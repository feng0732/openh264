# OpenH264 时间层间隙与中继删帧可解码性诊断报告

- 仓库：`/srv/fb2/feng0732/0303-openh264-10-972f7894`
- 版本：OpenH264 2.7.0（`codec/api/wels/codec_ver.h`），提交 `78783f1`（2026-11-20）
- 诊断日期：2026-12-01
- 结论性质：基于当前编码/解码源码逐路径分析 + 用本树构建的 `h264enc`/`h264dec`/`libopenh264.a` 做的实测验证 + 仓库自带 gtest 子集（23 项全部通过）
- 实验产物目录：`temporal-gap-lab/`（脚本、码流、CSV 逐 AU 结果、trace、YUV 对比均保留，可复现）

---

## 1. 结论摘要（先给答案）

1. **在 OpenH264 默认的 dyadic（二分）时间层结构下，只有"时间层前缀"子集 `{T0}`、`{T0,T1}`、`{T0,T1,T2}`、`{T0,T1,T2,T3}`（TL=4）能构成可持续解码的码流。** 实测 96 帧 320×240 序列上，四种前缀分别保留 12/24/48/96 个 AU，用关闭错误掩盖（`EC=0`）的解码器逐 AU 驱动，**全部返回 `dsErrorFree(0)`、每帧正常输出**；与完整码流解码结果按源 AU 映射逐帧比对，**YUV420 全帧（含色度）逐字节一致**。TL=2 的 `{T0}`、TL=3 的 `{T0}` 与 `{T0,T1}` 同样验证为逐字节一致。

2. **"码流允许 frame_num 间隙"（SPS `gaps_in_frame_num_value_allowed_flag=1`）与"接收端实际参考状态完整"是两件事。** 前者只是让解码器跳过 `decoder_core.cpp:2724` 的**帧号连续性启发式检查**；后者由 slice 头 `ref_pic_list_reordering` 给出的 PicNum 目标能否在 DPB 中找到、以及 MMCO/长参考目标是否存在来决定（`manage_dec_ref.cpp:431` 的 `WelsReorderRefList`）。TL=4 的 T0-only 前缀中保留帧的 frame_num 为 `0,4,8,12,…`（步长 4），但每个 P 帧重排序目标都精确指向保留的上一个 T0，因此解码完全正常。

3. **帧号间隙报警既不能证明参考丢失，也不能反过来证明删帧安全。** 两个对照实验直接证明：
   - 把完全可解码的 `keep_t0` 前缀流的 SPS `gaps_in_frame_num_value_allowed_flag` 从 1 改成 0（仅翻 1 bit），同一批帧在 `EC=0` 下立刻在第 2 个 AU 报 `referencing pictures lost due frame gaps exist, prev_frame_num: 0, curr_frame_num: 4` 并锁存"等待 IDR"，后续帧全部拒绝；`EC=1` 下每帧返回 `dsRefLost|dsDataErrorConcealed(34)` 并打印 11 次间隙警告，但输出 YUV 与干净解码**12/12 逐字节相同**（所有 MB 都正确解码，EC 无 MB 可修）。这是**不必要恢复请求**的典型来源。
   - 反之，真正删掉参考链上的帧（如删 AU4 这个 T1）时，`gaps` 标志仍为 1、**没有任何帧号间隙警告**，但 `WelsReorderRefList` 找不到目标 PicNum，精确地让依赖闭包内的 3 个帧失败（AU5/AU6/AU7），`EC=0` 只输出 92 帧。这才是**真正的参考丢失**。

4. **可判定的中继保留策略**：按编码器给出的 `uiTemporalId`（或内建时间层表）给每个 AU 打标签，转发 `TID ≤ k` 的前缀并始终保留 SPS/PPS/IDR；判据是**参考依赖闭包**（编码侧 `pRef->uiTemporalId <= kuiTid` 的资格规则 + 实际重排序/MMCO 目标），而不是 frame_num 是否连续或码流是否允许间隙。严格按前缀裁剪时，OpenH264 自身产生的 TL 码流在 OpenH264 解码器上**不会产生任何错误码或恢复请求**（实测返回 0）。

5. **长期参考（LTR）参与后，前缀策略的适用范围收窄但不失效**：相机视频模式下 OpenH264 只把 **T0 帧**标记为 LTR（`ref_list_mgr_svc.cpp:498` 的 `uiTemporalId == 0` 门槛），因此 `{T0}` 前缀天然包含全部相机 LTR 帧——实测 TL4+LTR 的 T0 前缀（含被 MMCO 标记为 long-term idx=1 的 AU80）12/12 帧 `ret=0` 且与完整 LTR 码流逐帧一致。但若在 T0 层内再做选择性删除（实测删掉 LTR 标记帧 AU80），其后继 AU88 的重排序目标 PicNum=40 缺失，立即 `dsRefLost` 失败。屏幕内容模式的 SceneLTR 可以落在更高时间层，TID 前缀不覆盖，需要按 LTR/MMCO 状态保留或在中继裁剪时关闭 LTR。

---

## 2. 分析与验证方法

### 2.1 代码路径

- 编码侧时间层分配与参考管理：
  - `codec/encoder/core/src/encoder_data_tables.cpp:322-339`：`g_kuiTemporalIdListTable`
  - `codec/encoder/core/inc/param_svc.h:365-374, 498-536`：GOP 尺寸与 `DetermineTemporalSettings()`
  - `codec/encoder/core/src/encoder_ext.cpp:3420-3422, 3618-3629`：每帧 TID 取值与 NAL `nal_ref_idc` 映射
  - `codec/encoder/core/src/encoder.cpp:234-268, 281-328`：`UpdateFrameNum()`/`InitFrameCoding()`
  - `codec/encoder/core/src/ref_list_mgr_svc.cpp:594-646`：`WelsBuildRefList()` 的 TID 资格过滤
  - `codec/encoder/core/src/ref_list_mgr_svc.cpp:353-431`：`WelsUpdateRefList()` 与 T0 列表剪枝
  - `codec/encoder/core/src/ref_list_mgr_svc.cpp:466-562`：MMCO/LTR 标记语法与 `FilterLTRRecoveryRequest()`
  - `codec/encoder/core/src/au_set.cpp:492-544`：SPS 中 `log2_max_frame_num=15` 与 `gaps_in_frame_num_value_allowed_flag` 的取值条件
  - `codec/encoder/core/src/au_set.cpp:88-133`：自动参考帧数（决定 SPS `max_num_ref_frames`）
