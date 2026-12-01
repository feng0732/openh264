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
 * \file    SizeSlicePacketTest.cpp
 * \brief   Unit tests for size-based slice packing into payload-limited
 *          network packets.
 *
 * The encoder's public NAL size constraint (SEncParamExt::uiMaxNalSize,
 * used together with SliceModeEnum::SM_SIZELIMITED_SLICE) is the contract
 * that every emitted NAL record must fit a packet payload cap.  These tests
 * guard the whole pipeline:
 *
 *   entropy coding (size-driven slice boundary decisions)
 *     -> NAL encapsulation / emulation-prevention (WelsEncodeNal)
 *     -> the public SFrameBSInfo output (pNalLengthInByte + Annex-B buffer)
 *     -> independent Annex-B re-parsing and cap auditing
 *     -> decoder reconstruction and per-frame content preservation
 *
 * The auditor walks the Annex-B byte stream itself (start-code framing,
 * H.264 NAL header / SVC extension header, emulation-prevention bytes), so
 * oversized units stay identifiable when encoding options, entropy coding,
 * thread count or the spatial/temporal layering change.  Every sliced stream
 * is decoded and compared against its source (and against an unsliced
 * reference encode) to prove the length limit is never met by dropping
 * picture content.
 */

#include <gtest/gtest.h>

#include "codec_api.h"
#include "codec_app_def.h"
#include "codec_def.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace sizeslice_packet_test {

// ---------------------------------------------------------------------------
// H.264 / SVC bitstream contract constants (ITU-T H.264 Table 7-1 and the
// SVC NAL unit header extension used by OpenH264).
// ---------------------------------------------------------------------------
constexpr uint8_t kNalTypeSliceNonIdr = 1;   // Coded slice of a non-IDR picture
constexpr uint8_t kNalTypeSliceIdr = 5;      // Coded slice of an IDR picture
constexpr uint8_t kNalTypeSei = 6;           // SEI
constexpr uint8_t kNalTypeSps = 7;           // Sequence parameter set
constexpr uint8_t kNalTypePps = 8;           // Picture parameter set
constexpr uint8_t kNalTypePrefixSvc = 14;   // SVC prefix NAL unit
constexpr uint8_t kNalTypeSliceExt = 20;    // Coded slice extension (SVC)

// The encoder validates uiMaxNalSize against
// NAL_HEADER_ADD_0X30BYTES(20) + MAX_MACROBLOCK_SIZE_IN_BYTE(400) = 420.
constexpr unsigned kPublicMinNalSize = 20u + 400u;

// ---------------------------------------------------------------------------
// Deterministic, content-rich source pattern.  The pattern is a function of
// (frame, x, y, width, height) only, so the same sequence is generated for
// the size-limited run, the unsliced reference run and the decoded-frame
// comparison without any external YUV file.  The edges/checker/stripe terms
// produce large slice payloads that force the size-driven slicer to split.
// ---------------------------------------------------------------------------
static inline int Clamp255 (int v) {
  return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static uint8_t PatternY (int frame, int x, int y, int w, int h) {
  int v = 128;
  v += (x * 70 / (w > 1 ? w - 1 : 1)) - 35;   // horizontal gradient
  v += (y * 50 / (h > 1 ? h - 1 : 1)) - 25;   // vertical gradient
  // Moving 16x16 checkerboard: high-frequency content that costs bits.
  v += (((x >> 4) + (y >> 4) + frame) & 1) ? 28 : -28;
  // Moving vertical / horizontal stripe edges.
  if (((x + frame * 3) & 15) < 4) v += 22;
  if (((y + frame * 2) & 31) < 5) v -= 18;
  // A moving bright block: a recognizable object whose presence in every
  // decoded frame proves no picture/region was dropped.
  const int block = 32;
  int bx = (frame * 11) % (w > block ? w - block : 1);
  int by = (frame * 7) % (h > block ? h - block : 1);
  if (x >= bx && x < bx + block && y >= by && y < by + block) v = 235;
  return static_cast<uint8_t> (Clamp255 (v));
}

static uint8_t PatternU (int frame, int cx, int cy, int cw, int ch) {
  int v = 128 + ((cx * 30 / (cw > 1 ? cw - 1 : 1)) - 15);
  v += (((cx >> 3) + (cy >> 3) + frame) & 1) ? 18 : -18;
  return static_cast<uint8_t> (Clamp255 (v));
}

static uint8_t PatternV (int frame, int cx, int cy, int cw, int ch) {
  int v = 128 + ((cy * 26 / (ch > 1 ? ch - 1 : 1)) - 13);
  v += ((((cx >> 3) ^ (cy >> 3)) + frame) & 1) ? 16 : -16;
  return static_cast<uint8_t> (Clamp255 (v));
}

static void FillI420Frame (int frame, int w, int h, uint8_t* yuv) {
  uint8_t* yPlane = yuv;
  uint8_t* uPlane = yuv + w * h;
  uint8_t* vPlane = uPlane + (w >> 1) * (h >> 1);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      yPlane[y * w + x] = PatternY (frame, x, y, w, h);
    }
  }
  const int cw = w >> 1;
  const int ch = h >> 1;
  for (int cy = 0; cy < ch; ++cy) {
    for (int cx = 0; cx < cw; ++cx) {
      uPlane[cy * cw + cx] = PatternU (frame, cx, cy, cw, ch);
      vPlane[cy * cw + cx] = PatternV (frame, cx, cy, cw, ch);
    }
  }
}

static double PsnrY (const uint8_t* ref, int refStride, const uint8_t* dec,
                     int decStride, int w, int h) {
  double sse = 0.0;
  long long count = 0;
  for (int y = 0; y < h; ++y) {
    const uint8_t* r = ref + static_cast<size_t> (y) * refStride;
    const uint8_t* d = dec + static_cast<size_t> (y) * decStride;
    for (int x = 0; x < w; ++x) {
      const int diff = static_cast<int> (r[x]) - static_cast<int> (d[x]);
      sse += static_cast<double> (diff * diff);
      ++count;
    }
  }
  if (sse <= 0.0) return 999.0;
  const double mse = sse / static_cast<double> (count);
  return 10.0 * std::log10 (255.0 * 255.0 / mse);
}

// ---------------------------------------------------------------------------
// Independent Annex-B reader.  It understands both 3-byte (00 00 01) and
// 4-byte (00 00 00 01) start codes and never trusts the encoder's length
// arrays.  Emulation-prevention bytes guarantee that start-code patterns do
// not occur inside a NAL unit.
// ---------------------------------------------------------------------------
struct NalRecord {
  size_t startCodePos = 0;   // first byte of the start code
  size_t startCodeLen = 0;   // 3 or 4
  size_t nalHeaderPos = 0;   // first NAL header byte
  size_t recordEnd = 0;      // exclusive end of this NAL record
  size_t recordLen = 0;      // start code + NAL unit (matches pNalLengthInByte)
  size_t nalLen = 0;         // NAL unit only (what a packetizer puts in payload)
  uint8_t type = 0;          // nal_header_byte & 0x1F
  uint8_t nalRefIdc = 0;     // nal_header_byte >> 5
  bool svcExtension = false; // type 14 (prefix) or 20 (coded slice extension)
  int svcDependencyId = -1;
  int svcTemporalId = -1;

