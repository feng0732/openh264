/*!
 * \file ParamSetManagementTest.cpp
 *
 * Unit / contract tests for H.264 parameter-set management while a call
 * adaptively switches between high and low resolutions, and for multi
 * spatial layer (SVC / simulcast) outputs.
 *
 * The tests deliberately verify the *continuously decodable bitstream
 * contract* instead of only checking that encoder/decoder calls return
 * success:
 *
 *  1. Every SPS/PPS / subset-SPS NAL emitted by the encoder carries an id
 *     and syntax content that matches one of the valid encoding
 *     configurations of the session.  A single persistent receiver caches
 *     the parameter sets across the whole switch sequence; every access
 *     unit must still decode error-free and produce a picture whose
 *     dimensions equal the active configuration.  Switching back to a
 *     previously used resolution must resolve to the same parameter-set
 *     identity under the listing policies (and to fresh, strictly
 *     increasing identities under INCREASING_ID), so a cached old parameter
 *     set can never be confused with a new configuration.
 *
 *  2. Parameter-set management stays consistent with the encoder session
 *     switch state: the public EParameterSetStrategy policies
 *     (CONSTANT_ID / INCREASING_ID / SPS_LISTING /
 *     SPS_LISTING_AND_PPS_INCREASING / SPS_PPS_LISTING) are exercised through
 *     the public encoder API with full round-trip decoding.  For SVC with
 *     two spatial layers the base layer and the enhancement layer keep
 *     their own dependencies (base SPS/PPS versus subset-SPS/PPS); the
 *     base layer is decoded independently from the base NAL subset and the
 *     full stream is decoded by a second persistent decoder.  Simulcast AVC
 *     layers are checked as independent per-layer streams.
 *
 * A implementation that only returns cmResultSuccess from the API calls but
 * emits parameter sets that do not match the active configuration, reuses an
 * id for different content, or breaks a layer dependency will fail the
 * decode-state / output-dimension / NAL-reference assertions below.
 */

#include <gtest/gtest.h>

#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "codec_api.h"
#include "codec_app_def.h"
#include "codec_def.h"
#include "wels_common_defs.h"

using namespace WelsCommon;

namespace {

// ---------------------------------------------------------------------------
// Minimal Annex-B NAL inspection for the parameter-set identity contract.
//
// SFrameBSInfo gives us each NAL as a byte range (pBsBuf + accumulated
// pNalLengthInByte[]); every encoded NAL is written with a 4-byte start code
// and pNalLengthInByte counts the whole NAL including that start code
// (see WelsEncodeNal() in codec/encoder/core/src/nal_encap.cpp).
// ---------------------------------------------------------------------------

struct NalUnit {
  int layer_index;     // index in SFrameBSInfo::sLayerInfo
  int spatial_id;      // SLayerBSInfo::uiSpatialId
  int nal_type;        // NAL unit type (after the start code / header byte)
  int nal_ref_idc;
  std::vector<uint8_t> bytes;  // full NAL, 4-byte start code included
};

struct AccessUnit {
  std::vector<NalUnit> nals;
  std::vector<uint8_t> bytes;  // concatenation of every NAL in presentation order
};

AccessUnit CollectAccessUnit (const SFrameBSInfo& info) {
  AccessUnit au;
  for (int layer = 0; layer < info.iLayerNum; ++layer) {
    const SLayerBSInfo& layer_info = info.sLayerInfo[layer];
    size_t offset = 0;
    for (int nal = 0; nal < layer_info.iNalCount; ++nal) {
      const int len = layer_info.pNalLengthInByte[nal];
      NalUnit unit;
      unit.layer_index = layer;
      unit.spatial_id = layer_info.uiSpatialId;
      if (len > 0) {
        unit.bytes.assign (layer_info.pBsBuf + offset, layer_info.pBsBuf + offset + len);
      }
      offset += static_cast<size_t> (len);
      unit.nal_type = -1;
      unit.nal_ref_idc = 0;
      // layout: [0..3] = 00 00 00 01 start code, [4] = NAL header
      if (unit.bytes.size() >= 5 && unit.bytes[0] == 0 && unit.bytes[1] == 0
          && unit.bytes[2] == 0 && unit.bytes[3] == 1) {
        unit.nal_type = unit.bytes[4] & 0x1f;
        unit.nal_ref_idc = (unit.bytes[4] >> 5) & 0x03;
      }
      au.nals.push_back (unit);
      au.bytes.insert (au.bytes.end(), unit.bytes.begin(), unit.bytes.end());
    }
  }
  return au;
}

// Remove emulation-prevention bytes (00 00 03 -> 00 00) so Exp-Golomb and
// fixed syntax fields can be read from the RBSP.
std::vector<uint8_t> RbspUnescape (const uint8_t* data, size_t size) {
  std::vector<uint8_t> rbsp;
  rbsp.reserve (size);
  int zero_count = 0;
  for (size_t i = 0; i < size; ++i) {
    const uint8_t b = data[i];
    if (zero_count == 2 && b == 0x03) {
      zero_count = 0;  // drop the emulation prevention byte
      continue;
    }
    rbsp.push_back (b);
    zero_count = (b == 0) ? zero_count + 1 : 0;
  }
  return rbsp;
}

class BitReader {
 public:
  BitReader (const uint8_t* data, size_t size, size_t start_bit = 0)
      : data_ (data), size_ (size), bit_ (start_bit) {}

  int ReadBit () {
    if ((bit_ >> 3) >= size_) return -1;
    const int b = (data_[bit_ >> 3] >> (7 - (bit_ & 7))) & 0x01;
    ++bit_;
    return b;
  }

  uint32_t ReadUe () {
    int leading_zeros = 0;
    while (ReadBit() == 0) {
      ++leading_zeros;
      if (leading_zeros > 32) return 0xffffffffu;
    }
    uint32_t value = 1;
    for (int i = 0; i < leading_zeros; ++i) {
      const int b = ReadBit();
      if (b < 0) return 0xffffffffu;
      value = (value << 1) | static_cast<uint32_t> (b);
    }
    return value - 1;
  }

  int32_t ReadSe () {
    const uint32_t v = ReadUe();
    if (v == 0xffffffffu) return 0;
    return (v & 1u) ? static_cast<int32_t> ((v + 1) / 2)
                    : -static_cast<int32_t> (v / 2);
  }