- 解码侧间隙/参考判定：
  - `codec/decoder/core/src/decoder_core.cpp:1058`：解析 slice 头 `frame_num`
  - `codec/decoder/core/src/decoder_core.cpp:2724-2753`：frame_num 间隙启发式检查
  - `codec/decoder/core/src/decoder_core.cpp:1465-1511`：`UpdateAccessUnit()` 的 `bReferenceLostAtT0Flag` 等待 IDR 锁存
  - `codec/decoder/core/src/manage_dec_ref.cpp:405-429, 431-524`：`WelsInitRefList()`/`WelsReorderRefList()` 的 PicNum 精确查找
  - `codec/decoder/core/src/decoder_core.cpp:296-308, 3017+`：`HandleReferenceLost*` 与 `CheckRefPicturesComplete()`
  - `codec/decoder/core/src/error_concealment.cpp:493-525`：EC 仅修补 `pMbCorrectlyDecodedFlag=false` 的 MB
  - `codec/api/wels/codec_app_def.h:81-90`：错误掩码（`dsRefLost=0x02`、`dsNoParamSets=0x10`、`dsDataErrorConcealed=0x20`）
  - `test/api/encode_decode_api_test.cpp:203-257`：仓库自带的恢复请求仲裁 `IsKeyFrameLost()`/`LTRRecoveryRequest()`

### 2.2 实测方法

- 用 Python（`-I` 隔离模式，纯标准库）生成 96 帧 320×240 I420 运动序列（静态纹理背景 + 平移亮块 + 移动色带），保证帧间有真实预测残差。
- 用本树构建的 `h264enc`（2026-12-01 16:06 构建，晚于源码时间戳）以确定性配置编码：`RCMode=-1`（RC 关，固定 QP=26）、`EnableFrameSkip=0`、场景检测/背景/自适应量化关、单线程、CAVLC、`SpsPpsIDStrategy=0`、`IntraPeriod=0`（仅首帧 IDR）、单层。分别编码 TL=1/2/3/4 与 TL=4+LTR。
- 自写 Annex-B 分析器 `temporal-gap-lab/bsanalyze.py`：解析 NAL 头、SPS（`log2_max_frame_num`、`max_num_ref_frames`、`gaps` 标志）、slice 头 `frame_num`、`ref_pic_list_reordering` 的 `abs_diff_pic_num_minus1`，反算每个 P 帧的**主参考帧 frame_num**；并解析 `dec_ref_pic_marking` 的 MMCO/LTR 操作。
- 自写过滤器 `temporal-gap-lab/filter_bs.py`：按 AU（帧）粒度按 TID 前缀 / 显式 AU 序号保留或删除，原样保留 SPS/PPS，输出过滤码流与 `keep.json`（输出帧序→源 AU 序号映射）。
- 自写逐 AU 解码驱动 `temporal-gap-lab/decharness.cpp`，链接本树 `libopenh264.a`，每 AU 一次 `DecodeFrameNoDelay`（线程数 0 的同步路径，与 `h264dec` 文件路径一致，`eVideoBsType=VIDEO_BITSTREAM_DEFAULT`），逐 AU 记录返回掩码、`iBufferStatus`、`DECODER_OPTION_FRAME_NUM` 反馈、输出帧数；并用仓库 `h264dec -ec 0/1 -trace 31` 交叉验证。
- 像素核验：`psnr_compare.py` 将过滤流输出帧按 `keep.json` 映射到完整码流解码 YUV，做 Y 平面 PSNR 与全 YUV420 逐字节比对。
- 运行仓库 `codec_unittest` 中 23 个相关用例（TID 反馈、时间层动态切换、LTR 选项/引擎、MMCO5），**全部 PASSED**。

---

## 3. OpenH264 时间层的真实依赖结构（编码侧事实）

### 3.1 TID 分配表与 GOP

`g_kuiTemporalIdListTable[MAX_TEMPORAL_LEVEL][MAX_GOP_SIZE+1]`（`encoder_data_tables.cpp:322-339`）：

| `iTemporalLayerNum` | `uiGopSize=1<<(TL-1)` | 编码序号 `idx mod GOP` 的 TID 序列（表中含下一 GOP 边界的尾项） |
|---|---|---|
| 1 | 1 | `0`（全 T0） |
| 2 | 2 | `0, 1, 0` |
| 3 | 4 | `0, 2, 1, 2, 0` |
| 4 | 8 | `0, 3, 2, 3, 1, 3, 2, 3, 0` |

每输入一帧 `iCodingIndex++`（`encoder_ext.cpp:4103-4108`），TID 取 `uiCodingIdx2TemporalId[iCodingIndex & (uiGopSize-1)]`（`encoder_ext.cpp:3420`、`wels_preprocess.cpp:428`）。编码顺序即显示顺序（OpenH264 该路径不产生 B 帧重排序）。

### 3.2 TID 到 NAL 参考属性（`nal_ref_idc`）的映射

`encoder_ext.cpp:3618-3629`（`iDecompositionStages = TL-1`）：

```cpp
if (iCurTid == 0 || pCtx->eSliceType == I_SLICE)
  eNalRefIdc = NRI_PRI_HIGHEST;          // 3, 参考
else if (iCurTid == iDecompositionStages)
  eNalRefIdc = NRI_PRI_LOWEST;           // 0, 非参考
else if (1 + iCurTid == iDecompositionStages)
  eNalRefIdc = NRI_PRI_LOW;              // 1, 参考
else if (2 + iCurTid == iDecompositionStages)
  eNalRefIdc = NRI_PRI_HIGH;             // 2, 参考
else
  eNalRefIdc = NRI_PRI_HIGHEST;
```

对 TL=4（stages=3），一个 GOP 内 8 帧的实测属性与源码完全吻合：

| GOP 内位置 | TID | `nal_ref_idc` | 是否进入解码 DPB 参考 | 实测 `frame_num`（第 g 个 GOP） | 主参考（由重排序语法反算） |
|---|---|---|---|---|---|
| `8g+0` | T0（首帧为 IDR） | 3 | 是 | `4g`（IDR=0） | `8(g-1)` 的 T0；g=0 为 IDR 根 |
| `8g+1` | T3（最高层） | **0（非参考）** | 否 | `4g+1` | `8g+0`（仅自身解码用） |
| `8g+2` | T2 | 1 | 是 | `4g+1` | `8g+0` 的 T0 |
| `8g+3` | T3 | 0 | 否 | `4g+2` | `8g+2`（仅自身） |
| `8g+4` | T1 | 2 | 是 | `4g+2` | `8g+0` 的 T0 |
| `8g+5` | T3 | 0 | 否 | `4g+3` | `8g+4`（仅自身） |
| `8g+6` | T2 | 1 | 是 | `4g+3` | `8g+4` 的 T1 |
| `8g+7` | T3 | 0 | 否 | `4g+4` | `8g+6`（仅自身） |

96 帧（12 个完整 GOP）的 TID 计数：**T0=12、T1=12、T2=24、T3=48**。

两个关键机制：