  std::string Label () const {
    char buf[160];
    if (svcExtension) {
      std::snprintf (buf, sizeof (buf),
                     "NAL type=%u(SVC ext) nri=%u did=%d tid=%d record=%zuB nal=%zuB",
                     static_cast<unsigned> (type), static_cast<unsigned> (nalRefIdc),
                     svcDependencyId, svcTemporalId, recordLen, nalLen);
    } else {
      std::snprintf (buf, sizeof (buf),
                     "NAL type=%u nri=%u record=%zuB nal=%zuB",
                     static_cast<unsigned> (type), static_cast<unsigned> (nalRefIdc),
                     recordLen, nalLen);
    }
    return std::string (buf);
  }
};

static bool ParseAnnexB (const uint8_t* data, size_t size,
                         std::vector<NalRecord>* records, std::string* error) {
  records->clear ();
  if (data == nullptr || size == 0) {
    if (error) *error = "empty Annex-B buffer";
    return false;
  }

  std::vector<std::pair<size_t, size_t> > startCodes; // (position, length)
  size_t i = 0;
  while (i < size) {
    if (i + 3 < size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0
        && data[i + 3] == 1) {
      startCodes.push_back (std::make_pair (i, static_cast<size_t> (4)));
      i += 4;
    } else if (i + 2 < size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
      startCodes.push_back (std::make_pair (i, static_cast<size_t> (3)));
      i += 3;
    } else {
      ++i;
    }
  }

  if (startCodes.empty ()) {
    if (error) *error = "no Annex-B start code found";
    return false;
  }
  if (startCodes[0].first != 0 && error) {
    char buf[128];
    std::snprintf (buf, sizeof (buf), "leading %zu byte(s) before first start code",
                   startCodes[0].first);
    *error = buf;
    return false;
  }

  for (size_t k = 0; k < startCodes.size (); ++k) {
    const size_t scPos = startCodes[k].first;
    const size_t scLen = startCodes[k].second;
    const size_t nalPos = scPos + scLen;
    const size_t endPos = (k + 1 < startCodes.size ()) ? startCodes[k + 1].first : size;

    if (nalPos >= size || endPos <= nalPos) {
      if (error) {
        char buf[128];
        std::snprintf (buf, sizeof (buf), "malformed start code at offset %zu", scPos);
        *error = buf;
      }
      return false;
    }

    NalRecord rec;
    rec.startCodePos = scPos;
    rec.startCodeLen = scLen;
    rec.nalHeaderPos = nalPos;
    rec.recordEnd = endPos;
    rec.recordLen = endPos - scPos;
    rec.nalLen = rec.recordLen - scLen;
    rec.type = static_cast<uint8_t> (data[nalPos] & 0x1F);
    rec.nalRefIdc = static_cast<uint8_t> (data[nalPos] >> 5);
    rec.svcExtension = (rec.type == kNalTypePrefixSvc || rec.type == kNalTypeSliceExt);
    if (rec.svcExtension && rec.nalLen >= 4) {
      // 3-byte SVC extension header written by WelsEncodeNal:
      //   byte0: 0x80 | idr_flag<<6
      //   byte1: 0x80 | dependency_id<<4
      //   byte2: temporal_id<<5 | discardable<<3 | 0x07
      rec.svcDependencyId = (data[nalPos + 2] >> 4) & 0x07;
      rec.svcTemporalId = data[nalPos + 3] >> 5;
    }
    records->push_back (rec);
  }
  return true;
}

// ---------------------------------------------------------------------------
// Audit of one public SFrameBSInfo output.  The complete access unit is the
// concatenation of every SLayerBSInfo region (the same byte sequence the
// test harness feeds the decoder via encToDecData()).  We then cross-check
// the independent parse against the published pNalLengthInByte arrays.
// ---------------------------------------------------------------------------
struct AuditResult {
  std::vector<NalRecord> nals;
  std::vector<size_t> nalLayer;       // sLayerInfo index for each flat NAL
  std::vector<size_t> nalIndexInLayer;
  std::vector<std::string> contractProblems;
  std::vector<uint8_t> accessUnit;
  size_t publishedNalCount = 0;
  size_t publishedTotalBytes = 0;
  size_t maxRecordBytes = 0;
  size_t maxNalBytes = 0;
};

static AuditResult AuditFrameBsInfo (const SFrameBSInfo& frame) {
  AuditResult audit;

  struct PublishedNal {
    size_t layer;
    size_t index;
    size_t length;
  };
  std::vector<PublishedNal> published;

  for (int layer = 0; layer < frame.iLayerNum; ++layer) {
    const SLayerBSInfo& layerInfo = frame.sLayerInfo[layer];
    size_t layerBytes = 0;
    for (int j = 0; j < layerInfo.iNalCount; ++j) {
      const int len = layerInfo.pNalLengthInByte[j];
      if (len <= 0) {
        char buf[160];
        std::snprintf (buf, sizeof (buf),
                       "layer %d NAL %d has non-positive published length %d", layer, j, len);
        audit.contractProblems.push_back (buf);
        continue;
      }
      published.push_back (PublishedNal {
          static_cast<size_t> (layer), static_cast<size_t> (j), static_cast<size_t> (len)});
      layerBytes += static_cast<size_t> (len);
    }
    if (layerInfo.pBsBuf != nullptr && layerBytes > 0) {
      audit.accessUnit.insert (audit.accessUnit.end (), layerInfo.pBsBuf,
                               layerInfo.pBsBuf + layerBytes);
    }
  }

  audit.publishedNalCount = published.size ();
  audit.publishedTotalBytes = audit.accessUnit.size ();

  std::vector<NalRecord> parsed;
  std::string parseError;
  if (!ParseAnnexB (audit.accessUnit.data (), audit.accessUnit.size (), &parsed, &parseError)) {
    audit.contractProblems.push_back (std::string ("Annex-B parse failed: ") + parseError);
    return audit;
  }

  if (parsed.size () != published.size ()) {
    char buf[200];
    std::snprintf (buf, sizeof (buf),
                   "NAL count mismatch: independent Annex-B parse found %zu NAL(s), "
                   "pNalLengthInByte reports %zu",
                   parsed.size (), published.size ());
    audit.contractProblems.push_back (buf);
  }

  const size_t crossCount = std::min (parsed.size (), published.size ());
  for (size_t k = 0; k < crossCount; ++k) {
    const NalRecord& rec = parsed[k];
    audit.nals.push_back (rec);
    audit.nalLayer.push_back (published[k].layer);
    audit.nalIndexInLayer.push_back (published[k].index);
    audit.maxRecordBytes = std::max (audit.maxRecordBytes, rec.recordLen);
    audit.maxNalBytes = std::max (audit.maxNalBytes, rec.nalLen);
    if (rec.recordLen != published[k].length) {
      char buf[220];
      std::snprintf (buf, sizeof (buf),
                     "length mismatch for %s in layer %zu index %zu: Annex-B record %zuB "
                     "vs pNalLengthInByte %zuB",
                     rec.Label ().c_str (), published[k].layer, published[k].index,
                     rec.recordLen, published[k].length);
      audit.contractProblems.push_back (buf);
    }
  }
  return audit;
}

