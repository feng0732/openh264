/*!
 * \file EncUT_ParameterSetLifecycle.cpp
 *
 * White-box unit tests for parameter-set numbering / identity management that
 * backs the public EParameterSetStrategy contract exercised end-to-end in
 * test/api/ParamSetManagementTest.cpp.
 *
 * Coverage:
 *  - FindExistingSps() keeps a stable identity for a previously used encoding
 *    configuration: config A -> slot 0, config B -> slot 1, A again -> slot 0
 *    (no identity confusion when returning to an old resolution), while a
 *    changed configuration is reported as not found so the strategy allocates
 *    a fresh parameter set.
 *  - The INCREASING_ID bitstream numbering state (id delta + next id in the
 *    bitstream) is carried across encoder-session reset via
 *    OutputCurrentStructure()/LoadPreviousStructure(); each new session
 *    segment that restarts encoder-local ids at 0 still emits strictly
 *    increasing public bitstream ids (0,1,2,3,...).
 *  - The public strategy factory creates a working strategy for every
 *    documented EParameterSetStrategy value and CONSTANT_ID never applies an
 *    id offset.
 */

#include <stdlib.h>
#include <gtest/gtest.h>

#include "au_set.h"
#include "param_svc.h"
#include "parameter_sets.h"
#include "wels_const.h"
#include "wels_common_basis.h"
#include "paraset_strategy.h"

using namespace WelsEnc;

namespace {

// Build a transcoded coding parameter set for one deterministic resolution.
void BuildCodingParam (SWelsSvcCodingParam* pParam, int width, int height) {
  SEncParamBase base;
  memset (&base, 0, sizeof (base));
  base.iUsageType = CAMERA_VIDEO_REAL_TIME;
  base.iPicWidth = width;
  base.iPicHeight = height;
  base.iTargetBitrate = 1000000;
  base.iRCMode = RC_BITRATE_MODE;
  base.fMaxFrameRate = 30.0f;
  ASSERT_EQ (pParam->ParamBaseTranscode (base), 0);
}

}  // namespace

class ParameterSetLifecycleTest : public ::testing::Test {
 public:
  virtual void SetUp() {
    pMa = new CMemoryAlign (0);
    m_pSpsArray = (SWelsSPS*)pMa->WelsMalloc (MAX_SPS_COUNT * sizeof (SWelsSPS), "m_pSpsArray");
    m_pSubsetArray = (SSubsetSps*)pMa->WelsMalloc (MAX_SPS_COUNT * sizeof (SSubsetSps), "m_pSubsetArray");
    ASSERT_TRUE (m_pSpsArray != NULL);
    ASSERT_TRUE (m_pSubsetArray != NULL);
    memset (m_pSpsArray, 0, MAX_SPS_COUNT * sizeof (SWelsSPS));
    memset (m_pSubsetArray, 0, MAX_SPS_COUNT * sizeof (SSubsetSps));
  }

  virtual void TearDown() {
    pMa->WelsFree (m_pSpsArray, "m_pSpsArray");
    pMa->WelsFree (m_pSubsetArray, "m_pSubsetArray");
    delete pMa;
  }

  // Initialize the SPS slot at sps_id from the layer-0 configuration.
  void InitSpsSlot (const SWelsSvcCodingParam& param, int sps_id) {
    SWelsSPS* slot = &m_pSpsArray[sps_id];
    SSpatialLayerConfig* pDlayerParam = const_cast<SSpatialLayerConfig*> (&param.sSpatialLayers[0]);
    int iRet = WelsInitSps (slot, pDlayerParam,
                            const_cast<SSpatialLayerInternal*> (&param.sDependencyLayers[0]),
                            param.uiIntraPeriod, param.iMaxNumRefFrame, sps_id,
                            param.bEnableFrameCroppingFlag, param.iRCMode != RC_OFF_MODE,
                            /*iDlayerCount=*/0, /*bSVCBaselayer=*/false);
    ASSERT_EQ (iRet, 0);
  }

