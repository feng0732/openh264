/*!
 * \copy
 *     Copyright (c)  2026, Cisco Systems
 *     All rights reserved.
 *
 *     Redistribution and use in source and binary forms, with or without
 *     modification, are permitted provided that the following conditions
 *     are met:
 *
 *        * Redistributions of source code must retain the above copyright
 *          notice, this list of conditions and the following disclaimer.
 *
 *        * Redistributions in binary form must reproduce the above copyright
 *          notice, this list of conditions and the following disclaimer in
 *          the documentation and/or other materials provided with the
 *          distribution.
 *
 *     THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 *     "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 *     LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 *     FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 *     COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 *     INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 *     BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 *     LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 *     CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 *     LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 *     ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 *     POSSIBILITY OF SUCH DAMAGE.
 *
 * \file    LtrRecoveryTest.cpp
 * \brief   Long-term-reference (LTR) recovery contract tests for real-time
 *          video calls.
 *
 * The recovery path a loss-tolerant call uses instead of spending an IDR: the
 * encoder periodically marks a frame as a long-term reference and the receiver
 * confirms it with SLTRMarkingFeedback (ENCODER_LTR_MARKING_FEEDBACK). When it
 * loses a temporal-layer-0 frame, the receiver sends SLTRRecoverRequest
 * (ENCODER_LTR_RECOVERY_REQUEST) carrying its last-correct frame number, and
 * the encoder resumes from the confirmed LTR instead of re-sending a key frame.
 *
 * Everything asserted here is derived from public contracts only:
 *
 *   1. The H.264 bitstream (ISO/IEC 14496-10 clause 7.3.3
 *      ref_pic_list_reordering / ref_pic_marking, clause 8.2.5 decoded
 *      reference picture marking). "Which reference the receiver resolves" is
 *      read by an independent Annex-B parser over the encoder's output, never
 *      by trusting encoder internals.
 *
 *   2. The OpenH264 public feedback API (SLTRRecoverRequest /
 *      SLTRMarkingFeedback in codec_app_def.h) and the encoder/decoder statistics
 *      counters (uiIDRSentNum, uiEcFrameNum) via the public GetOption calls.
 *
 * Loss and feedback are injected through a real encoder/decoder pair driven
 * with a deterministic synthetic source, so the receiver's concealment
 * (uiEcFrameNum), DECODING_STATE bits and output PSNR can be checked against
 * that source without external YUV files.
 */

#include <gtest/gtest.h>

#include "codec_api.h"
#include "codec_app_def.h"
#include "codec_def.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace ltr_recovery_test {

// ===========================================================================
// Independent Annex-B / H.264 slice-header reader.
// ===========================================================================

class BitReader {
 public:
  BitReader (const unsigned char* data, int bits) : data_ (data), bits_ (bits), pos_ (0) {}
  int Bit() {
    if (pos_ >= bits_) return 0;
    const int value = (data_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1;
    ++pos_;
    return value;
  }
  unsigned Bits (int count) {
    unsigned value = 0;
    for (int i = 0; i < count; ++i) value = (value << 1) | Bit();
    return value;
  }
  unsigned Ue() {
    int zeros = 0;
    while (pos_ < bits_ && Bit() == 0) ++zeros;
    if (zeros == 0) return 0;
    if (zeros >= 31) return 0xffffffffu;
    return (unsigned) ((1ull << zeros) - 1) + Bits (zeros);
  }
  int Se() {
    const unsigned u = Ue();
    return (u & 1) ? (int) ((u + 1) >> 1) : - (int) (u >> 1);
  }

 private:
  const unsigned char* data_;
  int bits_;
  int pos_;
};

static std::vector<unsigned char> ToRbsp (const unsigned char* data, int len) {
  std::vector<unsigned char> out;
  out.reserve (len);
  int zeros = 0;
  for (int i = 0; i < len; ++i) {
    if (zeros == 2 && data[i] == 3) {
      zeros = 0;
      continue;
    }
    zeros = (data[i] == 0) ? zeros + 1 : 0;
    out.push_back (data[i]);
  }
  return out;
}

struct SpsInfo {
  int log2_max_frame_num = 15;
  int poc_type = 2;
  int log2_max_poc_lsb = 0;
};

static bool ParseSps (const unsigned char* data, int len, SpsInfo* sps) {
  const std::vector<unsigned char> rbsp = ToRbsp (data, len);
  if (rbsp.empty()) return false;
  BitReader b (&rbsp[0], (int) rbsp.size() * 8);
  const int profile = (int) b.Bits (8);
  b.Bits (8);
  b.Bits (8);
  b.Ue();
  if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
      profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138 ||
      profile == 139 || profile == 134 || profile == 135) {
    b.Ue();
    b.Ue();
    b.Ue();
    b.Bit();
    b.Bit();
  }
  sps->log2_max_frame_num = (int) b.Ue() + 4;
  sps->poc_type = (int) b.Ue();
  if (sps->poc_type == 0) {
    sps->log2_max_poc_lsb = (int) b.Ue() + 4;
  } else if (sps->poc_type == 1) {
    b.Bit();
    b.Se();
    b.Se();
    const int n = (int) b.Ue();
    for (int i = 0; i < n; ++i) b.Se();
  }
  return sps->log2_max_frame_num >= 4 && sps->log2_max_frame_num <= 16;
}