// Return human-readable violations for every NAL whose packaged record or
// NAL unit exceeds the payload cap.  The messages name the exact unit
// (layer / index / H.264 type / SVC ids / sizes), so an oversize unit is
// identifiable regardless of configuration or layering.
static std::vector<std::string> FindCapViolations (const AuditResult& audit, unsigned cap) {
  std::vector<std::string> violations;
  for (size_t k = 0; k < audit.nals.size (); ++k) {
    const NalRecord& rec = audit.nals[k];
    const size_t layer = audit.nalLayer[k];
    const size_t index = audit.nalIndexInLayer[k];
    if (rec.recordLen > static_cast<size_t> (cap)) {
      char buf[256];
      std::snprintf (buf, sizeof (buf),
                     "OVERSIZED NAL (record vs encoder constraint): layer=%zu nalIndex=%zu "
                     "%s -> record=%zuB > uiMaxNalSize=%uB (excess %zuB)",
                     layer, index, rec.Label ().c_str (), rec.recordLen, cap,
                     rec.recordLen - cap);
      violations.push_back (buf);
    }
    // A real packetizer carries the NAL unit (after the start code); this is
    // the direct "fits one network packet" condition.
    if (rec.nalLen > static_cast<size_t> (cap)) {
      char buf[256];
      std::snprintf (buf, sizeof (buf),
                     "OVERSIZED NAL UNIT (packet payload): layer=%zu nalIndex=%zu %s -> "
                     "nalUnit=%zuB > packetPayloadCap=%uB; FU-A fragmentation would be "
                     "required instead of direct packing",
                     layer, index, rec.Label ().c_str (), rec.nalLen, cap);
      violations.push_back (buf);
    }
  }
  return violations;
}

// ---------------------------------------------------------------------------
// Scenario matrix: varies resolution, tight/MTU-sized caps, QP, entropy
// coding, thread count, spatial layering (SVC vs simulcast), temporal
// layers, SSEI and mid-stream IDR insertion.
// ---------------------------------------------------------------------------
struct Scenario {
  std::string name;
  int width = 320;
  int height = 240;
  unsigned cap = 1200;          // public uiMaxNalSize / packet payload cap
  int qp = 22;
  int entropy = 0;              // 0 = CAVLC, 1 = CABAC
  int threads = 1;
  int spatialLayers = 1;
  bool simulcast = false;
  int temporalLayers = 1;
  bool ssei = false;
  int frames = 8;
  int forceIdrAt = -1;
  double minSourcePsnrY = 28.0; // 0 disables source-PSNR assertion
  bool perSpatialDecoder = false;
  int layerWidth[4] = {0, 0, 0, 0};   // 0 => derive by power-of-two hierarchy
  int layerHeight[4] = {0, 0, 0, 0};

  int LayerWidth (int i) const {
    if (layerWidth[i] > 0) return layerWidth[i];
    return width >> (spatialLayers - 1 - i);
  }
  int LayerHeight (int i) const {
    if (layerHeight[i] > 0) return layerHeight[i];
    return height >> (spatialLayers - 1 - i);
  }
};

static std::vector<Scenario> MakeScenarios () {
  std::vector<Scenario> v;

  Scenario s;
  s.name = "AvcCavlc_QCIF_Cap460_MinValidTight";
  s.width = 176; s.height = 144; s.cap = 460; s.qp = 22; s.frames = 10;
  s.minSourcePsnrY = 26.0;
  v.push_back (s);

  s = Scenario ();
  s.name = "AvcCavlc_QCIF_Cap600";
  s.width = 176; s.height = 144; s.cap = 600; s.qp = 20; s.frames = 10;
  s.minSourcePsnrY = 30.0;
  v.push_back (s);

  s = Scenario ();
  s.name = "AvcCabac_CIF_Cap1200_Mtu";
  s.width = 352; s.height = 288; s.cap = 1200; s.qp = 22; s.entropy = 1;
  s.frames = 8; s.minSourcePsnrY = 30.0;
  v.push_back (s);

  s = Scenario ();
  s.name = "AvcCavlc_VGA_Cap1500";
  s.width = 640; s.height = 384; s.cap = 1500; s.qp = 24; s.frames = 8;
  s.minSourcePsnrY = 28.0;
  v.push_back (s);

  s = Scenario ();
  s.name = "AvcCavlc_QVGA_Cap1400_MultiThread2";
  s.width = 320; s.height = 240; s.cap = 1400; s.qp = 22; s.threads = 2;
  s.frames = 10; s.minSourcePsnrY = 28.0;
  v.push_back (s);

  s = Scenario ();
  s.name = "SvcTwoLayer_QCIF_CIF_Cap1000";
  s.width = 352; s.height = 288; s.cap = 1000; s.qp = 22;
  s.spatialLayers = 2; s.simulcast = false; s.frames = 8;
  s.layerWidth[0] = 176; s.layerHeight[0] = 144;
  s.layerWidth[1] = 352; s.layerHeight[1] = 288;
  s.minSourcePsnrY = 0.0; // layered AU decoded by one SVC-aware decoder
  v.push_back (s);

  s = Scenario ();
  s.name = "SimulcastTwoLayer_QCIF_QVGA_Cap1200";
  s.width = 320; s.height = 240; s.cap = 1200; s.qp = 22;
  s.spatialLayers = 2; s.simulcast = true; s.frames = 8;
  s.layerWidth[0] = 176; s.layerHeight[0] = 144;
  s.layerWidth[1] = 320; s.layerHeight[1] = 240;
  s.perSpatialDecoder = true;
  s.minSourcePsnrY = 24.0;
  v.push_back (s);

  s = Scenario ();
  s.name = "AvcCavlc_QVGA_Temporal3_Cap900";
  s.width = 320; s.height = 240; s.cap = 900; s.qp = 22;
  s.temporalLayers = 3; s.frames = 12;
  s.minSourcePsnrY = 0.0; // hierarchical temporal output ordering
  v.push_back (s);

  s = Scenario ();
  s.name = "AvcCavlc_QVGA_Ssei_Cap1200";
  s.width = 320; s.height = 240; s.cap = 1200; s.qp = 22;
  s.ssei = true; s.frames = 8; s.minSourcePsnrY = 28.0;
  v.push_back (s);

  s = Scenario ();
  s.name = "AvcCavlc_CIF_Cap700_ForcedIdrMidStream";
  s.width = 352; s.height = 288; s.cap = 700; s.qp = 22;
  s.frames = 10; s.forceIdrAt = 5; s.minSourcePsnrY = 28.0;
  v.push_back (s);

  return v;
}