- **最高时间层 T3 在 TL=4 下被编码为 `nal_ref_idc=0` 的非参考帧**（每个 GOP 4 个，占一半帧）。删除全部 T3（即保留前缀 `{T0,T1,T2}`）不破坏任何参考链，且保留帧的参考 `frame_num` 序列恰好连续。
- **`frame_num` 按"参考帧计数"递增，且非参考帧与紧随其后的参考帧共享同一个 `frame_num`**：`UpdateFrameNum()`（`encoder.cpp:234-250`）仅当上一帧 `eLastNalPriority != NRI_PRI_LOWEST`（即上一帧是参考）时才 `iFrameNum++`；IDR 显式置 0（`encoder.cpp:298`）。于是完整流中解码端按"参考 AU"维护的 `iPrevFrameNum`（`decoder_core.cpp:2921-2923` 只在 `uiNalRefIdc>0` 时更新）呈 `0,1,2,3,…` 连续，间隙启发式不会误报。

### 3.3 参考依赖的资格规则与单参考事实

`WelsBuildRefList()` 遍历短参考表时的硬过滤（`ref_list_mgr_svc.cpp:625`）：

```cpp
if (pRef != NULL && pRef->bUsedAsRef && pRef->iFramePoc >= 0
    && pRef->uiTemporalId <= kuiTid) {   // 只能引用同层或更低时间层
  ...
  pCtx->pRefList0[pCtx->iNumRef0++] = pRef;
}
```

而编码运动估计实际只使用重排序后的第 0 个参考（`encoder_ext.cpp:2810-2820`：`pCtx->pRefPic = pCtx->pRefList0[0]; uiRefIdx = 0`；每个 slice 的 `uiRefIndex=0`）。每个 P 帧 slice 头都写 `reordering_of_pic_nums_idc=0` + `abs_diff_pic_num_minus1 = curFn - ref0Fn - 1`（`ref_list_mgr_svc.cpp:710-725`、`svc_encode_slice.cpp:215-236`），因此**码流里可以直接反查出每条真实依赖边**（上表最后一列，已由 `bsanalyze.py` 对 `full_tl4.264` 全部 96 帧解析确认，`temporal-gap-lab/full_meta.json`）。

此外，每个 T0 P 帧编码后，`WelsUpdateRefList()` 会把短参考表剪枝到只剩最新 T0（`ref_list_mgr_svc.cpp:406-414`），形成 **T0 链**：`T0(8g) → T0(8g-8) → … → IDR`。这与上表反查边一致。

由此得到 TL=4 的参考 DAG（只列参考帧之间的边）：

```
IDR AU0 (T0, fn0)
  ├── T2 AU2  (fn1)            ──→ AU0
  ├── T1 AU4  (fn2)            ──→ AU0
  └── T0 AU8  (fn4)            ──→ AU0
         ├── T2 AU10 (fn5)     ──→ AU8
         ├── T1 AU12 (fn6)     ──→ AU8
         ├── T2 AU14 (fn7)     ──→ AU12   ← T2(+6) 依赖同 GOP 的 T1(+4)
         └── T0 AU16 (fn8)     ──→ AU8
                ... 每个 GOP 同构 ...
```

**依赖闭包天然就是 TID 前缀**：保留 `{T0..Tk}` 时，其中每个参考帧的所有祖先都在集合内；跨 GOP 的 T0 链只连到更早的 T0，也在集合内。

### 3.4 SPS 间隙标志与参考帧数的耦合

`WelsInitSps()`（`au_set.cpp:540-544`）：

```cpp
// bGapsInFrameNumValueAllowedFlag is false when only spatial layer number
// and temporal layer number is 1, and ltr is 0.
if ((kiDlayerCount == 1) && (pSps->iNumRefFrames == 1))
  pSps->bGapsInFrameNumValueAllowedFlag = false;
else
  pSps->bGapsInFrameNumValueAllowedFlag = true;
```

自动参考帧数 `WelsCheckNumRefSetting()`（`au_set.cpp:103-130`）对相机视频（LTR 关）取 `iNeededRefNum = max(1, uiGopSize>>1)`：TL=1→1、TL=2→1、TL=3→2、TL=4→4。实测各码流 SPS：

| 码流 | `max_num_ref_frames` | `gaps_in_frame_num_value_allowed_flag` | `log2_max_frame_num` |
|---|---|---|---|
| `tl1.264` | 1 | **0（不允许间隙）** | 15 |
| `tl2.264` | 1 | **0** | 15 |
| `tl3.264` | 2 | 1 | 15 |
| `full_tl4.264` | 4 | 1 | 15 |
| `tl4ltr.264` | 4（+LTR 调整） | 1 | 15 |

注意：OpenH264 把 `uiLog2MaxFrameNum` 硬编码为 15（`au_set.cpp:502`），96 帧实验远未到 32768 回绕，回绕逻辑不影响结论。

### 3.5 单层 AVC 时间层的 TID 不入码流

本实验全部是"单空间层 + 非 Simulcast + `bPrefixNalAddingCtrl=0`"，输出的是普通 AVC NAL（type 1/5/7/8），**NAL 头没有 SVC 时间扩展**。仓库测试 `GetOptionTid_AVC_NOPREFIX`（`test/api/decode_api_test.cpp:230-299`）明确断言：这种模式下 `DECODER_OPTION_TEMPORAL_ID` 反馈要么 -1 要么恒为 0；只有 `bPrefixNalAddingCtrl=true`（写 SVC prefix NAL）时解码器才反馈真实 `info.sLayerInfo[0].uiTemporalId`（同文件 301-356 行）。

**对中继的含义**：中继若用 OpenH264 编码 API 取流，应直接使用 `SFrameBSInfo.sLayerInfo[i].uiTemporalId`（在两条 slice 写出路径上由 `pLayerBsInfo->uiTemporalId = iCurTid` 填充，`encoder_ext.cpp:3700` 与 `encoder_ext.cpp:3854`）或按输入帧序号查 `g_kuiTemporalIdListTable` 自行打标；**不能靠解析裸 AVC NAL 头获得 TID**，也不能把 `nal_ref_idc` 直接等同于 TID（TL=4 中 T2 与 T1 都是参考但 NRI 不同，T3 是非参考）。

---

## 4. 解码侧的两套独立判定机制

### 4.1 机制 A：frame_num 连续性启发式（廉价、保守、可被 SPS 关闭）

`DecodeCurrentAccessUnit()` 在解析 slice 头后、建参考列表前（`decoder_core.cpp:2724-2753`）：

```cpp
if (!dq_cur->sLayerInfo.pSps->bGapsInFrameNumValueAllowedFlag) {
  int32_t iPrevFrameNum = pCtx->pLastDecPicInfo->iPrevFrameNum;
  ...
  if (!kbIdrFlag &&
      pSh->iFrameNum != iPrevFrameNum &&
      pSh->iFrameNum != ((iPrevFrameNum + 1) & (MaxFrameNum - 1))) {
    WelsLog(..., "referencing pictures lost due frame gaps exist, "
                 "prev_frame_num: %d, curr_frame_num: %d", ...);
    bAllRefComplete = false;
    pCtx->iErrorCode |= dsRefLost;
    if (pCtx->pParam->eEcActiveIdc == ERROR_CON_DISABLE) {
      pCtx->bReferenceLostAtT0Flag = true;
      return GENERATE_ERROR_NO(ERR_LEVEL_SLICE_HEADER, ERR_INFO_REFERENCE_PIC_LOST);
    }
  }
}
```

