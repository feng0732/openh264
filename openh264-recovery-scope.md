# OpenH264 恢复动作作用范围分析报告

- 分析对象：当前工作区 OpenH264 源码（版本 `2.7.0.2610`，见 `codec/api/wels/codec_ver.h`）
- 分支：`task/306`，基线提交 `78783f1`
- 议题：多方会议中，某一个接收层受损时，编码器的一次恢复动作（强制关键帧 / 长期参考帧 LTR 恢复）究竟会波及多少接收端；调用方能否承诺其他接收端的画面与带宽不受影响，以及应当采用什么请求策略。
- 结论性质：以下结论均来自当前源码路径，并辅以对仓库自带 `libopenh264.so.2.7.0` 的最小程序实测（实测程序与输出摘要见第 6 节）。

---

## 0. 结论摘要（先给答案）

1. **OpenH264 的一个 `ISVCEncoder` 实例，一次 `EncodeFrame()` 调用会把配置的全部空间层编码进同一个 `SFrameBSInfo`**，每层对应一个 `SLayerBSInfo`，用 `uiSpatialId` 标注层号（等于 `SEncParamExt.sSpatialLayers[]` 下标，也等于 SVC NAL 头扩展中的 `dependency_id`）。调用方必须按 `uiSpatialId` 分流，不能用顶层 `SFrameBSInfo.eFrameType` 判断某一层的帧类型（层间类型不一致时它会变成 `videoFrameTypeIPMixed`）。

2. **"按层强制 IDR" 只有在联播模式（`SEncParamExt.bSimulcastAVC = true`）下才真正按层隔离。**
   `ForceCodingIDR()` 的第一道分支条件是 `(iLayerId < 0) || (iLayerId >= MAX_SPATIAL_LAYER_NUM) || (!bSimulcastAVC)`
   （`codec/encoder/core/src/encoder_ext.cpp:3051`）。也就是说：
   - **SVC 空间层间预测模式（默认 `bSimulcastAVC=false`）下，无论传入的 `iLayerId` 是什么，都会把所有空间层的内部状态复位并把下一帧全部编成 IDR**，同时 `WriteSsvcParaset()` 写出全部层的参数集并递增所有层的 `uiIdrPicId`。实测：对 2 层 SVC 传入 `ForceIntraFrame(true, 1)`，输出中 `did=0` 与 `did=1` 的 VCL 层均为 IDR（`encoder_ext.cpp:3048-3081`、`3133-3163`）。
   - **联播 AVC 模式下，传入合法 `iLayerId`（`0 <= iLayerId < iSpatialLayerNum`）时，只有该层被复位并产出 SPS/PPS + IDR**；其他层仍按各自节奏编 P 帧。实测：`ForceIntraFrame(true, 1)` 时 `did=0` 输出为普通 P（89 B，与平时 80–92 B 一致），`did=1` 产出 SPS(19 B)+PPS(8 B)+IDR(1218 B)；顶层帧类型为 `IPMixed`（`encoder_ext.cpp:3166-3250`、`4144-4151`）。仓库单测 `ForceIntraFrameSimulCastAVC` 以断言固定了这一行为（`test/encoder/EncUT_EncoderExt.cpp:709-765`）。

3. **LTR 长期参考恢复的状态与参考列表是按空间层独立的**（`pCtx->pLtr[did]`、`ppRefPicListExt[did]`，分配数量为 `iSpatialLayerNum`，`encoder_ext.cpp:1690-1694`；状态结构 `SLTRState` 见 `codec/encoder/core/inc/encoder_context.h:80-102`）。带合法帧号的 LTR 恢复请求只置位目标层的 `bReceivedT0LostFlag`，使目标层下一个 T0 帧改用"接收端已确认的长期参考帧"作参考（`ref_list_mgr_svc.cpp:517-562`、`594-646`），**不产生 IDR、不重写参数集、不改变其他层的参考链**——这是 SVC 模式下唯一能把恢复作用域收敛到单层的机制，但它依赖完整的"标记→解码器反馈→确认"闭环，且只在 T0（时间基础层）帧生效。

4. **但 LTR 请求里 `iLastCorrectFrameNum == -1` 的"IDR 兜底"子路径，在 SVC 多层模式下不能可靠地只刷新指定层**：该分支只置位 `sDependencyLayers[iLayerId].bEncCurFrmAsIdrFlag`（`ref_list_mgr_svc.cpp:534-536`），而 SVC 模式下整个访问单元（AU）的帧类型在编码循环前只由空间索引映射的第 0 项（最低活动层，通常是 `did=0`）决定一次（`encoder_ext.cpp:3521-3531` + `encoder.cpp:335-407`）。实测 SVC 2 层对 `did=1` 发该请求后，下一帧两层仍是 P（目标层帧变大但不是 IDR）。在联播模式下每层在循环内各自调用 `PrepareEncodeFrame()`，同一请求则与 `ForceIntraFrame(true, iLayerId)` 一样精确命中单层（实测一致）。

5. **调用方能否承诺"其他接收端画面与带宽不受影响"，取决于部署模式与恢复手段**：
   - 联播 + 按层 `ForceIntraFrame` / 按层 LTR 闭环：**可以在编码器输出层面承诺**——其他 `uiSpatialId` 的码流条目帧类型与字节规模不变；恢复的 IDR 突发（实测目标层 IDR 约为其 P 帧的 6 倍以上，外加该层 SPS/PPS 几十字节）全部落在目标层的码流里。前提是媒体路由严格按 `uiSpatialId`（含该层的参数集条目）分发，且请求层号合法、时序正确。
   - SVC 层间预测 + `ForceIntraFrame`/IDR 类恢复：**不能承诺**——一次请求实际是全层 IDR AU，所有订阅任意层的接收端都会收到关键帧并承受各自层的码率突发；并且 SVC 增强层在同一 AU 内依赖基础层重建图像做层间预测（`pRefLayer`、`bBaseLayerAvailableFlag`、`WelsMdInterMbEnhancelayer`，`encoder_ext.cpp:2799-2805`、`2614-2618`、`svc_encode_slice.cpp:722-739`），基础层受损时恢复必须覆盖依赖闭包。
   - 无论哪种模式，**同一层如果有多个接收端共享同一条编码流，该层的恢复帧会被所有同层订阅者收到**——这是单编码器单流的固有粒度；要做到"只影响一个接收端"，需要按接收端独立编码实例（或每接收端独立联播流）。

6. **推荐策略**：对"多方会议中只恢复受损接收层"这一需求，首选 **`bSimulcastAVC=true` 的多层联播 + 按 `uiSpatialId` 路由**，硬恢复用 `ForceIntraFrame(true, damagedDid)`，带宽敏感场景用配置正确的 **按层 LTR 反馈闭环**；若业务必须使用 SVC 可伸缩流，则应把 IDR 恢复视为"全场刷新"并显式通知所有订阅方，单层恢复只走 LTR 参考替换路径，且基础层（`did=0`）损伤时直接走全层 IDR。C 语言/vtable 绑定的 `ForceIntraFrame` 没有层参数（`codec/api/wels/codec_api.h:489`），C 调用方需要用 `SetOption(ENCODER_LTR_RECOVERY_REQUEST, ...)` 携带 `iLayerId`，或改用 C++ API。