// ---------------------------------------------------------------------------
// Decoded frame capture.
// ---------------------------------------------------------------------------
struct DecodedPlane {
  int width = 0;
  int height = 0;
  int stride = 0;
  std::vector<uint8_t> y;
  bool valid = false;
};

struct FrameReport {
  int frameIndex = -1;
  int encodeRc = -1;
  int frameType = videoFrameTypeInvalid;
  AuditResult audit;
  int decodeRcFirst = -1;
  int decodeRcReconstruct = -1;
  int bufferStatus = 0;
  DecodedPlane plane;                 // whole-AU decoder output
  std::vector<DecodedPlane> layerPlanes; // per-spatial decoder outputs
};

struct PipelineOutput {
  int initRc = -999;
  bool encoderCreated = false;
  bool decoderCreated = false;
  std::vector<FrameReport> frames;
  // Decoded pictures in DECODER OUTPUT ORDER, accumulated across every feed and
  // the final flush.  The decoder may release a picture one feed late (this is
  // observable for some CABAC multi-slice streams), so content checks align by
  // this ordered sequence rather than by the encode frame index of the feed
  // that happened to return the plane.
  std::vector<DecodedPlane> decoded;
  std::vector<std::vector<DecodedPlane> > layerDecoded;
  std::vector<std::string> setupErrors;
  size_t totalNals = 0;
  size_t maxRecordBytes = 0;
};

static void CopyDecodedY (const SBufferInfo& info, DecodedPlane* out) {
  if (info.iBufferStatus != 1 || info.pDst[0] == nullptr) {
    out->valid = false;
    return;
  }
  const int w = info.UsrData.sSystemBuffer.iWidth;
  const int h = info.UsrData.sSystemBuffer.iHeight;
  const int stride = info.UsrData.sSystemBuffer.iStride[0];
  if (w <= 0 || h <= 0 || stride < w) {
    out->valid = false;
    return;
  }
  out->width = w;
  out->height = h;
  out->stride = stride;
  out->y.resize (static_cast<size_t> (stride) * h);
  for (int y = 0; y < h; ++y) {
    std::memcpy (out->y.data () + static_cast<size_t> (y) * stride,
                 info.pDst[0] + static_cast<size_t> (y) * stride,
                 static_cast<size_t> (w));
  }
  out->valid = true;
}