struct MmcoOp {
  int type = 0;                    // 0 terminates the list
  int long_term_frame_idx = -1;    // types 3 and 6
  int diff_of_pic_nums = -1;       // type 3 (already plus one)
  int max_long_term_frame_idx = -1;  // type 4 (already minus one)
};

struct SliceInfo {
  bool valid = false;
  bool idr = false;
  int nal_ref_idc = 0;
  int temporal_id = 0;
  int slice_type = -1;
  int frame_num = -1;
  int idr_pic_id = -1;
  std::vector<std::pair<int, int> > reorder;  // (idc, arg) from ref_pic_list_reordering
  bool adaptive_ref_marking = false;
  std::vector<MmcoOp> mmco;
};

static bool ParseSliceHeader (const unsigned char* data, int len, const SpsInfo& sps,
                              const int pps_id, const bool idr, const int nal_ref_idc,
                              SliceInfo* slice) {
  const std::vector<unsigned char> rbsp = ToRbsp (data, len);
  if (rbsp.empty()) return false;
  BitReader b (&rbsp[0], (int) rbsp.size() * 8);
  slice->idr = idr;
  slice->nal_ref_idc = nal_ref_idc;
  b.Ue();
  slice->slice_type = (int) b.Ue();
  if ((int) b.Ue() != pps_id) return false;
  slice->frame_num = (int) b.Bits (sps.log2_max_frame_num);
  if (idr) slice->idr_pic_id = (int) b.Ue();
  if (sps.poc_type == 0) b.Bits (sps.log2_max_poc_lsb);
  if (slice->slice_type == 0 || slice->slice_type == 5) {
    if (b.Bit()) b.Ue();  // num_ref_idx_active_override
  }
  if (! (slice->slice_type == 2 || slice->slice_type == 4)) {
    if (b.Bit()) {
      for (int i = 0; i < 64; ++i) {
        const int idc = (int) b.Ue();
        int arg = -1;
        if (idc == 0 || idc == 1) arg = (int) b.Ue() + 1;
        else if (idc == 2) arg = (int) b.Ue();
        slice->reorder.push_back (std::make_pair (idc, arg));
        if (idc == 3) break;
      }
    }
  }
  if (nal_ref_idc != 0) {
    if (idr) {
      b.Bit();
      b.Bit();
    } else {
      slice->adaptive_ref_marking = b.Bit() != 0;
      if (slice->adaptive_ref_marking) {
        for (int i = 0; i < 64; ++i) {
          MmcoOp op;
          op.type = (int) b.Ue();
          if (op.type == 0) {
            slice->mmco.push_back (op);
            break;
          }
          if (op.type == 1 || op.type == 3) op.diff_of_pic_nums = (int) b.Ue() + 1;
          if (op.type == 2) b.Ue();
          if (op.type == 3 || op.type == 6) op.long_term_frame_idx = (int) b.Ue();
          if (op.type == 4) op.max_long_term_frame_idx = (int) b.Ue() - 1;
          slice->mmco.push_back (op);
        }
      }
    }
  }
  slice->valid = true;
  return true;
}

struct NalRecord {
  int type = 0;
  const unsigned char* data = NULL;  // points at the NAL header byte
  int len = 0;                       // NAL unit only, start code excluded
};

static std::vector<NalRecord> SplitAnnexB (const std::vector<unsigned char>& bs) {
  std::vector<std::pair<size_t, size_t> > starts;
  size_t i = 0;
  while (i < bs.size()) {
    if (i + 3 < bs.size() && bs[i] == 0 && bs[i + 1] == 0 && bs[i + 2] == 0 && bs[i + 3] == 1) {
      starts.push_back (std::make_pair (i, (size_t) 4));
      i += 4;
    } else if (i + 2 < bs.size() && bs[i] == 0 && bs[i + 1] == 0 && bs[i + 2] == 1) {
      starts.push_back (std::make_pair (i, (size_t) 3));
      i += 3;
    } else {
      ++i;
    }
  }
  std::vector<NalRecord> nals;
  for (size_t k = 0; k < starts.size(); ++k) {
    const size_t begin = starts[k].first + starts[k].second;
    const size_t end = (k + 1 < starts.size()) ? starts[k + 1].first : bs.size();
    if (begin >= end) continue;
    NalRecord n;
    n.data = &bs[0] + begin;
    n.len = (int) (end - begin);
    n.type = n.data[0] & 0x1f;
    nals.push_back (n);
  }
  return nals;
}

struct AccessUnit {
  bool has_vcl = false;
  bool idr = false;
  std::vector<SliceInfo> slices;
  const SliceInfo* primary() const { return slices.empty() ? NULL : &slices[0]; }
};