 private:
  const uint8_t* data_;
  size_t size_;
  size_t bit_;
};

struct SpsDescriptor {
  int id = -1;            // seq_parameter_set_id as written in the bitstream
  int profile_idc = -1;
  int mb_width = 0;       // (pic_width_in_mbs_minus1 + 1) * 16
  int mb_height = 0;      // (pic_height_in_map_units_minus1 + 1) * 16
  int width = 0;          // luma width implied by the MB grid
  int height = 0;         // luma height implied by the MB grid
};

// Parse the fields needed to identify an SPS / subset-SPS: its id and the
// picture size declared by the parameter set.  OpenH264 test configurations
// use MB-aligned resolutions with cropping offsets zero, so the MB-grid size
// is exactly the configured layer size.
bool ParseSpsDescriptor (const NalUnit& nal, SpsDescriptor& out) {
  if (nal.bytes.size() < 6) return false;
  out.profile_idc = nal.bytes[5];
  const std::vector<uint8_t> rbsp = RbspUnescape (nal.bytes.data() + 5, nal.bytes.size() - 5);
  if (rbsp.size() < 4) return false;
  BitReader br (rbsp.data(), rbsp.size(), 24);  // skip profile/constraint/level
  out.id = static_cast<int> (br.ReadUe());

  // High profiles carry extra sequence-level syntax before the frame size.
  const int profile = out.profile_idc;
  if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44
      || profile == 83 || profile == 86 || profile == 118 || profile == 128
      || profile == 138 || profile == 139 || profile == 134 || profile == 135) {
    const uint32_t chroma_format = br.ReadUe();
    if (chroma_format == 3) br.ReadBit();  // separate_colour_plane_flag
    br.ReadUe();                           // bit_depth_luma_minus8
    br.ReadUe();                           // bit_depth_chroma_minus8
    br.ReadBit();                          // qpprime_y_zero_transform_bypass_flag
    if (br.ReadBit()) {                   // seq_scaling_matrix_present_flag
      for (int list = 0; list < 8; ++list) {
        if (br.ReadBit()) {                // seq_scaling_list_present_flag
          const int size = (list < 6) ? 16 : 64;
          int last_scale = 8;
          int next_scale = 8;
          for (int j = 0; j < size; ++j) {
            if (next_scale != 0) {
              const int delta = br.ReadSe();
              next_scale = (last_scale + delta + 256) % 256;
            }
            if (next_scale != 0) last_scale = next_scale;
          }
        }
      }
    }
  }

  br.ReadUe();  // log2_max_frame_num_minus4
  const uint32_t pic_order_cnt_type = br.ReadUe();
  if (pic_order_cnt_type == 0) {
    br.ReadUe();  // log2_max_pic_order_cnt_lsb_minus4
  } else if (pic_order_cnt_type == 1) {
    br.ReadBit();  // delta_pic_order_always_zero_flag
    br.ReadSe();   // offset_for_non_ref_pic
    br.ReadSe();   // offset_for_top_to_bottom_field
    const uint32_t cycle = br.ReadUe();
    for (uint32_t i = 0; i < cycle; ++i) br.ReadSe();
  }
  br.ReadUe();  // max_num_ref_frames
  br.ReadBit();  // gaps_in_frame_num_value_allowed_flag
  const uint32_t width_mbs_minus1 = br.ReadUe();
  const uint32_t height_map_units_minus1 = br.ReadUe();
  const int frame_mbs_only_flag = br.ReadBit();

  out.mb_width = static_cast<int> ((width_mbs_minus1 + 1) * 16);
  out.mb_height = static_cast<int> ((height_map_units_minus1 + 1) * 16);
  out.width = out.mb_width;
  out.height = (frame_mbs_only_flag ? 1 : 2) * out.mb_height;
  return out.id >= 0 && out.width > 0 && out.height > 0;
}

struct PpsDescriptor {
  int id = -1;
  int sps_id = -1;
};

bool ParsePpsDescriptor (const NalUnit& nal, PpsDescriptor& out) {
  if (nal.bytes.size() < 6) return false;
  const std::vector<uint8_t> rbsp = RbspUnescape (nal.bytes.data() + 5, nal.bytes.size() - 5);
  BitReader br (rbsp.data(), rbsp.size(), 0);
  out.id = static_cast<int> (br.ReadUe());
  out.sps_id = static_cast<int> (br.ReadUe());
  return out.id >= 0 && out.sps_id >= 0;
}

// Return the pic_parameter_set_id referenced by a VCL slice NAL.
// Type 1/5 (AVC base layer) put the slice header right after the NAL header;
// type 20 (SVC coded slice extension) has the 3-byte SVC NAL header extension
// between the NAL header and the RBSP slice header.
int ParseSlicePpsId (const NalUnit& nal) {
  size_t payload_offset = 5;  // 4-byte start code + 1-byte NAL header
  if (nal.nal_type == NAL_UNIT_CODED_SLICE_EXT) payload_offset = 8;
  if (nal.bytes.size() <= payload_offset) return -1;
  const std::vector<uint8_t> rbsp =
      RbspUnescape (nal.bytes.data() + payload_offset, nal.bytes.size() - payload_offset);
  BitReader br (rbsp.data(), rbsp.size(), 0);
  br.ReadUe();  // first_mb_in_slice
  br.ReadUe();  // slice_type
  return static_cast<int> (br.ReadUe());  // pic_parameter_set_id
}

bool IsSpsNal (int type) { return type == NAL_SPS; }          // 7
bool IsSubsetSpsNal (int type) { return type == NAL_UNIT_SUBSET_SPS; }  // 15
bool IsPpsNal (int type) { return type == NAL_PPS; }         // 8
bool IsParameterSetNal (int type) { return IsSpsNal (type) || IsSubsetSpsNal (type) || IsPpsNal (type); }
bool IsBaseVclNal (int type) { return type == NAL_UNIT_CODED_SLICE || type == NAL_UNIT_CODED_SLICE_IDR; }
bool IsEnhancementVclNal (int type) { return type == NAL_UNIT_CODED_SLICE_EXT; }

// ---------------------------------------------------------------------------
// Deterministic test configuration and frame generation.
// ---------------------------------------------------------------------------

struct LayerSpec {
  int width;
  int height;
};

struct PhaseSpec {
  int width;               // input / top-layer luma size
  int height;
  int layer_num;
  LayerSpec layers[MAX_SPATIAL_LAYER_NUM];
};