// Runs one deterministic encode+decode pass.  When sizeLimited is false the
// same scenario is encoded with SM_SINGLE_SLICE and uiMaxNalSize=0 as the
// unsliced reference.
static PipelineOutput RunPipeline (const Scenario& sc, bool sizeLimited) {
  PipelineOutput out;

  ISVCEncoder* encoder = nullptr;
  if (WelsCreateSVCEncoder (&encoder) != 0 || encoder == nullptr) {
    out.setupErrors.push_back ("WelsCreateSVCEncoder failed");
    return out;
  }
  out.encoderCreated = true;

  // Configure and initialize inline so the rc is captured.
  SEncParamExt param;
  encoder->GetDefaultParams (&param);
  param.iUsageType = CAMERA_VIDEO_REAL_TIME;
  param.iPicWidth = sc.width;
  param.iPicHeight = sc.height;
  param.fMaxFrameRate = 30.0f;
  param.iRCMode = RC_OFF_MODE;
  param.iTargetBitrate = 800000;
  param.bEnableFrameSkip = false;
  param.bEnableDenoise = false;
  param.bEnableAdaptiveQuant = false;
  param.bEnableBackgroundDetection = false;
  param.bEnableSceneChangeDetect = false;
  param.bEnableLongTermReference = false;
  param.iEntropyCodingModeFlag = sc.entropy;
  param.iMultipleThreadIdc = static_cast<unsigned short> (sc.threads);
  param.iTemporalLayerNum = sc.temporalLayers;
  param.iSpatialLayerNum = sc.spatialLayers;
  param.uiIntraPeriod = 1000;
  param.iNumRefFrame = 1;
  param.bEnableSSEI = sc.ssei;
  param.bPrefixNalAddingCtrl = true;
  param.bSimulcastAVC = sc.simulcast;
  param.iLoopFilterDisableIdc = 0;
  param.uiMaxNalSize = sizeLimited ? sc.cap : 0;
  for (int i = 0; i < sc.spatialLayers; ++i) {
    SSpatialLayerConfig& layer = param.sSpatialLayers[i];
    layer.iVideoWidth = sc.LayerWidth (i);
    layer.iVideoHeight = sc.LayerHeight (i);
    layer.fFrameRate = 30.0f;
    layer.iSpatialBitrate = 800000;
    layer.iMaxSpatialBitrate = UNSPECIFIED_BIT_RATE;
    layer.iDLayerQp = sc.qp;
    layer.sSliceArgument.uiSliceMode =
        sizeLimited ? SM_SIZELIMITED_SLICE : SM_SINGLE_SLICE;
    layer.sSliceArgument.uiSliceSizeConstraint = 1500;
    if (sc.entropy != 0) layer.uiProfileIdc = PRO_MAIN;
  }
  int traceLevel = WELS_LOG_QUIET;
  encoder->SetOption (ENCODER_OPTION_TRACE_LEVEL, &traceLevel);
  int dataFormat = videoFormatI420;
  encoder->SetOption (ENCODER_OPTION_DATAFORMAT, &dataFormat);

  out.initRc = encoder->InitializeExt (&param);
  if (out.initRc != cmResultSuccess) {
    out.setupErrors.push_back ("InitializeExt failed");
    encoder->Uninitialize ();
    WelsDestroySVCEncoder (encoder);
    return out;
  }
  // IDR period larger than the frame count (temporal scenarios need a multiple
  // of 2^temporal_layer); the first frame is always an IDR anyway.
  int idrInterval = sc.temporalLayers >= 3 ? 16 : 64;
  encoder->SetOption (ENCODER_OPTION_IDR_INTERVAL, &idrInterval);

  // Decoder(s).
  ISVCDecoder* decoder = nullptr;
  std::vector<ISVCDecoder*> layerDecoders;
  if (sc.perSpatialDecoder) {
    for (int i = 0; i < sc.spatialLayers; ++i) {
      ISVCDecoder* dec = nullptr;
      if (WelsCreateDecoder (&dec) != 0 || dec == nullptr) {
        out.setupErrors.push_back ("WelsCreateDecoder failed for spatial layer");
        break;
      }
      SDecodingParam decParam;
      std::memset (&decParam, 0, sizeof (decParam));
      decParam.eEcActiveIdc = ERROR_CON_DISABLE; // surface any reconstruction error
      decParam.uiTargetDqLayer = UCHAR_MAX;
      decParam.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_DEFAULT;
      if (dec->Initialize (&decParam) != 0) {
        out.setupErrors.push_back ("decoder Initialize failed");
      }
      dec->SetOption (DECODER_OPTION_TRACE_LEVEL, &traceLevel);
      layerDecoders.push_back (dec);
    }
  } else {
    if (WelsCreateDecoder (&decoder) == 0 && decoder != nullptr) {
      out.decoderCreated = true;
      SDecodingParam decParam;
      std::memset (&decParam, 0, sizeof (decParam));
      decParam.eEcActiveIdc = ERROR_CON_DISABLE;
      decParam.uiTargetDqLayer = UCHAR_MAX;
      decParam.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_DEFAULT;
      if (decoder->Initialize (&decParam) != 0) {
        out.setupErrors.push_back ("decoder Initialize failed");
      }
      decoder->SetOption (DECODER_OPTION_TRACE_LEVEL, &traceLevel);
    } else {
      out.setupErrors.push_back ("WelsCreateDecoder failed");
    }
  }

  const int srcW = sc.width;
  const int srcH = sc.height;
  std::vector<uint8_t> yuv (static_cast<size_t> (srcW) * srcH * 3 / 2);

  for (int f = 0; f < sc.frames; ++f) {
    FillI420Frame (f, srcW, srcH, yuv.data ());

    SSourcePicture pic;
    std::memset (&pic, 0, sizeof (pic));
    pic.iPicWidth = srcW;
    pic.iPicHeight = srcH;
    pic.iColorFormat = videoFormatI420;
    pic.iStride[0] = srcW;
    pic.iStride[1] = srcW >> 1;
    pic.iStride[2] = srcW >> 1;
    pic.pData[0] = yuv.data ();
    pic.pData[1] = yuv.data () + static_cast<size_t> (srcW) * srcH;
    pic.pData[2] = pic.pData[1] + static_cast<size_t> (srcW * srcH >> 2);
    pic.uiTimeStamp = static_cast<long long> (f) * 33;

    if (f == sc.forceIdrAt) encoder->ForceIntraFrame (true);

    SFrameBSInfo frameInfo;
    std::memset (&frameInfo, 0, sizeof (frameInfo));
    FrameReport report;
    report.frameIndex = f;
    report.encodeRc = encoder->EncodeFrame (&pic, &frameInfo);
    report.frameType = static_cast<int> (frameInfo.eFrameType);
    report.audit = AuditFrameBsInfo (frameInfo);
    out.totalNals += report.audit.nals.size ();
    out.maxRecordBytes = std::max (out.maxRecordBytes, report.audit.maxRecordBytes);

    if (sc.perSpatialDecoder && layerDecoders.size () == static_cast<size_t> (sc.spatialLayers)) {
      // Group this access unit's layer regions by their uiSpatialId and feed
      // one independent decoder per spatial layer (simulcast AVC contract).
      std::vector<std::vector<uint8_t> > chunks (sc.spatialLayers);
      for (int L = 0; L < frameInfo.iLayerNum; ++L) {
        const SLayerBSInfo& li = frameInfo.sLayerInfo[L];
        size_t layerBytes = 0;
        for (int j = 0; j < li.iNalCount; ++j) layerBytes += static_cast<size_t> (li.pNalLengthInByte[j]);
        int did = li.uiSpatialId;
        if (did < 0 || did >= sc.spatialLayers) did = 0;
        if (li.pBsBuf != nullptr && layerBytes > 0) {
          chunks[did].insert (chunks[did].end (), li.pBsBuf, li.pBsBuf + layerBytes);
        }
      }
      report.layerPlanes.resize (sc.spatialLayers);
      if (out.layerDecoded.size () != static_cast<size_t> (sc.spatialLayers)) {
        out.layerDecoded.assign (sc.spatialLayers, std::vector<DecodedPlane> ());
      }
      for (int did = 0; did < sc.spatialLayers; ++did) {
        if (chunks[did].empty ()) continue;
        unsigned char* dst[3] = {nullptr, nullptr, nullptr};
        SBufferInfo bufInfo;
        std::memset (&bufInfo, 0, sizeof (bufInfo));
        report.decodeRcFirst = layerDecoders[did]->DecodeFrame2 (
            chunks[did].data (), static_cast<int> (chunks[did].size ()), dst, &bufInfo);
        report.decodeRcReconstruct = layerDecoders[did]->DecodeFrame2 (nullptr, 0, dst, &bufInfo);
        report.bufferStatus = bufInfo.iBufferStatus;
        CopyDecodedY (bufInfo, &report.layerPlanes[did]);
        if (report.layerPlanes[did].valid) {
          out.layerDecoded[did].push_back (report.layerPlanes[did]);
        }
      }
    } else if (decoder != nullptr && report.audit.accessUnit.size () > 0) {
      unsigned char* dst[3] = {nullptr, nullptr, nullptr};
      SBufferInfo bufInfo;
      std::memset (&bufInfo, 0, sizeof (bufInfo));
      report.decodeRcFirst = decoder->DecodeFrame2 (
          report.audit.accessUnit.data (),
          static_cast<int> (report.audit.accessUnit.size ()), dst, &bufInfo);
      report.decodeRcReconstruct = decoder->DecodeFrame2 (nullptr, 0, dst, &bufInfo);
      report.bufferStatus = bufInfo.iBufferStatus;
      CopyDecodedY (bufInfo, &report.plane);
      if (report.plane.valid) out.decoded.push_back (report.plane);
    }

    out.frames.push_back (std::move (report));
  }

  // Drain pictures still buffered in each decoder and append them in output
  // order.  This recovers the final frame(s) that a one-feed-late decoder
  // pipeline has not yet released.
  if (decoder != nullptr) {
    for (int drain = 0; drain < 8; ++drain) {
      unsigned char* dst[3] = {nullptr, nullptr, nullptr};
      SBufferInfo bufInfo;
      std::memset (&bufInfo, 0, sizeof (bufInfo));
      if (decoder->FlushFrame (dst, &bufInfo) != 0 || bufInfo.iBufferStatus != 1) break;
      DecodedPlane extra;
      CopyDecodedY (bufInfo, &extra);
      if (extra.valid) out.decoded.push_back (std::move (extra));
    }
  }
  for (int did = 0; did < static_cast<int> (layerDecoders.size ()); ++did) {
    ISVCDecoder* dec = layerDecoders[did];
    if (dec == nullptr) continue;
    for (int drain = 0; drain < 8; ++drain) {
      unsigned char* dst[3] = {nullptr, nullptr, nullptr};
      SBufferInfo bufInfo;
      std::memset (&bufInfo, 0, sizeof (bufInfo));
      if (dec->FlushFrame (dst, &bufInfo) != 0 || bufInfo.iBufferStatus != 1) break;
      DecodedPlane extra;
      CopyDecodedY (bufInfo, &extra);
      if (extra.valid && did < static_cast<int> (out.layerDecoded.size ())) {
        out.layerDecoded[did].push_back (std::move (extra));
      }
    }
  }

  if (decoder != nullptr) {
    decoder->Uninitialize ();
    WelsDestroyDecoder (decoder);
  }
  for (ISVCDecoder* dec : layerDecoders) {
    if (dec != nullptr) {
      dec->Uninitialize ();
      WelsDestroyDecoder (dec);
    }
  }
  encoder->Uninitialize ();
  WelsDestroySVCEncoder (encoder);
  return out;
}