---

## 1. 恢复入口、层标识与实际输出的对应关系

### 1.1 三个恢复相关入口

| 入口 | 层参数 | 语义 | 源码位置 |
|---|---|---|---|
| `ISVCEncoder::ForceIntraFrame(bool bIDR, int iLayerId = -1)` | C++ 默认参数，`-1` 表示未指定 | 在下一次 `EncodeFrame()` 锁存一个 IDR 请求；`bIDR=false` 直接空操作 | `codec/api/wels/codec_api.h:319-323`；实现 `codec/encoder/plus/src/welsEncoderExt.cpp:491-504` |
| `SetOption(ENCODER_LTR_RECOVERY_REQUEST, SLTRRecoverRequest*)` | 结构内 `int iLayerId` | LTR 恢复请求：合法帧号→按层参考替换；`iLastCorrectFrameNum==-1`→该层 IDR 标志；LTR 关闭→全层 IDR | 选项枚举 `codec/api/wels/codec_app_def.h:124`；结构 `:239-245`；处理 `codec/encoder/core/src/ref_list_mgr_svc.cpp:517-562` |
| `SetOption(ENCODER_LTR_MARKING_FEEDBACK, SLTRMarkingFeedback*)` | 结构内 `int iLayerId` | 把解码器确认的 LTR 标记结果回灌编码器，使某个长期参考成为"接收端已确认" | `codec_app_def.h:250-255`；`ref_list_mgr_svc.cpp:563-589` |
| `SetOption(ENCODER_LTR_MARKING_PERIOD, uint32_t*)` / 参数 `iLtrMarkPeriod` | 全局参数（每层共用同一周期值，计数各自独立） | 两次 LTR 标记之间的最小 T0 帧间隔，默认 30 | `codec_app_def.h:126,575`；默认值 `codec/encoder/core/inc/param_svc.h:149`；生效判断 `ref_list_mgr_svc.cpp:494-515` |

解码器侧配套反馈选项（每个解码器实例返回的是该实例所解 AU 的信息）：
`DECODER_OPTION_LTR_MARKING_FLAG`、`DECODER_OPTION_LTR_MARKED_FRAME_NUM`、
`DECODER_OPTION_FRAME_NUM`、`DECODER_OPTION_IDR_PIC_ID`、`DECODER_OPTION_TEMPORAL_ID`
（`codec/api/wels/codec_app_def.h:155-158`；读取实现 `codec/decoder/plus/src/welsDecoderExt.cpp:600-630`）。

> 注意：C 语言 vtable 接口中的函数指针类型为 `int (*ForceIntraFrame) (ISVCEncoder*, bool bIDR);`
> （`codec/api/wels/codec_api.h:489`），**没有 `iLayerId` 形参**（默认参数是 C++ 语法，不进入 C ABI）。
> C 绑定或其他语言经 vtable 调用时只能触发"全层"语义；要按层必须走 `SetOption` 的 LTR 请求结构，或直接使用 C++ 类接口。

### 1.2 请求里的"层"如何对应到输出

- 层号空间统一为**空间依赖层号 `did`（0 基）**：
  - 配置侧：`SEncParamExt.iSpatialLayerNum`（1–`MAX_SPATIAL_LAYER_NUM=4`）与 `sSpatialLayers[did]`
    （`codec_app_def.h:45,551-552`）；
  - 编码内部：`sSvcParam->sDependencyLayers[did]`、`ppDqLayerList[did]`、`pLtr[did]`、`ppRefPicListExt[did]`；
  - 输出侧：每个 `SLayerBSInfo.uiSpatialId = iCurDid`（`encoder_ext.cpp:3699,3734,3761,3853,4639`）；
  - 码流侧：SVC NAL 头扩展的 `dependency_id`，测试工具直接从 NAL 头字节解析
    `int iDid = (uiCurByte & 0x70) >> 4;`（`test/api/encode_decode_api_test.cpp:269-279`）。
- 一次 `EncodeFrame()` 的输出是**扁平的层条目数组** `SFrameBSInfo.sLayerInfo[MAX_LAYER_NUM_OF_FRAME=128]`，
  每个条目自带 `uiSpatialId / uiTemporalId / uiLayerType / eFrameType / iNalCount / pNalLengthInByte / pBsBuf`
  （`codec_app_def.h:626-654`）。其中 `uiLayerType == NON_VIDEO_CODING_LAYER(0)` 的是参数集条目
  （SPS/PPS/Subset-SPS），`VIDEO_CODING_LAYER(1)` 才是 VCL 图像层。
- **顶层 `pFbi->eFrameType` 不可用于层粒度判断**：编码结束时若各层条目帧类型不一致，会被置为
  `videoFrameTypeIPMixed`（`encoder_ext.cpp:4144-4151`）。实测联播按层 IDR 时顶层正是 `IPMixed`。
  调用方核验恢复是否命中，应当遍历 `sLayerInfo`，匹配 `uiSpatialId == 请求层` 且
  `uiLayerType == VIDEO_CODING_LAYER` 的条目检查 `eFrameType`（仓库单测就是这么写的，
  `EncUT_EncoderExt.cpp:754-760`）。
- 码流拼接/路由的标准消费方式见测试 `TestOneSimulcastAVC`：遍历 `info.sLayerInfo[]`，
  按 `layerInfo.uiSpatialId` 把每个条目的全部 NAL 长度求和并从 `layerInfo.pBsBuf` 拷贝到该层独立缓冲，
  然后**每层使用独立的 `ISVCDecoder` 实例解码**（`test/api/encode_decode_api_test.cpp:161-191`）。
  这正是多方会议 SFU/媒体网关应当采用的分流形态。

### 1.3 请求是"锁存到下一帧"的异步动作

`ForceIntraFrame()` 只设置 `sDependencyLayers[did].bEncCurFrmAsIdrFlag` 并复位该层
`iCodingIndex/iFrameIndex/iFrameNum/iPOC`（`encoder_ext.cpp:3067-3075`；标志在
`InitFrameCoding()` 真正编 IDR 时清除，`codec/encoder/core/src/encoder.cpp:297-307`）。
因此请求必须发生在目标帧的 `EncodeFrame()` 之前；在两次 `EncodeFrame()` 之间调用即可，
在 `EncodeFrame()` 之后调用则作用于再下一帧。LTR 请求同理在 `SetOption` 时修改每一层状态，
由随后的编码循环消费。

---

## 2. 空间层间预测（SVC）与联播（SimulcastAVC）对恢复范围的约束

### 2.1 两种多层模式的本质区别