SEncParamExt MakeSwitchParam (ISVCEncoder* encoder, const PhaseSpec& phase,
                              EParameterSetStrategy strategy, bool simulcast_avc) {
  SEncParamExt param;
  encoder->GetDefaultParams (&param);

  param.iUsageType = CAMERA_VIDEO_REAL_TIME;
  param.iPicWidth = phase.width;
  param.iPicHeight = phase.height;
  param.iTargetBitrate = 1000000;
  param.iRCMode = RC_OFF_MODE;           // deterministic, no rate-control skips
  param.fMaxFrameRate = 30.0f;
  param.iMultipleThreadIdc = 1;         // single-threaded, deterministic output
  param.uiIntraPeriod = 300;             // phase-entry IDRs come from the switch reset
  param.iNumRefFrame = AUTO_REF_PIC_COUNT;
  param.iTemporalLayerNum = 1;
  param.iSpatialLayerNum = phase.layer_num;
  param.bSimulcastAVC = simulcast_avc;
  param.eSpsPpsIdStrategy = strategy;
  param.bEnableFrameSkip = false;
  param.iEntropyCodingModeFlag = 0;      // CAVLC
  param.bEnableDenoise = false;
  param.bEnableBackgroundDetection = false;
  param.bEnableAdaptiveQuant = false;
  param.bEnableSceneChangeDetect = false;
  param.bEnableLongTermReference = false;
  param.bEnableFrameCroppingFlag = true;

  for (int i = 0; i < MAX_SPATIAL_LAYER_NUM; ++i) {
    SSpatialLayerConfig& layer = param.sSpatialLayers[i];
    if (i < phase.layer_num) {
      layer.iVideoWidth = phase.layers[i].width;
      layer.iVideoHeight = phase.layers[i].height;
      layer.fFrameRate = 30.0f;
      layer.iSpatialBitrate = 500000;
      layer.iMaxSpatialBitrate = 1000000;
      layer.uiProfileIdc = PRO_UNKNOWN;   // let the encoder pick the compatible profile
      layer.uiLevelIdc = LEVEL_UNKNOWN;
      layer.iDLayerQp = 0;
      layer.sSliceArgument.uiSliceMode = SM_SINGLE_SLICE;
      layer.sSliceArgument.uiSliceNum = 1;
    }
  }
  return param;
}

// A deterministic I420 picture whose content changes with the frame index so
// that P frames are real inter-coded frames rather than skipped/empty.
struct YuvPicture {
  std::vector<uint8_t> buffer;
  SSourcePicture pic;

  void Fill (int width, int height, int frame_index) {
    const size_t luma_size = static_cast<size_t> (width) * height;
    buffer.assign (luma_size * 3 / 2, 0);
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        buffer[y * width + x] = static_cast<uint8_t> ((x * 2 + y * 3 + frame_index * 17) & 0xff);
      }
    }
    uint8_t* u = buffer.data() + luma_size;
    uint8_t* v = u + (luma_size / 4);
    for (int y = 0; y < height / 2; ++y) {
      for (int x = 0; x < width / 2; ++x) {
        u[y * (width / 2) + x] = static_cast<uint8_t> (128 + ((x + frame_index) % 40));
        v[y * (width / 2) + x] = static_cast<uint8_t> (128 + ((y + frame_index) % 40));
      }
    }
    memset (&pic, 0, sizeof (pic));
    pic.iColorFormat = videoFormatI420;
    pic.iPicWidth = width;
    pic.iPicHeight = height;
    pic.iStride[0] = width;
    pic.iStride[1] = width / 2;
    pic.iStride[2] = width / 2;
    pic.pData[0] = buffer.data();
    pic.pData[1] = u;
    pic.pData[2] = v;
    pic.uiTimeStamp = frame_index * 33;
  }
};

struct DecodeResult {
  bool frame_ready = false;
  int width = 0;
  int height = 0;
  DECODING_STATE state = dsErrorFree;
};

// Persistent decoder: mirrors the receiving endpoint that keeps every
// parameter set it has already received and must interpret each new image.
class PersistentDecoder {
 public:
  bool Init () {
    long rv = WelsCreateDecoder (&decoder_);
    if (rv != 0 || decoder_ == nullptr) return false;
    SDecodingParam dec_param;
    memset (&dec_param, 0, sizeof (dec_param));
    dec_param.uiTargetDqLayer = UCHAR_MAX;
    dec_param.eEcActiveIdc = ERROR_CON_SLICE_COPY;
    dec_param.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_DEFAULT;
    if (decoder_->Initialize (&dec_param) != 0) return false;
    int trace_level = WELS_LOG_ERROR;
    decoder_->SetOption (DECODER_OPTION_TRACE_LEVEL, &trace_level);
    return true;
  }

  DecodeResult Decode (const std::vector<uint8_t>& bitstream) {
    DecodeResult result;
    unsigned char* dst[3] = {nullptr, nullptr, nullptr};
    SBufferInfo buffer_info;
    memset (&buffer_info, 0, sizeof (buffer_info));
    result.state = decoder_->DecodeFrameNoDelay (bitstream.data(),
                                                 static_cast<int> (bitstream.size()),
                                                 dst, &buffer_info);
    result.frame_ready = (buffer_info.iBufferStatus == 1);
    result.width = buffer_info.UsrData.sSystemBuffer.iWidth;
    result.height = buffer_info.UsrData.sSystemBuffer.iHeight;
    return result;
  }

  int FlushPending (std::vector<std::pair<int, int> >* output_sizes) {
    int flushed = 0;
    for (int i = 0; i < 16; ++i) {
      unsigned char* dst[3] = {nullptr, nullptr, nullptr};
      SBufferInfo buffer_info;
      memset (&buffer_info, 0, sizeof (buffer_info));
      const DECODING_STATE state = decoder_->FlushFrame (dst, &buffer_info);
      if (state != dsErrorFree) break;
      if (buffer_info.iBufferStatus != 1) break;
      if (output_sizes != nullptr) {
        output_sizes->push_back (std::make_pair (buffer_info.UsrData.sSystemBuffer.iWidth,
                                                 buffer_info.UsrData.sSystemBuffer.iHeight));
      }
      ++flushed;
    }
    return flushed;
  }

  void Destroy () {
    if (decoder_ != nullptr) {
      decoder_->Uninitialize();
      WelsDestroyDecoder (decoder_);
      decoder_ = nullptr;
    }
  }

 private:
  ISVCDecoder* decoder_ = nullptr;
};

struct PhaseIdentity {
  int phase_index = 0;
  int expected_width = 0;
  int expected_height = 0;
  int active_sps_id = -1;   // SPS id resolved through the phase-entry IDR PPS
  int active_pps_id = -1;
  std::vector<SpsDescriptor> emitted_sps;
  std::vector<PpsDescriptor> emitted_pps;
};

// Receiver-side parameter-set caches with newest-same-id-wins semantics,
// matching how a decoder overwrites a parameter set when a new NAL with the
// same id arrives.
struct ReceiverParamCache {
  std::map<int, SpsDescriptor> sps;         // NAL type 7  (AVC SPS)
  std::map<int, SpsDescriptor> subset_sps;  // NAL type 15 (SVC subset SPS)
  std::map<int, PpsDescriptor> pps;         // NAL type 8  (PPS)

  void Ingest (const AccessUnit& au) {
    for (const NalUnit& nal : au.nals) {
      if (IsSpsNal (nal.nal_type)) {
        SpsDescriptor desc;
        if (ParseSpsDescriptor (nal, desc)) sps[desc.id] = desc;
      } else if (IsSubsetSpsNal (nal.nal_type)) {
        SpsDescriptor desc;
        if (ParseSpsDescriptor (nal, desc)) subset_sps[desc.id] = desc;
      } else if (IsPpsNal (nal.nal_type)) {
        PpsDescriptor desc;
        if (ParsePpsDescriptor (nal, desc)) pps[desc.id] = desc;
      }
    }
  }
};