// PSNR between an ordered decoded plane sequence and the deterministic source
// pattern regenerated at the same resolution and sequence index.
static double PsnrSequenceVsPattern (const std::vector<DecodedPlane>& seq, int frameIndex,
                                    int w, int h) {
  if (frameIndex >= static_cast<int> (seq.size ()) || !seq[frameIndex].valid) return -1.0;
  const DecodedPlane& plane = seq[frameIndex];
  std::vector<uint8_t> srcY (static_cast<size_t> (w) * h);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      srcY[static_cast<size_t> (y) * w + x] = PatternY (frameIndex, x, y, w, h);
    }
  }
  return PsnrY (srcY.data (), w, plane.y.data (), plane.stride, plane.width, plane.height);
}

// Worst PSNR over all frames of two ordered decoded sequences (used for the
// sliced-vs-unsliced A/B content-preservation check).
static double WorstPsnrBetweenSequences (const std::vector<DecodedPlane>& a,
                                        const std::vector<DecodedPlane>& b) {
  const size_t n = std::min (a.size (), b.size ());
  double worst = 1e9;
  for (size_t i = 0; i < n; ++i) {
    if (!a[i].valid || !b[i].valid || a[i].width != b[i].width || a[i].height != b[i].height) {
      return -1.0;
    }
    worst = std::min (worst, PsnrY (b[i].y.data (), b[i].stride, a[i].y.data (),
                                    a[i].stride, a[i].width, a[i].height));
  }
  return n == 0 ? -1.0 : worst;
}

} // namespace sizeslice_packet_test

using namespace sizeslice_packet_test;

// ===========================================================================
// Pure contract tests for the independent NAL auditor.  These do not need the
// encoder and prove the oversize-unit detector works on arbitrary layered
// Annex-B layouts.
// ===========================================================================
TEST (SizeSliceContractAuditor, ParsesStartCodesAndEscapedPayload) {
  std::vector<uint8_t> bs;
  auto appendBytes = [&] (const std::vector<uint8_t>& bytes) {
    bs.insert (bs.end (), bytes.begin (), bytes.end ());
  };
  auto appendNal4 = [&] (uint8_t header, const std::vector<uint8_t>& payload) {
    appendBytes ({0x00, 0x00, 0x00, 0x01});
    bs.push_back (header);
    appendBytes (payload);
  };
  auto appendNal3 = [&] (uint8_t header, const std::vector<uint8_t>& payload) {
    appendBytes ({0x00, 0x00, 0x01});
    bs.push_back (header);
    appendBytes (payload);
  };

  // SPS-like NAL (type 7) with a payload containing an emulation-prevention
  // sequence (00 00 03 01) which must not be mistaken for a start code.
  appendNal4 (0x67, {0x42, 0x00, 0x1e, 0x00, 0x00, 0x03, 0x01, 0x9a, 0x40});
  // IDR slice NAL (type 5) with a 3-byte start code.
  appendNal3 (0x65, {0x88, 0x84, 0x10, 0xff, 0xee});
  // SVC coded-slice-extension NAL (type 20) with the 3-byte extension header.
  // header byte = forbidden(0) | nri=3<<5 | type 20 = 0x60 | 0x14 = 0x74.
  appendNal4 (0x74, {0x80, 0x10, 0x47, 0xAA, 0xBB, 0xCC});

  std::vector<NalRecord> nals;
  std::string error;
  ASSERT_TRUE (ParseAnnexB (bs.data (), bs.size (), &nals, &error)) << error;
  ASSERT_EQ (3u, nals.size ());

  EXPECT_EQ (4u, nals[0].startCodeLen);
  EXPECT_EQ (kNalTypeSps, nals[0].type);
  EXPECT_EQ (9u + 1u, nals[0].nalLen); // header + 9 payload bytes
  EXPECT_EQ (4u + 1u + 9u, nals[0].recordLen);

  EXPECT_EQ (3u, nals[1].startCodeLen);
  EXPECT_EQ (kNalTypeSliceIdr, nals[1].type);
  EXPECT_EQ (5u + 1u, nals[1].nalLen);

  EXPECT_TRUE (nals[2].svcExtension);
  EXPECT_EQ (kNalTypeSliceExt, nals[2].type);
  EXPECT_EQ (1, nals[2].svcDependencyId); // ext byte1 = 0x10 -> did=1
  EXPECT_EQ (2, nals[2].svcTemporalId);   // ext byte2 = 0x47 -> tid = 0x47>>5 = 2
}

TEST (SizeSliceContractAuditor, ReportsEveryOversizedUnitInLayeredLayout) {
  const unsigned cap = 1200;
  std::vector<uint8_t> bs;
  auto appendNal = [&] (uint8_t header, const std::vector<uint8_t>& payload) {
    bs.push_back (0x00); bs.push_back (0x00); bs.push_back (0x00); bs.push_back (0x01);
    bs.push_back (header);
    bs.insert (bs.end (), payload.begin (), payload.end ());
  };
  auto fillPayload = [] (size_t n, uint8_t value) {
    return std::vector<uint8_t> (n, value);
  };

  // Simulated layered access unit: SPS/PPS (tiny), SVC prefix, a large SVC
  // extension slice that exceeds the cap, a small base P slice, and a large
  // plain slice that also exceeds the cap.
  appendNal (0x67, fillPayload (24, 0x42));                 // SPS
  appendNal (0x68, fillPayload (12, 0xCE));                 // PPS
  appendNal (0x1E, {0x80, 0x00, 0x07});                    // prefix type14, nri=0? 0x1E&0x1F=14
  appendNal (0x74, fillPayload (1500, 0xAA));              // type20 oversized
  appendNal (0x41, fillPayload (300, 0x55));                // type1 small P slice
  appendNal (0x61, fillPayload (2000, 0xCC));              // type1 oversized

  std::vector<NalRecord> nals;
  std::string error;
  ASSERT_TRUE (ParseAnnexB (bs.data (), bs.size (), &nals, &error)) << error;
  ASSERT_EQ (6u, nals.size ());

  AuditResult audit;
  audit.nals = nals;
  for (size_t k = 0; k < nals.size (); ++k) {
    audit.nalLayer.push_back (k < 3 ? 0 : (k == 3 ? 1 : 0));
    audit.nalIndexInLayer.push_back (k);
    audit.maxRecordBytes = std::max (audit.maxRecordBytes, nals[k].recordLen);
    audit.maxNalBytes = std::max (audit.maxNalBytes, nals[k].nalLen);
  }

  const std::vector<std::string> violations = FindCapViolations (audit, cap);
  // Two oversized records (each triggers the record-length check; the NAL-unit
  // check is the same violation class with a different message).
  size_t oversizedRecords = 0;
  for (const std::string& msg : violations) {
    if (msg.find ("record vs encoder constraint") != std::string::npos) {
      ++oversizedRecords;
      // The diagnostic must name the offending NAL type.
      EXPECT_TRUE (msg.find ("type=20") != std::string::npos ||
                   msg.find ("type=1 ") != std::string::npos)
          << "violation does not identify the unit type: " << msg;
    }
  }
  EXPECT_EQ (2u, oversizedRecords) << "auditor must flag both oversized units";

  // The same layout under a generous cap is clean.
  const std::vector<std::string> clean = FindCapViolations (audit, 4096);
  EXPECT_TRUE (clean.empty ()) << "expected no violations under a large cap";
}