`SEncParamExt.bSimulcastAVC` 的字段注释明确：
> `(when encoding more than 1 spatial layer) false: use SVC syntax for higher layers; true: use Simulcast AVC`
> （`codec/api/wels/codec_app_def.h:561`）

默认值为 `false`（`codec/encoder/core/inc/param_svc.h:152`），即**默认配置是 SVC 层间预测**；
`iSpatialLayerNum` 默认 1（同文件 `:173`）。

**SVC 模式（`bSimulcastAVC=false`）：**

- 高层使用 SVC 扩展 NAL（`NAL_UNIT_CODED_SLICE_EXT`，带 `dependency_id`），基础层是 AVC 兼容 NAL
  （`encoder_ext.cpp:3608-3617`；`bAvcBased = bSimulcastAVC || (iCurDid == BASE_DEPENDENCY_ID)`）。
- 编码按 `did` 升序遍历空间层（`sSpatialIndexMap[0]` 是最低活动层，填充顺序见
  `wels_preprocess.cpp:426-482` 与 `WelsUpdateSpatialIdxMap`，`wels_preprocess.cpp:78-79`）。
  每编完一层，`WelsSwapDqLayers()` 把刚编码完的低层 DQ 层挂到下一层的 `pRefLayer`：
  ```cpp
  SDqLayer* pRefLayer = pCtx->pCurDqLayer;          // 刚编完的低层重建层
  pCtx->pCurDqLayer = pTmpLayer;                   // 下一个（更高）空间层
  pCtx->pCurDqLayer->pRefLayer  = pRefLayer;
  ```
  （`encoder_ext.cpp:2799-2805`，调用点 `:4080-4083`）。
- 层间预测在宏块模式决策中实际启用：当 `bBaseLayerAvailableFlag`（由 `pRefLayer != NULL` 置位，
  `encoder_ext.cpp:2614-2618`）且当前是最高空间层时，P 帧模式决策切换为
  `WelsMdInterMbEnhancelayer`（`codec/encoder/core/src/svc_encode_slice.cpp:722-739`），
  层间运动/残差预测读取参考层 MB 数据（`svc_mode_decision.cpp:123-126`）。
- 解码器侧按 `SDecodingParam.uiTargetDqLayer` 选择目标 DQ 层重构
  （`codec/decoder/core/src/decoder_core.cpp:285-293`），但 SVC 依赖关系决定了增强层 AU
  的层间预测需要同一 AU 的基础层重建图像。
- 参数集：IDR AU 由 `WriteSsvcParaset()` 一次性写出参数集（含 AVC SPS/PPS 与各层 Subset-SPS），
  输出为**一个** `uiLayerType=NON_VIDEO_CODING_LAYER、uiSpatialId=0` 的条目（NAL 数 4，实测），
  并把**所有**空间层的 `uiIdrPicId` 各加 1（`encoder_ext.cpp:3133-3163`）。

**联播模式（`bSimulcastAVC=true`）：**

- 每个空间层都是独立的 AVC 兼容码流：每层有自己的 SPS/PPS（`WelsWriteOneSPS/WelsWriteOnePPS(..., iIdx, ...)`，
  `encoder_ext.cpp:3182,3218`），IDR 时由 `WriteSavcParaset(pCtx, iCurDid, ...)` 写出
  **仅属于该 `iIdx` 层**的 SPS 条目和 PPS 条目，且两个条目都标记 `uiSpatialId = iIdx`
  （`encoder_ext.cpp:3166-3250`）。
- 每层在编码循环内独立调用 `PrepareEncodeFrame()` → `DecideFrameType(..., iCurDid, ...)`，
  读取的是**本层** `sDependencyLayers[iCurDid].bEncCurFrmAsIdrFlag` 与本层帧序状态
  （`encoder_ext.cpp:3550-3558`；`encoder.cpp:335-407`）。各层参考列表、LTR 状态、
  帧号/POC 完全独立（`ppRefPicListExt[did]`、`pLtr[did]`）。
- 参数集策略会被强制调整为兼容形态：联播下若配置 `SPS_LISTING` 类策略会被改写为 `INCREASING_ID`，
  且 `bPrefixNalAddingCtrl` 被强制关闭（`encoder_ext.cpp:481-493`）。
- 集成范式是"按 `uiSpatialId` 拆成 N 条独立码流，每层一个解码器"（测试 `TestOneSimulcastAVC`，
  `encode_decode_api_test.cpp:124-201`）；`module/gmp-openh264.cpp` 这类单流集成则只配置
  一个空间层并断言 `uiSpatialId == 0`（`module/gmp-openh264.cpp:409-410,721-724`）。

### 2.2 强制关键帧的作用域门控（本报告最关键的一行代码）

```cpp
// codec/encoder/core/src/encoder_ext.cpp:3048
int32_t ForceCodingIDR (sWelsEncCtx* pCtx, int32_t iLayerId) {
  ...
  if ((iLayerId < 0) || (iLayerId >= MAX_SPATIAL_LAYER_NUM) || (!pCtx->pSvcParam->bSimulcastAVC)) {
    for (int32_t iDid = 0; iDid < pCtx->pSvcParam->iSpatialLayerNum; iDid++) {
      ...  // 复位该层 iCodingIndex/iFrameIndex/iFrameNum/iPOC，置 bEncCurFrmAsIdrFlag=true
    }
    ...
  } else {
    SSpatialLayerInternal* pParamInternal = &pCtx->pSvcParam->sDependencyLayers[iLayerId];
    ...  // 只复位/置位 iLayerId 这一层
  }
}
```

由此得到**单层强制 IDR 恢复成立的充要条件（在当前代码中）**：

1. 编码器以 `SEncParamExt` 初始化且 `bSimulcastAVC = true`（联播 AVC）；
2. 调用的是 C++ `ISVCEncoder::ForceIntraFrame(true, iLayerId)`，且
   `0 <= iLayerId < iSpatialLayerNum`（建议严格小于配置层数；门控只按 `MAX_SPATIAL_LAYER_NUM=4`
   兜底，传越界但 <4 的值会写到未配置层的内部结构，不会产出对应输出）；
3. 请求在目标帧 `EncodeFrame()` 之前发出；
4. 媒体分发按输出条目的 `uiSpatialId`（含同 `did` 的 `NON_VIDEO_CODING_LAYER` 参数集条目）
   把该恢复 AU 只路由给订阅该层的接收端；
5. 该层没有被其他机制（周期 IDR `uiIntraPeriod`、场景切换、参考列表失败兜底）在同一帧触发全 AU 动作。

不满足条件 1 时（SVC 模式，也是默认模式），`iLayerId` 参数被显式忽略，强制 IDR 的作用域是
**全部空间层**。这不是缺陷而是当前实现的明确设计：SVC AU 内各层共享一次帧类型决策与
参数集写入流程，代码没有实现"SVC 内只让某一空间层 IDR、其余层继续 P"的路径。

### 2.3 LTR 长期参考恢复的作用域与标记周期