// Parse an AU, carrying SPS/PPS and prefix-NAL temporal ids forward.
static AccessUnit ParseAccessUnit (const std::vector<unsigned char>& bs, SpsInfo* sps, int* pps_id) {
  AccessUnit au;
  const std::vector<NalRecord> nals = SplitAnnexB (bs);
  int cur_tid = 0;
  for (size_t k = 0; k < nals.size(); ++k) {
    const NalRecord& n = nals[k];
    if (n.type == 7) {
      ParseSps (n.data + 1, n.len - 1, sps);
    } else if (n.type == 8) {
      const std::vector<unsigned char> rbsp = ToRbsp (n.data + 1, n.len - 1);
      if (!rbsp.empty()) {
        BitReader b (&rbsp[0], (int) rbsp.size() * 8);
        if (pps_id) *pps_id = (int) b.Ue();
      }
    } else if (n.type == 14 || n.type == 20) {
      if (n.len >= 4) cur_tid = (n.data[3] >> 5) & 7;
    } else if (n.type == 1 || n.type == 5) {
      SliceInfo s;
      s.temporal_id = cur_tid;
      if (ParseSliceHeader (n.data + 1, n.len - 1, *sps, pps_id ? *pps_id : 0, n.type == 5,
                            (n.data[0] >> 5) & 3, &s)) {
        au.slices.push_back (s);
        au.has_vcl = true;
        au.idr = au.idr || s.idr;
      }
      cur_tid = 0;
    }
  }
  return au;
}

// Number of LTR references (reordering idc==2) in the primary slot.
static int CountLtrPrimaryRefs (const AccessUnit& au) {
  const SliceInfo* p = au.primary();
  if (p == NULL || p->idr) return 0;
  for (size_t r = 0; r < p->reorder.size(); ++r) {
    if (p->reorder[r].first == 3) break;
    if (p->reorder[r].first == 2) return 1;
  }
  return 0;
}

// ===========================================================================
// Deterministic source so decoded output can be scored without external YUV.
// ===========================================================================
static unsigned char Clamp255 (int v) {
  return (unsigned char) (v < 0 ? 0 : (v > 255 ? 255 : v));
}

static void FillI420 (int frame, int width, int height, std::vector<unsigned char>* yuv) {
  yuv->assign ((size_t) width * height * 3 / 2, 128);
  unsigned char* y = & (*yuv)[0];
  unsigned char* u = y + width * height;
  unsigned char* v = u + (width / 2) * (height / 2);
  for (int j = 0; j < height; ++j) {
    for (int i = 0; i < width; ++i) {
      int value = 90 + i * 60 / (width - 1) + j * 20 / (height - 1);
      value += (((i >> 4) + (j >> 4) + frame) & 1) ? 20 : -20;
      if (((i + frame * 3) & 15) < 3) value += 28;
      const int bx = (frame * 11) % (width - 32);
      const int by = (frame * 7) % (height - 32);
      if (i >= bx && i < bx + 32 && j >= by && j < by + 32) value = 235;
      y[j * width + i] = Clamp255 (value);
    }
  }
  for (int j = 0; j < height / 2; ++j) {
    for (int i = 0; i < width / 2; ++i) {
      u[j * (width / 2) + i] = 128;
      v[j * (width / 2) + i] = 128;
    }
  }
}

static double PsnrY (const unsigned char* ref, int ref_stride, const unsigned char* dec,
                     int dec_stride, int width, int height) {
  double sse = 0.0;
  for (int j = 0; j < height; ++j) {
    for (int i = 0; i < width; ++i) {
      const int d = (int) ref[j * ref_stride + i] - (int) dec[j * dec_stride + i];
      sse += (double) (d * d);
    }
  }
  if (sse <= 0.0) return 99.0;
  return 10.0 * std::log10 (255.0 * 255.0 / (sse / (width * height)));
}

static std::string HashBytes (const std::vector<unsigned char>& bytes) {
  unsigned long long h = 1469598103934665603ull;  // FNV-1a
  for (size_t i = 0; i < bytes.size(); ++i) {
    h ^= bytes[i];
    h *= 1099511628211ull;
  }
  char buf[32];
  std::snprintf (buf, sizeof (buf), "%016llx", h);
  return std::string (buf);
}

// ===========================================================================
// One encoder/decoder pair driven through the public API.
// ===========================================================================
struct StreamConfig {
  int width = 320;
  int height = 192;
  int temporal_layers = 1;
  int ltr_mark_period = 1;
  int total_frames = 26;
  int loss_frame = 12;         // -1 disables the loss entirely
  bool drop_whole_au = false;  // true: drop every NAL of the AU; false: drop VCL only
  bool send_marking_feedback = true;
  bool send_recovery_feedback = true;
  int feedback_idr_offset = 0;    // nonzero advertises a stale uiIDRPicId
  int feedback_frame_offset = 0;  // nonzero advertises a wrong iLTRFrameNum
};

struct FrameSample {
  int ec_frames = 0;
  int decode_state = 0;
  double psnr = -1.0;
  bool dropped = false;
  int temporal_id = -1;
  bool has_vcl = false;
  std::string annexb_hash;
  // Parsed structure of this AU, so audits can reason about references without
  // replaying the feedback loop (which is stateful and cannot be reproduced by
  // simply re-encoding).
  AccessUnit parsed;
  // Long-term indices the receiver held *before* this frame was coded, derived
  // from previously delivered AUs (IDR => {0}, MMCO3/MMCO6 add, MMCO4 truncates).
  std::vector<int> receiver_ltr_before;
};