- 比较基准 `iPrevFrameNum` 只在**参考 AU 完整解码后**更新为其 `frame_num`（`decoder_core.cpp:2921-2923`；AU 结束路径 `3009-3010` 同理），MMCO5 时清零（`2924-2925`）。
- 该检查只认"相等或 +1"，**不看 slice 头实际引用哪个 PicNum、也不查 DPB**。它是 H.264 8.2.5.2 间隙处理在 OpenH264 中的保守实现。
- `gaps=1` 时整段跳过——TL≥3 的 OpenH264 码流（含本报告所有 TL=4 前缀）都走这条路径之外的精确判定。
- `EC=0` 下一旦触发，置 `bReferenceLostAtT0Flag`；随后 `UpdateAccessUnit()`（`decoder_core.cpp:1475-1508`）在每个不含 IDR 的后续 AU 上直接返回 `ERR_INFO_REFERENCE_PIC_LOST` 并统计 `uiIDRLostNum`（日志 "Key frame lost.....CAN NOT find IDR from current AU"），形成**等待 IDR 的锁存**，直到下一个 IDR 或解码器重置。

### 4.2 机制 B：参考列表重排序的 PicNum/LTR 精确查找（权威）

`InitRefPicList()`（`decoder_core.cpp:2465-2482`）先 `WelsInitRefList()` 把 DPB 中短期+长期参考填入 `pRefList[LIST_0]`（`manage_dec_ref.cpp:405-429`），再 `WelsReorderRefList()`（`manage_dec_ref.cpp:431-524`）按 slice 头重排序语法把主参考换到 refIdx 0：

```cpp
// idc==0: iPredFrameNum = curFrameNum - (abs_diff_pic_num_minus1 + 1)
iPredFrameNum &= iMaxPicNum - 1;
for (i = iMaxRefIdx - 1; i >= 0; i--) {
  if (ppRefList[i] != NULL && ppRefList[i]->iFrameNum == iPredFrameNum
      && !ppRefList[i]->bIsLongRef) { ... break; }
}
...
if (i < 0) {
  return ERR_INFO_REFERENCE_PIC_LOST;   // 目标 PicNum 不在 DPB
}
```

- 找不到重排序目标（被删帧恰好是真实参考）时，`DecodeCurrentAccessUnit()` 调 `HandleReferenceLost()`（`decoder_core.cpp:303-308`：对 TID 0/1 置 `bReferenceLostAtT0Flag`，并 `iErrorCode |= dsRefLost`）；`EC=0` 直接返回错误，`EC≠0` 继续走错误掩盖。
- 帧解码后还有 `CheckRefPicturesComplete()`（`decoder_core.cpp:3017` 起）按 MB 实际 `ref_idx` 检查所引用图像的 `bIsComplete`；参考图被 EC 成不完整时当前帧 `bIsComplete=false` 并置 `dsDataErrorConcealed`（`decoder_core.cpp:2837-2840`）。
- EC 本身只修补未正确解码的 MB：`NeedErrorCon()` 遍历 `pMbCorrectlyDecodedFlag`（`error_concealment.cpp:493-503`）；所有 MB 都正确时 `ImplementErrorCon()` 不会被调用。但 API 层在"有错误码且输出了帧且 EC 开启"时仍会保守地 OR 上 `dsDataErrorConcealed`（`welsDecoderExt.cpp:878-901`）——这就是"像素无损但返回码带掩盖位"的来源。

**因此，判断接收端能否继续解码的权威依据是机制 B 的参考状态（DPB 中目标 PicNum/长参考索引是否存在且完整），机制 A 只是一个可能误报的廉价预检。**

---

## 5. 实测证据矩阵

驱动方式：`decharness` 逐 AU 调用与 `h264dec` 相同的同步 `DecodeFrameNoDelay` 路径；`ret` 为 `DecodeFrame2` 返回的 `iErrorCode` 掩码。所有场景均用同一 96 帧序列与同一套编码器配置，仅过滤策略不同。

### 5.1 时间层前缀：全部可持续、像素一致

| 场景（源码流） | 保留 AU | EC 模式 | 逐 AU 返回 | 输出帧数 | 与完整解码比对 |
|---|---|---|---|---|---|
| TL=4 `prefix T0`（`scen/keep_t0.264`） | 12（AU 0,8,…,88） | 0 | 12/12 `ret=0`，`bufStatus=1` | 12 | **12/12 全 YUV 逐字节相同**；反馈 frame_num `0,4,8,…,44` |
| TL=4 `prefix T01` | 24 | 0 | 24/24 `ret=0` | 24 | **24/24 逐字节相同** |
| TL=4 `prefix T012`（删全部 T3 非参考） | 48 | 0/1 | 48/48 `ret=0` | 48 | **48/48 逐字节相同** |
| TL=4 `keep_all`（对照） | 96 | 0 | 96/96 `ret=0` | 96 | — |
| TL=2 保留 T0（偶数序，删 48 个 T1 非参考） | 48 | 0 | 48/48 `ret=0`，间隙警告 0 | 48 | **48/48 逐字节相同** |
| TL=3 保留 T0（序 `mod4=0`，fn 步长 2，gaps=1） | 24 | 0 | 24/24 `ret=0` | 24 | **24/24 逐字节相同** |
| TL=3 保留 `{T0,T1}`（偶数序，删 T2 非参考） | 48 | 0 | 48/48 `ret=0` | 48 | **48/48 逐字节相同** |

前缀裁剪后的帧率档位（相对 96 输入帧/30fps）：TL=4 下 `{T0}`≈3.75fps（1/8）、`{T0,T1}`≈7.5fps（1/4）、`{T0,T1,T2}`≈15fps（1/2）、全层 30fps。TL=4 的 T3 占一半且全为非参考，**降到半帧（`{T0,T1,T2}`）对参考状态零影响**。

### 5.2 帧号间隙标志翻转：启发式误报 vs 真实参考完整

对 `keep_t0`（本已逐字节可解码）仅把 SPS 中 `gaps_in_frame_num_value_allowed_flag` 由 1 翻为 0（`mutate_gaps_flag.py`，SPS NAL 长度不变，解析器复核标志=false）：

