// Per-AU OpenH264 decoder harness for the temporal-gap study.
// Usage: decharness <input.264> <ec_idc 0..5> <out.yuv> [trace_level_bitmask]
// Prints one CSV-ish line per access unit: AU idx, ret mask, buffer status,
// decoded frame_num feedback, temporal-id feedback, output bytes written.
// Writes compact I420 (stride-copied) frames to <out.yuv> in output order.
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <string>
#include "codec_api.h"

static bool ReadFile(const char* path, std::vector<uint8_t>& buf) {
  FILE* f = fopen(path, "rb");
  if (!f) { perror("fopen"); return false; }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  buf.resize(n);
  size_t rd = fread(buf.data(), 1, n, f);
  fclose(f);
  return rd == (size_t)n;
}

struct Nal { size_t begin; size_t end; uint8_t hdr; };

static std::vector<Nal> SplitNals(const std::vector<uint8_t>& b) {
  std::vector<size_t> sc;  // offset of first 0x00 of each start code
  size_t n = b.size();
  for (size_t i = 0; i + 3 < n; ++i) {
    if (b[i] == 0 && b[i + 1] == 0) {
      if (b[i + 2] == 1) { sc.push_back(i); i += 2; }
      else if (i + 3 < n && b[i + 2] == 0 && b[i + 3] == 1) { sc.push_back(i); i += 3; }
    }
  }
  std::vector<Nal> nals;
  for (size_t k = 0; k < sc.size(); ++k) {
    size_t nalBegin = sc[k];
    // skip start code length
    size_t p = sc[k];
    if (b[p] == 0 && b[p + 1] == 0 && b[p + 2] == 1) nalBegin = p + 3;
    else nalBegin = p + 4;
    size_t end = (k + 1 < sc.size()) ? sc[k + 1] : n;
    nals.push_back({nalBegin, end, b[nalBegin]});
  }
  return nals;
}

int main(int argc, char** argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: %s <in.264> <ec> <out.yuv> [trace]\n", argv[0]);
    return 2;
  }
  const char* inPath = argv[1];
  int ec = atoi(argv[2]);
  const char* outPath = argv[3];
  int trace = argc > 4 ? atoi(argv[4]) : 31;

  std::vector<uint8_t> buf;
  if (!ReadFile(inPath, buf)) return 2;

  ISVCDecoder* dec = nullptr;
  if (WelsCreateDecoder(&dec) || !dec) { fprintf(stderr, "WelsCreateDecoder failed\n"); return 1; }
  dec->SetOption(DECODER_OPTION_TRACE_LEVEL, &trace);
  int threads = 0;  // 0 -> synchronous core path in DecodeFrameNoDelay (matches h264dec CLI)
  dec->SetOption(DECODER_OPTION_NUM_OF_THREADS, &threads);

  SDecodingParam param;
  memset(&param, 0, sizeof(param));
  param.eEcActiveIdc = (ERROR_CON_IDC)ec;
  param.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_DEFAULT;  // same as h264dec file path
  param.uiTargetDqLayer = (uint8_t)-1;  // decode all layers, like the CLI file path
  if (dec->Initialize(&param)) { fprintf(stderr, "Initialize failed\n"); return 1; }
  dec->SetOption(DECODER_OPTION_ERROR_CON_IDC, &ec);

  // Group NALs into AUs: accumulate non-VCL, emit at each VCL (type 1 or 5).
  std::vector<std::vector<uint8_t> > aus;
  std::vector<uint8_t> pending;
  std::vector<Nal> nals = SplitNals(buf);
  // Need start-code bytes for each NAL group: rebuild AU byte ranges from sc offsets.
  std::vector<size_t> sc;
  for (size_t i = 0; i + 3 < buf.size(); ++i) {
    if (buf[i] == 0 && buf[i + 1] == 0) {
      if (buf[i + 2] == 1) { sc.push_back(i); i += 2; }
      else if (i + 3 < buf.size() && buf[i + 2] == 0 && buf[i + 3] == 1) { sc.push_back(i); i += 3; }
    }
  }
  size_t nalIdx = 0;
  size_t auStart = 0;
  int auOrd = -1;
  for (size_t k = 0; k < sc.size(); ++k) {
    size_t nalBegin;
    if (buf[sc[k]] == 0 && buf[sc[k] + 1] == 0 && buf[sc[k] + 2] == 1) nalBegin = sc[k] + 3;
    else nalBegin = sc[k] + 4;
    uint8_t t = buf[nalBegin] & 0x1F;
    if (t == 1 || t == 5) {
      ++auOrd;
      size_t end = (k + 1 < sc.size()) ? sc[k + 1] : buf.size();
      // AU spans from previous AU end (or file start) to this NAL's end.
      // Simpler: AU starts at the start code of the first NAL after previous VCL.
      // We track auStart as sc of first NAL of this AU group.
      std::vector<uint8_t> au(buf.begin() + auStart, buf.begin() + end);
      aus.push_back(std::move(au));
      auStart = end;  // next group begins at next start code offset == end
    }
  }

  FILE* yuv = fopen(outPath, "wb");
  if (!yuv) { perror("fopen out"); return 1; }

  int outFrames = 0;
  printf("au,ret,bufStatus,frameNumFb,tidFb,width,height,yuvBytes\n");
  for (size_t i = 0; i < aus.size(); ++i) {
    unsigned char* dst[3] = {nullptr, nullptr, nullptr};
    SBufferInfo info;
    memset(&info, 0, sizeof(info));
    info.uiInBsTimeStamp = i + 1;
    DECODING_STATE st = dec->DecodeFrameNoDelay(aus[i].data(), (int)aus[i].size(), dst, &info);
    int fnFb = -999, tidFb = -999;
    dec->GetOption(DECODER_OPTION_FRAME_NUM, &fnFb);
    dec->GetOption(DECODER_OPTION_TEMPORAL_ID, &tidFb);
    int w = info.UsrData.sSystemBuffer.iWidth;
    int h = info.UsrData.sSystemBuffer.iHeight;
    long yuvBytes = 0;
    if (info.iBufferStatus == 1 && info.pDst[0]) {
      int sy = info.UsrData.sSystemBuffer.iStride[0];
      int sc2 = info.UsrData.sSystemBuffer.iStride[1];
      for (int j = 0; j < h; ++j)
        fwrite(info.pDst[0] + (size_t)j * sy, 1, w, yuv);
      int cw = w / 2, ch = h / 2;
      for (int j = 0; j < ch; ++j)
        fwrite(info.pDst[1] + (size_t)j * sc2, 1, cw, yuv);
      for (int j = 0; j < ch; ++j)
        fwrite(info.pDst[2] + (size_t)j * sc2, 1, cw, yuv);
      yuvBytes = (long)w * h * 3 / 2;
      ++outFrames;
    }
    printf("%zu,%d,%d,%d,%d,%d,%d,%ld\n", i, (int)st, info.iBufferStatus, fnFb, tidFb, w, h, yuvBytes);
    fflush(stdout);
  }

  // DecodeFrameNoDelay already performs the internal NULL flush per AU, so no
  // extra end-of-stream flush is needed (an extra NULL call can block in some
  // build configurations).
  fclose(yuv);
  dec->Uninitialize();
  WelsDestroyDecoder(dec);
  fprintf(stderr, "harness: %s ec=%d aus=%zu output_frames=%d yuv=%s\n",
          inPath, ec, aus.size(), outFrames, outPath);
  return 0;
}