// Verify the parameter-set reference graph of one access unit against the
// receiver caches (already updated with this AU's parameter sets) and check
// that every referenced SPS declares exactly the layer size expected for the
// active phase.  Returns the resolved (pps id, sps id) of the first base-layer
// IDR slice, or (-1,-1) when the AU has no base IDR slice.
void CheckBaseLayerGraph (const AccessUnit& au, const ReceiverParamCache& cache,
                          int expected_width, int expected_height,
                          int* idr_pps_id = nullptr, int* idr_sps_id = nullptr) {
  for (const NalUnit& nal : au.nals) {
    if (!IsBaseVclNal (nal.nal_type)) continue;
    const int pps_id = ParseSlicePpsId (nal);
    ASSERT_GE (pps_id, 0) << "base VCL NAL type " << nal.nal_type << " has no PPS id";
    auto pps_it = cache.pps.find (pps_id);
    ASSERT_TRUE (pps_it != cache.pps.end())
        << "base slice references PPS id " << pps_id << " that the receiver never cached";
    const int sps_id = pps_it->second.sps_id;
    auto sps_it = cache.sps.find (sps_id);
    ASSERT_TRUE (sps_it != cache.sps.end())
        << "PPS id " << pps_id << " references SPS id " << sps_id << " that the receiver never cached";
    EXPECT_EQ (sps_it->second.width, expected_width)
        << "SPS id " << sps_id << " content (" << sps_it->second.width << "x"
        << sps_it->second.height << ") does not match active config "
        << expected_width << "x" << expected_height;
    EXPECT_EQ (sps_it->second.height, expected_height);
    if (nal.nal_type == NAL_UNIT_CODED_SLICE_IDR && idr_pps_id != nullptr) {
      *idr_pps_id = pps_id;
      if (idr_sps_id != nullptr) *idr_sps_id = sps_id;
    }
  }
}