  CMemoryAlign* pMa;
  SWelsSPS* m_pSpsArray;
  SSubsetSps* m_pSubsetArray;
};

// Returning to a previously encoded configuration must resolve to the SAME
// cached SPS identity; a new configuration must not alias an existing slot.
TEST_F (ParameterSetLifecycleTest, FindExistingSps_StableIdentityForReturnedConfig) {
  const int kDlayerIndex = 0;
  const int kDlayerCount = 0;
  const bool kUseSubsetSps = false;

  SWelsSvcCodingParam param_low;
  SWelsSvcCodingParam param_high;
  SWelsSvcCodingParam param_low_again;
  BuildCodingParam (&param_low, 320, 240);
  BuildCodingParam (&param_high, 640, 480);
  BuildCodingParam (&param_low_again, 320, 240);

  // First configuration occupies encoder SPS slot 0.
  InitSpsSlot (param_low, /*sps_id=*/0);
  EXPECT_EQ (FindExistingSps (&param_low, kUseSubsetSps, kDlayerIndex, kDlayerCount,
                              /*iSpsNumInUse=*/1, m_pSpsArray, m_pSubsetArray, false),
             0);

  // A different resolution occupies slot 1.
  InitSpsSlot (param_high, /*sps_id=*/1);
  const int kSpsInUse = 2;
  EXPECT_EQ (FindExistingSps (&param_high, kUseSubsetSps, kDlayerIndex, kDlayerCount,
                              kSpsInUse, m_pSpsArray, m_pSubsetArray, false),
             1);
  // The old low-resolution config is still found at its original identity.
  EXPECT_EQ (FindExistingSps (&param_low, kUseSubsetSps, kDlayerIndex, kDlayerCount,
                              kSpsInUse, m_pSpsArray, m_pSubsetArray, false),
             0);

  // Re-encoding the returned low-resolution configuration (a freshly
  // transcoded parameter block, as a new encoder session would produce)
  // must map to slot 0 rather than allocate/confuse a new identity.
  EXPECT_EQ (FindExistingSps (&param_low_again, kUseSubsetSps, kDlayerIndex, kDlayerCount,
                              kSpsInUse, m_pSpsArray, m_pSubsetArray, false),
             0);

  // A configuration whose coding parameters differ (e.g. reference frame
  // count) must not match any cached SPS.
  SWelsSvcCodingParam param_changed = param_low_again;
  param_changed.iMaxNumRefFrame += 1;
  EXPECT_EQ (FindExistingSps (&param_changed, kUseSubsetSps, kDlayerIndex, kDlayerCount,
                              kSpsInUse, m_pSpsArray, m_pSubsetArray, false),
             INVALID_ID);

  // A resolution that was never encoded is also a new identity.
  SWelsSvcCodingParam param_other;
  BuildCodingParam (&param_other, 176, 144);
  EXPECT_EQ (FindExistingSps (&param_other, kUseSubsetSps, kDlayerIndex, kDlayerCount,
                              kSpsInUse, m_pSpsArray, m_pSubsetArray, false),
             INVALID_ID);
}