**状态按层隔离。** 编码器上下文持有 `SLTRState* pLtr`，按 `iNumDependencyLayers` 分配并逐层
`ResetLtrState()`（`encoder_ext.cpp:1690-1694`；结构定义 `encoder_context.h:80-102`）；
参考列表 `SRefList` 也是 `ppRefPicListExt[did]` 每層一份（`encoder_context.h:71-78`）。
所有 LTR 标记/更新/恢复逻辑都以 `pCtx->uiDependencyId`（编码循环中设为当前 `iCurDid`，
`encoder_ext.cpp:3548`）索引，只有 `FilterLTRRecoveryRequest/FilterLTRMarkingFeedback`
按请求携带的 `iLayerId` 直接索引目标层（`ref_list_mgr_svc.cpp:530,568`），并对越界层号直接返回
（`:527-528,565-567`）。

**标记周期（参考标记循环）的准确语义：**

- `iLtrMarkPeriod`（默认 30，`param_svc.h:149`；可用 `ENCODER_LTR_MARKING_PERIOD` 运行时改，
  `welsEncoderExt.cpp:995-1001`）是**每个空间层各自计数的 T0 P 帧间隔阈值**：
  `uiLtrMarkInterval` 只在 P 帧且 `uiTemporalId == 0` 的参考列表更新中自增
  （`ref_list_mgr_svc.cpp:395-404`）；IDR 后计数清零并使能标记（`:416-427`）。
- 真正发起标记的条件（`WelsMarkPic`，`ref_list_mgr_svc.cpp:494-515`）：
  LTR 使能 && `bLTRMarkEnable`（IDR 后或收到标记反馈后才置位）&& 当前是 T0 帧 &&
  没有未完成的 T0 丢失恢复（`!bReceivedT0LostFlag`）&&
  `uiLtrMarkInterval > iLtrMarkPeriod` && `CheckCurMarkFrameNumUsed()`（避免与已有长参考同帧号）。
- 标记通过该层 slice 头的 MMCO 参考图像管理语法写入（直接标记 `MMCO_SET_MAX_LONG`+`MMCO_LONG`，
  或延迟一个 GOP 的 `MMCO_SHORT2LONG`，`WelsMarkMMCORefInfo`，`ref_list_mgr_svc.cpp:466-492`），
  并复制到该层所有 slice（`WelsMarkMMCORefInfoWithBase`，`:453-464`）。
- 解码器解码到被标记帧后，应用通过 `DECODER_OPTION_LTR_MARKING_FLAG` /
  `DECODER_OPTION_LTR_MARKED_FRAME_NUM` 获知（`welsDecoderExt.cpp:620-627`），再用
  `SLTRMarkingFeedback{uiFeedbackType=LTR_MARKING_SUCCESS/FAILED, uiIDRPicId, iLTRFrameNum, iLayerId}`
  回灌编码器（应用范式见 `test/api/encode_decode_api_test.cpp:259-267` 的 `LTRMarkFeedback()`）。
- 只有收到 `LTR_MARKING_SUCCESS` 且帧号匹配时，编码器才把该长参考置为
  `uiRecieveConfirmed = RECIEVE_SUCCESS`（`HandleLTRMarkFeedback`，`ref_list_mgr_svc.cpp:202-230`）。
  **这一步是 LTR 恢复能选中"接收端确实持有"的参考帧的前提。**

**恢复请求的三个分支**（`FilterLTRRecoveryRequest`，`ref_list_mgr_svc.cpp:517-562`）：

| 条件 | 动作 | 作用域 |
|---|---|---|
| LTR 未使能 | 遍历**所有**空间层置 `bEncCurFrmAsIdrFlag=true`（`:519-523`） | 全层 IDR |
| LTR 使能，`iLayerId` 越界 | 直接 `return false`，不动作（`:527-528`） | 无 |
| 请求匹配 `uiFeedbackType==LTR_RECOVERY_REQUEST` 且 `uiIDRPicId == 目标层 uiIdrPicId`，且 `iLastCorrectFrameNum == -1` | 置**目标层** `bEncCurFrmAsIdrFlag=true`（`:534-536`） | 见 2.4 的模式差异 |
| `iCurrentFrameNum == -1` | 置目标层 `bReceivedT0LostFlag=true`（`:537-539`） | 目标层下一 T0 参考替换 |
| 帧号比较判定为 T0 丢失或恢复失败 | 置目标层 `bReceivedT0LostFlag=true` + 记录解码器最后正确帧/当前帧号（`:540-553`） | 目标层下一 T0 参考替换 |

参考替换发生在 `WelsBuildRefList()`（`ref_list_mgr_svc.cpp:609-621`）：当
`bReceivedT0LostFlag` 且当前是 T0 P 帧时，**只**从该层 `pLongRefList` 中挑第一个
`uiRecieveConfirmed == RECIEVE_SUCCESS` 的长参考作为 `RefList0[0]`；否则走普通短参考链。
恢复完成后 `WelsUpdateRefList` 清除 `bReceivedT0LostFlag`（`:401`）。

**两个安全兜底需要调用方知道：**

- 若置了 `bReceivedT0LostFlag` 但该层没有任何"接收端已确认"的 LTR（反馈闭环未建立/标记失败），
  `WelsBuildRefList` 的恢复分支不会回退到短参考列表，可能返回"无参考"；编码主循环随即把当前帧
  改为 IDR 并置 `ENC_RETURN_CORRECTED` 跳出（`encoder_ext.cpp:3639-3646`），函数尾部对当前层调用
  `ForceCodingIDR()`（`encoder_ext.cpp:4110-4118`）——在 SVC 模式下该调用又命中全层分支，
  即**退化为全层 IDR**；`EncodeFrame` 对 `ENC_RETURN_CORRECTED` 最终返回 `cmUnknownReason`
  （`welsEncoderExt.cpp:425-428`，LTR 测试据此容忍该返回值，`test/api/ltr_test.cpp:132`）。
- 标记反馈 `LTR_MARKING_FAILED` 且该层此前没有成功标记过 LTR 时，也会置本层 IDR 标志
  （`ref_list_mgr_svc.cpp:243-245`）；在 SVC 多层下同样受 2.4 的 AU 帧类型决策约束。

### 2.4 SVC 下 LTR"IDR 兜底"为何不能单层生效（实测确认）

SVC 模式的帧类型决策在编码循环之外只做一次：

```cpp
// encoder_ext.cpp:3521-3531
iCurDid = pSpatialIndexMap->iDid;                 // 最低活动层（通常 did=0）
...
if (!pSvcParam->bSimulcastAVC) {
  eFrameType = PrepareEncodeFrame (..., iCurDid, ...);  // 内部 DecideFrameType 读 did=0 的标志
  if (eFrameType == videoFrameTypeSkip) { ... return; }
} else {
  ... // 联播：在 while 循环内对每层各自 PrepareEncodeFrame
}
while (iSpatialIdx < iSpatialNum) {
  ...
  if (pSvcParam->bSimulcastAVC) {
    eFrameType = PrepareEncodeFrame (..., iCurDid, ...); // 每层独立决策
  }
  InitFrameCoding (pCtx, eFrameType, iCurDid);          // SVC：所有层共用这一个 eFrameType
```