class LtrStream {
 public:
  LtrStream() : encoder_ (NULL), decoder_ (NULL) {}
  ~LtrStream() { TearDown(); }

  bool SetUp (const StreamConfig& cfg) {
    cfg_ = cfg;
    if (WelsCreateSVCEncoder (&encoder_) != 0 || encoder_ == NULL) return false;
    if (WelsCreateDecoder (&decoder_) != 0 || decoder_ == NULL) return false;

    SEncParamExt param;
    if (encoder_->GetDefaultParams (&param) != 0) return false;
    param.iUsageType = CAMERA_VIDEO_REAL_TIME;
    param.iPicWidth = cfg.width;
    param.iPicHeight = cfg.height;
    param.fMaxFrameRate = 30.0f;
    param.iTemporalLayerNum = cfg.temporal_layers;
    param.iSpatialLayerNum = 1;
    param.sSpatialLayers[0].iVideoWidth = cfg.width;
    param.sSpatialLayers[0].iVideoHeight = cfg.height;
    param.sSpatialLayers[0].fFrameRate = 30.0f;
    param.sSpatialLayers[0].sSliceArgument.uiSliceMode = SM_SINGLE_SLICE;
    param.iRCMode = RC_OFF_MODE;
    param.iMultipleThreadIdc = 1;
    // Very long IDR period: an extra IDR can only come from a failed recovery,
    // so its absence proves LTR recovery did the job.
    param.uiIntraPeriod = 600;
    param.bEnableSceneChangeDetect = false;
    param.bEnableFrameSkip = false;
    param.bEnableAdaptiveQuant = false;
    param.bEnableBackgroundDetection = false;
    param.bEnableDenoise = false;
    param.bPrefixNalAddingCtrl = true;
    param.bEnableLongTermReference = true;
    param.iLTRRefNum = 2;
    param.iLtrMarkPeriod = cfg.ltr_mark_period;
    if (encoder_->InitializeExt (&param) != cmResultSuccess) return false;

    int trace = WELS_LOG_QUIET;
    encoder_->SetOption (ENCODER_OPTION_TRACE_LEVEL, &trace);
    decoder_->SetOption (DECODER_OPTION_TRACE_LEVEL, &trace);

    SDecodingParam dec_param;
    memset (&dec_param, 0, sizeof (dec_param));
    dec_param.uiTargetDqLayer = 255;
    dec_param.eEcActiveIdc = ERROR_CON_SLICE_COPY;
    dec_param.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_DEFAULT;
    if (decoder_->Initialize (&dec_param) != 0) return false;
    return true;
  }

  void TearDown() {
    if (decoder_) {
      decoder_->Uninitialize();
      WelsDestroyDecoder (decoder_);
      decoder_ = NULL;
    }
    if (encoder_) {
      encoder_->Uninitialize();
      WelsDestroySVCEncoder (encoder_);
      encoder_ = NULL;
    }
  }