// The increasing-id policy numbers public bitstream ids monotonically across
// encoder-session resets, even though each fresh session restarts its
// encoder-local parameter-set ids at 0.  The numbering structure is handed
// over with OutputCurrentStructure/LoadPreviousStructure (the same hand-off
// WelsEncoderParamAdjust performs on a resolution switch).
TEST (ParameterSetLifecycleNumberingTest, IncreasingIds_CarryAcrossSessionReset) {
  SParaSetOffsetVariable saved_structure[PARA_SET_TYPE];
  int32_t pps_id_list[MAX_DQ_LAYER_NUM * MAX_PPS_COUNT];
  memset (saved_structure, 0, sizeof (saved_structure));
  memset (pps_id_list, 0, sizeof (pps_id_list));

  const int kSessionCount = 4;  // e.g. LOW -> HIGH -> LOW -> HIGH
  for (int session = 0; session < kSessionCount; ++session) {
    IWelsParametersetStrategy* strategy =
        IWelsParametersetStrategy::CreateParametersetStrategy (INCREASING_ID,
                                                                  /*bSimulcastAVC=*/false,
                                                                  /*kiSpatialLayerNum=*/1);
    ASSERT_TRUE (strategy != NULL);

    if (session > 0) {
      strategy->LoadPreviousStructure (saved_structure, pps_id_list);
    }

    // One SPS and one PPS are written by this session segment; encoder-local
    // ids restart at 0 after the context re-initialization.
    strategy->Update (/*kuiId=*/0, PARA_SET_TYPE_AVCSPS);
    strategy->Update (/*kuiId=*/0, PARA_SET_TYPE_PPS);

    const int32_t bs_sps_id = 0 + strategy->GetSpsIdOffset (/*iPpsId=*/0, /*iSpsId=*/0);
    const int32_t bs_pps_id = 0 + strategy->GetPpsIdOffset (/*iPpsId=*/0);
    EXPECT_EQ (bs_sps_id, session)
        << "INCREASING_ID public SPS id must continue across session reset at segment "
        << session;
    EXPECT_EQ (bs_pps_id, session)
        << "INCREASING_ID public PPS id must continue across session reset at segment "
        << session;

    // Snapshot the numbering state for the next (reinitialized) session.
    strategy->OutputCurrentStructure (saved_structure, pps_id_list,
                                     /*pCtx=*/NULL,
                                     /*pExistingParasetList=*/NULL);
    delete strategy;
  }
}

// CONSTANT_ID is the identity policy: every segment maps encoder id 0 to
// public bitstream id 0 regardless of how many switches happen.
TEST (ParameterSetLifecycleNumberingTest, ConstantIds_AlwaysZero) {
  IWelsParametersetStrategy* strategy =
      IWelsParametersetStrategy::CreateParametersetStrategy (CONSTANT_ID, false, 1);
  ASSERT_TRUE (strategy != NULL);

  for (int round = 0; round < 4; ++round) {
    strategy->Update (0, PARA_SET_TYPE_AVCSPS);
    strategy->Update (0, PARA_SET_TYPE_SUBSETSPS);
    strategy->Update (0, PARA_SET_TYPE_PPS);
    EXPECT_EQ (strategy->GetSpsIdOffset (0, 0), 0);
    EXPECT_EQ (strategy->GetPpsIdOffset (0), 0);
  }
  EXPECT_GT (strategy->GetAllNeededParasetNum(), 0u);
  EXPECT_EQ (strategy->GetNeededSpsNum(), 1u);
  delete strategy;
}

// Every value of the public EParameterSetStrategy enum creates a usable
// strategy object with a non-empty parameter-set budget.
TEST (ParameterSetLifecycleNumberingTest, Factory_CreatesStrategyForEveryPublicPolicy) {
  const EParameterSetStrategy policies[] = {
    CONSTANT_ID, INCREASING_ID, SPS_LISTING,
    SPS_LISTING_AND_PPS_INCREASING, SPS_PPS_LISTING
  };
  for (size_t i = 0; i < sizeof (policies) / sizeof (policies[0]); ++i) {
    IWelsParametersetStrategy* strategy =
        IWelsParametersetStrategy::CreateParametersetStrategy (policies[i], false, 1);
    ASSERT_TRUE (strategy != NULL) << "factory returned NULL for policy " << static_cast<int> (policies[i]);
    EXPECT_GT (strategy->GetAllNeededParasetNum(), 0u);
    EXPECT_TRUE (strategy->GetSpsIdOffsetList (PARA_SET_TYPE_AVCSPS) != NULL);
    delete strategy;
  }
}