`DecideFrameType()` 只读取传入 `kiDidx` 对应层的 `bEncCurFrmAsIdrFlag`
（`codec/encoder/core/src/encoder.cpp:338,390-391`）。因此 SVC 下对 `did=1` 置的 IDR 标志
不会改变本 AU 的 `eFrameType`；`InitFrameCoding(P, did=1)` 的 P 分支也不会清除该标志
（清除只在 IDR 分支，`encoder.cpp:300`）。实测第 4 节 Case E 证实：请求后该 AU 两层均为 P。
而联播模式下每层独立决策，同一请求精确产出单层 IDR（Case D）。

> 因此对 SVC 部署，"按层恢复"在当前代码中**可靠的只有 LTR 参考替换路径**（它在每层自己的
> `WelsBuildRefList` 内生效，与 AU 帧类型决策无关）；任何 IDR 语义的恢复都应直接使用
> `ForceIntraFrame(true)`（不带层号或带 `-1`）并接受全层刷新，不要期待 `iLayerId` 在 SVC 下
> 能把 IDR 限制在高层。

### 2.5 单层恢复可成立的条件（汇总）

| 恢复手段 | 联播 SimulcastAVC | SVC 层间预测（默认） |
|---|---|---|
| `ForceIntraFrame(true, k)`，k 合法 | ✅ 仅 did=k 出 IDR+本层参数集（代码门控 + 单测 + 实测） | ❌ 忽略 k，全部层 IDR + 全参数集（代码 + 实测） |
| `ForceIntraFrame(true, -1)` / C vtable 调用 | 全层 IDR | 全层 IDR |
| LTR 请求 + 合法帧号（参考替换），闭环健康 | ✅ 仅 did=k 下一 T0 P 换参考，无 IDR | ✅ 状态/参考列表按层隔离，仅 did=k 换参考（代码 + 实测类型/作用域） |
| LTR 请求 `iLastCorrectFrameNum=-1`（IDR 兜底） | ✅ 仅 did=k IDR（实测） | ⚠️ 标志只置目标层，但 AU 类型由最低层决定；对非基础层不产生 IDR（实测）；若随后参考列表失败还会兜底为全层 IDR |
| LTR 关闭时任何恢复请求 | 全层 IDR | 全层 IDR |
| 周期 IDR / 场景切换 / 参考失败兜底 | 按层各自决策（周期 `uiIntraPeriod` 为全局参数，判断用最高层帧序，见 `wels_preprocess.cpp:374-383`） | 一次 AU 全层 IDR |

---

## 3. 请求所指层、标记周期与实际输出的联系（调用方如何对账）

建议调用方在每次恢复动作前后用以下映射对账，而不是凭"我请求了第 2 层"想当然：

1. **请求层号 = 配置下标 = 输出 `uiSpatialId` = NAL `dependency_id`**。
   发送请求前记录 `damagedDid`（来自受损接收端订阅的层）；请求结构里 `iLayerId = damagedDid`。
   注意 LTR 请求的匹配还要求 `uiIDRPicId` 等于编码器该层当前的 `uiIdrPicId`
   （`ref_list_mgr_svc.cpp:533`）。应用范式中 `uiIDRPicId` 取自解码器
   `DECODER_OPTION_IDR_PIC_ID`，并在检测到 IDR pic id 变化时把 `iLastCorrectFrameNum` 置 `-1`
   （`test/api/encode_decode_api_test.cpp:211-216`）。`uiIDRPicId` 不匹配时请求被静默忽略
   （只打日志），所以这是最常见的"请求了但没恢复"原因。
2. **标记周期决定 LTR 恢复的时延与可用锚点**。`iLtrMarkPeriod` 以 T0 帧为单位（30 表示约每
   30 个基础层帧才允许发起一次标记，30fps 且 `iTemporalLayerNum=1` 时约 1 秒；若启用时间层，
   T0 帧更稀疏，墙钟间隔更长）。标记还需要一个往返：编码器在某 T0 帧写 MMCO 标记 →
   接收端解码并经 `DECODER_OPTION_LTR_MARKED_FRAME_NUM` 上报 → 应用发
   `ENCODER_LTR_MARKING_FEEDBACK`（带相同 `iLayerId` 与 `uiIDRPicId`）→ 编码器确认
   `RECIEVE_SUCCESS`。会议开始后应先让每个订阅层跑通这个闭环（测试里 `iLtrPeriod=2` 只是为了
   加速测试，`test/api/ltr_test.cpp:46-49`）。
3. **在恢复动作对应的那次 `EncodeFrame()` 输出上逐条目核验**：
   - 硬恢复（按层 IDR）：应在 `sLayerInfo` 中看到 `uiSpatialId==damagedDid &&
     uiLayerType==VIDEO_CODING_LAYER && eFrameType==videoFrameTypeIDR`，
     且联播下伴随同 `did` 的 `NON_VIDEO_CODING_LAYER` SPS/PPS 条目；
     其他 `did` 的 VCL 条目应为 `P/Skip`（若出现 `IDR` 说明实际走了全层路径——检查
     `bSimulcastAVC` 与层号）。
   - LTR 参考替换：目标层 VCL 条目 `eFrameType` 仍为 `videoFrameTypeP`（除非触发兜底），
     码流中该帧 slice 头引用的长参考是已确认 LTR；其他层条目类型与尺寸应与常态一致。
   - 顶层 `pFbi->eFrameType` 为 `IPMixed` 是按层恢复的正常表现，不要据此重发请求。
4. **带宽账要按 `SLayerBSInfo` 条目求和**：`SFrameBSInfo.iFrameSizeInBytes` 是整个 AU
   （所有层）的总字节；判断"其他层带宽是否受影响"必须对每个 `uiSpatialId` 分别累加
   `pNalLengthInByte[0..iNalCount-1]`（范式同 `encToDecData`，
   `encode_decode_api_test.cpp:59-67`）。实测第 5 节给出了量级对照。
5. **路由账**：把每个 `SLayerBSInfo` 的字节按其 `uiSpatialId` 投递到对应订阅组；
   参数集条目在联播下带目标 `did`，必须随该层一起投递（否则该层新接收端/丢参数集的接收端
   无法解码 IDR）；在 SVC 下参数集条目 `uiSpatialId=0` 但内含全部层的 SPS/PPS/Subset-SPS，
   应作为公共参数集分发给所有 SVC 接收端（或按 SVC 协商的参数集策略处理）。

---

## 4. 调用方能否承诺"其他接收端画面与带宽不受影响"

### 4.1 承诺矩阵