| 变体 | EC=0 | EC=1 |
|---|---|---|
| `keep_t0_gaps0`（12 AU，fn `0,4,…,44`） | AU0 正常输出；AU1 触发 `prev=0,curr=4` 间隙警告并 `ret=2(dsRefLost)` 后立即返回；AU2–AU11 共 10 个 AU 被 IDR 等待锁存（`ret=18=0x12`），**仅输出 IDR 1 帧** | 12 帧全部输出；AU1–AU11 均 `ret=34(0x22=dsRefLost\|dsDataErrorConcealed)`，trace 中 11 条间隙警告；**输出 YUV 与未翻转的干净 `keep_t0` 解码结果 12/12 逐字节相同** |
| `keep_t01_gaps0`（24 AU，fn `0,2,4,…`） | 仅 IDR 1 帧，AU1 报 `prev=0,curr=2` | 24 帧全输出，23 帧 `ret=34`、23 条警告；**24/24 逐字节相同** |

这组对照说明：**间隙检查报警时，参考未必丢失**——码流的重排序目标全部可解析、MB 全部正确解码，EC 无事可做；`dsDataErrorConcealed` 只是 API 层在 EC 开启时的保守置位。若中继/业务仅凭该返回码或间隙计数就发 IDR/PLI，即为**不必要的恢复请求**。

### 5.3 定向删帧：真实参考丢失的传播簇与依赖图一致

用 `filter_bs.py` 从完整 TL4 流删除单个 AU（其余全保留），逐 AU 结果（`decharness`，`VIDEO_BITSTREAM_DEFAULT`，与 CLI 同驱动）：

| 删除帧 | 它在依赖图中的角色 | EC=0 失败 AU（输出帧数） | EC=1 表现 |
|---|---|---|---|
| AU2（T2@+2，fn1，→AU0；仅被非参考 AU3 引用） | 低层 T2，但唯一后继是 T3 非参考帧 | 仅过滤后 out-row2＝源 AU3 失败 `ret=2`；**输出 94 帧**（CSV 95 行中 1 行非零） | 95 帧全输出，仅 1 AU `ret=34` |
| AU4（T1@+4，fn2，→AU0；被 AU5(T3) 与 **AU6(T2@+6)** 引用） | T1，是 T2(+6) 的祖先 | 源 AU5、AU6、AU7 共 **3 个 AU `ret=2`**（正是闭包 `{AU5,AU6,AU7}`）；**输出 92 帧** | 95 帧全输出，3 AU 带掩码（`ret=34`×2、`ret=32`×1） |
| AU8（T0，第 2 个 T0，fn4，T0 链上 AU16 的祖先，且是 GOP1 全部帧的 T0 根） | **T0 链关键节点** | out-row8（源 AU9）起 **87 个 AU `ret=2`**，**仅输出前 8 帧（AU0–AU7）**，之后持续失败直到流末（无周期 IDR） | 95 帧全输出但 87 AU 带 `dsDataErrorConcealed`（`ret=32`×83、`ret=34`×4），后续画面靠拷贝掩盖 |
| TL1 流删 AU5（全 T0 连续 IPP 链，SPS gaps=0、max_ref=1） | 链上一环 | AU6 触发 `prev_frame_num: 4, curr_frame_num: 6` 间隙警告 + 重排序目标缺失，链断裂，**输出 5 帧** | — |

库存 `h264dec` CLI（默认 `ERROR_CON_SLICE_COPY` 与 `-ec 0`）交叉验证得到相同帧数与掩码（CLI 打印的 `failure type:2`＝`dsRefLost`、`failure type:34`＝`dsRefLost|dsDataErrorConcealed`）。

要点：**真实丢失的失败范围严格等于被删帧在参考 DAG 中的后代闭包**；T0（尤其 T0 链中段）丢失是灾难性且持续的，因为码流 `IntraPeriod=0` 时没有后续 IDR 自愈。

### 5.4 非前缀子集：违反闭包必然失败

保留 `{T0,T2}` 但删掉全部 T1（显式保留序 `idx mod 8 ∈ {0,2,6}`，共 36 AU＝12 T0＋24 T2）：

- EC=0：每个 GOP 中位置 `+6` 的 T2（依赖同 GOP T1@+4）共 **12 个 AU 失败 `ret=2`**（out-au 2,5,8,…,35，反馈 fn `3,7,11,…,31`），输出 24 帧（每 GOP 的 T0 与 T2@+2，二者都只依赖 T0）；间隙警告 **0**（gaps=1，失败完全由重排序 PicNum 查找检出）。
- EC=1：36 帧全输出，12 个依赖帧 `ret=34`；与完整解码映射比对，**24 个成功帧逐字节一致，12 个受损帧平均 Y-PSNR≈25.4 dB**（EC 帧拷贝掩盖，相对 QP26 正常质量明显劣化）。

这反证了保留策略必须是**按层前缀（向下封闭）**，任意"挑层组合"（如只留 T0 和 T2 省掉 T1）不满足参考闭包。

### 5.5 长期参考（LTR）实验

`enc_tl4ltr.cfg`：TL=4、`EnableLongTermReference=1`、`LtrMarkPeriod=8`、相机模式 `iLTRRefNum` 被 `WelsCheckNumRefSetting()` 校正为 `LONG_TERM_REF_NUM=2`（`wels_const.h:116`）。码流解析到的 LTR 语法（`tl4ltr_meta.json`）：

- AU0 IDR：`dec_ref_pic_marking` 中 `long_term_reference_flag=1`（IDR 自身成为 long-term idx 0，见 `ref_list_mgr_svc.cpp:694-697`）。
- AU80（T0，`frame_num=40`）：自适应标记，MMCO 序列为
  `type=4 SET_MAX_LONG, max_long_term_frame_idx_plus1=2`（MaxLongTermFrameIdx=1）→
  `type=1 SHORT2UNUSED, difference_of_pic_nums_minus1=3`（实际 diff=4，把 PicNum=36 的 AU72 T0 移出短参考）→
  `type=6 MMCO_LONG, long_term_frame_idx=1`（把当前 AU80 标记为 long-term idx 1）→ `type=0` 结束。
  解码 trace 对应 `ex_mark_avc():::MMCO_LONG:::LTR marking....iFrameNum: 40`。

过滤/解码结果：

| 场景 | 结果 |
|---|---|
| TL4+LTR 完整流 | 96/96 `ret=0`，96 帧输出 |
| LTR `prefix T0`（12 个 T0，**含被标记的 AU80**，MMCO 仍随流下发并执行，trace `mmcoLong=1`） | 12/12 `ret=0`；与完整 LTR 解码映射比对 **12/12 逐字节相同** |
| T0 前缀中再删除 LTR 标记帧 AU80（保留 11 个 T0：`0,8,…,72,88`） | 前 10 个 AU（源 AU0–72）正常且逐字节一致；最后一个 AU＝源 AU88（fn44）`ret=2`（其重排序目标 PicNum=40＝已删的 LTR 帧 AU80；注意该帧在完整流中经 LTR 状态被引用），EC=0 输出 10 帧 |

---

## 6. 哪些时间层子集能形成可持续解码的码流（判定准则）