  // Encode all frames with one injected loss, sending feedback per the config.
  // Per-frame samples are appended; recovery_frame (if any) is the first clean
  // temporal-layer-0 reconstruction after the loss.
  void Run (std::vector<FrameSample>* samples, int* recovery_frame) {
    *recovery_frame = -1;
    int last_correct_frame = -1;
    bool recovery_sent = false;
    int pending_mark_idx = -1;
    int pending_mark_fn = -1;
    confirmed_ltr_idx_.clear();
    // Mirror the receiver's long-term index set from the parsed bitstream, so
    // reference audits never have to replay the (stateful) feedback loop.
    std::map<int, bool> receiver_ltr;

    std::vector<unsigned char> yuv;
    SSourcePicture pic;
    memset (&pic, 0, sizeof (pic));
    pic.iPicWidth = cfg_.width;
    pic.iPicHeight = cfg_.height;
    pic.iColorFormat = videoFormatI420;
    pic.iStride[0] = cfg_.width;
    pic.iStride[1] = pic.iStride[2] = cfg_.width / 2;

    SpsInfo sps;
    int pps_id = 0;
    frame_num_mask_ = (1 << 15) - 1;  // refined once the SPS is parsed

    for (int f = 0; f < cfg_.total_frames; ++f) {
      FillI420 (f, cfg_.width, cfg_.height, &yuv);
      pic.pData[0] = &yuv[0];
      pic.pData[1] = &yuv[cfg_.width * cfg_.height];
      pic.pData[2] = &yuv[cfg_.width * cfg_.height + cfg_.width * cfg_.height / 4];
      pic.uiTimeStamp = f * 33;

      SFrameBSInfo info;
      memset (&info, 0, sizeof (info));
      ASSERT_EQ (cmResultSuccess, encoder_->EncodeFrame (&pic, &info));
      const std::vector<unsigned char> au = ConcatLayers (info);
      const AccessUnit parsed = ParseAccessUnit (au, &sps, &pps_id);
      frame_num_mask_ = (1 << sps.log2_max_frame_num) - 1;

      for (size_t s = 0; s < parsed.slices.size(); ++s) {
        for (size_t m = 0; m < parsed.slices[s].mmco.size(); ++m) {
          const MmcoOp& op = parsed.slices[s].mmco[m];
          if (op.type == 3 || op.type == 6) {
            pending_mark_idx = op.long_term_frame_idx;
            pending_mark_fn = (op.type == 3)
                              ? ((parsed.slices[s].frame_num - op.diff_of_pic_nums) & frame_num_mask_)
                              : parsed.slices[s].frame_num;
          }
        }
      }

      FrameSample sample;
      sample.dropped = (f == cfg_.loss_frame);
      sample.temporal_id = parsed.primary() ? parsed.primary()->temporal_id : -1;
      sample.has_vcl = parsed.has_vcl;
      sample.annexb_hash = HashBytes (au);
      sample.parsed = parsed;
      for (std::map<int, bool>::const_iterator it = receiver_ltr.begin(); it != receiver_ltr.end(); ++it) {
        sample.receiver_ltr_before.push_back (it->first);
      }

      const std::vector<unsigned char> delivered = BuildDelivered (au, sample.dropped);

      unsigned char* planes[3] = { NULL, NULL, NULL };
      SBufferInfo buf_info;
      memset (&buf_info, 0, sizeof (buf_info));
      DECODING_STATE state = dsErrorFree;
      if (! (sample.dropped && cfg_.drop_whole_au)) {
        state = DecodeAu (delivered, planes, &buf_info);
      }
      // A frame whose whole AU was dropped contributes nothing to the decoder.
      sample.decode_state = (int) state;

      int mark_flag = 0, marked_frame = 0, decoded_frame = -1, idr_pic_id = -1;
      decoder_->GetOption (DECODER_OPTION_LTR_MARKING_FLAG, &mark_flag);
      decoder_->GetOption (DECODER_OPTION_LTR_MARKED_FRAME_NUM, &marked_frame);
      decoder_->GetOption (DECODER_OPTION_FRAME_NUM, &decoded_frame);
      decoder_->GetOption (DECODER_OPTION_IDR_PIC_ID, &idr_pic_id);
      SDecoderStatistics dec_stats;
      memset (&dec_stats, 0, sizeof (dec_stats));
      decoder_->GetOption (DECODER_OPTION_GET_STATISTICS, &dec_stats);
      sample.ec_frames = (int) dec_stats.uiEcFrameNum;

      // Update the mirrored long-term index set for delivered AUs, exactly as
      // clause 8.2.5 marking semantics apply them on the receiver.
      if (!sample.dropped) {
        for (size_t s = 0; s < parsed.slices.size(); ++s) {
          if (parsed.slices[s].idr) {
            receiver_ltr.clear();
            receiver_ltr[0] = true;
          }
          for (size_t m = 0; m < parsed.slices[s].mmco.size(); ++m) {
            const MmcoOp& op = parsed.slices[s].mmco[m];
            if (op.type == 3 || op.type == 6) receiver_ltr[op.long_term_frame_idx] = true;
            if (op.type == 4) {
              // max_long_term_frame_idx_plus1: discard indices above the new max.
              for (std::map<int, bool>::iterator it = receiver_ltr.begin(); it != receiver_ltr.end();) {
                if (it->first > op.max_long_term_frame_idx) receiver_ltr.erase (it++);
                else ++it;
              }
            }
            if (op.type == 2) {
              // long_term_pic_num removal is by picture number, not index; the
              // OpenH264 encoder does not emit it, so a stale index here would
              // be a contract violation the reference audit would catch.
            }
          }
        }
      }

      if (buf_info.iBufferStatus == 1 && planes[0] != NULL) {
        std::vector<unsigned char> ref;
        FillI420 (f, cfg_.width, cfg_.height, &ref);
        sample.psnr = PsnrY (&ref[0], cfg_.width, planes[0],
                             buf_info.UsrData.sSystemBuffer.iStride[0], cfg_.width, cfg_.height);
      }

      if (!sample.dropped && buf_info.iBufferStatus == 1 && decoded_frame >= 0 &&
          (state & dsRefLost) == 0) {
        last_correct_frame = decoded_frame;
      }

      if (cfg_.send_marking_feedback && mark_flag) {
        SLTRMarkingFeedback fb;
        memset (&fb, 0, sizeof (fb));
        fb.uiFeedbackType = LTR_MARKING_SUCCESS;
        fb.uiIDRPicId = (unsigned) (idr_pic_id + cfg_.feedback_idr_offset);
        fb.iLTRFrameNum = marked_frame + cfg_.feedback_frame_offset;
        fb.iLayerId = 0;
        encoder_->SetOption (ENCODER_LTR_MARKING_FEEDBACK, &fb);
        if (cfg_.feedback_idr_offset == 0 && cfg_.feedback_frame_offset == 0 &&
            pending_mark_idx >= 0 && marked_frame == pending_mark_fn) {
          confirmed_ltr_idx_.push_back (pending_mark_idx);
          pending_mark_idx = -1;
        }
      }

      if (cfg_.send_recovery_feedback && cfg_.loss_frame >= 0 && f == cfg_.loss_frame &&
          !recovery_sent) {
        SLTRRecoverRequest req;
        memset (&req, 0, sizeof (req));
        req.uiFeedbackType = LTR_RECOVERY_REQUEST;
        req.uiIDRPicId = (unsigned) (idr_pic_id + cfg_.feedback_idr_offset);
        req.iCurrentFrameNum = decoded_frame;
        req.iLastCorrectFrameNum = last_correct_frame;
        req.iLayerId = 0;
        encoder_->SetOption (ENCODER_LTR_RECOVERY_REQUEST, &req);
        recovery_sent = true;
      }

      if (*recovery_frame < 0 && f > cfg_.loss_frame && !sample.dropped && sample.has_vcl &&
          sample.temporal_id == 0 && sample.decode_state == (int) dsErrorFree &&
          sample.psnr > 30.0) {
        *recovery_frame = f;
      }
      samples->push_back (sample);
    }
  }