| 部署 / 手段 | 其他层接收端的画面 | 其他层的带宽 | 同层其他订阅者 |
|---|---|---|---|
| 联播 + `ForceIntraFrame(true,k)`（k 合法） | **不受影响**：其他层编码状态、参考链、帧序不复位，输出仍为 P 序列（实测 `did=0` 帧类型与字节不变） | **不受影响**：其他层条目字节规模与常态一致（实测 89 B vs 常态 80–92 B） | 同层所有订阅者都会收到该层 IDR（画面一起刷新一次、承受该层 IDR 突发）；这是单流固有粒度 |
| 联播 + 健康 LTR 闭环的按层恢复 | **不受影响**：仅目标层下一 T0 帧换参考；不发 IDR | 其他层不变；目标层恢复帧为 P，体积通常远小于 IDR（实际大小取决于所选 LTR 与内容/码控） | 同层所有订阅者共享同一恢复帧；若只有一个接收端受损而编码器只有一条层流，恢复动作在编码侧无法区分同层订阅者 |
| SVC + 任意 `ForceIntraFrame`/IDR 请求 | **所有层接收端都收到 IDR AU**：每层参考列表重置、帧号/POC 归零、LTR 状态重置（`encoder.cpp:634-640` 的 IDR 分支），画面均经历一次关键帧刷新 | **所有层都出现 IDR 级突发**，另加公共参数集块；实测被请求的 `did=1` IDR 1222 B（其 P 约 188 B，≈6.5×），未被请求的 `did=0` 也从 P≈89 B 变为 IDR 429 B（≈4.8×） | 所有 SVC 订阅者 |
| SVC + 健康 LTR 按层参考替换 | 其他层参考链不变；目标层用确认 LTR 恢复 | 其他层条目不变；目标层为 P 帧 | 同层共享 |
| SVC 基础层（did=0）损伤后的任何恢复 | 若只对高层做 LTR，**无法修复基础层时间链与同 AU 层间预测依赖**；安全做法是全层 IDR | 全层突发 | 全部 |
| 每接收端独立编码器实例 | 可对单个实例 `ForceIntraFrame(true)`（单层配置），物理上只影响该接收端的流 | 仅该实例的输出 | 天然一对一 |

### 4.2 实测数据（本工作区库 `libopenh264.so.2.7.0`，2 空间层 320×180 + 640×360，
`RC_OFF_MODE`、`iTemporalLayerNum=1`、关场景检测、`uiIntraPeriod=0`，合成渐变内容；
数据用于验证**作用域与帧类型**，绝对字节随内容/码控变化，不构成码率基准）

实验程序对第 4 帧发出恢复请求，关键输出：

**A. SVC（`bSimulcastAVC=0`）+ `ForceIntraFrame(true, 1)`：**
```
frame 4: top=IDR layerNum=3 totalBytes=1702
  L[0] did=0 layerType=0(NON_VCL 参数集) frame=IDR nals=4 bytes=51
  L[1] did=0 layerType=1(VCL)          frame=IDR nals=2 bytes=429   ← 未请求的层也变 IDR
  L[2] did=1 layerType=1(VCL)          frame=IDR nals=1 bytes=1222  ← 请求的层
对照普通 P AU（frame 5）：did=0 P 89 B，did=1 P 188 B（total 277）
```

**B. 联播（`bSimulcastAVC=1`）+ `ForceIntraFrame(true, 1)`：**
```
frame 4: top=IPMixed layerNum=4 totalBytes=1334
  L[0] did=0 layerType=1(VCL) frame=P   nals=1 bytes=89    ← 其他层完全保持 P，尺寸如常
  L[1] did=1 layerType=0(SPS)  frame=IDR nals=1 bytes=19
  L[2] did=1 layerType=0(PPS)  frame=IDR nals=1 bytes=8
  L[3] did=1 layerType=1(VCL) frame=IDR nals=1 bytes=1218 ← 仅目标层 IDR
对照：frame 5 两层均 P（did=0 80 B，did=1 190 B）
```

**C. 联播 + `ForceIntraFrame(true, -1)`：** 第 4 帧 6 个条目，did=0/did=1 的 SPS/PPS/IDR
全部为 IDR（total 1693 B）——全层恢复对照。

**D. LTR 使能 + `ENCODER_LTR_RECOVERY_REQUEST{iLayerId=1, iLastCorrectFrameNum=-1}`：**
- 联播：第 4 帧与实验 B 完全同构（did=0 P 89 B；did=1 SPS/PPS/IDR，19+8+1218 B）。
- SVC：第 4 帧 `top=P layerNum=2`：did=0 P 98 B，did=1 P 756 B——**没有任何 IDR 条目**，
  证实 2.4 的 AU 帧类型决策约束。

**E. LTR 使能 + 合法帧号（参考替换分支，`iLastCorrectFrameNum=0, iCurrentFrameNum=2`）：**
- 联播与 SVC 下第 4 帧均保持 `top=P`；`did=0` 条目不变（89/98 B P），仅 `did=1` 的 VCL P 帧
  改变（合成内容下为 1607/1610 B，因锚定旧 LTR、残差较大；真实码控与内容下通常远小于 IDR 突发）；
  无参数集条目。作用域严格限定在目标层。

### 4.3 对"承诺"的严谨表述

- 在**联播 + 按层接口 + 正确路由**的组合下，调用方**可以**向其他接收端承诺：
  "恢复动作不会改变其他层码流的帧类型与参考依赖，其他层的瞬时带宽不出现关键帧级突发"。
  代码与实测支持这一承诺；需要把路由、层号合法性、请求时序作为调用方的前置条件写进协议。
- 在 **SVC 模式**下，调用方**不能**作出该承诺：当前实现把 IDR 恢复定义为全 AU/全层动作，
  且层间预测带来同 AU 依赖。即使走 LTR 参考替换可以收敛编码器内部作用域，也仍需应用层
  保证反馈闭环健康；一旦闭环缺失触发兜底，会退回全层 IDR。
- 还有两个与编码库无关、但决定承诺边界的事实：
  1. **同层多接收端共享一条编码流时，恢复粒度是"层"不是"接收端"**。要做到接收端级隔离，
     需要 per-receiver 编码器实例（或在 SFU 上做转码/独立联播流）。
  2. 网络层拥塞、SFU 转发策略、FEC/重传等不在 OpenH264 编码作用域内；本报告的"带宽不受影响"
     仅指**编码器产出的其他层码流字节**。

---

## 5. 符合现有编码依赖的请求策略（建议落地）

### 5.1 架构选型