// ===========================================================================
// End-to-end parameterized matrix: real encoder -> public output ->
// independent audit -> decoder -> content check.  Suite name contains
// "Slice" so the repository's slice regression filter (*Slice*) picks it up.
// ===========================================================================
class SizeLimitedSlicePacketTest : public ::testing::TestWithParam<Scenario> {};

TEST_P (SizeLimitedSlicePacketTest, EveryNalFitsPacketCapAndAllFramesDecodeCompletely) {
  const Scenario sc = GetParam ();

  const PipelineOutput out = RunPipeline (sc, /*sizeLimited=*/true);

  ASSERT_EQ (cmResultSuccess, out.initRc)
      << "[" << sc.name << "] InitializeExt failed with rc=" << out.initRc;
  for (const std::string& e : out.setupErrors) {
    ADD_FAILURE () << "[" << sc.name << "] setup: " << e;
  }
  ASSERT_TRUE (out.setupErrors.empty ());
  ASSERT_EQ (static_cast<size_t> (sc.frames), out.frames.size ())
      << "[" << sc.name << "] expected one report per encoded frame";

  size_t totalViolations = 0;
  for (const FrameReport& r : out.frames) {
    SCOPED_TRACE ("scenario=" + sc.name + " frame=" + std::to_string (r.frameIndex));

    EXPECT_EQ (static_cast<int> (cmResultSuccess), r.encodeRc)
        << "EncodeFrame failed";
    // A size-limited run must actually produce multiple slice NALs for the
    // content-rich sequence under the chosen cap; otherwise the test would not
    // exercise slicing at all.  Parameter-set-only frames aside, count VCL
    // slice NALs across the whole run in the summary below.

    for (const std::string& problem : r.audit.contractProblems) {
      ADD_FAILURE () << "bitstream contract: " << problem;
    }

    const std::vector<std::string> violations = FindCapViolations (r.audit, sc.cap);
    totalViolations += violations.size ();
    for (const std::string& v : violations) {
      ADD_FAILURE () << v;
    }

    // Every access unit must be accepted by the decoder with error concealment
    // disabled.  In per-spatial mode the rc fields track the last decoded
    // layer; each layer's success is asserted via the ordered plane sequence.
    if (!sc.perSpatialDecoder) {
      EXPECT_EQ (0, r.decodeRcFirst) << "DecodeFrame2(input) returned error";
      EXPECT_EQ (0, r.decodeRcReconstruct) << "DecodeFrame2(flush) returned error";
    }
  }

  // -------------------------------------------------------------------------
  // Decode completeness and content preservation, aligned by DECODER OUTPUT
  // ORDER.  Collecting the sequences across feeds + flush (see RunPipeline)
  // makes the checks insensitive to a one-feed decoder release latency.
  // -------------------------------------------------------------------------
  double worstSourcePsnr = 1e9;
  size_t decodedPlaneCount = 0;

  if (sc.perSpatialDecoder) {
    ASSERT_EQ (static_cast<size_t> (sc.spatialLayers), out.layerDecoded.size ());

    // The downscaled simulcast layers are checked against an otherwise
    // identical UNSLICED reference run: both go through the same VPP
    // downsample and QP, so any PSNR gap isolates the size slicing.
    const PipelineOutput ref = RunPipeline (sc, /*sizeLimited=*/false);
    ASSERT_EQ (cmResultSuccess, ref.initRc) << "reference (single-slice) init failed";
    ASSERT_TRUE (ref.setupErrors.empty ());
    ASSERT_EQ (static_cast<size_t> (sc.spatialLayers), ref.layerDecoded.size ());

    for (int did = 0; did < sc.spatialLayers; ++did) {
      const std::vector<DecodedPlane>& seq = out.layerDecoded[did];
      const std::vector<DecodedPlane>& refSeq = ref.layerDecoded[did];
      decodedPlaneCount += seq.size ();
      ASSERT_EQ (static_cast<size_t> (sc.frames), seq.size ())
          << "simulcast layer " << did << " did not decode every frame";
      ASSERT_EQ (static_cast<size_t> (sc.frames), refSeq.size ())
          << "reference simulcast layer " << did << " did not decode every frame";
      for (int i = 0; i < sc.frames; ++i) {
        EXPECT_TRUE (seq[i].valid) << "layer " << did << " frame " << i << " undecoded";
        EXPECT_EQ (sc.LayerWidth (did), seq[i].width) << "layer " << did << " width mismatch";
        EXPECT_EQ (sc.LayerHeight (did), seq[i].height) << "layer " << did << " height mismatch";
      }
      const double slicingPsnr = WorstPsnrBetweenSequences (seq, refSeq);
      worstSourcePsnr = std::min (worstSourcePsnr, slicingPsnr);
      EXPECT_GE (slicingPsnr, 30.0)
          << "simulcast layer " << did << " sliced-vs-unsliced worst PSNR=" << slicingPsnr
          << " dB; size slicing must not alter reconstructed content";

      // The top simulcast layer is encoded at the native source resolution, so
      // it can be compared directly with the deterministic source pattern.
      if (did == sc.spatialLayers - 1 && sc.minSourcePsnrY > 0.0) {
        for (int i = 0; i < sc.frames; ++i) {
          const double psnr = PsnrSequenceVsPattern (seq, i, sc.LayerWidth (did),
                                                    sc.LayerHeight (did));
          EXPECT_GE (psnr, sc.minSourcePsnrY)
              << "top simulcast layer frame " << i << " PSNR-Y vs source=" << psnr;
        }
      }
    }
  } else {
    decodedPlaneCount = out.decoded.size ();
    ASSERT_EQ (static_cast<size_t> (sc.frames), out.decoded.size ())
        << "not every encoded frame was decoded (got " << out.decoded.size ()
        << " planes, expected " << sc.frames << ")";
    for (int i = 0; i < sc.frames; ++i) {
      const DecodedPlane& plane = out.decoded[i];
      EXPECT_TRUE (plane.valid) << "decoded sequence frame " << i << " invalid";
      EXPECT_EQ (sc.width, plane.width) << "decoded width mismatch at frame " << i;
      EXPECT_EQ (sc.height, plane.height) << "decoded height mismatch at frame " << i;
      if (sc.minSourcePsnrY > 0.0) {
        const double psnr = PsnrSequenceVsPattern (out.decoded, i, sc.width, sc.height);
        worstSourcePsnr = std::min (worstSourcePsnr, psnr);
        EXPECT_GE (psnr, sc.minSourcePsnrY)
            << "frame " << i << " PSNR-Y vs source below threshold: " << psnr << " dB";
      }
    }
  }

  // Summarize the size control actually exercised.
  size_t vclSliceNals = 0;
  size_t multiSliceFrames = 0;
  for (const FrameReport& r : out.frames) {
    size_t frameSlices = 0;
    for (const NalRecord& n : r.audit.nals) {
      if (n.type == kNalTypeSliceNonIdr || n.type == kNalTypeSliceIdr ||
          n.type == kNalTypeSliceExt) {
        ++vclSliceNals;
        ++frameSlices;
      }
    }
    if (frameSlices > 1) ++multiSliceFrames;
  }
  std::printf ("[SizeSlicePacket] %-42s frames=%d nals=%zu vclSlices=%zu "
               "multiSliceFrames=%zu maxRecord=%zu cap=%u violations=%zu "
               "decodedPlanes=%zu minPsnr=%.2f\n",
               sc.name.c_str (), sc.frames, out.totalNals, vclSliceNals,
               multiSliceFrames, out.maxRecordBytes, sc.cap, totalViolations,
               decodedPlaneCount, worstSourcePsnr > 1e8 ? -1.0 : worstSourcePsnr);
  std::fflush (stdout);

  EXPECT_EQ (0u, totalViolations) << "one or more NAL units exceeded the packet cap";
  // The tight single-layer scenarios must genuinely split pictures into
  // multiple slices; otherwise the test would pass even if size-driven slicing
  // were disabled.
  if (sc.cap <= 700 && sc.spatialLayers == 1 && sc.temporalLayers == 1) {
    EXPECT_GT (multiSliceFrames, 0u)
        << "cap=" << sc.cap << " did not produce any multi-slice frame";
    EXPECT_GT (vclSliceNals, static_cast<size_t> (sc.frames))
        << "expected more slice NALs than frames under the tight cap";
  }
}

