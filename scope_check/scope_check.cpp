// Scratch verification harness for openh264-recovery-scope.md (not part of the report deliverable).
#include "codec_api.h"
#include "codec_app_def.h"
#include <cstdio>
#include <cstring>
#include <vector>

static const char* FtName(int t) {
  switch (t) {
    case videoFrameTypeInvalid: return "Invalid";
    case videoFrameTypeIDR:     return "IDR";
    case videoFrameTypeI:       return "I";
    case videoFrameTypeP:       return "P";
    case videoFrameTypeSkip:    return "Skip";
    case videoFrameTypeIPMixed: return "IPMixed";
    default:                    return "?";
  }
}

static void RunCase(const char* name, bool simulcast, int forceLayer) {
  ISVCEncoder* enc = nullptr;
  if (WelsCreateSVCEncoder(&enc) != 0 || enc == nullptr) {
    printf("FAIL create encoder for %s\n", name);
    return;
  }
  SEncParamExt param;
  enc->GetDefaultParams(&param);
  param.iUsageType = CAMERA_VIDEO_REAL_TIME;
  param.iPicWidth = 640;
  param.iPicHeight = 360;
  param.fMaxFrameRate = 30.0f;
  param.iRCMode = RC_OFF_MODE;
  param.iTargetBitrate = 0;
  param.iSpatialLayerNum = 2;
  param.bSimulcastAVC = simulcast ? true : false;
  param.uiIntraPeriod = 0;          // no periodic IDR
  param.iTemporalLayerNum = 1;
  param.iMultipleThreadIdc = 1;
  param.bEnableLongTermReference = false;
  param.bEnableSceneChangeDetect = false;

  param.sSpatialLayers[0].iVideoWidth = 320;
  param.sSpatialLayers[0].iVideoHeight = 180;
  param.sSpatialLayers[0].fFrameRate = 30.0f;
  param.sSpatialLayers[0].iSpatialBitrate = 200000;
  param.sSpatialLayers[0].iMaxSpatialBitrate = 400000;
  param.sSpatialLayers[1].iVideoWidth = 640;
  param.sSpatialLayers[1].iVideoHeight = 360;
  param.sSpatialLayers[1].fFrameRate = 30.0f;
  param.sSpatialLayers[1].iSpatialBitrate = 800000;
  param.sSpatialLayers[1].iMaxSpatialBitrate = 1600000;

  int rv = enc->InitializeExt(&param);
  printf("=== %s: InitializeExt rv=%d bSimulcastAVC=%d forceLayer=%d\n",
         name, rv, (int)param.bSimulcastAVC, forceLayer);
  if (rv != cmResultSuccess) { WelsDestroySVCEncoder(enc); return; }
  int trace = WELS_LOG_ERROR;
  enc->SetOption(ENCODER_OPTION_TRACE_LEVEL, &trace);

  const int W = 640, H = 360;
  std::vector<unsigned char> yuv((size_t)W * H * 3 / 2);
  SSourcePicture pic;
  memset(&pic, 0, sizeof(pic));
  pic.iPicWidth = W;
  pic.iPicHeight = H;
  pic.iColorFormat = videoFormatI420;
  pic.iStride[0] = W;
  pic.iStride[1] = pic.iStride[2] = W / 2;
  pic.pData[0] = yuv.data();
  pic.pData[1] = yuv.data() + (size_t)W * H;
  pic.pData[2] = yuv.data() + (size_t)W * H * 5 / 4;

  for (int f = 0; f < 8; ++f) {
    for (int y = 0; y < H; ++y)
      for (int x = 0; x < W; ++x)
        yuv[y * W + x] = (unsigned char)((x / 4 + y / 8 + f * 7) & 0xff);
    memset(yuv.data() + (size_t)W * H, 128, (size_t)W * H / 2);

    SFrameBSInfo info;
    memset(&info, 0, sizeof(info));
    if (f == 4) {
      int fr = enc->ForceIntraFrame(true, forceLayer);
      printf("  -- ForceIntraFrame(true,%d) returned %d before frame %d\n", forceLayer, fr, f);
    }
    rv = enc->EncodeFrame(&pic, &info);
    printf(" frame %d: rv=%d top=%s layerNum=%d totalBytes=%d\n",
           f, rv, FtName((int)info.eFrameType), info.iLayerNum, info.iFrameSizeInBytes);
    if (f == 0 || f == 4 || f == 5) {
      for (int i = 0; i < info.iLayerNum; ++i) {
        const SLayerBSInfo& L = info.sLayerInfo[i];
        int bytes = 0;
        for (int j = 0; j < L.iNalCount; ++j) bytes += L.pNalLengthInByte[j];
        printf("   L[%2d] did=%d tid=%d layerType=%d frame=%-9s nals=%d bytes=%d\n",
               i, (int)L.uiSpatialId, (int)L.uiTemporalId, (int)L.uiLayerType,
               FtName((int)L.eFrameType), L.iNalCount, bytes);
      }
    }
  }
  enc->Uninitialize();
  WelsDestroySVCEncoder(enc);
}

int main() {
  RunCase("SVC-interlayer Force(did=1)", false, 1);
  RunCase("SimulcastAVC Force(did=1)", true, 1);
  RunCase("SimulcastAVC Force(did=-1)", true, -1);
  return 0;
}