- **方案一（推荐，直接满足"只恢复受损接收层"）：多层联播**
  `SEncParamExt.bSimulcastAVC = true`，按会议需要配置 2–4 个分辨率/码率的空间层
  （每层 `iVideoWidth/iVideoHeight/iSpatialBitrate/fFrameRate` 独立，参照
  `EncUT_EncoderExt.cpp:725-732` 的等比配置），`iTemporalLayerNum` 按需（≤4）。
  媒体面把 `SFrameBSInfo.sLayerInfo` 按 `uiSpatialId` 拆成 N 条独立 AVC 流分发，
  每个订阅层的接收端用独立 `ISVCDecoder`（范式：`TestOneSimulcastAVC`）。
  这样"层"就是天然的恢复隔离域，`ForceIntraFrame(true, damagedDid)` 是库内已实现、
  有单测覆盖、实测精确的单层恢复。
- **方案二：保留 SVC 可伸缩流**（需要层间预测压缩率或单流分层订阅时）：
  - 把 IDR 恢复视为**会议级事件**：任一接收端报告需要 IDR（解码器返回 `dsNoParamSets`
    等参数集丢失，或应用判定必须硬刷新）时，调用 `ForceIntraFrame(true)`（全层），
    并通过信令通知所有层订阅端"下一 AU 为全层 IDR、请准备接收参数集"，同时在带宽规划上
    预留所有层同时 IDR 的突发（可用 `iIdrBitrateRatio` 影响 IDR 目标码率，
    `codec_app_def.h:594`）。
  - 对**仅参考链损伤、参数集完好**的增强层，优先使用 LTR 按层恢复（见 5.2），
    不要使用 `iLastCorrectFrameNum=-1` 的高层 IDR 兜底（在 SVC 多层下不生效，见 2.4）。
  - 依赖闭包规则：`did=0` 基础层损伤 → 全层 IDR（基础层是所有增强层同 AU 层间预测的源）；
    `did=k>0` 增强层损伤且其依赖的低层同一 AU 数据完好 → 可对 `k` 走 LTR；
    若损伤涉及低层 NAL，按最低受损 `did` 触发全层 IDR。
- **方案三（最强隔离）：每个接收端（或每个转发出口）一个编码器实例**，单空间层配置
  （与 `module/gmp-openh264.cpp` 的单流形态一致）。此时 `ForceIntraFrame(true)` 天然只影响
  该接收端，代价是编码算力与码率冗余随接收端数线性增长，适合小规模会议或 SFU 转码架构。

### 5.2 LTR 闭环策略（带宽敏感的恢复，两种模式均适用）

1. 初始化时 `bEnableLongTermReference=true`、`iLTRRefNum` 用库固定值（视频内容
   `LONG_TERM_REF_NUM=2`，屏幕内容 `LONG_TERM_REF_NUM_SCREEN`，由 `WelsEncoderApplyLTR`
   强制设置，`encoder_ext.cpp:4481-4525`；API 注释也说明"LTR number is fixed to be 2"，
   `codec_app_def.h:127`），并按网络 RTT 与帧速率设置 `iLtrMarkPeriod`
   （建议略大于"标记帧到反馈回来"所跨越的 T0 帧数，默认 30 可先验证闭环）。
2. 每个层（联播下即每条独立流）维护独立的 `SLTRRecoverRequest` / `SLTRMarkingFeedback`
   状态与 `uiIDRPicId` 跟踪；解码侧对每层解码器分别轮询 LTR 标记选项，收到标记即回灌
   `ENCODER_LTR_MARKING_FEEDBACK`（字段照 `LTRMarkFeedback()` 范式填 `iLayerId`）。
3. 损伤检测沿用仓库参考逻辑 `IsKeyFrameLost()`（`encode_decode_api_test.cpp:203-231`）：
   - `hr & dsNoParamSets`（参数集丢失）→ IDR 级恢复：联播下可
     `ForceIntraFrame(true, damagedDid)`（若参数集是该层专属，只刷该层即可）；
     SVC 下 `ForceIntraFrame(true)` 全层。
   - 参考丢失（T0 帧出错/`dsRefLost`）→ 填 `SLTRRecoverRequest`：
     `uiFeedbackType=LTR_RECOVERY_REQUEST`、`iLayerId=damagedDid`、
     `uiIDRPicId=解码器 DECODER_OPTION_IDR_PIC_ID`、
     `iCurrentFrameNum=解码器 DECODER_OPTION_FRAME_NUM`、
     `iLastCorrectFrameNum=应用维护的最后正确帧号`（IDR 切换时按范式置 `-1`），
     经 `SetOption(ENCODER_LTR_RECOVERY_REQUEST,...)` 发出。
4. 发出后在随后 1–2 个 `EncodeFrame()` 输出上核验：目标层是否保持 P 且引用恢复 LTR；
   若 `EncodeFrame` 返回 `cmUnknownReason`（`ENC_RETURN_CORRECTED` 兜底路径）或目标层出现 IDR，
   说明 LTR 锚点不可用，应降级为该层（联播）或全层（SVC）IDR。
5. 不要对同一层在一个 GOP 内重复发恢复请求；`FilterLTRRecoveryRequest` 用
   `iLastRecoverFrameNum` 做去重/恢复失败判定（`ref_list_mgr_svc.cpp:540-545`），
   应用层也应做请求节流，避免与自动标记周期互相干扰。

### 5.3 调用时序与输出核验伪代码（联播按层硬恢复）

```cpp
// 初始化：bSimulcastAVC=true，iSpatialLayerNum=N，每层分辨率/码率独立
encoder->InitializeExt(&param);

// 媒体线程：每帧编码后按层分发
int rv = encoder->EncodeFrame(&srcPic, &fbi);
for (int i = 0; i < fbi.iLayerNum; ++i) {
  const SLayerBSInfo& L = fbi.sLayerInfo[i];
  route(L.uiSpatialId, L.uiLayerType, L.pBsBuf, /*length*/ sumNal(L));
  // 建议记录：L.uiSpatialId -> 本帧 eFrameType、字节数、uiTemporalId
}

// 某接收端（订阅 did=k）报告其解码层损伤、且判定需要硬刷新：
encoder->ForceIntraFrame(/*bIDR=*/true, /*iLayerId=*/k);   // C++ API；k < iSpatialLayerNum

// 下一帧 EncodeFrame 的输出中断言作用域：
//   存在 uiSpatialId==k 的 VIDEO_CODING_LAYER 且 eFrameType==videoFrameTypeIDR；
//   所有 uiSpatialId!=k 的 VIDEO_CODING_LAYER 均为 P/Skip（非 IDR）。
// 若顶层 fbi.eFrameType == videoFrameTypeIPMixed，属预期，不要据此重试。
```

C/C++ 混合或经 vtable/其他语言绑定时：
- 层定向硬恢复无法经 C vtable 的 `ForceIntraFrame(bool)` 完成；应升级为 C++ 链接使用带
  `iLayerId` 的虚函数，或部署上改为"每接收端独立编码器实例 + C 接口全层 ForceIntraFrame"。
- LTR 通道的 `SetOption(ENCODER_LTR_RECOVERY_REQUEST, &req)` 在 C vtable 上可用，
  且 `SLTRRecoverRequest.iLayerId` 可指定层；但如上所述，SVC 下其 IDR 兜底子路径不可靠，
  参考替换子路径依赖反馈闭环。

