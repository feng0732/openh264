#include <gtest/gtest.h>
#include <math.h>
#include <string.h>
#include "cpu.h"
#include "cpu_core.h"
#include "IWelsVP.h"
#include "ScrollDetection.h"
#include "ScrollDetectionFuncs.h"
#include "utils/DataGenerator.h"

using namespace WelsVP;

#define ASSERT_MEMORY_FAIL2X(A, B)     \
  if (NULL == B) {                     \
  delete []A;\
  ASSERT_TRUE(0);                    \
  }

TEST (ScrollDetectionTest, TestScroll) {
  unsigned char* pSrc, *pRef;
  int iWidthSets[4] = {640, 1024, 1280, 1980};
  int iHeightSets[4] = {360, 768, 720, 1080};
  int iStride = 0;

  for (int i = 0; i < 4; i++) {
    int iWidth = iWidthSets[i];
    int iHeight = iHeightSets[i];
    iStride = iWidth + 16;
    pSrc = new unsigned char[iHeight * iStride];
    ASSERT_TRUE (NULL != pSrc);
    pRef = new unsigned char[iHeight * iStride];
    ASSERT_MEMORY_FAIL2X (pSrc, pRef)
    RandomPixelDataGenerator (pRef, iWidth, iHeight, iStride);

    int iMvRange = iHeight / 3;
    int iScrollMv = rand() % (iMvRange << 1) - iMvRange;
    unsigned char* pSrcTmp = pSrc;
    unsigned char* pRefTmp = pRef;

    for (int j = 0; j < iHeight; j++) {
      if ((j + iScrollMv) >= 0 && (j + iScrollMv) < iHeight)
        for (int i = 0; i < iWidth; i++) {
          memcpy (pSrcTmp , &pRefTmp[ (j + iScrollMv)*iStride], iWidth * sizeof (unsigned char));
        }
      else {
        for (int i = 0; i < iWidth; i++)
          pSrcTmp[i] = rand() % 256;
      }
      pSrcTmp += iStride;
    }


    SPixMap sSrcMap = { { 0 } };
    SPixMap sRefMap = { { 0 } };

    sSrcMap.pPixel[0] = pSrc;
    sRefMap.pPixel[0] = pRef;
    sSrcMap.iStride[0] = sRefMap.iStride[0] = iStride;
    sSrcMap.sRect.iRectWidth = sRefMap.sRect.iRectWidth = iWidth;
    sSrcMap.sRect.iRectHeight = sRefMap.sRect.iRectHeight = iHeight;

    SScrollDetectionParam sScrollDetectionResult;
    WelsMemset (&sScrollDetectionResult, 0, sizeof (sScrollDetectionResult));
    int iCoreNum = 1;
    unsigned int uiCPUFlag = WelsCPUFeatureDetect (&iCoreNum);

    CScrollDetection* pTest = new CScrollDetection (uiCPUFlag);
    int iMethodIdx = METHOD_SCROLL_DETECTION;

    pTest->Set (iMethodIdx, (&sScrollDetectionResult));
    int ret = pTest->Process (iMethodIdx, &sSrcMap, &sRefMap);
    EXPECT_EQ (ret, 0);
    pTest->Get (iMethodIdx, (&sScrollDetectionResult));

    EXPECT_EQ (sScrollDetectionResult.bScrollDetectFlag, true);
    EXPECT_EQ (sScrollDetectionResult.iScrollMvY, iScrollMv);

    delete pTest;
    delete []pSrc;
    delete []pRef;
  }
}

