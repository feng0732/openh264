// Scratch verification #2: ENCODER_LTR_RECOVERY_REQUEST layer scoping.
#include "codec_api.h"
#include "codec_app_def.h"
#include <cstdio>
#include <cstring>
#include <cstdint>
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

static void DumpFrame(const char* tag, int f, const SFrameBSInfo& info, int rv) {
  printf(" %s f=%d rv=%d top=%s layerNum=%d bytes=%d\n",
         tag, f, rv, FtName((int)info.eFrameType), info.iLayerNum, info.iFrameSizeInBytes);
  for (int i = 0; i < info.iLayerNum; ++i) {
    const SLayerBSInfo& L = info.sLayerInfo[i];
    int bytes = 0;
    for (int j = 0; j < L.iNalCount; ++j) bytes += L.pNalLengthInByte[j];
    printf("    L[%2d] did=%d layerType=%d frame=%-9s nals=%d bytes=%d\n",
           i, (int)L.uiSpatialId, (int)L.uiLayerType, FtName((int)L.eFrameType), L.iNalCount, bytes);
  }
}

static void RunCase(const char* name, bool simulcast, int reqLayer, int lastCorrect) {
  ISVCEncoder* enc = nullptr;
  WelsCreateSVCEncoder(&enc);
  SEncParamExt param;
  enc->GetDefaultParams(&param);
  param.iUsageType = CAMERA_VIDEO_REAL_TIME;
  param.iPicWidth = 640; param.iPicHeight = 360;
  param.fMaxFrameRate = 30.0f;
  param.iRCMode = RC_OFF_MODE;
  param.iSpatialLayerNum = 2;
  param.bSimulcastAVC = simulcast ? true : false;
  param.uiIntraPeriod = 0;
  param.iTemporalLayerNum = 1;
  param.iMultipleThreadIdc = 1;
  param.bEnableSceneChangeDetect = false;
  param.sSpatialLayers[0].iVideoWidth = 320; param.sSpatialLayers[0].iVideoHeight = 180;
  param.sSpatialLayers[0].fFrameRate = 30.0f; param.sSpatialLayers[0].iSpatialBitrate = 200000;
  param.sSpatialLayers[1].iVideoWidth = 640; param.sSpatialLayers[1].iVideoHeight = 360;
  param.sSpatialLayers[1].fFrameRate = 30.0f; param.sSpatialLayers[1].iSpatialBitrate = 800000;
  int rv = enc->InitializeExt(&param);
  printf("=== %s init=%d simulcast=%d reqLayer=%d lastCorrect=%d\n",
         name, rv, (int)param.bSimulcastAVC, reqLayer, lastCorrect);

  SLTRConfig ltrCfg;
  ltrCfg.bEnableLongTermReference = true;
  ltrCfg.iLTRRefNum = 1;
  enc->SetOption(ENCODER_OPTION_LTR, &ltrCfg);
  uint32_t markPeriod = 30;
  enc->SetOption(ENCODER_LTR_MARKING_PERIOD, &markPeriod);
  int trace = WELS_LOG_WARNING;
  enc->SetOption(ENCODER_OPTION_TRACE_LEVEL, &trace);

  const int W = 640, H = 360;
  std::vector<unsigned char> yuv((size_t)W * H * 3 / 2);
  SSourcePicture pic; memset(&pic, 0, sizeof(pic));
  pic.iPicWidth = W; pic.iPicHeight = H; pic.iColorFormat = videoFormatI420;
  pic.iStride[0] = W; pic.iStride[1] = pic.iStride[2] = W / 2;
  pic.pData[0] = yuv.data();
  pic.pData[1] = yuv.data() + (size_t)W * H;
  pic.pData[2] = yuv.data() + (size_t)W * H * 5 / 4;

  SLTRRecoverRequest req;
  memset(&req, 0, sizeof(req));
  req.uiFeedbackType = LTR_RECOVERY_REQUEST;
  req.iLayerId = reqLayer;
  req.uiIDRPicId = 1;          // after first IDR AU, per-layer uiIdrPicId == 1
  req.iLastCorrectFrameNum = lastCorrect; // -1 => IDR fallback sub-path
  req.iCurrentFrameNum = 2;

  for (int f = 0; f < 7; ++f) {
    for (int y = 0; y < H; ++y)
      for (int x = 0; x < W; ++x)
        yuv[y * W + x] = (unsigned char)((x / 4 + y / 8 + f * 7) & 0xff);
    memset(yuv.data() + (size_t)W * H, 128, (size_t)W * H / 2);
    SFrameBSInfo info; memset(&info, 0, sizeof(info));
    if (f == 4) {
      int orv = enc->SetOption(ENCODER_LTR_RECOVERY_REQUEST, &req);
      printf("  -- SetOption(LTR_RECOVERY_REQUEST) rv=%d at frame %d\n", orv, f);
    }
    rv = enc->EncodeFrame(&pic, &info);
    if (f == 0 || f >= 3) DumpFrame("LTR", f, info, rv);
  }
  enc->Uninitialize();
  WelsDestroySVCEncoder(enc);
}

int main() {
  RunCase("Simulcast LTR-req did=1 lastCorrect=-1 (IDR fallback)", true, 1, -1);
  RunCase("SVC       LTR-req did=1 lastCorrect=-1 (IDR fallback)", false, 1, -1);
  RunCase("Simulcast LTR-req did=1 valid frame nums (ref-subst)", true, 1, 0);
  RunCase("SVC       LTR-req did=1 valid frame nums (ref-subst)", false, 1, 0);
  return 0;
}