综合源码与实验，一个被中继裁剪后的子集 S 对"已从 IDR/参数集开始、解码器状态干净"的接收端**可持续解码**，当且仅当满足：

- **C1 参数集与随机接入点完整**：SPS/PPS（及流中周期性下发的参数集）与至少一个 IDR 必须在转发集合内。本实验 `SpsPpsIDStrategy=0` 时参数集只随首 IDR 出现一次；若策略为递增/列表模式，需保留所有被引用的 SPS/PPS。
- **C2 参考闭包（核心判据）**：对 S 中每个作为参考的帧（`nal_ref_idc>0`，或被 MMCO 标为长期参考），其 slice 头重排序/MMCO/LTR 所命名的每个参考图像（按 PicNum 或 LongTermPicNum 寻址）都必须在 S 中且在接收端 DPB 中完整解码。对 OpenH264  dyadic 结构，编码侧资格规则 `ref.TID ≤ cur.TID` 与 T0 链剪枝保证：**所有 TID 前缀 `{0..k}` 天然满足 C2**；非前缀组合不满足（5.4 实验）。
- **C3 帧号寻址自洽**：裁剪后 `frame_num` 可以有任意步长（TL4 T0-only 步长 4 已验证），只要重排序算术（模 `2^log2_max_frame_num`）能落到 C2 的目标帧；`gaps_in_frame_num_value_allowed_flag` 影响解码器是否运行机制 A 预检，但不改变 C2。OpenH264 对 TL≥3 自动置 `gaps=1` 且自动参考帧数≥2，正是为这种层级化 frame_num 留了余量；TL=1/2 置 `gaps=0`，但 TL=2 的 T0 前缀保留帧 frame_num 仍连续（0,1,2,…），所以也安全。
- **C4 参考管理语法可执行**：保留帧携带的 `dec_ref_pic_marking`（含 MMCO）所操作的目标不能因裁剪而指向"不存在的帧"造成状态错乱。实测 T0 前缀中 AU80 的 MMCO 目标 AU72（fn36）在 T0 前缀内，故 LTR 前缀安全；删除 MMCO 涉及的特定帧会破坏后续（5.5）。

按 C1–C4，本仓库默认时间层配置下的**安全裁剪档位**就是 TID 前缀四档（TL=4）/三档（TL=3）/两档（TL=2）；TL=1 没有时间层可裁（所有帧都是 T0 参考链，删任何一帧都是真实丢失，见 5.3 TL1 实验）。

---

## 7. 帧号间隙容许与实际参考状态的关系（澄清）

可以把两者关系概括为"**信号**与**状态**"的分离：

1. **`frame_num` 是 DPB 参考图像的编号命名空间**，服务于 `ref_pic_list_reordering`、MMCO 标记和间隙处理；它不是"帧是否可解码"的依赖声明。OpenH264 编码器用"参考帧计数 + 非参考帧共享相邻参考帧号"的赋值法（3.2），使完整流的参考帧号严格连续，同时允许高层非参考帧在编号上"贴"在参考帧旁。
2. **中继按 TID 删帧会在接收端看到的 frame_num 序列中制造结构化间隙**（如 TL4 删到只剩 T0：`0,4,8,…`）。这些间隙对应"被删掉的、本就不被保留集合引用的高层帧的编号槽位"，**不代表保留帧缺参考**——保留帧的重排序目标用 `curFn-(diff+1)` 算术直接寻址到保留的 T0（如 AU8 `fn=4,diff=3 → 目标 0`）。
3. **SPS `gaps_in_frame_num_value_allowed_flag` 是解码器的"预检开关"而非依赖证明**：
   - `=1`（TL≥3、或 `max_num_ref_frames>1`）：OpenH264 解码器跳过 `decoder_core.cpp:2733` 的连续性检查，直接进入精确的重排序解析；TL4 所有前缀实测零警告、零错误。
   - `=0`（TL=1/2 且单参考、无 LTR）：解码器对"既非 prev 也非 prev+1"的 frame_num 置 `dsRefLost`。该检查是启发式的：5.2 的 bit-flip 实验证明它会对参考完整的前缀流误报（EC=1 输出逐字节无损却每帧返回 34）；5.3 的 TL1 删帧实验证明它在真实断链时也会报警。
4. **真正决定能否续解的是机制 B**：`WelsReorderRefList` 按重排序算出的 PicNum 在 DPB 短/长参考表中查找（`manage_dec_ref.cpp:476-509`），找不到即 `ERR_INFO_REFERENCE_PIC_LOST`；帧级还有 `CheckRefPicturesComplete()` 校验参考完整性。5.3/5.4/5.5 中所有真实失败都由这条路径精确命中依赖闭包，且与有无间隙警告无关（非前缀实验 `gapWarn=0` 仍有 12 帧失败）。

因此报告明确支持题设的判断：**不能仅凭码流允许帧号间隙（`gaps=1` 或 frame_num 跳变可被语法接受）就认定删帧安全**；同样，也不应仅凭间隙警告/非零返回码就认定发生了真实参考丢失。安全判据必须落到"保留集合的参考闭包 + DPB 实际参考状态"。

---

## 8. 真正的参考丢失 vs 不必要的恢复请求

### 8.1 两类事件的可观测签名

| 维度 | 真正参考丢失（应恢复） | 不必要的恢复请求（应抑制） |
|---|---|---|
| 成因 | 删除/丢失了保留帧的真实祖先参考（违反 C2/C4） | 仅按 TID 前缀裁剪，闭包完整；或解码器启发式误报 |
| 解码器精确信号 | `WelsReorderRefList` 返回 `ERR_INFO_REFERENCE_PIC_LOST`（PicNum/LTR idx 未命中，`manage_dec_ref.cpp:507`）；`InitRefPicList` 失败走 `HandleReferenceLost`；`CheckRefPicturesComplete` 发现参考 `bIsComplete=false` | 无重排序失败；逐 MB 正确解码（`NeedErrorCon=false`）；前缀矩阵 `DecodeFrame2` 返回 0 |
| 返回码（EC 关） | `dsRefLost(0x02)`；T0 丢失后后续 AU 被 `UpdateAccessUnit` 锁存为 `0x12/…` 并等待 IDR | 干净前缀返回 `0`；人为 gaps=0 时才出现 `0x02` 锁存（配置/标志不匹配所致） |
| 返回码（EC 开） | 失败簇帧 `dsRefLost|dsDataErrorConcealed(0x22=34)`，输出为掩盖帧（实验中受损帧 ~25dB）；T0 断链后大量帧带 `0x20` | gaps=0 误报场景每帧 `34` 但输出与无损解码**逐字节相同**（`dsDataErrorConcealed` 为 API 保守置位，EC 实际未修任何 MB） |
| 传播范围 | 严格等于被删帧的后代闭包；T0 链断裂则持续到下个 IDR（5.3 AU8 实验：87 帧失败） | 无传播；所有保留帧像素正确 |
| trace 关键行 | `WelsReorderRefList()::::` 查找失败、`DecodeCurrentAccessUnit() failed ... ERR_INFO_REFERENCE_PIC_LOST`、`Key frame lost.....CAN NOT find IDR` | 仅 `referencing pictures lost due frame gaps exist`（机制 A），无重排序失败、无 MB 错误 |