TEST (ScrollDetectionTest, TestHorizontalScroll) {
  unsigned char* pSrc, *pRef;
  int iWidthSets[4] = {640, 1024, 1280, 1980};
  int iHeightSets[4] = {360, 768, 720, 1080};
  int iStride = 0;

  for (int i = 0; i < 4; i++) {
    int iWidth = iWidthSets[i];
    int iHeight = iHeightSets[i];
    iStride = iWidth + 16;
    pSrc = new unsigned char[iHeight * iStride];
    ASSERT_TRUE (NULL != pSrc);
    pRef = new unsigned char[iHeight * iStride];
    ASSERT_MEMORY_FAIL2X (pSrc, pRef)
    // deterministic pseudo-random pattern that is textured in both dimensions,
    // so every candidate test column/line qualifies without any short-period
    // repetition that could be mistaken for a scroll in the other direction
    for (int y = 0; y < iHeight; y++)
      for (int x = 0; x < iWidth; x++) {
        uint32_t uSeed = static_cast<uint32_t> (x * 73856093u ^ y * 19349663u ^ 0x9e3779b9u);
        uSeed ^= (uSeed << 13);
        uSeed ^= (uSeed >> 17);
        uSeed ^= (uSeed << 5);
        pRef[y * iStride + x] = static_cast<unsigned char> (uSeed & 0xFF);
      }

    int iMvRange = iWidth / 3;
    int iScrollMv = (iWidthSets[i] % (iMvRange << 1)) - iMvRange;
    if (iScrollMv == 0)
      iScrollMv = 37;

    // build a purely horizontally shifted picture:
    // src(x, y) == ref(x + iScrollMv, y) where the shifted location exists
    for (int j = 0; j < iHeight; j++) {
      unsigned char* pSrcRow = pSrc + j * iStride;
      unsigned char* pRefRow = pRef + j * iStride;
      for (int x = 0; x < iWidth; x++) {
        if ((x + iScrollMv) >= 0 && (x + iScrollMv) < iWidth)
          pSrcRow[x] = pRefRow[x + iScrollMv];
        else {
          uint32_t uSeed = static_cast<uint32_t> (x * 83492791u ^ j * 2654435761u ^ 0x85ebca6bu);
          uSeed ^= (uSeed << 13);
          uSeed ^= (uSeed >> 17);
          uSeed ^= (uSeed << 5);
          pSrcRow[x] = static_cast<unsigned char> (uSeed & 0xFF);
        }
      }
    }

    SPixMap sSrcMap = { { 0 } };
    SPixMap sRefMap = { { 0 } };

    sSrcMap.pPixel[0] = pSrc;
    sRefMap.pPixel[0] = pRef;
    sSrcMap.iStride[0] = sRefMap.iStride[0] = iStride;
    sSrcMap.sRect.iRectWidth = sRefMap.sRect.iRectWidth = iWidth;
    sSrcMap.sRect.iRectHeight = sRefMap.sRect.iRectHeight = iHeight;

    SScrollDetectionParam sScrollDetectionResult;
    WelsMemset (&sScrollDetectionResult, 0, sizeof (sScrollDetectionResult));
    int iCoreNum = 1;
    unsigned int uiCPUFlag = WelsCPUFeatureDetect (&iCoreNum);

    CScrollDetection* pTest = new CScrollDetection (uiCPUFlag);
    int iMethodIdx = METHOD_SCROLL_DETECTION;

    pTest->Set (iMethodIdx, (&sScrollDetectionResult));
    int ret = pTest->Process (iMethodIdx, &sSrcMap, &sRefMap);
    EXPECT_EQ (ret, 0);
    pTest->Get (iMethodIdx, (&sScrollDetectionResult));

    EXPECT_EQ (sScrollDetectionResult.bScrollDetectFlag, true);
    EXPECT_EQ (sScrollDetectionResult.iScrollMvX, iScrollMv);
    EXPECT_EQ (sScrollDetectionResult.iScrollMvY, 0);

    delete pTest;
    delete []pSrc;
    delete []pRef;
  }
}