### 5.4 给信令/带宽管理的建议

- 恢复请求应携带"受损层标识 + 该接收端已正确收到的最后帧号/IDR pic id"，编码器侧的层号
  必须与媒体分发层号使用同一套 `did` 编号（建议在会议信令中直接约定为 OpenH264 的
  `uiSpatialId/dependency_id`，不要另建一套层映射）。
- 对按层 IDR 的带宽突发做准入：单层 IDR 体积经验上可达该层 P 帧的数倍至十余倍（取决于内容、
  QP 与 `iIdrBitrateRatio`），应在该层的发送带宽预算/拥塞控制中预留 IDR 余量；
  其他层预算不受影响（联播隔离时）。
- 在 SVC 模式下，任何恢复请求都应按"全场 IDR"做带宽与抖动预算，并通过信令通知所有订阅端
  预期关键帧到达；不要向其他接收端作出"无感恢复"的承诺。

---

## 6. 分析的验证方式与复现说明

- 静态分析覆盖：公共 API（`codec/api/wels/codec_api.h`、`codec_app_def.h`、`codec_def.h`）、
  编码器 plus 层（`codec/encoder/plus/src/welsEncoderExt.cpp`）、核心编码链路
  （`codec/encoder/core/src/encoder_ext.cpp`、`encoder.cpp`、`ref_list_mgr_svc.cpp`、
  `wels_preprocess.cpp`、`svc_encode_slice.cpp`）、参数与上下文
  （`param_svc.h`、`encoder_context.h`、`wels_const.h`）、解码器反馈
  （`codec/decoder/plus/src/welsDecoderExt.cpp`、`decoder_core.cpp`）以及仓库自带测试与
  应用范式（`test/encoder/EncUT_EncoderExt.cpp`、`test/api/encode_decode_api_test.cpp`、
  `test/api/ltr_test.cpp`、`test/api/c_interface_test.c`、`module/gmp-openh264.cpp`）。
- 动态验证：用仓库根目录已构建的 `libopenh264.so.2.7.0`（与源码同版本 2.7.0.2610）编译
  两个最小 C++ 探针，构造 2 空间层（320×180 / 640×360）、`RC_OFF_MODE`、单线程、
  单层时间层、无周期 IDR，分别执行：
  1. SVC/联播 × `ForceIntraFrame(true, 1|-1)` 的输出层类型与字节对账（结果见 4.2 A–C）；
  2. LTR 使能 × 按层 `ENCODER_LTR_RECOVERY_REQUEST`（`iLastCorrectFrameNum=-1` 与
     合法帧号两种）在 SVC/联播下的输出对账（结果见 4.2 D–E 与 2.4）。
  实测结果与源码分支逻辑、仓库单测/测试夹具的预期完全一致。探针为分析期间的临时文件，
  未作为仓库交付物保留。

---

## 7. 关键代码索引

| 主题 | 位置 |
|---|---|
| 带层参数的强制 IDR API | `codec/api/wels/codec_api.h:319-323` |
| C vtable 的 ForceIntraFrame（无层参数） | `codec/api/wels/codec_api.h:489` |
| LTR 请求/反馈结构与选项 | `codec/api/wels/codec_app_def.h:124-127,227-263` |
| 空间层参数与 `bSimulcastAVC` | `codec/api/wels/codec_app_def.h:540-598` |
| 输出层信息结构（uiSpatialId/eFrameType） | `codec/api/wels/codec_app_def.h:626-654` |
| `ForceCodingIDR` 作用域门控 | `codec/encoder/core/src/encoder_ext.cpp:3048-3081` |
| ForceIntraFrame 实现 | `codec/encoder/plus/src/welsEncoderExt.cpp:491-504` |
| LTR 恢复请求过滤（三分支） | `codec/encoder/core/src/ref_list_mgr_svc.cpp:517-562` |
| LTR 标记反馈过滤 | `codec/encoder/core/src/ref_list_mgr_svc.cpp:563-589` |
| LTR 标记周期判断与 MMCO 写入 | `codec/encoder/core/src/ref_list_mgr_svc.cpp:466-515` |
| 参考列表更新/周期计数/IDR 后 LTR 初始化 | `codec/encoder/core/src/ref_list_mgr_svc.cpp:353-431` |
| 恢复时按确认 LTR 选参考 | `codec/encoder/core/src/ref_list_mgr_svc.cpp:594-646` |
| 帧类型决策（按层标志） | `codec/encoder/core/src/encoder.cpp:335-407` |
| IDR 初始化清标志/复位帧序 | `codec/encoder/core/src/encoder.cpp:281-333` |
| 主编码循环：SVC 单次决策 vs 联播逐层决策 | `codec/encoder/core/src/encoder_ext.cpp:3518-3558` |
| 层间参考链 `pRefLayer` 交换 | `codec/encoder/core/src/encoder_ext.cpp:2799-2805,4080-4083` |
| 层间预测模式切换 | `codec/encoder/core/src/svc_encode_slice.cpp:722-739` |
| SVC 参数集写入（全层 id 递增） | `codec/encoder/core/src/encoder_ext.cpp:3133-3163` |
| 联播单层 SPS/PPS 写入 | `codec/encoder/core/src/encoder_ext.cpp:3166-3250` |
| 顶层 IPMixed 聚合 | `codec/encoder/core/src/encoder_ext.cpp:4144-4151` |
| LTR 每層状态数组分配 | `codec/encoder/core/src/encoder_ext.cpp:1690-1694` |
| 默认参数（Simulcast=false、LTR 关、周期 30） | `codec/encoder/core/inc/param_svc.h:134-173` |
| 按层 ForceIntraFrame 单测 | `test/encoder/EncUT_EncoderExt.cpp:709-765` |
| 联播按 uiSpatialId 分流+每层解码器范式 | `test/api/encode_decode_api_test.cpp:124-201` |
| 应用层丢失判定/LTR 请求/反馈范式 | `test/api/encode_decode_api_test.cpp:203-267` |
| 按 dependency_id 过滤 NAL | `test/api/encode_decode_api_test.cpp:269-314` |
| LTR 端到端测试 | `test/api/ltr_test.cpp:33-160` |

---

## 8. 一句话结论

**在当前 OpenH264 代码中，"一次恢复只影响受损接收层"不是默认 SVC 模式能提供的语义：
`ForceIntraFrame` 的层参数在 SVC 层间预测下被显式忽略、必然全层 IDR；只有切到
`bSimulcastAVC=true` 联播并按 `uiSpatialId` 路由时，按层 `ForceIntraFrame(true, did)`
（或闭环健康的按层 LTR 参考替换）才能在编码器输出层面把画面刷新与带宽突发严格限制在目标层；
SVC 部署下应把 IDR 恢复按全场事件处理，仅用 LTR 路径做单层参考恢复，并对基础层损伤执行
依赖闭包式的全层恢复。**