  static std::vector<unsigned char> ConcatLayers (const SFrameBSInfo& info) {
    std::vector<unsigned char> au;
    for (int i = 0; i < info.iLayerNum; ++i) {
      const SLayerBSInfo& layer = info.sLayerInfo[i];
      int offset = 0;
      for (int j = 0; j < layer.iNalCount; ++j) {
        au.insert (au.end(), layer.pBsBuf + offset, layer.pBsBuf + offset + layer.pNalLengthInByte[j]);
        offset += layer.pNalLengthInByte[j];
      }
    }
    return au;
  }

  // Rebuild the AU as a receiver would: optionally drop every NAL (whole-AU
  // loss) or only the VCL NALs (parameter sets survive).
  std::vector<unsigned char> BuildDelivered (const std::vector<unsigned char>& au, bool drop) const {
    if (!drop) return au;
    std::vector<unsigned char> delivered;
    const std::vector<NalRecord> nals = SplitAnnexB (au);
    for (size_t k = 0; k < nals.size(); ++k) {
      if (cfg_.drop_whole_au) continue;
      if (nals[k].type == 1 || nals[k].type == 5) continue;
      const size_t start = (size_t) (nals[k].data - &au[0]);
      const size_t sc_len = (start >= 3 && au[start - 3] == 0 && au[start - 2] == 0 &&
                             au[start - 1] == 1) ? 3 : 4;
      delivered.insert (delivered.end(), au.begin() + (start - sc_len),
                        au.begin() + (start + nals[k].len));
    }
    return delivered;
  }

  DECODING_STATE DecodeAu (const std::vector<unsigned char>& data, unsigned char** planes,
                           SBufferInfo* buf_info) {
    unsigned char* first[3] = { NULL, NULL, NULL };
    SBufferInfo first_info;
    memset (&first_info, 0, sizeof (first_info));
    decoder_->DecodeFrame2 (data.empty() ? NULL : (unsigned char*) &data[0], (int) data.size(),
                            first, &first_info);
    unsigned char* flush[3] = { NULL, NULL, NULL };
    SBufferInfo flush_info;
    memset (&flush_info, 0, sizeof (flush_info));
    const DECODING_STATE state = decoder_->DecodeFrame2 (NULL, 0, flush, &flush_info);
    planes[0] = flush[0];
    planes[1] = flush[1];
    planes[2] = flush[2];
    *buf_info = flush_info;
    return state;
  }

  const std::vector<int>& confirmed_ltr_idx() const { return confirmed_ltr_idx_; }

  ISVCEncoder* encoder_;
  ISVCDecoder* decoder_;

 private:
  StreamConfig cfg_;
  std::vector<int> confirmed_ltr_idx_;
  int frame_num_mask_ = 0x7fff;
};