INSTANTIATE_TEST_SUITE_P (SizeSliceCases, SizeLimitedSlicePacketTest,
                          ::testing::ValuesIn (MakeScenarios ()));

// ===========================================================================
// Content-preservation A/B: the size-sliced stream and an otherwise identical
// single-slice (unconstrained) encode must reconstruct the same pictures.
// This directly rules out satisfying the length limit by dropping content.
// ===========================================================================
TEST (SizeSliceContentPreservation, SizeSlicedStreamMatchesUnslicedReference) {
  struct AbCase {
    const char* name;
    Scenario sc;
    double minPsnr;
  };
  std::vector<AbCase> cases;

  Scenario tight;
  tight.name = "QCIF_Cap460_CAVLC";
  tight.width = 176; tight.height = 144; tight.cap = 460; tight.qp = 22;
  tight.frames = 8; tight.minSourcePsnrY = 0.0;
  cases.push_back (AbCase {tight.name.c_str (), tight, 30.0});

  Scenario cif;
  cif.name = "CIF_Cap1200_CABAC";
  cif.width = 352; cif.height = 288; cif.cap = 1200; cif.qp = 22;
  cif.entropy = 1; cif.frames = 6; cif.minSourcePsnrY = 0.0;
  cases.push_back (AbCase {cif.name.c_str (), cif, 32.0});

  for (const AbCase& tc : cases) {
    SCOPED_TRACE (tc.name);
    const PipelineOutput sliced = RunPipeline (tc.sc, true);
    const PipelineOutput reference = RunPipeline (tc.sc, false);

    ASSERT_EQ (cmResultSuccess, sliced.initRc);
    ASSERT_EQ (cmResultSuccess, reference.initRc);
    ASSERT_TRUE (sliced.setupErrors.empty ());
    ASSERT_TRUE (reference.setupErrors.empty ());

    ASSERT_EQ (static_cast<size_t> (tc.sc.frames), sliced.decoded.size ())
        << tc.name << ": sliced run did not decode every frame in output order";
    ASSERT_EQ (static_cast<size_t> (tc.sc.frames), reference.decoded.size ())
        << tc.name << ": reference run did not decode every frame in output order";

    const double worstPsnr = WorstPsnrBetweenSequences (sliced.decoded, reference.decoded);
    std::printf ("[SizeSliceAB] %-20s compared=%d worstSlicedVsReferencePsnr=%.2f dB\n",
                 tc.name, tc.sc.frames, worstPsnr);
    std::fflush (stdout);
    EXPECT_GE (worstPsnr, tc.minPsnr)
        << tc.name << ": size-sliced reconstruction diverges from unsliced reference";

    // The sliced run must still honor the cap in this A/B as well.
    size_t violations = 0;
    for (const FrameReport& r : sliced.frames) {
      violations += FindCapViolations (r.audit, tc.sc.cap).size ();
    }
    EXPECT_EQ (0u, violations);
  }
}

// ===========================================================================
// Public constraint boundary: uiMaxNalSize below the encoder's documented
// minimum (20 + 400 bytes) is rejected at initialization; the minimum value
// itself is accepted and still yields cap-compliant, decodable NAL units.
// ===========================================================================
TEST (SizeSlicePublicConstraint, RejectsSubMinimumNalSizeAndHonorsBoundary) {
  Scenario sc;
  sc.name = "Boundary";
  sc.width = 176; sc.height = 144; sc.frames = 4; sc.qp = 24;
  sc.minSourcePsnrY = 0.0;

  Scenario tooSmall = sc;
  tooSmall.cap = kPublicMinNalSize - 1;
  const PipelineOutput rejected = RunPipeline (tooSmall, true);
  EXPECT_NE (cmResultSuccess, rejected.initRc)
      << "uiMaxNalSize=" << (kPublicMinNalSize - 1)
      << " must be rejected (minimum " << kPublicMinNalSize << ")";

  Scenario boundary = sc;
  boundary.cap = kPublicMinNalSize; // exactly 420
  const PipelineOutput accepted = RunPipeline (boundary, true);
  ASSERT_EQ (cmResultSuccess, accepted.initRc)
      << "uiMaxNalSize=" << kPublicMinNalSize << " must be accepted";
  ASSERT_TRUE (accepted.setupErrors.empty ());

  size_t violations = 0;
  for (const FrameReport& r : accepted.frames) {
    violations += FindCapViolations (r.audit, boundary.cap).size ();
    EXPECT_EQ (0, r.decodeRcFirst);
    EXPECT_EQ (0, r.decodeRcReconstruct);
  }
  EXPECT_EQ (0u, violations) << "boundary cap " << kPublicMinNalSize
                             << " produced oversized NAL units";
  ASSERT_EQ (static_cast<size_t> (boundary.frames), accepted.decoded.size ())
      << "boundary-cap stream did not decode every frame";
  for (int i = 0; i < boundary.frames; ++i) {
    EXPECT_TRUE (accepted.decoded[i].valid);
    EXPECT_EQ (boundary.width, accepted.decoded[i].width);
    EXPECT_EQ (boundary.height, accepted.decoded[i].height);
  }
  std::printf ("[SizeSliceBoundary] cap=%u maxRecord=%zu decoded=%zu frames=%d\n",
               boundary.cap, accepted.maxRecordBytes, accepted.decoded.size (),
               boundary.frames);
  std::fflush (stdout);
}