### 8.2 仓库自带的恢复仲裁逻辑（可直接借鉴）

测试辅助 `IsKeyFrameLost()`（`test/api/encode_decode_api_test.cpp:203-227`）给出了 OpenH264 生态的标准仲裁：

```cpp
if (hr == dsErrorFree) {
  // 正常：对 tid==0 帧更新 iLastCorrectFrameNum / uiIDRPicId
  bLost = NO_RECOVERY_REQUSET;
} else if (hr & dsNoParamSets) {
  bLost = IDR_RECOVERY_REQUEST;            // 参数集丢失 → 强制 IDR
} else if (((hr & dsRefLost) && (temple_id == 1))
           || ((dsErrorFree != hr) && (0 == temple_id))) {
  bLost = LTR_RECOVERY_REQUEST;           // T0/T1 参考丢失 → 优先 LTR 恢复
} else {
  bLost = NO_RECOVERY_REQUSET;
}
```

`LTRRecoveryRequest()`（同文件 239-257）在 P2P 模式下：`IDR_RECOVERY_REQUEST` → `pEncoder->ForceIntraFrame(true)`；`LTR_RECOVERY_REQUEST` → 取解码器 `DECODER_OPTION_FRAME_NUM` 与 `DECODER_OPTION_IDR_PIC_ID` 填 `SLTRRecoverRequest`，通过 `ENCODER_LTR_RECOVERY_REQUEST` 送编码器。编码器侧 `FilterLTRRecoveryRequest()`（`ref_list_mgr_svc.cpp:517-562`）再仲裁：

- 未开 LTR：直接 `bEncCurFrmAsIdrFlag=true`（下次编码 IDR）；
- `iLastCorrectFrameNum == -1`（接收端没有任何正确参考位置）：强制 IDR；
- `iCurrentFrameNum == -1` 或反馈帧号满足新旧恢复点比较条件：置 `bReceivedT0LostFlag=true`，下一个 T0 帧的 `WelsBuildRefList()` 改从 `uiRecieveConfirmed==RECIEVE_SUCCESS` 的长参考列表选参考（`ref_list_mgr_svc.cpp:610-621`），实现不发 IDR 的恢复；
- `DeleteInvalidLTR()`（`ref_list_mgr_svc.cpp:152-191`）依据解码器回报的 `iLastCorFrameNumDec/iCurFrameNumInDec` 清理接收端并不存在的 LTR，长参考全部失效时也会回退 IDR。

**对中继的含义**：恢复请求应由"机制 B 的真实参考状态 + 中继自己掌握的裁剪闭包"驱动；对严格 TID 前缀裁剪（闭包完整、解码器返回 0）不应产生任何 IDR/PLI/LTR 请求。只有确认保留集合中某帧的祖先被实际丢弃/丢失时，才按上述仲裁选择 LTR 恢复（有确认长参考时）或 IDR（参数集丢失、T0 链断、无可用 LTR 时）。把机制 A 的间隙警告或 API 的保守错误位当作丢帧证据，会在正常降帧率时引发周期性 IDR，反而造成码率尖峰与延迟。

---

## 9. 面向中继的可判定保留策略（建议实现）

### 9.1 标签与集合

1. 中继从编码器回调 `SFrameBSInfo.sLayerInfo[i].uiTemporalId` 取得每个 AU 的 TID（或用 `g_kuiTemporalIdListTable` 按该层 `iCodingIndex` 查表；TL 数与 GOP 由编码器配置决定）。不要解析裸 AVC NAL 头推断 TID。
2. 按目标帧率选择最高保留层 `k`（TL=4：k=0/1/2/3 对应 1/8、1/4、1/2、满帧；注意 T3 为非参考层，k=2 已是半帧且零参考风险）。
3. 转发集合 `S = {AU | TID(AU) ≤ k} ∪ {全部 SPS/PPS/参数集 NAL} ∪ {IDR AU}`。在 OpenH264 默认 dyadic 结构与默认 NRI 映射下，S 满足 C1–C4，是可持续解码的前缀闭包（第 5 节实测逐帧一致）。
4. 若中继还做丢包恢复/抖动缓冲，按 AU（而非单个 NAL）为单位处理：一个 AU 的所有 slice/NAL 要么全转要么全丢；参数集 NAL 始终可靠优先。

### 9.2 在线判定（不要只看 frame_num）

中继维护两份轻量状态即可做出可判定决策：

- **裁剪闭包表（发送侧已知）**：当前 GOP 的 TID 序列与"每层引用谁"的规则（`ref.TID ≤ cur.TID` + T0 链）。任何计划删除的 AU，先求其在保留集合内是否仍有完整祖先；对前缀策略此检查恒真。
- **接收侧反馈（可选但推荐）**：把下游解码器的 `DecodeFrame2` 返回掩码与 `DECODER_OPTION_TEMPORAL_ID/FRAME_NUM`、或 RTCP/NACK/PLI 反馈纳入。判定规则：
  - 返回 `0`（或仅 `dsDataErrorConcealed` 但经独立 parse-only/参考解码确认图像无损）→ 裁剪安全，不发恢复；
  - 出现 `dsRefLost` 且定位到的是**保留 T0/T1 祖先缺失**（机制 B 失败）→ 真实丢失，进入 9.3 恢复；
  - 仅出现 `decoder_core.cpp:2737` 的 frame-gap 警告而无重排序失败、且发送侧闭包完整 → 判为启发式误报/配置性间隙（典型：SPS `gaps=0` 与实际前缀 stride 不匹配，或第三方解码器行为差异），不发 IDR；必要时中继可在转发前确认/重写 SPS 的 `gaps` 标志（需重算并保证 SPS 一致性，本报告仅在实验中用 bit-flip 验证其影响，不建议在生产链路上随意改写）。

### 9.3 恢复动作分级

1. 参数集丢失 / `dsNoParamSets` / 下游请求 IDR 且无 LTR → 请求编码器 `ForceIntraFrame`（或中继注入下一个 IDR）。
2. T0/T1 参考真实丢失且启用 LTR、且存在接收端已确认的长参考 → 走 `ENCODER_LTR_RECOVERY_REQUEST`（填 `iLastCorrectFrameNum/iCurrentFrameNum/uiIDRPicId`），让编码器用确认 LTR 恢复，避免 IDR。
3. T0 链中段被删（如误删 T0 或丢包）且流中无周期 IDR → 必须尽快 IDR；实验表明否则下游会持续掩盖/拒帧到下一个 IDR。
4. 对纯时间层降帧（前缀裁剪）→ **不触发**任何恢复请求；这是本策略相对"见 gap 就 PLI"的核心收益。