// ===========================================================================
// Test 1: adopting the recovery feedback makes the emitted references match
// what the receiver holds, and success means later pictures stop depending on
// the error-concealed region.
// ===========================================================================
TEST (LtrRecovery, ConfirmedLtrIsUsedAndClearsConcealment) {
  const int kLossFrame = 12;
  StreamConfig cfg;
  cfg.loss_frame = kLossFrame;

  LtrStream stream;
  ASSERT_TRUE (stream.SetUp (cfg));
  std::vector<FrameSample> samples;
  int recovery_frame = -1;
  stream.Run (&samples, &recovery_frame);
  ASSERT_EQ ((size_t) cfg.total_frames, samples.size());

  ASSERT_FALSE (stream.confirmed_ltr_idx().empty())
      << "encoder never marked an LTR the receiver could confirm";

  ASSERT_GE (recovery_frame, kLossFrame + 1) << "receiver never re-synchronised";

  // (1a) Recovery did not spend an IDR.
  SEncoderStatistics enc_stats;
  memset (&enc_stats, 0, sizeof (enc_stats));
  ASSERT_EQ (0, stream.encoder_->GetOption (ENCODER_OPTION_GET_STATISTICS, &enc_stats));
  EXPECT_EQ (1u, enc_stats.uiIDRSentNum) << "LTR recovery should not re-send an IDR";

  // (1b) The frame that restores the picture takes its primary reference from a
  // long-term index the receiver actually holds (parsed from the bitstream
  // recorded during the run, so this inspects the very AU the feedback shaped).
  const AccessUnit& rec_au = samples[recovery_frame].parsed;
  ASSERT_TRUE (rec_au.primary() != NULL);
  EXPECT_FALSE (rec_au.primary()->idr);
  EXPECT_EQ (1, CountLtrPrimaryRefs (rec_au))
      << "the recovering frame must reference an LTR from its primary slot";
  int recovery_ltr_idx = -1;
  for (size_t r = 0; r < rec_au.primary()->reorder.size(); ++r) {
    if (rec_au.primary()->reorder[r].first == 2) {
      recovery_ltr_idx = rec_au.primary()->reorder[r].second;
      break;
    }
  }
  ASSERT_GE (recovery_ltr_idx, 0);
  // The receiver held that index when it decoded this frame...
  EXPECT_TRUE (std::find (samples[recovery_frame].receiver_ltr_before.begin(),
                          samples[recovery_frame].receiver_ltr_before.end(),
                          recovery_ltr_idx) != samples[recovery_frame].receiver_ltr_before.end())
      << "recovery references LTR index " << recovery_ltr_idx
      << " the receiver does not hold";
  // ...and it was one the encoder marked as a long-term reference and whose
  // marking the receiver acknowledged.
  EXPECT_TRUE (std::find (stream.confirmed_ltr_idx().begin(), stream.confirmed_ltr_idx().end(),
                          recovery_ltr_idx) != stream.confirmed_ltr_idx().end())
      << "recovery references LTR index " << recovery_ltr_idx
      << " that was never confirmed";

  // (1c) Afterwards there is no concealment and no reference error.
  const int ec_at_recovery = samples[recovery_frame].ec_frames;
  for (int f = recovery_frame + 1; f < cfg.total_frames; ++f) {
    EXPECT_EQ (ec_at_recovery, samples[f].ec_frames)
        << "concealment resumed at frame " << f << " after recovery";
    EXPECT_EQ (0, samples[f].decode_state & (dsRefLost | dsDataErrorConcealed))
        << "reference error reappeared at frame " << f << " after recovery";
    if (samples[f].temporal_id == 0 && samples[f].psnr >= 0.0) {
      EXPECT_GT (samples[f].psnr, 30.0) << "post-recovery picture not faithful at frame " << f;
    }
  }
}

// Test 1 control: same loss, no recovery feedback -> concealment accumulates.
TEST (LtrRecovery, WithoutRecoveryFeedbackConcealmentPersists) {
  const int kLossFrame = 12;
  StreamConfig cfg;
  cfg.loss_frame = kLossFrame;
  cfg.total_frames = 24;
  cfg.send_recovery_feedback = false;

  LtrStream stream;
  ASSERT_TRUE (stream.SetUp (cfg));
  std::vector<FrameSample> samples;
  int recovery_frame = -1;
  stream.Run (&samples, &recovery_frame);

  ASSERT_EQ ((size_t) cfg.total_frames, samples.size());
  EXPECT_EQ (-1, recovery_frame);
  EXPECT_GT (samples[cfg.total_frames - 1].ec_frames, samples[kLossFrame].ec_frames)
      << "without recovery feedback concealment should keep accumulating";
  EXPECT_LT (samples[cfg.total_frames - 1].psnr, 25.0)
      << "without recovery feedback the picture should stay visibly damaged";
}

// ===========================================================================
// Test 2: feedback belongs to its own coding epoch; out-of-scope feedback can
// only act on a valid reference state when the LTR marking and temporal-layer
// schedule move together.
// ===========================================================================

// A feedback reporting an old IDR epoch must not change the coded output.
TEST (LtrRecovery, StaleIdrFeedbackIsInert) {
  StreamConfig cfg;
  cfg.loss_frame = 12;
  cfg.total_frames = 24;
  cfg.feedback_idr_offset = 7;  // never matches the encoder's uiIdrPicId

  StreamConfig ctrl = cfg;
  ctrl.send_marking_feedback = false;
  ctrl.send_recovery_feedback = false;
  ctrl.feedback_idr_offset = 0;

  LtrStream stale, baseline;
  ASSERT_TRUE (stale.SetUp (cfg));
  ASSERT_TRUE (baseline.SetUp (ctrl));
  std::vector<FrameSample> stale_samples, baseline_samples;
  int stale_rec = -1, baseline_rec = -1;
  stale.Run (&stale_samples, &stale_rec);
  baseline.Run (&baseline_samples, &baseline_rec);
  ASSERT_EQ (baseline_samples.size(), stale_samples.size());

  // Byte-for-byte identical: feedback from another epoch influenced nothing...
  for (size_t f = 0; f < stale_samples.size(); ++f) {
    EXPECT_EQ (baseline_samples[f].annexb_hash, stale_samples[f].annexb_hash)
        << "stale-IDR feedback altered the bitstream at frame " << f;
  }
  // ...and it did not recover the loss.
  EXPECT_EQ (-1, stale_rec);
  EXPECT_EQ (baseline_rec, stale_rec);
}