TEST (ScrollDetectionTest, TestStaticContentNoScroll) {
  // identical, textured frames have no real motion: both detectors may report a
  // zero-motion match, but the resulting motion vector must be (0, 0), which the
  // encoder treats as "no scrolling" in its motion search entry conditions.
  const int kiWidth = 640;
  const int kiHeight = 360;
  const int kiStride = kiWidth + 16;
  unsigned char* pSrc = new unsigned char[kiHeight * kiStride];
  unsigned char* pRef = new unsigned char[kiHeight * kiStride];
  ASSERT_TRUE (NULL != pSrc);
  ASSERT_TRUE (NULL != pRef);
  RandomPixelDataGenerator (pRef, kiWidth, kiHeight, kiStride);
  for (int j = 0; j < kiHeight; j++)
    memcpy (pSrc + j * kiStride, pRef + j * kiStride, kiWidth);

  SPixMap sSrcMap = { { 0 } };
  SPixMap sRefMap = { { 0 } };
  sSrcMap.pPixel[0] = pSrc;
  sRefMap.pPixel[0] = pRef;
  sSrcMap.iStride[0] = sRefMap.iStride[0] = kiStride;
  sSrcMap.sRect.iRectWidth = sRefMap.sRect.iRectWidth = kiWidth;
  sSrcMap.sRect.iRectHeight = sRefMap.sRect.iRectHeight = kiHeight;

  SScrollDetectionParam sScrollDetectionResult;
  WelsMemset (&sScrollDetectionResult, 0, sizeof (sScrollDetectionResult));
  int iCoreNum = 1;
  unsigned int uiCPUFlag = WelsCPUFeatureDetect (&iCoreNum);

  CScrollDetection* pTest = new CScrollDetection (uiCPUFlag);
  int iMethodIdx = METHOD_SCROLL_DETECTION;
  pTest->Set (iMethodIdx, (&sScrollDetectionResult));
  EXPECT_EQ (pTest->Process (iMethodIdx, &sSrcMap, &sRefMap), 0);
  pTest->Get (iMethodIdx, (&sScrollDetectionResult));

  // the key guarantee for static content: no non-zero motion is ever reported
  EXPECT_EQ (sScrollDetectionResult.iScrollMvX, 0);
  EXPECT_EQ (sScrollDetectionResult.iScrollMvY, 0);

  delete pTest;
  delete []pSrc;
  delete []pRef;
}

TEST (ScrollDetectionTest, TestUnrelatedContentNoScroll) {
  // two independently random frames must not produce a confident scroll vector
  const int kiWidth = 640;
  const int kiHeight = 360;
  const int kiStride = kiWidth + 16;
  unsigned char* pSrc = new unsigned char[kiHeight * kiStride];
  unsigned char* pRef = new unsigned char[kiHeight * kiStride];
  ASSERT_TRUE (NULL != pSrc);
  ASSERT_TRUE (NULL != pRef);
  RandomPixelDataGenerator (pRef, kiWidth, kiHeight, kiStride);
  RandomPixelDataGenerator (pSrc, kiWidth, kiHeight, kiStride);

  SPixMap sSrcMap = { { 0 } };
  SPixMap sRefMap = { { 0 } };
  sSrcMap.pPixel[0] = pSrc;
  sRefMap.pPixel[0] = pRef;
  sSrcMap.iStride[0] = sRefMap.iStride[0] = kiStride;
  sSrcMap.sRect.iRectWidth = sRefMap.sRect.iRectWidth = kiWidth;
  sSrcMap.sRect.iRectHeight = sRefMap.sRect.iRectHeight = kiHeight;

  SScrollDetectionParam sScrollDetectionResult;
  WelsMemset (&sScrollDetectionResult, 0, sizeof (sScrollDetectionResult));
  int iCoreNum = 1;
  unsigned int uiCPUFlag = WelsCPUFeatureDetect (&iCoreNum);

  CScrollDetection* pTest = new CScrollDetection (uiCPUFlag);
  int iMethodIdx = METHOD_SCROLL_DETECTION;
  pTest->Set (iMethodIdx, (&sScrollDetectionResult));
  EXPECT_EQ (pTest->Process (iMethodIdx, &sSrcMap, &sRefMap), 0);
  pTest->Get (iMethodIdx, (&sScrollDetectionResult));

  EXPECT_EQ (sScrollDetectionResult.bScrollDetectFlag, false);
  EXPECT_EQ (sScrollDetectionResult.iScrollMvX, 0);
  EXPECT_EQ (sScrollDetectionResult.iScrollMvY, 0);

  delete pTest;
  delete []pSrc;
  delete []pRef;
}