### 9.4 LTR 参与后的适用范围

- 相机视频（`CAMERA_VIDEO_REAL_TIME`）LTR 标记门槛是 `uiTemporalId == 0` 且满足标记周期（`WelsMarkPic`，`ref_list_mgr_svc.cpp:498-512`）；IDR 默认成为 long-term idx 0。因此 **`{T0}` 前缀在 LTR 开启时仍覆盖全部相机 LTR 帧**，9.1 策略继续成立（5.5 实测逐字节一致，MMCO 正常执行）。
- 但 LTR 引入了 TID 表之外的跨 GOP 引用边（MMCO `SHORT2LONG/LONG` 与 `WelsBuildRefList` 的 LTR 恢复分支不受 `TID≤cur` 过滤约束，`ref_list_mgr_svc.cpp:610-621`）。此时保留集合必须额外保证：**所有被 MMCO 标记为长期参考、以及被 LTR 恢复路径选中的帧都在转发集合内**。实践中最稳妥的做法是"**完整保留 T0 层，只在 T1–T3 上做前缀裁剪**"，并消费 `ENCODER_LTR_MARKING_FEEDBACK` 维持 LTR 状态一致性。
- 屏幕内容模式（`SCREEN_CONTENT_REAL_TIME`）下，场景切换可把非 T0 帧标记为 SceneLTR（`encoder.cpp:348-366` 的 `bCurFrameMarkedAsSceneLtr` 路径、`ref_list_mgr_svc.cpp:827-842` 的屏幕参考选择允许 `bIsSceneLTR` 跨层）。**TID 前缀不保证覆盖 SceneLTR 帧**；若中继要对屏幕内容做时间层裁剪，应解析 MMCO/LTR 标记或依赖编码器 LTR 反馈保留这些帧，否则应在中继裁剪策略中关闭 LTR。
- LTR 恢复请求本身是处理"真实 T0 丢失"的正确通道；但它的有效性依赖标记反馈闭环（`LTRMarkFeedback`：解码器按 `hr==dsErrorFree` 回报 `LTR_MARKING_SUCCESS/FAILED`，测试 `GetOptionLTR_*` 覆盖）。中继若只转发码流而不透传/处理这些反馈，LTR 状态会失配，编码器可能 `DeleteInvalidLTR` 后回退 IDR——这属于正常降级，但中继不应把 LTR 当成"可以随意删 T0"的依据。

---

## 10. 复现方式与产物

```bash
cd /srv/fb2/feng0732/0303-openh264-10-972f7894/temporal-gap-lab
python3 -I gen_yuv.py motion_320x240_96.yuv          # 生成测试序列
python3 -I make_cfgs.py                                # 生成 enc_tl1/2/3/4/tl4ltr.cfg
../h264enc enc_tl4.cfg                                 # 本报告主码流 full_tl4.264
python3 -I bsanalyze.py full_tl4.264 --json full_meta.json
python3 -I filter_bs.py full_tl4.264 prefix 0 scen/keep_t0.264 scen/keep_t0.keep.json
# ... 其余场景见本报告第 5 节命令历史；decharness 编译：
g++ -std=c++11 -O2 -I../codec/api/wels decharness.cpp -o decharness ../libopenh264.a -lpthread
./decharness scen/keep_t0.264 0 dec/h_t0_ec0.yuv 31   # 逐 AU CSV 到 stdout，trace 到 stderr
python3 -I psnr_compare.py dec/h3_keep_t0_ec0.yuv dec/h3_keep_all_ec0.yuv \
        320 240 scen/keep_t0.keep.json
python3 -I mutate_gaps_flag.py scen/keep_t0.264 scen/keep_t0_gaps0.264   # SPS 标志对照实验
```

关键产物：`full_meta.json`/`tl*_meta.json`（全帧 TID/fn/refFn/MMCO 解析）、`scen/*.264` 与 `*.keep.json`（各过滤场景）、`dec/h_*.csv`（逐 AU 返回码）、`dec/*.trace`（解码器日志）、`dec/h3_*.yuv`（解码输出）、`unittest_temporal.log`（23 项 gtest 结果）。

仓库测试复核：

```bash
cd /srv/fb2/feng0732/0303-openh264-10-972f7894
./codec_unittest --gtest_filter='*GetOptionTid*:*TemporalLayer*:*ForceIntraFrameWithTemporal*:*SetOptionLTR*:*GetOptionLTR*:*ManageDecRefMmco5*'
# [==========] 23 tests from 5 test suites ran. [  PASSED  ] 23 tests.
```

---

## 11. 边界与局限

- 实测基于单一合成序列（320×240、96 帧、运动内容、CAVLC、固定 QP26、单切片、单空间层、无周期 IDR）；依赖图结构由编码器时间层表与参考策略决定，与内容无关，但 EC 掩盖的 PSNR 数值随内容/码率变化。
- 实验使用本树构建的 `h264enc`/`h264dec`/`libopenh264.a`（2.7.0，`78783f1`）；结论针对 OpenH264 编解码实现。对第三方解码器，机制 A 的严格程度与 EC 行为可能不同，但 H.264 参考依赖与 PicNum/MMCO 寻址的原理一致。
- 未覆盖多空间层/SVC 扩展（`iSpatialLayerNum>1`、prefix NAL、MGS/CGS）与 CABAC、多切片、多线程解码路径；这些场景下 TID 可在 SVC prefix 中显式信令，且线程路径使用 `GetPrevFrameNum()`（`decoder_context.h:569`）取相邻时间戳线程的 frame_num，间隙检查的基准来源不同，但参考闭包判据不变。
- 本报告是诊断与策略分析，未修改仓库源码；`temporal-gap-lab/` 为分析工作目录（未纳入 git 提交）。

---

## 附：一句话诊断

OpenH264 的时间层是一张由 `g_kuiTemporalIdListTable` 定义、按 `TID≤当前TID` 选参考、并由 T0 链收口的**前缀依赖 DAG**；中继按 TID 前缀丢高层帧属于"删非闭包外节点"，接收端凭重排序 PicNum 与 DPB 状态可无缝续解（实测逐字节一致、返回码 0）。frame_num 间隙与 SPS 间隙标志只是解码器的连续性预检开关，既不是删帧安全性的证明，也不是参考丢失的充分证据；真实丢帧的判据是保留帧的参考目标在 DPB 中缺失（重排序失败/参考不完整），其失败范围等于被删帧的依赖后代闭包，T0 链断裂必须靠 IDR 或已确认的 LTR 恢复。LTR 开启后需把被标记/确认的长参考帧（相机模式下即全部 T0）纳入保留集，前缀策略在"完整保留 T0、仅裁剪 T1–T3"的范围内继续成立。