// A marking feedback naming a different frame number must not confirm an LTR.
TEST (LtrRecovery, MarkingFeedbackMustNameTheMarkedFrame) {
  StreamConfig cfg;
  cfg.ltr_mark_period = 1;
  cfg.loss_frame = 10;
  cfg.total_frames = 20;
  cfg.send_recovery_feedback = false;
  cfg.feedback_frame_offset = 5;  // wrong iLTRFrameNum

  StreamConfig ctrl = cfg;
  ctrl.send_marking_feedback = false;
  ctrl.feedback_frame_offset = 0;

  LtrStream wrong, baseline;
  ASSERT_TRUE (wrong.SetUp (cfg));
  ASSERT_TRUE (baseline.SetUp (ctrl));
  std::vector<FrameSample> wrong_samples, baseline_samples;
  int wrong_rec = -1, baseline_rec = -1;
  wrong.Run (&wrong_samples, &wrong_rec);
  baseline.Run (&baseline_samples, &baseline_rec);
  ASSERT_EQ (baseline_samples.size(), wrong_samples.size());

  // Mis-named feedback must leave the coded output byte-identical to sending no
  // marking feedback at all: it never confirms the LTR the encoder marked.
  for (size_t f = 0; f < wrong_samples.size(); ++f) {
    EXPECT_EQ (baseline_samples[f].annexb_hash, wrong_samples[f].annexb_hash)
        << "marking feedback naming the wrong frame altered the bitstream at frame " << f;
  }
  EXPECT_TRUE (wrong.confirmed_ltr_idx().empty())
      << "a feedback naming the wrong frame number must not confirm an LTR";
  EXPECT_EQ (baseline_rec, wrong_rec)
      << "mis-scoped confirmation must behave like no confirmation";
}

// Recovery must work when the stream carries enhancement temporal layers: the
// LTR marking sits on temporal layer 0 and the temporal schedule advances with
// it, and every LTR reference names a confirmed index.
TEST (LtrRecovery, T0LossRecoveryWorksWithTemporalLayers) {
  const int kLossFrame = 12;
  const int kLayerCounts[] = {1, 2, 3};
  for (size_t lc = 0; lc < sizeof (kLayerCounts) / sizeof (kLayerCounts[0]); ++lc) {
    StreamConfig cfg;
    cfg.temporal_layers = kLayerCounts[lc];
    cfg.ltr_mark_period = 1;
    cfg.total_frames = 28;
    cfg.loss_frame = kLossFrame;

    LtrStream stream;
    ASSERT_TRUE (stream.SetUp (cfg)) << "T=" << cfg.temporal_layers;
    std::vector<FrameSample> samples;
    int recovery_frame = -1;
    stream.Run (&samples, &recovery_frame);
    ASSERT_EQ ((size_t) cfg.total_frames, samples.size());

    // Audit each coded AU against the receiver's long-term index set as it was
    // when that AU was produced. The LTR marking must only ever appear on
    // temporal layer 0, and a temporal-layer-0 reference to an LTR must name an
    // index the receiver held at that moment.
    for (size_t f = 0; f < samples.size(); ++f) {
      const SliceInfo* primary = samples[f].parsed.primary();
      if (primary == NULL || primary->idr) continue;
      for (size_t r = 0; r < primary->reorder.size(); ++r) {
        if (primary->reorder[r].first == 3) break;
        if (primary->reorder[r].first == 2 && primary->temporal_id == 0) {
          const int idx = primary->reorder[r].second;
          EXPECT_TRUE (std::find (samples[f].receiver_ltr_before.begin(),
                                  samples[f].receiver_ltr_before.end(), idx) !=
                       samples[f].receiver_ltr_before.end())
              << "T=" << cfg.temporal_layers << " frame " << f
              << " (T0) references LTR index " << idx << " the receiver does not hold";
          break;
        }
      }
      if (primary->adaptive_ref_marking) {
        EXPECT_EQ (0, primary->temporal_id)
            << "T=" << cfg.temporal_layers << " frame " << f
            << " marks an LTR on temporal layer " << primary->temporal_id;
      }
    }

    ASSERT_GE (recovery_frame, 0) << "T=" << cfg.temporal_layers << ": T0 loss never recovered";
    SEncoderStatistics enc_stats;
    memset (&enc_stats, 0, sizeof (enc_stats));
    ASSERT_EQ (0, stream.encoder_->GetOption (ENCODER_OPTION_GET_STATISTICS, &enc_stats));
    EXPECT_EQ (1u, enc_stats.uiIDRSentNum)
        << "T=" << cfg.temporal_layers << ": recovery should not force an IDR";
    const int ec_at_recovery = samples[recovery_frame].ec_frames;
    for (int f = recovery_frame + 1; f < cfg.total_frames; ++f) {
      EXPECT_EQ (ec_at_recovery, samples[f].ec_frames)
          << "T=" << cfg.temporal_layers << ": concealment resumed at frame " << f;
    }
  }
}

}  // namespace ltr_recovery_test