void CheckEnhancementLayerGraph (const AccessUnit& au, const ReceiverParamCache& cache,
                                 int expected_width, int expected_height) {
  for (const NalUnit& nal : au.nals) {
    if (!IsEnhancementVclNal (nal.nal_type)) continue;
    const int pps_id = ParseSlicePpsId (nal);
    ASSERT_GE (pps_id, 0) << "enhancement VCL NAL has no PPS id";
    auto pps_it = cache.pps.find (pps_id);
    ASSERT_TRUE (pps_it != cache.pps.end())
        << "enhancement slice references PPS id " << pps_id << " that the receiver never cached";
    const int subset_id = pps_it->second.sps_id;
    auto subset_it = cache.subset_sps.find (subset_id);
    ASSERT_TRUE (subset_it != cache.subset_sps.end())
        << "enhancement PPS id " << pps_id << " references subset SPS id " << subset_id
        << " that the receiver never cached";
    EXPECT_EQ (subset_it->second.width, expected_width)
        << "subset SPS id " << subset_id << " content (" << subset_it->second.width << "x"
        << subset_it->second.height << ") does not match enhancement config "
        << expected_width << "x" << expected_height;
    EXPECT_EQ (subset_it->second.height, expected_height);
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Suite 1: every public numbering strategy, single spatial layer, deterministic
// high<->low resolution switch sequence on one persistent receiver.
// ---------------------------------------------------------------------------

class ParamSetSwitchMatrixTest : public ::testing::TestWithParam<EParameterSetStrategy> {};

TEST_P (ParamSetSwitchMatrixTest, ResolutionSwitchSequence_RemainsContinuouslyDecodable) {
  const EParameterSetStrategy strategy = GetParam();

  const PhaseSpec low = {320, 240, 1, {{320, 240}, {0, 0}, {0, 0}, {0, 0}}};
  const PhaseSpec high = {640, 480, 1, {{640, 480}, {0, 0}, {0, 0}, {0, 0}}};
  const PhaseSpec phases[4] = {low, high, low, high};
  const char* phase_tags[4] = {"LOW#1", "HIGH#1", "LOW#2", "HIGH#2"};
  const int kFramesPerPhase = 3;
  const int kTotalFrames = 4 * kFramesPerPhase;

  ISVCEncoder* encoder = nullptr;
  ASSERT_EQ (WelsCreateSVCEncoder (&encoder), 0);
  ASSERT_NE (encoder, nullptr);
  int trace_level = WELS_LOG_ERROR;
  encoder->SetOption (ENCODER_OPTION_TRACE_LEVEL, &trace_level);

  PersistentDecoder decoder;
  ASSERT_TRUE (decoder.Init());

  ReceiverParamCache cache;
  std::vector<PhaseIdentity> phase_identities;
  int decoded_frames = 0;
  int frame_index = 0;

  SEncParamExt initial_param = MakeSwitchParam (encoder, phases[0], strategy, false);
  ASSERT_EQ (encoder->InitializeExt (&initial_param), cmResultSuccess)
      << "InitializeExt failed for strategy " << static_cast<int> (strategy);

  for (int phase = 0; phase < 4; ++phase) {
    if (phase > 0) {
      SEncParamExt switched_param = MakeSwitchParam (encoder, phases[phase], strategy, false);
      const int rv = encoder->SetOption (ENCODER_OPTION_SVC_ENCODE_PARAM_EXT, &switched_param);
      ASSERT_EQ (rv, cmResultSuccess)
          << "SetOption failed at " << phase_tags[phase] << " for strategy "
          << static_cast<int> (strategy) << " rv=" << rv;
    }

    for (int frame = 0; frame < kFramesPerPhase; ++frame, ++frame_index) {
      YuvPicture picture;
      picture.Fill (phases[phase].width, phases[phase].height, frame_index);

      SFrameBSInfo frame_info;
      memset (&frame_info, 0, sizeof (frame_info));
      const int encode_rv = encoder->EncodeFrame (&picture.pic, &frame_info);
      ASSERT_EQ (encode_rv, cmResultSuccess)
          << "EncodeFrame failed at " << phase_tags[phase] << " frame " << frame
          << " rv=" << encode_rv;

      const AccessUnit au = CollectAccessUnit (frame_info);
      ASSERT_FALSE (au.bytes.empty()) << "empty access unit at " << phase_tags[phase];

      const bool phase_entry_idr = (frame == 0);
      PhaseIdentity* identity = nullptr;
      if (phase_entry_idr) {
        phase_identities.push_back (PhaseIdentity());
        identity = &phase_identities.back();
        identity->phase_index = phase;
        identity->expected_width = phases[phase].width;
        identity->expected_height = phases[phase].height;
        for (const NalUnit& nal : au.nals) {
          if (IsSpsNal (nal.nal_type)) {
            SpsDescriptor desc;
            if (ParseSpsDescriptor (nal, desc)) identity->emitted_sps.push_back (desc);
          } else if (IsPpsNal (nal.nal_type)) {
            PpsDescriptor desc;
            if (ParsePpsDescriptor (nal, desc)) identity->emitted_pps.push_back (desc);
          }
        }
      }

      // Receiver caches the parameter sets of this AU before decoding it.
      cache.Ingest (au);

      // Every slice must reference parameter sets that exist and whose content
      // matches the active encoding configuration.
      int idr_pps = -1;
      int idr_sps = -1;
      CheckBaseLayerGraph (au, cache, phases[phase].width, phases[phase].height,
                           phase_entry_idr ? &idr_pps : nullptr,
                           phase_entry_idr ? &idr_sps : nullptr);
      if (phase_entry_idr && identity != nullptr) {
        identity->active_pps_id = idr_pps;
        identity->active_sps_id = idr_sps;
        ASSERT_GE (identity->active_sps_id, 0)
            << "phase-entry IDR of " << phase_tags[phase] << " did not resolve an SPS";
      }

      // The persistent receiver must continuously decode every frame at the
      // resolution of the active configuration.  Checking only the API return
      // code would not catch a stream that the decoder cannot reconstruct.
      const DecodeResult result = decoder.Decode (au.bytes);
      EXPECT_EQ (result.state, dsErrorFree)
          << "decode error at " << phase_tags[phase] << " frame " << frame
          << " state=0x" << std::hex << static_cast<unsigned> (result.state);
      ASSERT_TRUE (result.frame_ready)
          << "decoder produced no picture at " << phase_tags[phase] << " frame " << frame;
      EXPECT_EQ (result.width, phases[phase].width)
          << "decoded width mismatch at " << phase_tags[phase];
      EXPECT_EQ (result.height, phases[phase].height)
          << "decoded height mismatch at " << phase_tags[phase];
      ++decoded_frames;
    }
  }

  std::vector<std::pair<int, int> > flushed_sizes;
  const int flushed = decoder.FlushPending (&flushed_sizes);
  EXPECT_EQ (decoded_frames + flushed, kTotalFrames)
      << "continuous decode contract broken: decoded " << decoded_frames
      << " + flushed " << flushed << " of " << kTotalFrames;
  for (size_t i = 0; i < flushed_sizes.size(); ++i) {
    // Flushed pictures belong to the last active phase (HIGH#2).
    EXPECT_EQ (flushed_sizes[i].first, high.width);
    EXPECT_EQ (flushed_sizes[i].second, high.height);
  }

  // ---- Public numbering-policy identity contract -----------------------
  ASSERT_EQ (phase_identities.size(), 4u);
  for (size_t i = 0; i < phase_identities.size(); ++i) {
    const PhaseIdentity& id = phase_identities[i];
    ASSERT_FALSE (id.emitted_sps.empty()) << phase_tags[i] << " IDR must carry an SPS";
    bool content_matches = false;
    for (size_t s = 0; s < id.emitted_sps.size(); ++s) {
      if (id.emitted_sps[s].width == id.expected_width
          && id.emitted_sps[s].height == id.expected_height) {
        content_matches = true;
      }
    }
    EXPECT_TRUE (content_matches)
        << "no emitted SPS at " << phase_tags[i] << " declares "
        << id.expected_width << "x" << id.expected_height;
  }

  if (strategy == CONSTANT_ID) {
    // Constant policy keeps id 0 for SPS and PPS; the new configuration is
    // carried by overwriting the parameter-set content at each IDR.
    for (size_t i = 0; i < phase_identities.size(); ++i) {
      EXPECT_EQ (phase_identities[i].active_sps_id, 0)
          << "CONSTANT_ID must keep SPS id 0 at " << phase_tags[i];
      EXPECT_EQ (phase_identities[i].active_pps_id, 0)
          << "CONSTANT_ID must keep PPS id 0 at " << phase_tags[i];
    }
  } else if (strategy == INCREASING_ID) {
    // Each adaptive switch starts a new IDR round with fresh, strictly
    // increasing bitstream ids; returning to an old resolution must not
    // reuse the old identity.
    for (size_t i = 1; i < phase_identities.size(); ++i) {
      EXPECT_LT (phase_identities[i - 1].active_sps_id, phase_identities[i].active_sps_id)
          << "INCREASING_ID SPS ids must strictly increase across " << phase_tags[i - 1]
          << " -> " << phase_tags[i];
      EXPECT_LT (phase_identities[i - 1].active_pps_id, phase_identities[i].active_pps_id)
          << "INCREASING_ID PPS ids must strictly increase across " << phase_tags[i - 1]
          << " -> " << phase_tags[i];
    }
    EXPECT_NE (phase_identities[0].active_sps_id, phase_identities[2].active_sps_id)
        << "returning to LOW must allocate a new SPS identity under INCREASING_ID";
    EXPECT_NE (phase_identities[1].active_sps_id, phase_identities[3].active_sps_id)
        << "returning to HIGH must allocate a new SPS identity under INCREASING_ID";
  } else if (strategy == SPS_LISTING || strategy == SPS_LISTING_AND_PPS_INCREASING) {
    // Listing policy reuses the SPS identity of a matching cached
    // configuration and allocates a distinct identity for a new size.
    std::map<std::pair<int, int>, int> sps_id_by_size;
    std::set<int> distinct_active_sps;
    for (size_t i = 0; i < phase_identities.size(); ++i) {
      const PhaseIdentity& id = phase_identities[i];
      const std::pair<int, int> size_key = std::make_pair (id.expected_width, id.expected_height);
      const std::map<std::pair<int, int>, int>::iterator it = sps_id_by_size.find (size_key);
      if (it == sps_id_by_size.end()) {
        sps_id_by_size[size_key] = id.active_sps_id;
      } else {
        EXPECT_EQ (it->second, id.active_sps_id)
            << "returning to " << id.expected_width << "x" << id.expected_height
            << " must reuse SPS id " << it->second << " (got " << id.active_sps_id
            << ") under the listing policy";
      }
      distinct_active_sps.insert (id.active_sps_id);
    }
    const int low_id = sps_id_by_size[std::make_pair (low.width, low.height)];
    const int high_id = sps_id_by_size[std::make_pair (high.width, high.height)];
    EXPECT_NE (low_id, high_id) << "different resolutions must own distinct listed SPS ids";
    EXPECT_EQ (distinct_active_sps.size(), 2u);
  }
  // The SPS_PPS_LISTING policy keeps its own PPS-list lifecycle and is
  // verified separately in SpsPpsListingTest below: in this version a
  // resolution switch after the listing has been generated is a rejected
  // (unsupported) transition rather than a continuous-switch flow, so it is
  // not part of this switch matrix (see the upstream
  // ParameterSetStrategy_SPS_PPS_LISTING3 expectation).
  decoder.Destroy();
  encoder->Uninitialize();
  WelsDestroySVCEncoder (encoder);
}

INSTANTIATE_TEST_SUITE_P (PublicParameterSetStrategies, ParamSetSwitchMatrixTest,
                          ::testing::Values (CONSTANT_ID, INCREASING_ID, SPS_LISTING,
                                             SPS_LISTING_AND_PPS_INCREASING));

// ---------------------------------------------------------------------------
// Suite 1b: SPS_PPS_LISTING lifecycle on a stable configuration.
//
// The listing policy pre-populates the whole PPS id list and maps successive
// IDR rounds to distinct PPS identities (iPpsIdList[idrLoop]); every IDR
// re-lists the SPS and the PPS list so a persistent receiver can resolve
// the referenced parameter sets.  The test verifies the numbering/content
// contract and continuous decoding across several forced IDR rounds.
// ---------------------------------------------------------------------------

TEST (SpsPpsListingTest, MultipleIdrRounds_ListPpsIdentitiesAndDecodeContinuously) {
  const int kWidth = 640;
  const int kHeight = 480;
  const int kFrameCount = 7;
  // Frames 3 and 5 are forced IDR rounds (frame 0 is an IDR by startup).
  const int kForcedIdrFrames[] = {3, 5};
  const int kExpectedIdrRoundCount = 3;  // frame 0 + two forced IDRs
  const int kExpectedActivePpsIds[] = {0, 1, 2};

  ISVCEncoder* encoder = nullptr;
  ASSERT_EQ (WelsCreateSVCEncoder (&encoder), 0);
  int trace_level = WELS_LOG_ERROR;
  encoder->SetOption (ENCODER_OPTION_TRACE_LEVEL, &trace_level);

  PersistentDecoder decoder;
  ASSERT_TRUE (decoder.Init());
  ReceiverParamCache cache;

  const PhaseSpec stable = {kWidth, kHeight, 1, {{kWidth, kHeight}, {0, 0}, {0, 0}, {0, 0}}};
  SEncParamExt param = MakeSwitchParam (encoder, stable, SPS_PPS_LISTING, false);
  ASSERT_EQ (encoder->InitializeExt (&param), cmResultSuccess);

  std::vector<int> idr_active_pps_ids;
  int total_distinct_pps_emitted = 0;
  std::set<int> all_emitted_pps_ids;
  int decoded_frames = 0;

  for (int frame = 0; frame < kFrameCount; ++frame) {
    for (size_t i = 0; i < sizeof (kForcedIdrFrames) / sizeof (kForcedIdrFrames[0]); ++i) {
      if (frame == kForcedIdrFrames[i]) {
        ASSERT_EQ (encoder->ForceIntraFrame (true), cmResultSuccess);
      }
    }

    YuvPicture picture;
    picture.Fill (kWidth, kHeight, frame);
    SFrameBSInfo frame_info;
    memset (&frame_info, 0, sizeof (frame_info));
    ASSERT_EQ (encoder->EncodeFrame (&picture.pic, &frame_info), cmResultSuccess);

    const AccessUnit au = CollectAccessUnit (frame_info);
    cache.Ingest (au);

    int idr_pps = -1;
    int idr_sps = -1;
    CheckBaseLayerGraph (au, cache, kWidth, kHeight, &idr_pps, &idr_sps);

    int pps_nal_count = 0;
    bool idr_round = false;
    for (const NalUnit& nal : au.nals) {
      if (IsPpsNal (nal.nal_type)) {
        PpsDescriptor desc;
        if (ParsePpsDescriptor (nal, desc)) {
          ++pps_nal_count;
          all_emitted_pps_ids.insert (desc.id);
        }
      }
      if (nal.nal_type == NAL_UNIT_CODED_SLICE_IDR) {
        idr_round = true;
      }
      if (IsSpsNal (nal.nal_type)) {
        SpsDescriptor desc;
        ASSERT_TRUE (ParseSpsDescriptor (nal, desc));
        EXPECT_EQ (desc.id, 0) << "SPS_PPS_LISTING keeps the single SPS identity at id 0";
        EXPECT_EQ (desc.width, kWidth);
        EXPECT_EQ (desc.height, kHeight);
      }
    }
    total_distinct_pps_emitted = static_cast<int> (all_emitted_pps_ids.size());

    if (idr_round) {
      ASSERT_GE (idr_pps, 0) << "IDR round at frame " << frame << " must reference a listed PPS";
      idr_active_pps_ids.push_back (idr_pps);
      // Each IDR round re-lists a PPS array containing the active identity.
      EXPECT_GE (pps_nal_count, 2) << "listing policy must emit a PPS list at the IDR";
    }

    const DecodeResult result = decoder.Decode (au.bytes);
    EXPECT_EQ (result.state, dsErrorFree) << "SPS_PPS_LISTING decode error at frame " << frame;
    ASSERT_TRUE (result.frame_ready) << "no decoded picture at frame " << frame;
    EXPECT_EQ (result.width, kWidth);
    EXPECT_EQ (result.height, kHeight);
    ++decoded_frames;
  }

  EXPECT_EQ (decoded_frames, kFrameCount);
  EXPECT_EQ (decoder.FlushPending (nullptr), 0);

  // The listing mapping assigns a fresh PPS identity to each successive IDR
  // round; every referenced id must be one of the emitted listed PPS NALs.
  ASSERT_EQ (static_cast<int> (idr_active_pps_ids.size()), kExpectedIdrRoundCount);
  for (int round = 0; round < kExpectedIdrRoundCount; ++round) {
    EXPECT_EQ (idr_active_pps_ids[round], kExpectedActivePpsIds[round])
        << "IDR round " << round << " must map to listed PPS id "
        << kExpectedActivePpsIds[round];
    EXPECT_TRUE (all_emitted_pps_ids.count (idr_active_pps_ids[round]) != 0)
        << "active PPS id " << idr_active_pps_ids[round] << " was never emitted";
  }
  EXPECT_GE (total_distinct_pps_emitted, kExpectedIdrRoundCount + 1);

  decoder.Destroy();
  encoder->Uninitialize();
  WelsDestroySVCEncoder (encoder);
}

// ---------------------------------------------------------------------------
// Suite 2: two spatial layers in SVC syntax (bSimulcastAVC=false).  The base
// layer depends on the AVC SPS/PPS; the enhancement layer depends on the
// subset SPS / its PPS.  Both dependencies must survive resolution switches
// on persistent receivers, and the base layer must be decodable from the
// base NAL subset alone.
// ---------------------------------------------------------------------------

class SvcLayerDependencyTest : public ::testing::TestWithParam<EParameterSetStrategy> {};

TEST_P (SvcLayerDependencyTest, TwoSpatialLayers_KeepDependenciesAcrossSwitch) {
  const EParameterSetStrategy strategy = GetParam();

  const PhaseSpec low = {640, 480, 2, {{320, 240}, {640, 480}, {0, 0}, {0, 0}}};
  const PhaseSpec high = {768, 576, 2, {{384, 288}, {768, 576}, {0, 0}, {0, 0}}};
  const PhaseSpec phases[3] = {low, high, low};
  const char* tags[3] = {"SVC-LOW", "SVC-HIGH", "SVC-LOW2"};
  const int kFramesPerPhase = 3;
  const int kTotalFrames = 3 * kFramesPerPhase;

  ISVCEncoder* encoder = nullptr;
  ASSERT_EQ (WelsCreateSVCEncoder (&encoder), 0);
  int trace_level = WELS_LOG_ERROR;
  encoder->SetOption (ENCODER_OPTION_TRACE_LEVEL, &trace_level);

  PersistentDecoder full_decoder;
  PersistentDecoder base_decoder;
  ASSERT_TRUE (full_decoder.Init());
  ASSERT_TRUE (base_decoder.Init());

  ReceiverParamCache cache;
  int full_decoded = 0;
  int base_decoded = 0;
  int frame_index = 0;

  SEncParamExt initial = MakeSwitchParam (encoder, phases[0], strategy, /*simulcast=*/false);
  ASSERT_EQ (encoder->InitializeExt (&initial), cmResultSuccess);

  for (int phase = 0; phase < 3; ++phase) {
    if (phase > 0) {
      SEncParamExt switched = MakeSwitchParam (encoder, phases[phase], strategy, false);
      ASSERT_EQ (encoder->SetOption (ENCODER_OPTION_SVC_ENCODE_PARAM_EXT, &switched), cmResultSuccess)
          << "SVC switch failed at " << tags[phase] << " strategy " << static_cast<int> (strategy);
    }

    for (int frame = 0; frame < kFramesPerPhase; ++frame, ++frame_index) {
      const PhaseSpec& ph = phases[phase];
      YuvPicture picture;
      picture.Fill (ph.width, ph.height, frame_index);

      SFrameBSInfo frame_info;
      memset (&frame_info, 0, sizeof (frame_info));
      ASSERT_EQ (encoder->EncodeFrame (&picture.pic, &frame_info), cmResultSuccess);

      const AccessUnit au = CollectAccessUnit (frame_info);
      cache.Ingest (au);

      // Bitstream dependency graph: base slices -> AVC SPS of layer 0 size;
      // enhancement slices -> subset SPS of the top-layer size.
      CheckBaseLayerGraph (au, cache, ph.layers[0].width, ph.layers[0].height);
      CheckEnhancementLayerGraph (au, cache, ph.layers[1].width, ph.layers[1].height);

      // At every phase-entry IDR the stream must actually carry a base SPS
      // and a subset SPS whose content matches the two layer configurations.
      if (frame == 0) {
        bool found_base_sps = false;
        bool found_subset_sps = false;
        for (const NalUnit& nal : au.nals) {
          SpsDescriptor desc;
          if (IsSpsNal (nal.nal_type) && ParseSpsDescriptor (nal, desc)) {
            if (desc.width == ph.layers[0].width && desc.height == ph.layers[0].height) {
              found_base_sps = true;
            }
          }
          if (IsSubsetSpsNal (nal.nal_type) && ParseSpsDescriptor (nal, desc)) {
            if (desc.width == ph.layers[1].width && desc.height == ph.layers[1].height) {
              found_subset_sps = true;
            }
          }
        }
        EXPECT_TRUE (found_base_sps) << tags[phase] << ": missing base SPS for "
                                    << ph.layers[0].width << "x" << ph.layers[0].height;
        EXPECT_TRUE (found_subset_sps) << tags[phase] << ": missing subset SPS for "
                                       << ph.layers[1].width << "x" << ph.layers[1].height;
      }

      // Full SVC stream: one persistent decoder outputs the top layer.
      const DecodeResult full_result = full_decoder.Decode (au.bytes);
      EXPECT_EQ (full_result.state, dsErrorFree) << "full SVC decode error at " << tags[phase];
      ASSERT_TRUE (full_result.frame_ready) << "full decoder no output at " << tags[phase] << " f" << frame;
      EXPECT_EQ (full_result.width, ph.layers[1].width);
      EXPECT_EQ (full_result.height, ph.layers[1].height);
      ++full_decoded;

      // Base-only subset: all parameter sets plus the AVC base VCL NALs
      // (types 1/5; the enhancement uses type 20).  A second persistent
      // decoder must reconstruct the base layer at its own resolution for
      // every frame, proving the base dependency is self-contained and the
      // cached parameter sets stay valid across switches.
      std::vector<uint8_t> base_stream;
      for (const NalUnit& nal : au.nals) {
        if (IsParameterSetNal (nal.nal_type) || IsBaseVclNal (nal.nal_type)) {
          base_stream.insert (base_stream.end(), nal.bytes.begin(), nal.bytes.end());
        }
      }
      ASSERT_FALSE (base_stream.empty());
      const DecodeResult base_result = base_decoder.Decode (base_stream);
      EXPECT_EQ (base_result.state, dsErrorFree) << "base-layer decode error at " << tags[phase];
      ASSERT_TRUE (base_result.frame_ready) << "base decoder no output at " << tags[phase] << " f" << frame;
      EXPECT_EQ (base_result.width, ph.layers[0].width)
          << "base layer decoded size mismatch at " << tags[phase];
      EXPECT_EQ (base_result.height, ph.layers[0].height);
      ++base_decoded;
    }
  }

  EXPECT_EQ (full_decoded, kTotalFrames);
  EXPECT_EQ (base_decoded, kTotalFrames);
  EXPECT_EQ (full_decoder.FlushPending (nullptr), 0);
  EXPECT_EQ (base_decoder.FlushPending (nullptr), 0);

  full_decoder.Destroy();
  base_decoder.Destroy();
  encoder->Uninitialize();
  WelsDestroySVCEncoder (encoder);
}

// Listing policies are not supported for non-simulcast multi-layer SVC and
// are transparently adjusted to CONSTANT_ID during parameter validation
// (CWelsParametersetSpsListing::CheckParamCompatibility).  The resulting
// stream must still satisfy the continuous-decode contract with stable
// per-layer ids.
TEST (SvcLayerDependencyTest, SvcWithListingStrategy_IsCompatibleAndContinuous) {
  const PhaseSpec low = {640, 480, 2, {{320, 240}, {640, 480}, {0, 0}, {0, 0}}};
  const PhaseSpec high = {768, 576, 2, {{384, 288}, {768, 576}, {0, 0}, {0, 0}}};
  const PhaseSpec phases[2] = {low, high};

  ISVCEncoder* encoder = nullptr;
  ASSERT_EQ (WelsCreateSVCEncoder (&encoder), 0);
  int trace_level = WELS_LOG_ERROR;
  encoder->SetOption (ENCODER_OPTION_TRACE_LEVEL, &trace_level);
  PersistentDecoder full_decoder;
  ASSERT_TRUE (full_decoder.Init());
  ReceiverParamCache cache;

  SEncParamExt initial = MakeSwitchParam (encoder, phases[0], SPS_LISTING, false);
  ASSERT_EQ (encoder->InitializeExt (&initial), cmResultSuccess);

  int frames = 0;
  for (int phase = 0; phase < 2; ++phase) {
    if (phase > 0) {
      SEncParamExt switched = MakeSwitchParam (encoder, phases[phase], SPS_LISTING, false);
      ASSERT_EQ (encoder->SetOption (ENCODER_OPTION_SVC_ENCODE_PARAM_EXT, &switched), cmResultSuccess);
    }
    for (int frame = 0; frame < 2; ++frame) {
      YuvPicture picture;
      picture.Fill (phases[phase].width, phases[phase].height, frames);
      SFrameBSInfo info;
      memset (&info, 0, sizeof (info));
      ASSERT_EQ (encoder->EncodeFrame (&picture.pic, &info), cmResultSuccess);
      const AccessUnit au = CollectAccessUnit (info);
      cache.Ingest (au);
      CheckBaseLayerGraph (au, cache, phases[phase].layers[0].width, phases[phase].layers[0].height);
      CheckEnhancementLayerGraph (au, cache, phases[phase].layers[1].width, phases[phase].layers[1].height);
      const DecodeResult result = full_decoder.Decode (au.bytes);
      EXPECT_EQ (result.state, dsErrorFree);
      ASSERT_TRUE (result.frame_ready);
      EXPECT_EQ (result.width, phases[phase].layers[1].width);
      EXPECT_EQ (result.height, phases[phase].layers[1].height);
      ++frames;
    }
  }
  EXPECT_EQ (frames, 4);

  full_decoder.Destroy();
  encoder->Uninitialize();
  WelsDestroySVCEncoder (encoder);
}

INSTANTIATE_TEST_SUITE_P (SvcIdStrategies, SvcLayerDependencyTest,
                          ::testing::Values (CONSTANT_ID, INCREASING_ID));

// ---------------------------------------------------------------------------
// Suite 3: Simulcast AVC with two spatial layers.  Each layer is an independent
// AVC stream with its own SPS/PPS and must be decodable by its own persistent
// receiver across the resolution switch; parameter-set identities are
// per-layer stable under CONSTANT_ID.
// ---------------------------------------------------------------------------

TEST (SimulcastLayerTest, TwoLayers_AreIndependentAndTrackSwitch) {
  const PhaseSpec low = {640, 480, 2, {{320, 240}, {640, 480}, {0, 0}, {0, 0}}};
  const PhaseSpec high = {768, 576, 2, {{384, 288}, {768, 576}, {0, 0}, {0, 0}}};
  const PhaseSpec phases[3] = {low, high, low};
  const int kFramesPerPhase = 3;

  ISVCEncoder* encoder = nullptr;
  ASSERT_EQ (WelsCreateSVCEncoder (&encoder), 0);
  int trace_level = WELS_LOG_ERROR;
  encoder->SetOption (ENCODER_OPTION_TRACE_LEVEL, &trace_level);

  PersistentDecoder* layer_decoders[MAX_SPATIAL_LAYER_NUM] = {nullptr, nullptr, nullptr, nullptr};
  for (int layer = 0; layer < 2; ++layer) {
    layer_decoders[layer] = new PersistentDecoder();
    ASSERT_TRUE (layer_decoders[layer]->Init());
  }

  std::map<int, ReceiverParamCache> layer_caches;  // keyed by uiSpatialId
  int decoded_per_layer[2] = {0, 0};
  int frame_index = 0;

  SEncParamExt initial = MakeSwitchParam (encoder, phases[0], CONSTANT_ID, /*simulcast=*/true);
  ASSERT_EQ (encoder->InitializeExt (&initial), cmResultSuccess);

  for (int phase = 0; phase < 3; ++phase) {
    if (phase > 0) {
      SEncParamExt switched = MakeSwitchParam (encoder, phases[phase], CONSTANT_ID, true);
      ASSERT_EQ (encoder->SetOption (ENCODER_OPTION_SVC_ENCODE_PARAM_EXT, &switched), cmResultSuccess);
    }
    for (int frame = 0; frame < kFramesPerPhase; ++frame, ++frame_index) {
      const PhaseSpec& ph = phases[phase];
      YuvPicture picture;
      picture.Fill (ph.width, ph.height, frame_index);
      SFrameBSInfo info;
      memset (&info, 0, sizeof (info));
      ASSERT_EQ (encoder->EncodeFrame (&picture.pic, &info), cmResultSuccess);
      const AccessUnit au = CollectAccessUnit (info);

      // Group NAL bytes by the public uiSpatialId metadata; in simulcast each
      // group is a self-contained AVC layer (SPS + PPS + slices).
      std::vector<uint8_t> layer_stream[MAX_SPATIAL_LAYER_NUM];
      AccessUnit layer_au[MAX_SPATIAL_LAYER_NUM];
      for (size_t i = 0; i < au.nals.size(); ++i) {
        const NalUnit& nal = au.nals[i];
        ASSERT_GE (nal.spatial_id, 0);
        ASSERT_LT (nal.spatial_id, MAX_SPATIAL_LAYER_NUM);
        layer_stream[nal.spatial_id].insert (layer_stream[nal.spatial_id].end(),
                                             nal.bytes.begin(), nal.bytes.end());
        layer_au[nal.spatial_id].nals.push_back (nal);
        layer_au[nal.spatial_id].bytes.insert (layer_au[nal.spatial_id].bytes.end(),
                                               nal.bytes.begin(), nal.bytes.end());
      }

      for (int layer = 0; layer < ph.layer_num; ++layer) {
        ASSERT_FALSE (layer_stream[layer].empty()) << "simulcast layer " << layer << " missing NALs";
        ReceiverParamCache& cache = layer_caches[layer];
        cache.Ingest (layer_au[layer]);
        CheckBaseLayerGraph (layer_au[layer], cache, ph.layers[layer].width, ph.layers[layer].height);

        const DecodeResult result = layer_decoders[layer]->Decode (layer_stream[layer]);
        EXPECT_EQ (result.state, dsErrorFree)
            << "simulcast layer " << layer << " decode error at phase " << phase;
        ASSERT_TRUE (result.frame_ready)
            << "simulcast layer " << layer << " no output at phase " << phase << " f" << frame;
        EXPECT_EQ (result.width, ph.layers[layer].width);
        EXPECT_EQ (result.height, ph.layers[layer].height);
        ++decoded_per_layer[layer];
      }
    }
  }

  EXPECT_EQ (decoded_per_layer[0], 3 * kFramesPerPhase);
  EXPECT_EQ (decoded_per_layer[1], 3 * kFramesPerPhase);

  for (int layer = 0; layer < 2; ++layer) {
    EXPECT_EQ (layer_decoders[layer]->FlushPending (nullptr), 0);
    layer_decoders[layer]->Destroy();
    delete layer_decoders[layer];
  }
  encoder->Uninitialize();
  WelsDestroySVCEncoder (encoder);
}
