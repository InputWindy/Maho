# RenderPostProcessAcesTsr_UE56_DISTILL

> 参考版本：UE 5.6。所有 `Engine/...` 路径相对 UE 引擎根；`Plugins/...`、`docs/...` 相对本仓库根。
>
> 本报告记录 UE 5.6 源码分析得出的架构与数学公式，行号以参考版本 UE 5.6 为准。
>
> 本文不重复 `docs/ue_distill/RenderMotionVectorsTsr_UE56_DISTILL.md` 已给出的速度生成/编码、运动矢量与 TSR 拒绝细节；重合处只引用其结论，并把本文重点放在 **Bloom 能量、Histogram/EyeAdaptation、ACES/Film/LUT、真低分 TSR 的输入/输出映射与 Jitter** 上。

## 1. 工业实践总览与模块入口索引

### 1.1 一句话架构

UE 5.6 的后处理不是“四个独立滤镜”，而是四条共享同一张 HDR SceneColor 的约束链：

1. **Bloom**：`BloomSetup` 只做曝光域阈值/局部曝光，真正的金字塔是 `FTextureDownsampleChain` + **归一化的可分离 Gaussian 各向同性滤波**，质量档只决定级数和尺寸/染色；另有 **FFT Bloom** 走卷积核能量拆分（5.6 中唯一显式的中心/散射能量守恒路径）。
2. **Auto Exposure**：默认走 **atomic 64-bin 直方图**（`r.Histogram.UseAtomic=1`），先按面积/人像 mask 归一化成像素权重，再在 **log2 亮度域** 对 `LowPercent..HighPercent` 做部分 bin 剔除；目标曝光是 `白点亮度 → 18% 中灰`，眼适应在 log2 域做非对称指数/线性混合，`bCameraCut`/无效范围用 `ForceTarget` 直接收敛。
3. **ACES Filmic + 3D LUT**：SDR 路径的 `FilmToneMap`（ACES RRT 的 glow/red modifier + 0.88/0.55/0.26/0/0.04 toe/shoulder）**在 CombineLUT 里求值**，结果和设备 OETF 一起写进 LUT；ToneMap pass 只做 log/PQ 编码采样。`BlueCorrection`、`ExpandGamut`、ColorCorrectAll（AP1 的 Saturation/Contrast/Gamma/Gain/Offset 与 SMH 混合）全部属于 **LUT 生成阶段**，不是 ToneMap PS 的逐像素数学。
4. **TSR**：低分只作用于 **输入 SceneColor / SceneDepth / SceneVelocity**；历史、Guide、Metadata、Reprojection Field 与输出都在 **OutputRect**（历史 100%/200% 输出分辨率），由 `UpdateHistory` 在输出分辨率做真实重建。Jitter 是 `Halton(2,3)-0.5`，周期随 `InputRect/OutputRect` 比例放大并吸附到 TSR 专用素数；3x3 最近深度在 Reverse-Z 下用“打包整数 `max`”一次选出。

### 1.2 阅读前必须先纠正的任务前提

| 任务表述 | UE 5.6 实际源码 |
|---|---|
| `PostProcessBloomSetup.usf`、`PostProcessUpsample.usf`、`PostProcessWeightedSampleSum.usf` 是 5.6 的 Bloom 源文件 | 这三个文件在UE 5.6 **不存在**。5.6 实际是 `Engine/Shaders/Private/PostProcessBloom.usf`（Setup）、`Engine/Shaders/Private/PostProcessDownsample.usf`（4-tap 降采样）、`Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessWeightedSampleSum.cpp`（CPU 生成 Gaussian 核，shader 是 `Engine/Shaders/Private/FilterPixelShader.usf`）。 |
| Bloom 用 Karis 平均预过滤 + 13-tap 降采样 + tent 能量守恒升采样 | 5.6 的 SOG Bloom **不使用 Karis 平均，也不使用 13-tap/tent**。预过滤是 4-tap bilinear 的 **4x4 box**；升采样不是独立 pass，而是每级 **可分离 Gaussian 的横向/纵向两 pass**，纵向 pass 用 `Additive` 累加上一级。Karis 权重在UE 5.6 只出现在 **移动端 in-pass Bloom 的 2x2 quad reduction**（`Engine/Shaders/Private/PostProcessTonemap.usf:893-936`）与 **TSR 历史 HDR 权重**（`Engine/Shaders/Private/TemporalSuperResolution/TSRColorSpace.ush:162-238`）。 |
| Bloom 有 soft-knee 阈值 | 5.6 桌面 SOG 路径没有 `BloomKnee`：阈值是 `saturate((Luma*ExposureScale - Threshold)*0.5)` 的固定 2.0 宽度线性 ramp（`PostProcessBloom.usf:58-64`）；`BloomSetup` 的 `BloomThreshold` 默认 `-1.0` 仅是“禁用阈值、复用 SceneDownsampleChain”的哨兵（`Scene.cpp:423`、`PostProcessing.cpp:1494-1528`）。 |
| Bloom mip 链自适应终止 | SOG 链固定 6 级（`SceneDownsampleChain.Init(..., 6, ...)`、`BloomDownsampleChain.Init(..., EBloomQuality::MAX, ...)`），终止条件是固定的 `max(1, ceil(extent/2))`，不是按尺寸自动停止（`PostProcessing.cpp:1381-1394`、`1526`；`PostProcessDownsample.cpp:215-243`；`ScreenPass.inl:5-11`）。FFT 的核求和循环才按 `X>1 && Y>1` 动态停止（`PostProcessFFTBloom.cpp:512-545`）。 |
| 直方图默认走 `PostProcessHistogram.usf` / `PostProcessHistogramReduce.usf` | 5.6 默认 `r.Histogram.UseAtomic=1`，走 `Engine/Shaders/Private/Histogram.usf` 的 `MainAtomicCS`（输入行式 LDS 直方图 + 原子写 R32_UINT）和 `HistogramConvertCS`；`PostProcessHistogram.usf`/`Reduce` 是 legacy 路径（`PostProcessHistogram.cpp:16-19`、`447-473`；`Histogram.usf:295-435`）。 |
| TSR 用 YCoCg 方差裁剪（`mu ± k sigma`） | 5.6 TSR 不用 YCoCg，也不做方差裁剪；它使用 **GCS/SMCS**（`LinearToGCS`/`GCSToSMCS`）和 3x3 包围盒 + 误差扩张的 shading rejection。方差裁剪只存在于 `Engine/Shaders/Private/TemporalAA.usf`，且默认不启用。Maho 当前 TSR 的 YCoCg+Karis 方差裁剪是 TAA 机制的迁移，不能称为 5.6 TSR 等价（见 `TSRColorSpace.ush:58-159`、`TSRShadingAnalysis.ush:458-590`）。 |
| TSR 的 3x3 最近深度用满 3x3 九个点 | TSR 确实加载完整 3x3，但 `FindClosestDepthOffset` 只比较 **中心 + 两对正交通道**：`kPairOffsets[0]=(1,0)` 与 `kPairOffsets[2]=(0,1)`，循环 `i=0; i<4; i+=2`；对角点不参与最近深度选择，只参与深度 bilateral/协方差（`TSRDepthVelocityAnalysis.ush:270-322`、`TSRKernels.ush:79-84`）。 |
| LUT 域用 `LinearToLogC` / `LogToLin` | 5.6 函数名是 **`LinToLog` / `LogToLin`**（`Engine/Shaders/Private/GammaCorrectionCommon.ush:78-110`）；参数是固定 `LinearRange=14`、`LinearGrey=0.18`、`ExposureGrey=444`、`1023`，采样坐标是 `LUTEncodedColor * (N-1)/N + 0.5/N`（`PostProcessTonemap.usf:310-345`、`PostProcessTonemap.cpp:1731-1734`）。 |
| Blue Correction / AP1 Color Grading 在 ToneMap PS 里 | `BlueCorrection`、`ExpandGamut`、`ToneCurveAmount` 和 `ColorCorrectAll` 均在 `Engine/Shaders/Private/PostProcessCombineLUTs.usf` 的 LUT 生成阶段；ToneMap PS 只做 3D/2D LUT 查询与设备输出（`PostProcessCombineLUTs.usf:229-343`）。 |
| TSR 的 Halton 周期固定 8/16 | TSR 的实际采样数先强制为 8，再在 `TemporalUpscale` 分支按 `1/EffectivePrimaryResolutionFraction²` 放大并吸附到素数；投影偏移是 `(+2*Jx/W, -2*Jy/H)` 的 NDC 偏移（`SceneVisibility.cpp:10083-10127`、`10158-10280`）。 |
| 全部 TSR 历史是低分 | 低分的是 **输入 SceneColor/Depth/Velocity**；TSR 的 `History.ColorArray/Guide/Metadata/Moire/Coverage` 都在输出分辨率（默认 100%，Epic/Cinematic 可 200%），`UpdateHistory` 以 `HistorySize` 调度（`TemporalSuperResolution.cpp:1838-1968`、`2060-2110`、`3066-3071`、`3234-3317`）。 |

### 1.3 入口索引（按执行顺序）

#### 1.3.1 Bloom

| 阶段 | 入口 | 关键行 |
|---|---|---|
| 阈值/局部曝光 Setup（PS/CS，Permutation `USE_LOCAL_EXPOSURE`、`USE_THRESHOLD`） | `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessBloomSetup.cpp`；`Engine/Shaders/Private/PostProcessBloom.usf` | `PostProcessBloomSetup.cpp:28-41,43-63,120-185`；`PostProcessBloom.usf:27-67,89-108` |
| 曝光度与 18% 中灰 | `PostProcessBloom.usf` | `:27-35`（`EyeAdaptationBuffer.xw`）；`ExposureScale = .x` |
| 质量档/Stage 映射 | `PostProcessBloomSetup.cpp` | `:187-195,197-276` |
| SOG 降采样链（4-tap/低质量 1-tap，ceil、最小 1） | `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessDownsample.cpp`；`PostProcessDownsample.usf` | `PostProcessDownsample.cpp:93-162,195-243`；`.usf:34-68` |
| Gaussian 核生成（高斯+Cross、双线性配对、归一化） | `PostProcessWeightedSampleSum.cpp` | `:22-53,94-116,138-187,189-203` |
| Gaussian 横/纵横 pass 选择与 Additive | `PostProcessWeightedSampleSum.cpp`；`FilterPixelShader.usf` | `:467-564`；`.usf:174-201` |
| Bloom 质量/Stage/合成循环 | `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessing.cpp` | `:923-949,1381-1394,1437-1532` |
| FFT Bloom 能量/卷积 | `PostProcessFFTBloom.cpp`；`Engine/Shaders/Private/Bloom/*.usf` | `PostProcessFFTBloom.cpp:234-236,398-501,503-569,857-917`；`BloomFinalizeApplyConstants.usf:22-41` |
| 移动端 in-pass 2x2 Karis + R11G11B10F 打包 | `PostProcessTonemap.usf` | `:133-156,893-936` |
| 与 ToneMap 的合成（`SceneColorTint * SceneColorApplyParamaters[0]`） | `PostProcessTonemap.usf` | `:597-601,705-746` |

#### 1.3.2 Histogram / EyeAdaptation

| 阶段 | 入口 | 关键行 |
|---|---|---|
| 64-bin 定义与 log 域位置/反变换 | `Engine/Shaders/Private/PostProcessHistogramCommon.ush` | `:54-88`；`HISTOGRAM_SIZE=64` |
| 百分位 log 均值、目标曝光换算 | `PostProcessHistogramCommon.ush` | `:116-169` |
| 非对称眼适应（指数/线性/ForceTarget） | `PostProcessHistogramCommon.ush` | `:171-219` |
| legacy 直方图（block 归约 8x8x4） | `Engine/Shaders/Private/PostProcessHistogram.usf` | `:72-253` |
| legacy 行归约（第二行携带旧曝光） | `Engine/Shaders/Private/PostProcessHistogramReduce.usf` | `:21-47` |
| 默认 atomic 直方图（64 线程/行 + 64-bit 模拟） | `Engine/Shaders/Private/Histogram.usf` | `:155-181,295-386,390-435` |
| 直方图/适应资源与调度 | `PostProcessHistogram.cpp`、`PostProcessEyeAdaptation.cpp` | `PostProcessHistogram.cpp:241-334,337-444,447-473`；`PostProcessEyeAdaptation.cpp:825-876` |
| EyeAdaptationCS 与 Basic 路径 | `PostProcessEyeAdaptation.cpp`、`PostProcessEyeAdaptation.usf` | `.cpp:800-823,945-1031`；`.usf:170-198,229-247,250-263,305-365` |
| 参数生成（EV100、LuminanceMax、Speed/M、ForceTarget） | `PostProcessEyeAdaptation.cpp` | `:224-237,294-375,377-565,1197-1307` |
| 默认属性（百分比、EV 窗口、速度） | `Engine/Source/Runtime/Engine/Private/Scene.cpp` | `:457-487` |

#### 1.3.3 ACES / Film / LUT

| 阶段 | 入口 | 关键行 |
|---|---|---|
| AP0/AP1/sRGB 矩阵、Bradford CAT、Glow/Hue 辅助 | `Engine/Shaders/Private/ACES/ACESCommon.ush` | `:17-124,140-164,199-231,234-300` |
| ACES 1.3 RRT/ODT sweeteners 与 HDR 输出 | `Engine/Shaders/Private/ACES/ACES_v1.3.ush` | `:850-953,1026-1069` |
| `FilmToneMap`（RRT glow/red modifier + toe/shoulder） | `Engine/Shaders/Private/TonemapCommon.ush` | `:142-311` |
| `FilmToneMapInverse`（局部曝光使用） | `TonemapCommon.ush` | `:313-343` |
| LUT 生成（中性格点→log/PQ→WB→AP1→Expand→ColorCorrect→Blue→Film） | `Engine/Shaders/Private/PostProcessCombineLUTs.usf` | `:88-140,159-343` |
| LUT 设备编码分支（sRGB/Rec709/ACES/PQ/Linear） | `PostProcessCombineLUTs.usf` | `:342-422` |
| LUT 采样与 sRGB OETF 的归属 | `PostProcessTonemap.usf` | `:297-345,740-766` |
| LUT 大小/格式/缓存/参数上传 | `PostProcessTonemap.cpp`、`PostProcessCombineLUTs.cpp`、`ScenePrivate.h` | `PostProcessTonemap.cpp:1610,1665-1669,1705-1734`；`PostProcessCombineLUTs.cpp:37-58,150-202,530-600`；`ScenePrivate.h:1575-1600` |
| LUT 域 log 编解码 | `Engine/Shaders/Private/GammaCorrectionCommon.ush` | `:78-110` |
| `FPostProcessSettings` 默认值（Film/Blue/Expand/ToneCurve） | `Scene.cpp` | `:372-416` |

#### 1.3.4 TSR

| 阶段 | 入口 | 关键行 |
|---|---|---|
| 输入/输出矩形、历史倍率、格式 | `TemporalSuperResolution.cpp` | `:1830-1968,2060-2110` |
| 参数/常量/默认 pass config | `TemporalSuperResolution.cpp`、`TemporalAA.h` | `.cpp:43-130,1740-1744,1797`；`.h:230-274` |
| 低分输入→输出像素坐标 + Jitter | `TemporalSuperResolution.cpp`、`TSRUpdateHistory.usf` | `.cpp:2016-2033,3059-3064`；`.usf:660-700` |
| ClearPrevAtomics | `TemporalSuperResolution.cpp`、`TSRClearPrevTextures.usf` | `.cpp:2263-2289`；`.usf:18-45` |
| DilateVelocity（Reverse-Z 最近深度打包 + 速度） | `TSRDilateVelocity.usf`、`TSRDepthVelocityAnalysis.ush`、`TSRKernels.ush` | `TSRDilateVelocity.usf:177-263`；`TSRDepthVelocityAnalysis.ush:256-322`；`TSRKernels.ush:79-84` |
| History Guide 重投影/Decimate | `TemporalSuperResolution.cpp`、`TSRDecimateHistory.usf` | `.cpp:2509-2599` |
| Shading rejection（GCS/SMCS、包围盒、有效性） | `TSRRejectShading.usf`、`TSRShadingAnalysis.ush`、`TSRColorSpace.ush` | `TSRRejectShading.usf:390-393,676-695,826-873`；`TSRShadingAnalysis.ush:458-590`；`TSRColorSpace.ush:58-159` |
| UpdateHistory（输入重建、CatmullRom5、权重、NaN 钳制） | `TSRUpdateHistory.usf` | `:38-56,263-384,939-1055,1109-1168,1171-1344` |
| ResolveHistory（200% 历史→输出） | `TemporalSuperResolution.cpp`、`TSRResolveHistory.usf` | `.cpp:3234-3317`；`.usf:245-386` |
| 相机 cut/历史失效 | `TemporalSuperResolution.cpp` | `:1898-1903,2114-2129,3083-3090` |
| Jitter 周期与投影 NDC 偏移 | `SceneVisibility.cpp`、`SceneView.h` | `SceneVisibility.cpp:10083-10127,10158-10282`；`SceneView.h:601-615` |

### 1.4 关键默认值与 CVar（本次实际读取）

| 子系统 | 名称 | 值 | 出处 |
|---|---|---|---|
| Bloom | `r.BloomQuality` | `5`（Q5） | `Engine/Source/Runtime/Core/Private/HAL/ConsoleManager.cpp:3917-3922`；Renderer 端 clamp `PostProcessBloomSetup.cpp:187-195` |
| Bloom | `r.Bloom.Cross` | `0.0` | `PostProcessBloomSetup.cpp:18-26` |
| Bloom | `r.Filter.LoopMode` / `r.Filter.SizeScale` / `r.FastBlurThreshold` | `0` / `1.0` / `7.0` | `PostProcessWeightedSampleSum.cpp:22-53` |
| Bloom | `r.PostProcessing.QuarterResolutionDownsample` / `.DownsampleQuality` / `.DownsampleChainQuality` | `0` / `0` / `1` | `PostProcessing.cpp:199-217` |
| Bloom | `FPostProcessSettings`：Method/Intensity/Threshold/SizeScale | `BM_SOG` / `0.675` / `-1.0` / `4.0` | `Scene.cpp:420-425` |
| Bloom | 6 级 Size（Bloom1..Bloom6） | `0.3,1.0,2.0,10.0,30.0,64.0` | `Scene.cpp:426-437` |
| Exposure | `r.Histogram.UseAtomic` | `1`（默认 atomic） | `PostProcessHistogram.cpp:16-19` |
| Exposure | `r.EyeAdaptation.ExponentialTransitionDistance` | `1.5` | `PostProcessEyeAdaptation.cpp:46-51` |
| Exposure | `r.EyeAdaptation.LensAttenuation` | `0.78` | `PostProcessEyeAdaptation.cpp:62-66` |
| Exposure | `r.EyeAdaptation.BlackHistogramBucketInfluence` | `0.0` | `PostProcessEyeAdaptation.cpp:68-74` |
| Exposure | `r.AutoExposure.LuminanceMethod` | `0`（uniform 权重） | `PostProcessEyeAdaptation.cpp:83-89` |
| Exposure | 直方图 size | `64` | `PostProcessHistogramCommon.ush:86-88`；`PostProcessHistogram.cpp:94-97` |
| Exposure | `AutoExposureLowPercent` / `HighPercent` | `10.0` / `90.0`（代码再 clamp 到 1..99%） | `Scene.cpp:459-460`；`PostProcessEyeAdaptation.cpp:391-392` |
| Exposure | `AutoExposureSpeedUp` / `SpeedDown` | `3.0` / `1.0`（F-stop/s） | `Scene.cpp:484-485` |
| Exposure | 非扩展亮度范围：Min/MaxWhite、LogMin/Max | `0.03`/`8.0`；`-8`/`4` | `Scene.cpp:472-478` |
| Exposure | 扩展亮度范围：EV100 Min/Max、Log | `-10`/`20`；`-10`/`20` | `Scene.cpp:464-471` |
| ACES/LUT | `r.LUT.Size` | `32` | `PostProcessCombineLUTs.cpp:37-41` |
| ACES/LUT | `r.Color.Grading` / `r.LUT.UpdateEveryFrame` / `r.PostProcess.VolumeLUT` | `1` / `0` / `1` | `PostProcessCombineLUTs.cpp:43-58` |
| ACES/LUT | `r.HDR.Aces.Version` | `1`（ACES 1.3） | `Engine/Source/Runtime/RenderCore/Private/RenderCore.cpp:456-461`；`PostProcessCombineLUTs.cpp:595-596` |
| ACES/LUT | `WhiteTemp`/`WhiteTint`；`BlueCorrection`/`ExpandGamut`/`ToneCurveAmount` | `6500`/`0`；`0.6`/`1.0`/`1.0` | `Scene.cpp:372-374,405-407` |
| ACES/LUT | FilmSlope/Toe/Shoulder/BlackClip/WhiteClip | `0.88`/`0.55`/`0.26`/`0.0`/`0.04` | `Scene.cpp:411-416` |
| TSR | `r.TSR.History.SampleCount` | `16.0`（clamp 8..32） | `TemporalSuperResolution.cpp:43-51,1797` |
| TSR | `r.TSR.History.ScreenPercentage` | `100.0`（clamp 1..2 倍） | `TemporalSuperResolution.cpp:52-61,1921-1945` |
| TSR | `r.TSR.History.R11G11B10` / `.UpdateQuality` | `1` / `3`（Epic） | `TemporalSuperResolution.cpp:62-76,1740-1744` |
| TSR | `r.TSR.ShadingRejection.SampleCount` | `2.0` | `TemporalSuperResolution.cpp:121-127` |
| TSR | `r.TSR.Velocity.WeightClampingSampleCount` / `PixelSpeed` | `4.0` / `1.0` | `TemporalSuperResolution.cpp:285-306` |
| TSR | `r.TemporalAASamples` / `r.TemporalAAScaleSamples` | `8` / `1` | `SceneVisibility.cpp:372-378` |
| TSR | `r.TSR.16BitVALU`（Vulkan 实际不可用） | `1`，但 `Supports16BitVALU` 在 Vulkan 返回 `Unsupported` | `TemporalSuperResolution.cpp:97-111,458-466` |

> 说明：Renderer 中的 `r.BloomQuality` 默认值来自 Core 的 ConsoleManager；`r.LUT.Size` 是 `ECVF_Scalability`，移动端/画质组可能覆盖它，不能假设所有平台都是 32。`r.TSR.History.ScreenPercentage` 的实际值由 `sg.AntiAliasingQuality` 的 scalability 组决定，默认 100，Epic/Cinematic 可为 200（`TemporalSuperResolution.cpp:52-61` 的说明）。

## 2. 核心架构、Pass 管线阶段与数据流图

### 2.1 Bloom：SOG Gaussian 路径

```
SceneColor HDR（pre-exposed；extent = E；format = scene color）
   │
   ├─(BloomThreshold > -1 或 启用 LocalExposure)──► BloomSetup  [E, same format]
   │      Scene*OneOverPreExposure
   │      Lum*EyeAdaptation.x - Threshold  →  saturate(x*0.5)
   │      Out = Amount * Scene * PreExposure
   │                                                │
   └─(否则复用主 SceneDownsampleChain)─────────────┤
                                                    ▼
       FTextureDownsampleChain（StageCount=6；Stage0=场景 E/2；或 E/4、E/8）
       Stage1..5：GetDownscaledViewport(...,2)（ceil、最小1；format 继承）
                                                    │
       for Stage=0..BloomStageCount-1（SourceIndex=5-Stage）：
           Filter = Chain[SourceIndex]（6→1，按质量）
           Horizontal Gaussian   [同 Filter 尺寸；sampleOffsets/weights]
           Vertical Gaussian + Additive（上一级 Bloom）[同 Filter 尺寸]
           tint = BloomTint[Stage] * (BloomIntensity / 6)
                                                    ▼
       BloomTexture（最后一次 Filter 的尺寸；ToneMap 以 bilinear 采样）
```

- `BloomQuality` 到 Stage 的映射（`PostProcessBloomSetup.cpp:235-243`）：`Disabled=-1, Q1=3, Q2=3, Q3=4, Q4=5, Q5=6`。因此 Q5 使用 `Bloom6..Bloom1` 对应 mip 5..0；Q1/Q2 只使用 `Bloom6..Bloom4` 对应 mip 5..3。`StageCount` 必须与 `EBloomQuality::MAX` 的链条数一致（`:199`）。
- `bBloomSetupRequiredEnabled = BloomThreshold > -1.0f || 启用 LocalExposure`；否则如果主 SceneDownsampleChain 已初始化，直接复用，不跑 BloomSetup（`PostProcessing.cpp:1489-1500`）。当 `BloomThreshold=-1` 且未启用局部曝光时，Bloom 起点就是主场景降采样链。
- `PostProcessBloom.usf` 的 `USE_LOCAL_EXPOSURE` 分支在阈值之前把 SceneColor 乘上局部曝光（`:43-54`）；`ExposureScale` 是 `EyeAdaptationBuffer.x`（当前曝光倍率），`ExposureScale.y` 被改写成 `log2(0.18*MiddleGreyCompensation*LocalExposure_MiddleGrey...)`，只用于局部曝光（`:27-35`）。

### 2.2 Bloom：FFT 能量守恒路径

```
SceneColor (FFT input: 1.0/0.5/0.25/0.125 分辨率)
   │
   ├─[可选] ApplyLocalExposure
   ▼
FFTBloomPass:
  1) SpatialKernel → FindKernelCenter → FFT/频谱
  2) 对 kernel 足迹做 Survey：
       MaxScatterDispersion（接近中心的最大能量）
       KernelCenterEnergy（中心像素足迹内的能量）
  3) SumScatterDispersionEnergy：8x8 tile 归约，循环直到 X>1 && Y>1
  4) PackKernelConstants
  5) 卷积：FFT(input, spectral kernel)
  6) FinalizeApplyConstants:
       Tint = saturate((Center+Scatter)/max3(...))
       FinalScatter = Scatter * (BloomConvolutionScatterDispersion * BloomIntensity)
       FinalCenter  = Total - FinalScatter
       SceneColorApply = Tint * saturate(FinalCenter/Total)
       FFTMultiply    = Tint * saturate(FinalScatter/Total)
  7) SceneColor *= SceneColorApply（ToneMap 内对 SceneColorTint 乘）
     Bloom = FFT 卷积结果（被 FFTMultiply 缩放）
```

这是 5.6 唯一**显式能量守恒**的 Bloom：中心散射能量与卷积散射能量按 `Tint` 归一后拆成互补的两份，`SceneColorApply + FFTMultiply = Tint`（逐通道在 `saturate` 后；未饱和时严格守恒）。`PostProcessTonemap.usf:598-599` 把 `SceneColorApplyParameters[0].xyz` 乘进 `SceneColorTint`；`PostProcessFFTBloom.cpp:880` 的 `ScatterDispersionIntensity` 默认是 `BloomConvolutionScatterDispersion * BloomIntensity`，在 `Scene.cpp` 中分别默认 `1.0` 与 `0.675`。

### 2.3 Histogram / Eye Adaptation

```
SceneColor（默认取 HalfRes / QuarterRes / EighthRes SceneColor；可带 meter mask）
   │
   ├─ 默认 atomic 路径（r.Histogram.UseAtomic=1）
   │    Histogram.MainAtomicCS:
   │      64 线程/行，64-bin LDS；每个像素按 log2(Luma) 映射到两个相邻 bin
   │      R32_UINT Scatter32 [128x1]（低/高 32 位拼 64 位计数）
   │    HistogramConvertCS:
   │      Histogram [16x2] A32B32G32R32F
   │        第 0 行：4 个 bin/texel × 16 = 64 bins；按 1/(W*H) 与旧 reduce 语义归一
   │        第 1 行：旧 EyeAdaptationBuffer[0]（供同帧读取）
   │
   └─ legacy 路径（UseAtomic=0）
        PostProcessHistogram [16 x (ceil(W/64)*ceil(H/32))] PF_FloatRGBA
        PostProcessHistogramReduce → [16x2] A32B32G32R32F（第 1 行旧曝光）

EyeAdaptationCS (1x1):
   Histogram 行 0 → 像素百分位 log 均值 → 目标曝光
   Histogram 行 1 → OldExposureScale
   ComputeEyeAdaptation(Old, Target, DeltaWorldTime)
   → EyeAdaptationBuffer[0] (x=曝光倍率, y=目标倍率, z=平均亮度, w=中灰补偿)
   → EyeAdaptationBuffer[1] (x=AverageLocalExposure)
   → CopyEyeAdaptationToTexture → 1x1 A32B32G32R32F

Basic 模式（AEM_Basic）:
   SceneDownsampleChain 的最后一个 mip 的 alpha = log 亮度（clamp -10..20）
   BasicEyeAdaptationCS (256 线程) 256 子矩形归约 → 同一个 EyeAdaptationCommon
```

- 默认 atomic 路径的关键差异：它没有 `PostProcessHistogramReduce` 的 bilinear 行采样，而是 `HistogramConvertCS` 显式乘 `0.5` 以模拟旧 reduce 的 bilinear 效果（`Histogram.usf:430-433`），然后用 `1/(W*H)` 归一（`:394-395,432`）。
- `PostProcessHistogramReduce.usf` 用 `Texture2DSample` 隔行累加，并在第 1 行复制 `EyeAdaptationBuffer[0]`（`:29-47`）。两条路径最终都得到“第 0 行 64 bins、第 1 行旧曝光”的同一 contract。

### 2.4 ACES Film / LUT / 最终输出

```
FPostProcessSettings（WhiteTemp/Tint、ColorSaturation/Contrast/Gamma/Gain/Offset 及 SMH、BlueCorrection、ExpandGamut、ToneCurveAmount、Film*、OutputDevice/Gamut）
   │
   ▼
CombineLUT（32³；PF_A2B10G10R10，HDR 捕获时 PF_FloatRGBA；无法 3D 时 1024x32 的 2D 展开）
  中性格点（3D：UV - 0.5/N 后 * N/(N-1)）
   → 解码 log / PQ（GetOutputDevice>=ACES1000nitST2084 用 PQ，否则 Log）
   → WhiteBalance（Bradford CCT/tint）
   → WorkingColorSpace.ToAP1
   → ExpandGamut（Wide 2 AP1）
   → ColorCorrectAll（AP1，Saturation/Contrast/Gamma/Gain/Offset + SMH）
   → BlueCorrect（AP0→AP1→AP0 包裹）
   → FilmToneMap * ToneCurveAmount
   → BlueCorrectInv
   → WorkingColorSpace.FromAP1（FilmColor）
   → [可选 legacy LDR LUT 混合]
   → ColorCorrection 多项式、Overlay、Gamma
   → 设备 OETF：sRGB / Rec709 / ACES PQ / scRGB / Linear / 显式 gamma
   ▼
持久化 ColorGradingLUT（每 view state；设置变化或 r.LUT.UpdateEveryFrame 才更新）

ToneMap PS:
  SceneColor * SceneColorTint * SceneColorApplyParamaters[0] + Bloom
  * ExposureScale（EyeAdaptationBuffer.x / PreExposure）
  * LocalExposure, Vignette, FilmGrain
  → ColorLookupTable：
      LUTEncoded = LinToLog(LinearColor + LogToLin(0))  [SDR]
                 或 LinearToST2084(clamp(L*100,0,10000)) [HDR PQ]
      UVW = LUTEncoded * (N-1)/N + 0.5/N
      OutDeviceColor = LUT(UVW)
  → 输出设备颜色；若 USE_LINEAR_FLOAT_RT 则 sRGBToLinear；LinearEXR 分支等
  → 量化 dither（UE 5.6 被 `&& 0` 关闭）
```

- **顺序要点**：在 UE 5.6 中，WhiteBalance、ExpandGamut、ColorCorrectAll、BlueCorrection、FilmToneMap 都在 LUT 生成时发生，且 `ColorCorrectAll` 在 **FilmToneMap 之前**。ToneMap PS 里的 `ColorLookupTable` 只是把 LDR 后的线形值编码到 LUT 域并取样；它不做逐像素 WhiteBalance/Contrast/Saturation。
- LUT 是 **设备编码**（sRGB/Rec709/PQ 等）后的颜色；在 LUT 路径之后再套一次 sRGB OETF 会双重编码（`PostProcessCombineLUTs.usf:343-354`；`PostProcessTonemap.usf:740-766`）。
- sRGB OETF 的精确分支在 `GammaCorrectionCommon.ush:16-52`：`min(lin*12.92, pow(max(lin,0.00313067),1/2.4)*1.055-0.055)`（branchless）或分段 `lin<0.00313067`（branching）；反变换阈值 `0.04045`。**注意阈值是 0.00313067，不是常见文档的 0.0031308**。
- Dither：UE 5.6 的 `PostProcessTonemap.usf` 把量化抖动包在 `#if (!USE_GAMMA_ONLY && 0)` 内（`:771-810`，所以实际编译关闭）；但 `BackbufferQuantizationDithering` 仍在 `PostProcessTonemap.cpp:1705-1730` 按后端格式计算（10-bit 默认 `1/1023`，8-bit `1/255`）。实现代码仍在 `:771-810`，是三角分布 dither，加在编码域；不要误以为 `BackbufferQuantizationDithering` 参数被使用。

### 2.5 TSR：低分输入 → 全分输出

```
Host（低分场景）:
  SceneColor / SceneDepth / SceneVelocity 在 InputRect = View.ViewRect（低分 primary）
  View.SecondaryViewRectSize = 全分 OutputRect
  JitterPixels（低分像素单位；Halton(2,3)-0.5）
  History: 输出分辨率 100%（或 200%）的 ping-pong 对

TSR passes（低分/输出分辨率明确标注）:
  1. ClearPrevTextures        [InputRect]  R32_UINT atomics 清零
  2. DilateVelocity            [InputRect]
       3x3 depth → closest depth（Reverse-Z: max packed）
       → ClosestDepth (R16F/G16R16F 或 R32F/G32R32F)
       → Dilated velocity / ReprojectionField (R32_UINT 1~4 slices)
       → DilateR8 (R8_UINT 3~4 slices: mask/depth error/moving/thin)
  3. DecimateHistory           [InputRect]
       → Guide (A2B10G10R10 或 RGBA16F；历史分辨率)
       → Moire (RGBA8), Coverage (R8)
  4. [可选] DetectThinGeometry/WeightRelaxation [InputRect]
  5. RejectShading             [InputRect，Tile 32 / overscan]
       → HistoryRejection (RGBA8: RejectionBlendFinal, DisableClamp, ValidityMult, BitMask)
       → [可选] Reprojected Guide/Moire/Coverage, ReprojectionField
  6. [可选] SpatialAntiAliasing [InputRect] → RG8_UINT
  7. UpdateHistory             [HistorySize = 100%/200% OutputRect]
       → History.Color (R11G11B10 或 RGBA16F)
       → History.Metadata (R8 validity)
       → 可选输出 Mip1/半分辨率链
  8. ResolveHistory            [OutputRect，仅当 HistorySize != OutputRect]
       → TSR.Output (R11G11B10/RGBA16F)，Nyquist 2x 历史用 6x6 线程
```

- **InputRect**：`InputExtent = SceneColor texture extent`，`InputRect = View.ViewRect`（低分 primary）；**OutputRect**：`MainUpsampling` 时 `(0,0)..View.GetSecondaryViewRectSize()`，否则 `View.ViewRect.Size()`（`TemporalSuperResolution.cpp:1838-1868`）。
- **HistorySize**：`OutputRect * Clamp(HistoryScreenPercentage/100, 1.0, 2.0)`，按 `CeilToInt`，并受 `GMaxTextureDimensions` 与 4 GB－64 KB 的 D3D12 资源上限保护；超限时回落到 `HistoryUpscaleFactor=1.0`（`:1921-1945`）。所以默认 100% 历史=输出分辨率，200% 历史=2×2 输出像素/历史像素。
- **分辨率分数**：`OutputToHistoryFraction = HistorySize.X / OutputRect.Width()`、`InputToHistoryFraction = HistorySize.X / InputRect.Width()`、`OutputToInputFraction = InputRect.Width() / OutputRect.Width()`，三者平方分别用于样本数、输入贡献与核宽度（`:1961-1968,3066-3074`）。
- **`bCameraCut`**：`!InputHistory.IsValid() || View.bCameraCut || HistoryFormatBits 改变`（`:1898-1903`）；为真时 `PrevHistoryColor/Metadata = BlackArrayDummy`、`PrevFrameIndex=0`（`:3083-3090`）。
- **Jitter**：`CommonParameters.InputJitter = View.TemporalJitterPixels`（`:2030`）；TSR 的输入坐标变换把 jitter 加在低分像素域，ToneMap 绝不再二次加 jitter。

## 3. 关键数据结构、GPU Buffer/Texture/Uniform 布局与资源生命周期

### 3.1 Bloom

| 结构/资源 | 定义 | 关键字段/大小 | 生命周期/约束 |
|---|---|---|---|
| `FBloomSetupParameters` | `PostProcessBloomSetup.cpp:28-41` | `View`、`Input` viewport、`InputTexture/Sampler`、`LocalExposureTexture`、`EyeAdaptationBuffer`、`EyeAdaptation`、`BloomThreshold` | 每帧 RDG 参数；`BloomSetup` 输出与 SceneColor **同 extent、同 format**（`:131-139`） |
| `FBloomSetupInputs` | `PostProcessBloomSetup.h:26-48` | `SceneColor`、`EyeAdaptationBuffer`、`Threshold`、可选 LocalExposure | `Threshold=-1` 表示不跑 Setup |
| `EBloomQuality` | `PostProcessBloomSetup.h:11-20` | `Disabled, Q1..Q5, MAX`（`MAX=6`） | 与 downsample chain stage count 的 `checkf` 绑定（`PostProcessBloomSetup.cpp:199`） |
| `FTextureDownsampleChain` | `PostProcessDownsample.h:59-103` | `TArray<FScreenPassTextureSlice> Textures`；`GetLastTexture()` | 每个 RDG 帧内部生命周期；stage0 是输入，不新分配 |
| `FDownsampleParameters` | `PostProcessDownsample.cpp:14-20` | View、Input/Output viewport、InputTexture/Sampler | 输出 format 继承输入（`:115-119`） |
| `FFilterParameters` | `PostProcessWeightedSampleSum.cpp:55-61` | `SampleOffsets[64]`（`FVector4f`，成对 UV）、`SampleWeights[128]`（`FLinearColor`）、`SampleCount` | 约 `64*16 + 128*16 + 8 = 3080 B`；`MAX_FILTER_SAMPLES=128`，unrolled 上限 32（`:9-15`） |
| `FCombineAdditive` / `FFilterPS` | `PostProcessWeightedSampleSum.cpp:223-337` | `USE_COMBINE_ADDITIVE`、`FStaticSampleCount`、`USE_MANUAL_UV_BORDER` | 静态样本为 1..32 的 permutation；dynamic 为 0；采样数上限受平台/feature level 影响 |
| `FBloomKernelInfo` | `Engine/Shaders/Private/Bloom/BloomCommon.ush:14-29` | `CenterEnergy`、`ScatterDispersionEnergy`、`MaxScatterDispersionEnergy`、`CenterPixelCoord` | FFT 路径 StructuredBuffer，1 个元素；含 padding 以适配 Vulkan |

- **降采样链尺寸**：`GetDownscaledExtent` 用 `DivideAndRoundUp`，再 `max(1, ...)`（`ScreenPass.inl:5-11`）；`GetDownscaledViewport` 同时缩 `Rect` 和 `Extent`（`:58-63`）。``FTextureDownsampleChain::Init` 第一级是输入，`StageIndex=1..StageCount-1` 每级调用 `AddDownsamplePass`；`bLogLumaInAlpha` 只为 Basic EyeAdaptation 的某个 mip 加一次 `AddBasicEyeAdaptationSetupPass`（`PostProcessDownsample.cpp:215-243`）。
- **格式/标志**：BloomSetup 输出继承 `InputDesc.Format`，加 `ShaderResource|UAV/RT` 与 FastVRAM 标志（`PostProcessBloomSetup.cpp:131-139`）；Downsample 输出 `FormatOverride` 或输入格式、`GFastVRamConfig.Downsample`、clear black（`PostProcessDownsample.cpp:109-119`）；Gaussian 输出继承 filter 格式、clear transparent、`NoFastClear`（`PostProcessWeightedSampleSum.cpp:386-393`）。
- **Stage 数量**：`SceneDownsampleChain.Init` 的 `StageCount=6`（`PostProcessing.cpp:1390`）；Bloom 新建链也用 `(uint32)EBloomQuality::MAX`（`:1526`）。`InputResolutionExponent` 只影响调试命名，不改变实际分配（`PostProcessDownsample.cpp:220-228`）。

### 3.2 Histogram / EyeAdaptation

| 结构/资源 | 定义 | 字段/尺寸 | 生命周期/约束 |
|---|---|---|---|
| `FEyeAdaptationParameters` | `PostProcessEyeAdaptation.h:51-79` | `ExposureLowPercent/HighPercent`、`Min/MaxAverageLuminance`、`ExposureCompensationSettings/Curve`、`DeltaWorldTime`、`ExposureSpeedUp/Down`、`HistogramScale/Bias`、`LuminanceMin`、`BlackHistogramBucketInfluence`、`GreyMult`、`LuminanceWeights`、`ExponentialUpM/DownM`、`StartDistance`、`LuminanceMax`、`IgnoreMaterials*`、`ForceTarget`、`VisualizeDebugType`、`MeterMaskTexture/Sampler` | 每 view 每帧由 `GetEyeAdaptationParameters` 生成（`.cpp:377-565`）；`ExposureLow/High` 为 0..1，Low≤High |
| `FEyeAdaptationBuffer` | `PostProcessEyeAdaptation.usf:30-37`；`ScenePrivate.h:1119-1150` | `StructuredBuffer<float4>` 2 个 `float4`/slice；`NUM_BUFFERS=2`；`EXPOSURE_BUFFER_SIZE_IN_VECTOR4=2` | `FSceneViewState::FEyeAdaptationManager` 管理；首建时 `BufferData[0]=BufferData[1]=float4(1,1,1,1)`（`.cpp:1101-1118`）；读写双缓冲 + `MAX_READBACK_BUFFERS=4` |
| `EyeAdaptationBuffer[0]` | 语义由 `.usf:189-196` 定义 | `x=MiddleGreyCompensation * SmoothedExposureScale`（曝光倍率）；`y=MiddleGreyCompensation * TargetExposureScale`；`z=AverageSceneLuminance`；`w=MiddleGreyCompensation` | 同一帧中 `EyeAdaptationCS` 读取 `Histogram` 第 1 行的旧值再写回新 buffer |
| `EyeAdaptationBuffer[1]` | `.usf:245-246,362-363` | `x=AverageLocalExposure` | 局部曝光平均，`ComputeAverageLocalExposure` 打开时才写 |
| `EyeAdaptationTexture` | `PostProcessEyeAdaptation.cpp:614-621,1084-1089` | 1×1 `PF_A32B32G32R32F`，`UAV|ShaderResource` | 每 view state 持久化；每帧从 buffer copy（`FCopyEyeAdaptationToTextureCS`） |
| Legacy Histogram texture | `PostProcessHistogram.cpp:257-267` | extent `(16, ThreadGroupCountTotal)`，`PF_FloatRGBA`，`GFastVRamConfig.Histogram` | 每帧临时 RDG；线程组 8×4、每线程 8×8 像素 → 每组覆盖 64×32 |
| Legacy Reduce texture | `PostProcessHistogram.cpp:299-334` | `(16,2)`，`PF_A32B32G32R32F` | 输出行 0 直方图、行 1 旧曝光 |
| Atomic Scatter texture | `PostProcessHistogram.cpp:363-370` | `(128,1)` `PF_R32_UINT`，`AtomicCompatible` | 先 `AddClearUAVPass` 清零（`:394-396`）；两个 uint/bin 模拟 64 位计数 |
| Atomic Histogram texture | `PostProcessHistogram.cpp:411-440` | `(16,2)` `PF_A32B32G32R32F` | 由 `HistogramConvertCS` 写入（`Histogram.usf:390-435`） |
| Histogram layout | `PostProcessHistogramCommon.ush:86-90`；`Histogram.usf:155-181` | `HISTOGRAM_SIZE=64`；4 bins/texel；`ThreadGroupSizeX=64` | 64-bin 是 ABI 约定；Maho 的 `KPostProcessHistogramBins=64` 与之同名同值（见第 6 章） |

**关键计算 contract**：histogram 位置 `pos = log2(L)*Scale + Bias`，`Scale=1/(LogMax-LogMin)`、`Bias=-LogMin*Scale`（`.cpp:465-470` 生成，`PostProcessHistogramCommon.ush:57-68` 使用）。`LowPercent`/`HighPercent` 是 **总权重（≈总像素数）的比例**；`ComputeAverageLuminanceWithoutOutlier` 用部分 bin 裁剪，不使用整 bin 丢弃。`LuminanceMin` 在 Histogram 模式下是 `exp2(HistogramLogMin)`，在 Basic 模式下是 `0.0001`（`.cpp:471-474`）。

### 3.3 ACES / Film / LUT

| 结构/资源 | 定义 | 字段/尺寸 | 生命周期/约束 |
|---|---|---|---|
| `FACESTonemapShaderParameters` | `PostProcessCombineLUTs.cpp:141-153` | Min/Max/Mid、CoefsLow/High、SceneColorMultiplier、GamutCompression、Reach/Gamut/Gamma tables（ACES 2.0） | 默认 `r.HDR.Aces.Version=1` → `USE_ACES_2=0`；HDR 设备输出走 ACES 1.3 `ACESOutputTransform` |
| `FCombineLUTParameters` | `PostProcessCombineLUTs.cpp:156-202` | `Textures[5]/Samplers[5]/LUTWeights[5]`、`WorkingColorSpace`、ACESTonemapParameters、`OverlayColor`、`ColorScale`、全部 `ColorSaturation/Contrast/Gamma/Gain/Offset`（global + Shadows/Midtones/Highlights）、`LUTSize`、`WhiteTemp/Tint`、`ColorCorrection*`、`BlueCorrection`、`ExpandGamut`、`ToneCurveAmount`、`Film*`、`bUseMobileTonemapper`、`bIsTemperatureWhiteBalance`、`ColorRemap`、`OutputDevice` | 由 `GetCombineLUTParameters` 填充（`:249-348`）；`FCachedLUTSettings` 用 `UniqueID/ShaderPlatform/bUseCompute` 等判断是否重建（`:211-247`） |
| LUT render target | `ScenePrivate.h:1575-1600` | 2D `(LUTSize*LUTSize, LUTSize)`，默认 `PF_A2B10G10R10`（不支持回退 `PF_R8G8B8A8`；`bNeedFloatOutput` → `PF_FloatRGBA`）；Volume 时 extent `(LUTSize,LUTSize)`、depth `LUTSize` | 由 `FSceneViewState::CombinedLUTRenderTarget` 持有（`ScenePrivate.h` 的 `FSceneViewState` 成员）；`View.GetTonemappingLUT()` 注册为 RDG 外部纹理（`PostProcessCombineLUTs.cpp:559-577`）；参数未变且允许缓存时直接复用 |
| 2D/3D 输出尺寸 | `PostProcessCombineLUTs.cpp:589-590` | 3D: `32×32×32`；2D: `1024×32`（32³ 展开） | 3D 支持由 `RHIVolumeTextureRenderingSupportGuaranteed` 与 geometry/vertex layer 能力决定（`:94-108`） |
| LUT 采样参数 | `PostProcessTonemap.cpp:1610,1731-1734`；`PostProcessTonemap.usf:305-308` | `LUTSize`（默认 32）、`InvLUTSize`、`LUTScale=(N-1)/N`、`LUTOffset=0.5/N`，BilinearClamp | 在 ToneMap pipeline 的 `ColorGradingLUTSampler` 绑定；3D/2D 由 `USE_VOLUME_LUT` permutation 决定 |
| LUT 生成缓存 | `PostProcessCombineLUTs.cpp:211-247,530-577` | `bHasChanged`、`r.LUT.UpdateEveryFrame`、`GEffectiveScalability`（LUT size） | 参数变化或强制每帧才重建；否则复用 view state 的 LUT；`bReadOnlyMobileBloom` 可用临时只读 settings |

**LUT 中性格点**（`PostProcessCombineLUTs.usf:159-188`）：

- 3D：`UV = InUV - (0.5/N, 0.5/N)`；`Neutral = (UV*N/(N-1), layer/(N-1), 0)`。
- 2D 展开：`UV -= (0.49999/(N*N), 0.49999/N)`；`Scale=N/(N-1)`；`R=frac(UV.x*N)`、`B=UV.x-R/N`、`G=UV.y`；`Neutral = RGB*Scale`。2D 路径要用 `UnwrappedTexture3DSample`（`PostProcessCommon.ush:167-181`）按 Z 做两片 bilinear 混合。

**LUT 编码**：采样端先 `LinToLog(LinearColor + LogToLin(0))` 或 `LinearToST2084(clamp(LinearColor*100,0,10000))`；生成端反向 `LogToLin(encoded) - LogToLin(0)` 或 `ST2084ToLinear(encoded)*0.01`（`PostProcessCombineLUTs.usf:200-218`、`PostProcessTonemap.usf:310-330`）。`LinToLog`/`LogToLin` 的参数是固定 14/0.18/444/1023，不是可配置的 histogram 窗口（`GammaCorrectionCommon.ush:78-110`）。

### 3.4 TSR

| 结构/资源 | 定义 | 字段/尺寸 | 生命周期/约束 |
|---|---|---|---|
| `FTSRPassConfig` | `TemporalAA.h:230-274` | `Resurrection*`、`AlphaChannel`、`ShadingRejection*`、`ThinGeometry*`、`RejectionAntiAliasingQuality=3`、`HistoryRejectionSampleCount=2.0`、`HistoryScreenPercentage=100`、`HistorySampleCount=16`、`HistoryUpdateQuality=3`、`HistoryR11G11B10=1`、`ReprojectionField=0`、`VelocityWeightClamping*`、`Pass` | 每帧由 `GetTSRMainPassConfig` 从 CVar 填入（`.cpp:1740-1757`）；`HistorySampleCount` 再 clamp 8..32（`:1797`） |
| `FTSRCommonParameters` | `TemporalSuperResolution.cpp:384-398` | `InputInfo`、`HistoryInfo`、`InputPixelPosMin/Max`、`InputPixelPosToScreenPos`、`InputJitter`、`bCameraCut`、`ScreenVelocityToInputPixelVelocity`、`InputPixelVelocityToScreenVelocity`、`ViewUniformBuffer` | 每个 TSR pass 的公共参数；`InputJitter = View.TemporalJitterPixels`（`:2030`） |
| `FTSRHistory` | `SceneRendering.h:892-935` | `ColorArray`、`MetadataArray`（Output 分辨率）；`GuideArray`、`MoireArray`、`CoverageArray`（Input 分辨率表示）；`InputViewportRect/OutputViewportRect`、`FormatBit`、`FrameStorageCount/Period`、`AccumulatedFrameCount`、`LastFrameRollingIndex`、`ViewMatrices[]`、`SceneColorPreExposures[]` | view state 持久化；输出历史格式/尺寸变化触发 camera cut；`bCameraCut` 时以 BlackArrayDummy 替代并 `PrevFrameIndex=0`（`.cpp:3083-3090`） |
| History Color | `TemporalSuperResolution.cpp:1829-1830,2060-2070` | `bSupportsAlpha ? PF_FloatRGBA : PF_FloatR11G11B10`；2DArray + Mips（可选 2） | 默认 `r.TSR.History.R11G11B10=1`；Alpha 支持时退回 RGBA16F；`HistorySize` 可为 2× 输出 |
| History Metadata | `:2073-2081` | `PF_R8`，2DArray，`HistorySliceSequence.FrameStorageCount` | validity 值按 `ceil(255*v)/255` 量化（`TSRUpdateHistory.usf:1296-1297`） |
| History Guide | `:2083-2091` | `bSupportsAlpha ? PF_FloatRGBA : PF_A2B10G10R10`；ArraySize = `FrameStorageCount * (bSupportsAlpha ? 2 : 1)` | Guide 以 **input 分辨率表示**，随历史一起重投影（`SceneRendering.h:899-900`） |
| History Moire/Coverage | `:2093-2110` | Moire `PF_R8G8B8A8`、Coverage `PF_R8`；ArraySize=1 | 仅在 `r.TSR.ShadingRejection.Flickering` / `ThinGeometryDetection` 时分配/使用 |
| `FTSRHistorySliceSequence` | `TemporalSuperResolution.cpp:1441-1470` | `kTransientSliceCount=2`；`FrameStorageCount/Period`；`FrameStorageCount==1 || (>=4 && even)` | 历史 resurrection 时多帧；默认 `ResurrectionEnable=true`、persistent count 2、interval 31（`TemporalAA.h:241-243`） |
| `FTSRDilateVelocity` 输出 | `TemporalSuperResolution.cpp:2309-2378` | ClosestDepth `R16F/G16R16F`（正交 `R32F/G32R32F`）；ReprojectionField `R32_UINT` 1~4 slices（reprojection vector/jacobian/boundary/dilated vector）；DilateR8 `R8_UINT` 3~4 slices（mask/depth error/moving/thin） | 低分输入分辨率；随帧临时 |
| History update 额外纹理 | `:2770-2815` | `HistoryRejection` `R8G8B8A8`；`AntiAliasing.Mask` `R8_UINT`；`TSR.SceneColor` = HistoryColorFormat；`TSR.SceneColorLdrLuma` `R8` | 低分输入分辨率；Spatial AA 输出 `R8G8_UINT`（`:3003-3008`） |
| `FTSRPrevHistoryParameters` | `:413-418` | `PrevHistoryInfo`、`ScreenPosToPrevHistoryBufferUV`、`HistoryPreExposureCorrection`、`ResurrectionPreExposureCorrection` | `HistoryPreExposureCorrection = View.PreExposure / PrevViewInfo.SceneColorPreExposure`（`:2259`） |

**历史/分辨率合成公式**：`OutputToHistoryFraction = HistorySize.X / OutputRect.Width()`；`HistorySampleCount = MaxHistorySampleCount / OutputToHistoryFraction²`；`HistoryHisteresis = 1 / HistorySampleCount`（`.cpp:3067-3068`）。`UpdateHistory` 的输入坐标是“输出像素经过 history pixel → viewport UV → InputPixelPos 变换”得到的 `InputPPCo`；`InputPixelPK = floor(InputPPCo)+0.5`，`dInputKO = InputPPCo - InputPKK`（`TSRUpdateHistory.usf:660-700`）。

### 3.5 资源生命周期小结

- Bloom 的 SceneDownsampleChain 可在主后处理内被复用（`bBloomSetupRequiredEnabled=false`），但新的 BloomSetup 链和 Set Bloom 输出是每帧 RDG 临时资源；不存在跨帧 Bloom 历史。
- Histogram 纹理是每帧临时 RDG；EyeAdaptationBuffer 与 1×1 EyeAdaptationTexture 是 **view state 持久化**（`.cpp:1034-1121,1067-1091`）；首建初值全 1；`bCameraCut`/无 view state 时不更新时由 `ShouldUpdateEyeAdaptationBuffer()` 决定（`.cpp:833,981`）。
- LUT 是 **view state 持久化**，更新条件为参数变化或强制每帧；`LUTSize` 由 Scalability 决定，缓存字段含 `UniqueID/ShaderPlatform/bUseCompute`。
- TSR 历史是 **view state 持久化**的 2DArray；`bCameraCut`/history 不合法/格式变化时不读取旧 history，而是用 black dummy；History 格式、历史分辨率、数组层数、resurrection 设置均在 `InputHistory` 的有效性/cut 判定中（`TemporalSuperResolution.cpp:2114-2129`）。

## 4. 可复用复杂数学工具与算法清单

> 复用级别：`direct-port` = 公式/常数可直接搬到 GLSL/C++，不依赖 UE 运行时；`adapt-interface` = 数学成立但要换资源/坐标/格式接口；`reference-only` = 依赖完整 UE 管线或仅对特定平台路径成立，不建议在 Wave2C 重写。

### 4.1 Bloom

**B1. 移动端 Karis 2x2 quad 归约（direct-port）**

`PostProcessTonemap.usf:893-936`：

```
SafeColor = isfinite(C) ? clamp(C, 0, 64000) : 0     // 逐通道，float32
Luma4     = 2G + R + B
Weight    = rcp(Luma4 + 4) = 1 / (4 * (1 + Y)),  Y=(R+2G+B)/4
Weighted  = float4(SafeColor * Weight, Weight)
SumX      = Weighted + QuadReadAcrossX(Weighted)
SumXY     = SumX + QuadReadAcrossY(SumX)
Avg       = clamp(SumXY.rgb / SumXY.w, 0, 64000)
```

- 先 `Gather` 四个 quad lane，`SumXY.w` 为权重和；`SumXY.w > 0` 时取倒数（`:926`）。权重就是 Karis 的 `1/(1+luma)`，只是 luma 采用 `(R+2G+B)/4` 且用 `Luma4+4` 保持 FP16 安全。
- **关键边界**：SafeColor 必须是 `float` 不是 `half`（注释明确 HDR>16384 时 half 会溢出），并显式 `isfinite`；`clamp(...,64000)` 是为了 R11G11B10F 的 10-bit 蓝通道在硬件四舍五入到 64512 时不溢到 +Inf（`PostProcessTonemap.usf:144-156`）。
- GLSL 没有 `QuadReadAcrossX/Y` 时，用 4 个 `texelFetch` 合成同一公式即可；不要改变 `Luma4+4` 的常数。

**B2. Bloom 曝光域阈值 ramp（direct-port）**

`PostProcessBloom.usf:58-66`：

```
TotalLuminance = Luminance(LinearColor) * ExposureScale
BloomAmount    = saturate((TotalLuminance - BloomThreshold) * 0.5)
Out            = BloomAmount * LinearColor * View.PreExposure
```

- `ExposureScale` 是 `EyeAdaptationBuffer.x`（当前曝光倍率），不是 `PreExposure`；输入先乘 `OneOverPreExposure`，输出再乘 `PreExposure`，两者抵消但把阈值放到了曝光后空间。
- 5.6 没有 `BloomKnee`；如果 Maho 的 ABI 仍暴露 `BloomKnee`，应在 UE 5.6 等价路径里固定 ramp 宽度 2.0，或将 `BloomKnee` 只保留给 legacy 路径（见第 6 章）。

**B3. SOG 4-tap 降采样（direct-port）**

`PostProcessDownsample.usf:34-68`：

```
// LOW
Out = Texture2DSample(Input, UV)
// HIGH
UVs = UV + Input_ExtentInverse * {(-1,-1),(1,-1),(-1,1),(1,1)}
Out = 0.25 * Σ Texture2DSample(Input, clamp(UVs, BilinearMin, BilinearMax))
Out.rgb = max(Out.rgb, 0)
```

- 每个 tap 是 bilinear，`Input_ExtentInverse` 是 **输入纹素** 的倒数，所以 4 个 tap 的有效足迹是 4×4 个输入像素；这不是 13-tap。
- LOW 是单次 filtered sample（2×2 足迹）；两者都由 `DOWNSAMPLE_QUALITY` permutation 选择（`PostProcessDownsample.cpp:39-40`、`.usf:13-18`）。

**B4. 可分离 Gaussian 1D 核构造（direct-port，CPU 侧）**

`PostProcessWeightedSampleSum.cpp:94-116,138-187`：

```
r      = ViewSize * KernelSizePercent * 0.01 * 0.5
R      = clamp(r, DELTA, SampleCountMax-1)
N      = min(ceil(R * FilterSizeScale), SampleCountMax-1)       // 实际采样半径
W(x)   = exp(-16.7 * (x/R)^2)                                  // x 为像素偏移
// 若 CrossCenterWeight > 1: W(x) = (max(0,1-|x|))^CrossCenterWeight
// 否则: W(x) = lerp(exp(...), max(0,1-|x|), CrossCenterWeight)
for s = -N .. N step 2:
    w0 = W(s)
    w1 = (s != N) ? W(s+1) : 0
    total = w0 + w1
    offset = s + w1/total
    weight = total
weight /= Σ weight
```

- `KernelSizePercent = BloomSize * BloomSizeScale`；`BloomSizeScale` 默认 `4.0`，所以 `Bloom6=64` 时 radius 可到 `ViewSize*2.56`；采样数受 `SampleCountMax` 限制（unrolled 32 / dynamic 128，平台/feature level 下探；`:118-136`）。`r.Filter.SizeScale` clamp 0.1..10。`r.FastBlurThreshold=7.0` 时，若 `BlurRadius>=7`，横向 pass 把输出宽度减半（`:486-489`），再由纵向 pass 恢复到原尺寸。
- **双线性配对**：`offset=s+w1/total` 与 `weight=total` 让 GPU 的双线性滤波同时取 `s` 和 `s+1`，但最后一个 `s==N` 只取 `s`，避免把核的最后一个样本偏到边界外（`:160-177`）。移植时不能只做 `W(s)+W(s+1)` 而不改 offset。
- 最终 kernel 权重和严格归一为 1；`additive` 不是归一化卷积的一部分，而是另一项。

**B5. 归一化 Gaussian + 逐级 tint/additive（direct-port）**

`PostProcessWeightedSampleSum.cpp:467-564`、`FilterPixelShader.usf:174-201`、`PostProcessBloomSetup.cpp:253-270`：

```
tintStage = BloomStageTint * (BloomIntensity / EBloomQuality::MAX)
Accum_0   = 0
Accum_{s+1} = Accum_s + GaussianY(GaussianX(Filter_mip_s; weights_s); weights_s) * tintStage
```

- 高斯滤波的横向 weights 是白色 `Weight`，纵向 weights 是 `TintColor * Weight`；横向 pass 不使用 Additive，纵向使用 `USE_COMBINE_ADDITIVE`（`:501-528,537-563`；`FilterPixelShader.usf:196-198`）。因此**每个 stage 是“高斯模糊结果加到上一级累加图”**，不是互相混合，也不是对场景的卷积归一。
- `intensity/6` 是固定 `BloomQualityCountMax=6` 的 TintScale（`PostProcessBloomSetup.cpp:253`）。在 5.6 SOG 中，这个加法链**没有全局能量守恒**；它只保证每个高斯核的权重和为 1。

**B6. FFT 中心/散射能量拆分（direct-port，严格守恒）**

`Engine/Shaders/Private/Bloom/BloomFinalizeApplyConstants.usf:22-41`：

```
Total    = CenterEnergy + ScatterDispersionEnergy
MaxE     = max3(Total.r, Total.g, Total.b)
Tint     = float4(saturate(Total.rgb / MaxE), 1)
FinalScatter = ScatterDispersionEnergy * ScatterDispersionIntensity
FinalCenter  = Total - FinalScatter
SceneColorMultiply = Tint * saturate(FinalCenter / Total)
BloomMultiply      = Tint * saturate(FinalScatter / Total)
```

- `ScatterDispersionIntensity = BloomConvolutionScatterDispersion * BloomIntensity`（`PostProcessFFTBloom.cpp:880`）；默认 1.0×0.675。`Total` 的通道可能为 0，`max3` 可能为 0；若 kernel 全黑，后续除法应避免（UE 此处没有显式 `max(MaxE, eps)`，这是调用约束：kernel 必须有能量；移植时加 `max(MaxE,1e-6)` 不改变有能量 kernel 的结果）。
- 语义：`SceneColorMultiply` 保留中心（未散射）能量；`BloomMultiply` 是 FFT 卷积输出（散射）能量；两者在未饱和时相加为 `Tint`。`saturate` 是防止 `Intensity>1` 或数值误差时反号。

**B7. FFT kernel 能量 survey 与归约终止（reference-only/adapt-interface）**

- `SurveyMaxScatterDispersion` / `SurveyKernelCenterEnergy` 在 kernel 中心足迹内取 `max` 与 `sum`；`SurveyKernelCenterEnergy.usf:52-58` 用 `saturate(ViewTexelRadius + 0.5 - max(|dx|,|dy|))` 作为方形足迹权重，并先 `max(Kernel - MaxScatterDispersion, 0)`（`:55`）。
- `SumScatterDispersionEnergy` 每 pass 把 `ceil(Extent/8)` 作为下一尺寸，循环条件 `ScatterDispersionTexture->Desc.Extent.X > 1 && Y > 1`（`PostProcessFFTBloom.cpp:512-545`）；`BloomSumScatterDispersionEnergy.usf:42-46` 在 `PassId==0` 时用 `MaxScatterDispersion` 做 clamp，`PassId>0` 不再 clamp。**边界**：循环假设 kernel 接近方形；只有一边先到 1 时会提前停止并在后面读取 `[0,0]`（`BloomPackKernelConstants.usf:23-25`），非方形 kernel 的求和不完整。

### 4.2 Histogram / Eye Adaptation

**E1. log 域 histogram 位置映射（direct-port）**

`Engine/Shaders/Private/PostProcessHistogramCommon.ush:54-84`：

```
pos = log2(L) * EyeAdaptation_HistogramScale + EyeAdaptation_HistogramBias
L   = exp2((pos - Bias) / Scale)
Scale = 1/(HistogramLogMax - HistogramLogMin)
Bias  = -HistogramLogMin * Scale
```

- `HistogramLogMin/Max` 在 `GetEyeAdaptationParameters` 中生成；若开启 `r.DefaultFeature.AutoExposure.ExtendDefaultLuminanceRange`，它们先经 `EV100ToLog2(LuminanceMax, ...)`；否则就直接是 log2 亮度（`PostProcessEyeAdaptation.cpp:394-395,465-470`）。
- `CalculateEyeAdaptationLuminance(Color) = max(dot(Color, EyeAdaptation_LuminanceWeights), EyeAdaptation_LuminanceMin)`（`PostProcessHistogramCommon.ush:49-52`）；默认 `LuminanceWeights=(1/3,1/3,1/3)`，NTSC/WorkingColorSpace 可选（`.cpp:547-562`）。

**E2. 64-bin 两桶分数累积（direct-port）**

`Histogram.usf:155-181`（legacy `PostProcessHistogram.usf:143-190` 同构）：

```
f = saturate(ComputeHistogramPositionFromLuminance(L)) * (N-1)
b0 = min(floor(f), N-1); b1 = min(b0+1, N-1)
w1 = frac(f); w0 = 1 - w1
if (b0 == 0) w0 *= BlackHistogramBucketInfluence
```

- 每个像素同时贡献到两个相邻 bin，不是只落一个整数 bin；这能避免直方图/曝光随亮度抖动跳变。
- `AdaptationWeightTexture`（meter mask）读到 `ScreenWeight`，再乘到 `w0/w1`；没有 meter mask 时绑定白纹理（`PostProcessEyeAdaptation.cpp:476-487`；`Histogram.usf:372-374`）。因此百分位的“像素权”包含 mask 权重。
- 默认 `N=64`，`BlackHistogramBucketInfluence=0` 时 **bin 0 的权重被清零**，即纯黑像素不参与自动曝光（`PostProcessEyeAdaptation.cpp:68-74`；`Histogram.usf:176-179`）。编辑器黑背景依赖这个默认值；有真实黑画面时要显式设 1.0。

**E3. 像素百分位 log 均值（direct-port）**

`PostProcessHistogramCommon.ush:128-156`：

```
MinFraction = HistogramSum * LowPercent
MaxFraction = HistogramSum * HighPercent
SumLog = 0; SumW = 0
for i = 0..N-1:
    v = bin[i]
    // 从低端裁掉超出 MinFraction 的部分
    sub = min(v, MinFraction); v -= sub; MinFraction -= sub; MaxFraction -= sub
    // 从高端裁掉超出 MaxFraction 的部分
    v = min(v, MaxFraction); MaxFraction -= v
    logLumAtBucket = ComputeLogLuminanceFromHistogramPosition(i/(N-1))
    SumLog += logLumAtBucket * v
    SumW   += v
AvgLum = exp2(SumLog / max(1e-4, SumW))
```

- `LowPercent/HighPercent` 都是 **总权重的比例**，不是 bin 的下标；低端和高端各自从边界 bin 里“部分扣除”。这等价于把最暗的 `LowPercent` 和最亮的 `1-HighPercent` 像素剪掉后求均值（`PostProcessEyeAdaptation.cpp:391-392` 将输入 clamp 到 1..99% 并保证 Low≤High）。
- **桶代表位置是 `i/(N-1)`**，不是 `(i+0.5)/N`。这是与很多其他实现不同的精确点；挪动会系统偏移曝光。
- `HistogramSum` 在 atomic/legacy 路径中都被面积归一（`Histogram.usf:394-395,432`；`PostProcessHistogram.usf:243-250`），所以 Low/High 的“比例”在不同分辨率下保持稳定。
- `ComputeEyeAdaptationExposure` 直接返回 `AvgLum`，不做上下限 clamp；目标上下限由后面的 `MinAverageLuminance/MaxAverageLuminance` 和白点窗口处理（`:158-169`；`PostProcessEyeAdaptation.usf:172-186`）。

**E4. 目标曝光与输出数据（direct-port）**

`PostProcessEyeAdaptation.usf:170-198`：

```
AvgClamped = clamp(AverageSceneLuminance, MinAverageLuminance, MaxAverageLuminance)
TargetExposure = AvgClamped / 0.18
Comp = ExposureCompensationSettings * ExposureCompensationCurve
OldExposure = Comp / (OldExposureScale != 0 ? OldExposureScale : 1)
Estimated = ComputeEyeAdaptation(OldExposure, TargetExposure, DeltaWorldTime)
Smoothed  = clamp(Estimated, MinAverageLuminance/0.18, MaxAverageLuminance/0.18)
Out.x = Comp * (1 / max(1e-4, Smoothed))
Out.y = Comp * (1 / max(1e-4, TargetExposure))
Out.z = AverageSceneLuminance
Out.w = Comp
```

- `MinAverageLuminance = MinWhitePointLuminance * 0.18`，`MaxAverageLuminance = MaxWhitePointLuminance * 0.18`（`PostProcessEyeAdaptation.cpp:507-509`）。`Min/MaxWhitePoint` 在自动模式由 `AutoExposureMinBrightness/MaxBrightness` 经 EV100→亮度得到；`FixedEV100`/manual 走 `CalculateFixedAutoExposure`/`CalculateManualAutoExposure`（`:416-463`、`:357-375`）。
- `ExposureCompensationSettings = 2^AutoExposureBias`（`:294-308`）；曲线补偿 `ExposureCompensationCurve` 用 `LuminanceToEV100(LuminanceMax, AverageSceneLuminance) + log2(1/0.18)` 查曲线（`:311-339`）。曲线使用的是上一帧的 `View.GetLastAverageSceneLuminance()`，所以 camera cut 时补偿也可能跳变；这是注释中明确接受的行为（`:321-327`）。
- `GreyMult`（自动=0.18、manual=1.0，`:409-412`）不参与上述主公式；它在其他局部曝光/显示路径使用。不要把它误当成 `KeyValue`。

**E5. EV100 与亮度/曝光换算（adapt-interface）**

`Engine/Source/Runtime/RenderCore/Public/RenderUtils.h:671-696`：

```
EV100ToLuminance(LuminanceMax, EV100) = LuminanceMax * 2^EV100
EV100ToLog2(LuminanceMax, EV100)      = EV100 + log2(LuminanceMax)
LuminanceToEV100(LuminanceMax, Lum)   = log2(Lum / LuminanceMax)
```

- `LuminanceMax = IsExtendLuminanceRangeEnabled() ? 0.78 / max(LensAttenuation, 0.01) : 1.0`（`PostProcessEyeAdaptation.cpp:224-237`，`LensAttenuation` CVar 默认 0.78，所以默认 `LuminanceMax=1.0`）。`0.78` 来自 ISO 12232:2006 的 saturation-speed constant（源码注释 `:230-233`）。
- 扩展亮度范围下：`MinWhite = EV100ToLuminance(LuminanceMax, AutoExposureMinBrightness)`、`MaxWhite = EV100ToLuminance(LuminanceMax, AutoExposureMaxBrightness)`；非扩展时这两个属性本身就是亮度（`:440-450`）。
- 手动固定曝光：`Fixed = EV100ToLuminance(LuminanceMax, View.Family->ExposureSettings.FixedEV100)`（`:357-361`）；物理相机 manual：`EV100 = log2(Fstop² * Shutter * 100 / max(1, ISO))`，再 `EV100ToLuminance`（`:363-375`）。注意这与 Maho 的 `ManualEV100 → 2^-EV` 不是同一单位约定；迁移必须显式映射（见 §6.3）。
- 相机曲线示例：`LuminanceEV100 = LuminanceToEV100(LuminanceMax, AvgLum) + log2(1/0.18)`（`:328-334`）。

**E6. 非对称、带线性/指数切换的眼适应（direct-port）**

`PostProcessHistogramCommon.ush:176-219`：

```
LogDiff = log2(TargetExposure) - log2(OldExposure)
Speed   = LogDiff > 0 ? ExposureSpeedUp : ExposureSpeedDown
M       = LogDiff > 0 ? ExponentialUpM : ExponentialDownM
ExpFactor = 1 - exp2(-DeltaTime * Speed)               // 以 2 为底！
Exp       = OldLog + (TargetLog - OldLog) * ExpFactor * M
Lin       = OldLog 向 TargetLog 移动 DeltaTime*Speed（不过冲）
LogAdapted = |LogDiff| > StartDistance ? Lin : Exp
Exposure   = exp2(LogAdapted)
Exposure   = lerp(Exposure, TargetExposure, ForceTarget)
```

- **`exp2` 而不是 `exp`**；`Speed` 的单位是 F-stop/s，因为 log2 域里 1 单位=1 档。Maho 当前用 `1-exp(-dt*speed)`（自然对数），数值/手感都不同；迁移时必须以 UE 的 `exp2` 为准。
- `ExponentialUpM/DownM` 由 1/60 秒的固定 epsilon 求解：`StartTimeUp=StartDistance/max(SpeedUp,0.001)`，`M_up=(1/60)/((1-exp2(-(1/60)*SpeedUp))*StartTimeUp)`，Down 对称（`PostProcessEyeAdaptation.cpp:489-505`）。`StartDistance` 默认 1.5。
- `ForceTarget = 1` 的条件：`bCameraCut || AEM_Manual || MinBrightness>=MaxBrightness || SpeedUp<0 || SpeedDown<0`（`:511-517`）；`ComputeEyeAdaptation` 最后用 `lerp` 直接跳到 Target。`EyeAdaptationCommon` 的最终 `SmoothedExposure` 还会 clamp 到 `[MinWhite, MaxWhite]`（`:184`），不要额外在 target 上做硬 clamp 改变过渡曲线。

**E7. 首帧/Cut 与状态缓冲（direct-port）**

- `EyeAdaptationBuffer` 首次创建时 `BufferData[0] = BufferData[1] = float4(1,1,1,1)`（`PostProcessEyeAdaptation.cpp:1114-1117`）；`FEyeAdaptationManager::SafeRelease` 把 `LastExposure/LastAverageSceneLuminance/LastAverageLocalExposure` 重置（`:1039-1051`）。
- `View.bCameraCut` 直接令 `ForceTarget=1`；相机 cut 时不应期待“首帧指数过渡”。UE 的 `TemporalViewState->TemporalAASampleIndex` 也会在 `View.bCameraCut` 时归零（`SceneVisibility.cpp:10139-10143`），所以曝光与 jitter 相位在 cut 上都重新开始。
- 同一帧内 `EyeAdaptationCS` 需要上一帧曝光，但此时它还要写新 buffer；解决方式是先 `SwapEyeAdaptationBuffers`，再从 `Histogram` 第 1 行读旧值（`PostProcessEyeAdaptation.cpp:833-842`；`Histogram.usf:432-433`）。多 view 时只有 `ShouldUpdateEyeAdaptationBuffer()` 为真的 owner view 更新，其余 view 复用（`:833-873`；`SceneRendering.h:2053-2062`）。

**E8. Basic 模式（reference-only）**

`PostProcessEyeAdaptation.usf:250-365`：

```
alpha = saturate(HistogramScale * clamp(log2(max(CalculateEyeAdaptationLuminance(Color*OneOverPreExposure),
                                               LuminanceMin)), -10, 20) + HistogramBias)
BasicEyeAdaptationCS: 256 线程 → 256 个 3x3? 子矩形? 的子矩形归约
LogLum = Sum(alpha * weight)/Sum(weight)，再做 (LogLum-Bias)/Scale → exp2
```

- 实际是 16×16 thread = 256 个屏幕子矩形；每个线程遍历其子矩形计算加权 alpha 均值，再通过 8 次 LDS 蝶形归约（`:305-365`）。它不是 64-bin histogram 路径；用于不支持/AEM_Basic 的模式。Maho 若只做 64-bin，不应混用 alpha 存储路径。

**E9. E6 的 `ForceTarget` 与窗口边界保护（direct-port）**

- `EyeAdaptation_ForceTarget` 是 shader uniform，从 CPU 的 `ForceTarget` 写入（`PostProcessEyeAdaptation.cpp:514-517,542`）。
- `SmoothedExposureScale`、`TargetExposureScale` 都以 `max(0.0001, exposure)` 取倒数（`.usf:186-187`）；`OldExposure` 对 `OldExposureScale==0` 用 1.0（`:178`）。移植时这三个 guard 必须保留，否则首帧/cut 会出 NaN/Inf。
- `FPostProcessEyeAdaptation` 的 `bStatePrevViewInfoIsReadOnly`/frozen 情况下不更新 view state（`SceneVisibility.cpp:10037-10040`；`PostProcessEyeAdaptation.cpp:1197-1305` 的 PreExposure 更新也受它约束）。如果 Maho 的暂停/回放需要冻结历史，应加同样的“只读历史”标志，而不是每帧重置。

### 4.3 ACES / Film / LUT

**A1. sRGB/Rec.709 ↔ AP0 ↔ AP1 与 D65/D60 Bradford（direct-port）**

`Engine/Shaders/Private/ACES/ACESCommon.ush:17-124`（3x3 矩阵按行展开）：

```
AP0_2_XYZ = [ 0.9525523959, 0.0000000000, 0.0000936786
              0.3439664498, 0.7281660966,-0.0721325464
              0.0000000000, 0.0000000000, 1.0088251844 ]
XYZ_2_AP0 = [ 1.0498110175, 0.0000000000,-0.0000974845
             -0.4959030231, 1.3733130458, 0.0982400361
              0.0000000000, 0.0000000000, 0.9912520182 ]

AP1_2_XYZ = [ 0.6624541811, 0.1340042065, 0.1561876870
              0.2722287168, 0.6740817658, 0.0536895174
             -0.0055746495, 0.0040607335, 1.0103391003 ]
XYZ_2_AP1 = [ 1.6410233797,-0.3248032942,-0.2364246952
             -0.6636628587, 1.6153315917, 0.0167563477
              0.0117218943,-0.0082844420, 0.9883948585 ]

AP0_2_AP1 = [ 1.4514393161,-0.2365107469,-0.2149285693
             -0.0765537734, 1.1762296998,-0.0996759264
              0.0083161484,-0.0060324498, 0.9977163014 ]
AP1_2_AP0 = [ 0.6954522414, 0.1406786965, 0.1638690622
              0.0447945634, 0.8596711185, 0.0955343182
             -0.0055258826, 0.0040252103, 1.0015006723 ]
AP1_RGB2Y = (0.2722287168, 0.6740817658, 0.0536895174)

XYZ_2_sRGB = [ 3.2409699419,-1.5373831776,-0.4986107603
             -0.9692436363, 1.8759675015, 0.0415550574
              0.0556300797,-0.2039769589, 1.0569715142 ]
sRGB_2_XYZ = [ 0.4123907993, 0.3575843394, 0.1804807884
              0.2126390059, 0.7151686788, 0.0721923154
              0.0193308187, 0.1191947798, 0.9505321522 ]

D65_2_D60_CAT = [ 1.0130349146, 0.0061052578,-0.0149709436
                  0.0076982301, 0.9981633521,-0.0050320385
                 -0.0028413174, 0.0046851567, 0.9245061375 ]
D60_2_D65_CAT = [ 0.9872240087,-0.0061132286, 0.0159532883
                 -0.0075983718, 1.0018614847, 0.0053300358
                  0.0030725771,-0.0050959615, 1.0816806031 ]
```

组合矩阵（`TonemapCommon.ush:150-160`）：

```
sRGB_2_AP0 = XYZ_2_AP0 * D65_2_D60_CAT * sRGB_2_XYZ
sRGB_2_AP1 = XYZ_2_AP1 * D65_2_D60_CAT * sRGB_2_XYZ
AP0_2_sRGB = XYZ_2_sRGB * D60_2_D65_CAT * AP0_2_XYZ
AP1_2_sRGB = XYZ_2_sRGB * D60_2_D65_CAT * AP1_2_XYZ
AP0_2_AP1 = XYZ_2_AP1 * AP0_2_XYZ
AP1_2_AP0 = XYZ_2_AP0 * AP1_2_XYZ
```

- `TonemapCommon.ush:156-160` 定义了这些矩阵，但 `FilmToneMap` 的入口 `ColorAP1 = LinearColor` 假设输入已是 AP1；用于 sRGB→AP1 的乘法在源码里是注释掉的临时实验（`:159-160`）。调用方必须先把颜色转到 AP1（`PostProcessCombineLUTs.usf:229` 在 LUT 内完成）。
- `D65_2_D60_CAT`/`D60_2_D65_CAT` 是 Bradford 白点适配；`ChromaticAdaptation(float2 src_xy, dst_xy)` 用 Bradford ConeResponse `{0.8951,0.2664,-0.1614; -0.7502,1.7135,0.0367; 0.0389,-0.0685,1.0296}` 与逆矩阵做 Von Kries（`ACESCommon.ush:199-231`）。

**A2. FilmToneMap（direct-port）**

`Engine/Shaders/Private/TonemapCommon.ush:148-311`：

```
ColorAP0 = AP1_2_AP0 * ColorAP1
// Glow（AP0）
sat = rgb_2_saturation(ColorAP0)
yc  = rgb_2_yc(ColorAP0, 1.75)
s   = sigmoid_shaper((sat - 0.4) / 0.2)
ColorAP0 *= 1 + glow_fwd(yc, 0.05*s, 0.08)

// Red modifier（AP0）
hue = rgb_2_hue(ColorAP0); center = center_hue(hue, 0)
hueWeight = smoothstep(0,1,1 - abs(2*center/135))^2
ColorAP0.r += hueWeight * sat * (0.03 - ColorAP0.r) * (1 - 0.82)

Working = max(0, AP0_2_AP1 * ColorAP0)
Working = lerp(dot(Working, AP1_RGB2Y), Working, 0.96)       // pre-desat

ToeScale      = 1 + FilmBlackClip - FilmToe
ShoulderScale = 1 + FilmWhiteClip - FilmShoulder

if (FilmToe > 0.8)
    ToeMatch = (1 - FilmToe - 0.18) / FilmSlope + log10(0.18)
else {
    bt = (0.18 + FilmBlackClip) / ToeScale - 1
    ToeMatch = log10(0.18) - 0.5*log((1+bt)/(1-bt)) * (ToeScale/FilmSlope)
}
StraightMatch = (1 - FilmToe)/FilmSlope - ToeMatch
ShoulderMatch = FilmShoulder/FilmSlope - StraightMatch

LogColor      = log10(Working)
StraightColor = FilmSlope * (LogColor + StraightMatch)
ToeColor      = -FilmBlackClip + 2*ToeScale / (1 + exp((-2*FilmSlope/ToeScale)*(LogColor - ToeMatch)))
ShoulderColor = 1 + FilmWhiteClip - 2*ShoulderScale / (1 + exp((2*FilmSlope/ShoulderScale)*(LogColor - ShoulderMatch)))

ToeSeg      = log10(Working) <  ToeMatch ? ToeColor : StraightColor
ShoulderSeg = log10(Working) >  ShoulderMatch ? ShoulderColor : StraightColor
t = saturate((LogColor - ToeMatch)/(ShoulderMatch - ToeMatch))
t = (ShoulderMatch < ToeMatch) ? 1 - t : t
t = (3 - 2t)t²
Tone = lerp(ToeSeg, ShoulderSeg, t)

Tone = lerp(dot(Tone, AP1_RGB2Y), Tone, 0.93)               // post-desat
return max(0, Tone)                                         // AP1 output
```

- 这是 5.6 的 `FilmToneMap` 主线（`:205-310`）；默认 `FilmSlope=0.88, Toe=0.55, Shoulder=0.26, BlackClip=0, WhiteClip=0.04`（`Scene.cpp:411-416`）。`FilmToe>0.8` 时 middle grey 走直段；`ShoulderMatch<ToeMatch` 时 `t` 反向（`:293-296`）。
- 上述公式对应默认 ACES 1.3 / SDR Film 路径。
- `FilmToneMapInverse` 是 0.374816/0.227986 等拟合反函数（`:313-343`），用于局部曝光/融合；**不是** FilmToneMap 的严格解析逆，不要把它当作 LUT 反演。

**A3. Blue Correction 与 ExpandGamut（direct-port）**

`PostProcessCombineLUTs.usf:231-285`：

```
LumaAP1 = dot(ColorAP1, AP1_RGB2Y)
Chroma  = ColorAP1 / LumaAP1
ChromaDistSqr = dot(Chroma - 1, Chroma - 1)
ExpandAmount = (1 - exp2(-4*ChromaDistSqr)) * (1 - exp2(-4*ExpandGamut*LumaAP1²))
Wide_2_XYZ = { 0.5441691,0.2395926,0.1666943;
               0.2394656,0.7021530,0.0583814;
              -0.0023439,0.0361834,1.0552183 }
Wide_2_AP1 = XYZ_2_AP1 * Wide_2_XYZ
ExpandMat  = Wide_2_AP1 * AP1_2_sRGB
ColorAP1   = lerp(ColorAP1, ExpandMat * ColorAP1, ExpandAmount)

BlueCorrect = { 0.9404372683,-0.0183068787,0.0778696104;
                0.0083786969,0.8286599939,0.1629613092;
                0.0005471261,-0.0008833746,1.0003362486 }
BlueCorrectInv = { 1.06318,0.0233956,-0.0865726;
                  -0.0106337,1.20632,-0.19569;
                  -0.000590887,0.00105248,0.999538 }
BlueCorrectAP1    = AP0_2_AP1 * BlueCorrect    * AP1_2_AP0
BlueCorrectInvAP1 = AP0_2_AP1 * BlueCorrectInv * AP1_2_AP0
ColorAP1 = lerp(ColorAP1, BlueCorrectAP1 * ColorAP1, BlueCorrection)
ToneMapped = FilmToneMap(ColorAP1)
ColorAP1 = lerp(ColorAP1, ToneMapped, ToneCurveAmount)
ColorAP1 = lerp(ColorAP1, BlueCorrectInvAP1 * ColorAP1, BlueCorrection)
FilmColor = max(0, WorkingColorSpace.FromAP1 * ColorAP1)
```

- 默认 `BlueCorrection=0.6`、`ExpandGamut=1.0`、`ToneCurveAmount=1.0`（`Scene.cpp:405-407`）。`Wide_2_XYZ` 是源码注释中 P3/AP1 之间的“ bizarre matrix ”（`:238-249`）；它把 sRGB 之外的高饱和色向 AP1 扩展。
- **顺序**：`BlueCorrect` 在 `ToneCurveAmount` 之前，`BlueCorrectInv` 在其后。若 `ToneCurveAmount=0`，两次 `BlueCorrection` 互相抵消（因为 `BlueCorrect * BlueCorrectInv = I` 的近似矩阵），所以不会改变白点；若只移植一半会造成偏蓝/白点漂移。`BlueCorrect`/`BlueCorrectInv` 是在 **AP0 空间定义**，再用 `AP1_2_AP0` 转换，不要直接在 AP1 抄矩阵元素（源码在 `:262-275` 明确做了包裹）。

**A4. AP1 ColorCorrect / ColorCorrectAll（direct-port）**

`PostProcessCombineLUTs.usf:88-140`：

```
Luma = dot(WorkingColor, AP1_RGB2Y)
c = max(0, lerp(Luma.xxx, c, Sat.xyz * Sat.w))
c = pow(c * (1/0.18), Contrast.xyz * Contrast.w) * 0.18
c = pow(c, 1 / (Gamma.xyz * Gamma.w))
c = c * (Gain.xyz * Gain.w) + (Offset.xyz + Offset.w)
```

- `ColorCorrectAll` 对 Shadows / Highlights / Midtones 分别用 `(SMH * Global)` 的 Sat/Contrast/Gamma/Gain/Offset；权重：
  - `wShadow = 1 - smoothstep(0, ColorCorrectionShadowsMax, Luma)`
  - `wHighlight = smoothstep(ColorCorrectionHighlightsMin, ColorCorrectionHighlightsMax, Luma)`
  - `wMid = 1 - wShadow - wHighlight`
- 默认 `ColorCorrectionShadowsMax=0.09`、`HighlightsMin=0.5`、`HighlightsMax=1.0`（`Scene.cpp:401-403`）；`ColorSaturation/Contrast/Gamma/Gain` 全 1、Offset 全 0（`:376-399`）。
- **位置**：在 ExpandGamut 之后、BlueCorrect 之前（`:255-257`）；即先做宽色域扩展，再做 AP1 色彩校正，再做蓝校正与 Film。不要把它移动到 ToneMap pass 后面；否则与 LUT 的“画面调色后再 tone curve”语义不同。

**A5. WhiteBalance：CCT/Tint + Bradford（adapt-interface）**

`TonemapCommon.ush:618-702`、`ACESCommon.ush:199-231`：

```
SrcWhite = (WhiteTemp < 4000) ? PlanckianLocusChromaticity(WhiteTemp)
                              : D_IlluminantChromaticity(WhiteTemp)
D65 = (0.31270, 0.32900)
SrcWhite += PlanckianIsothermal(WhiteTemp, WhiteTint) - PlanckianLocusChromaticity(WhiteTemp)
if (!bIsTemperatureWhiteBalance) { swap(SrcWhite, D65) }
M = ChromaticAdaptation(SrcWhite, D65)            // Bradford; 3x3
WBMat = XYZ_2_WCS * M * WCS_2_XYZ
out = WBMat * LinearColor
```

- `D_IlluminantChromaticity` 是 4000–25000K 的 CIE 1931 近似，`PlanckianLocusChromaticity` 是 1000–15000K 近似；`D65=(0.31270,0.32900)` 固定；`ChromaticAdaptation` 使用 Bradford 矩阵（`ACESCommon.ush:204-231`）。默认 `TemperatureType = TEMP_WhiteBalance`（即 `bIsTemperatureWhiteBalance=true`），`WhiteTemp=6500`、`WhiteTint=0`（`Scene.cpp:372-374`）。
- **不要用 Tanner Helland 黑体近似替代它做 UE 5.6 等价白平衡**；Tanner 只是 RGB 增益近似，缺少 Bradford 与 CCT 权重、且不是 D60 白点。Maho 当前 `PostProcessMath.h:267-308` 正是 Tanner + 亮度归一，只能保留给 legacy 路径。
- `PlanckianIsothermal` 的 tint 偏移方向：先由 Planck 轨迹算出 `(u,v)` 导数，再 `u += uvd.y*tint*0.05; v += -uvd.x*tint*0.05`（`TonemapCommon.ush:657-675`）；`WhiteBalance` 调用它时先减 Planck 基础点（`:685-689`）。

**A6. LUT 域的 log 编解码（direct-port）**

`GammaCorrectionCommon.ush:80-110`：

```
LogToLin(L) = exp2((L - 444/1023) * 14) * 0.18
LinToLog(x) = saturate(log2(x)/14 - log2(0.18)/14 + 444/1023)
```

- LUT 生成端用 `LogToLin(encoded) - LogToLin(0)`，采样端用 `LinToLog(LinearColor + LogToLin(0))`（`PostProcessCombineLUTs.usf:200-218`；`PostProcessTonemap.usf:310-330`）。`+LogToLin(0)` 是零值保护，使 `x=0` 映射到编码域下界而不走 `log2(0)`；两端必须成对使用，否则黑点会偏移。
- `LogToLin(0)` 的数值约为 `0.0027`（由 444/1023 与 14/0.18 决定；用 UE 的公式在浮点下求值即可，不要写死十进制常量）。
- 动态范围由 14 档决定：编码域 `[0,1]` 对应线性约 `[0, 2^(14-444*14/1023)*0.18]`；它是 LUT 的固定域，与 histogram 的 `HistogramLogMin/Max` 无关。

**A7. LUT 生成的中性格点与 2D/3D 展开（adapt-interface）**

`PostProcessCombineLUTs.usf:159-188`；`PostProcessCommon.ush:167-181`：

```
// 3D
UV = InUV - 0.5/N
Neutral = (UV * N/(N-1), layer/(N-1))

// 2D unwrap (N=32 → 1024x32)
UV -= (0.49999/(N*N), 0.49999/N)
Scale = N/(N-1)
R = frac(UV.x * N); B = UV.x - R/N; G = UV.y
Neutral = RGB * Scale

// 2D sample
IntW = floor(UVW.z*N - 0.5); FracW = UVW.z*N - 0.5 - IntW
U = (UVW.x + IntW)/N; V = UVW.y
RG0 = sample(U,V); RG1 = sample(U+1/N,V); lerp(RG0,RG1,FracW)
```

- 3D 路径的 `LayerIndex` 是 `gl_GlobalInvocationID.z`（compute）或 GS 的 layer（graphics）；`0..N-1`。2D 路径用 `N*N` 宽展开，z 定位到 `IntW` 与 `IntW+1` 两片，再按 `FracW` 混合。`0.49999` 是为了避免 `UV` 落到负值（`:175`）。
- 采样端的 `UVW = LUTEncodedColor * LUTScale + LUTOffset`，`LUTScale=(N-1)/N`、`LUTOffset=0.5/N`（`PostProcessTonemap.usf:334`；`PostProcessTonemap.cpp:1731-1734`）；采样器是 `BilinearClamp`，3D/2D 的 `ColorGradingLUTSampler` 都是该 sampler（`PostProcessTonemap.cpp:1654-1656`）。半纹素缩放/偏移保证 LUT 的格点位置与采样点中心对齐。

**A8. sRGB/Rec709 OETF、LUT 的设备编码（direct-port）**

- `GammaCorrectionCommon.ush:16-52`：`LinearToSrgbBranchless` / `LinearToSrgbBranching`、`sRGBToLinear`、`LinearTo709Branchless`。精确公式见 §2.4。
- `PostProcessCombineLUTs.usf:343-354` 在 `sRGB` 输出设备上对 LUT 输出做 `LinearToSrgb`；`357-364` 对 Rec709 做 `LinearTo709Branchless`；`367-379` 对 ACES HDR 输出先 `ACESOutputTransform` 再 `AP1_2_Output` 再 `LinearToST2084`；`382-391` 对 scRGB 输出做 `AP1_2_sRGB * ODT/80`；`393-397` 对 LinearEXR 做 `LinearToST2084`；`399-409` 做无 tone curve / 带 tone curve 的线性输出；`413-421` 做显式 gamma。**设备编码是 LUT 的一部分**，ToneMap 不得再按分支重复做。
- `GetOutputDevice() >= TONEMAPPER_OUTPUT_ACES1000nitST2084` 是 PQ 域的分支条件；`TONEMAPPER_OUTPUT_sRGB=0`、`Rec709=1`、`ExplicitGamma=2`、`ACES1000ST2084=3`、`ACES2000ST2084=4`、`ACES1000ScRGB=5`、`ACES2000ScRGB=6`、`LinearEXR=7`、`NoToneCurve=8`、`WithToneCurve=9`（`TonemapCommon.ush:22-32`）。Maho 的 Vulkan SDR 输出应只走 sRGB/Rec709/显式 gamma 之一，不要走 PQ 分支。

**A9. 量化 dither（reference-only in UE 5.6）**

`PostProcessTonemap.usf:771-810`：

```
GrainUniform = GrainFromUV(GrainUV.zw) = frac(sin(x + y*543.31) * 493013) // :190-194
GrainNP = Uniform*2 - 1
GrainTriangular = sign(GrainNP)*(1 - sqrt(1 - abs(GrainNP))) // 三角分布
OutColor.rgb += FinalGrain * BackbufferQuantizationDithering
```

- 该块在 `#if (!USE_GAMMA_ONLY && 0)` 下，即UE 5.6 实际 **关闭**；`BackbufferQuantizationDithering` 仍按目标格式计算（`PostProcessTonemap.cpp:1705-1730`）：10-bit 默认 `1/1023`，8-bit `1/255`；如果 `r.BackbufferQuantizationDitheringOverride` 给出位数，则为 `1/(2^bits-1)`（`:80-84`）。
- 移植建议：在编码域（sRGB）加三角 dither，幅度为 1 LSB；不要在线性域加。Maho 当前已有 `PostProcessIgn` 加在 sRGB 之后（`KPostProcessGlsl.glsl:168-172`），可保留；但如果 LUT 路径已经输出设备编码，dither 应在 LUT 之后，并且幅度仍按 8-bit 输出。

**A10. ACES 1.3 HDR `ACESOutputTransform`（reference-only for SDR）**

- SDR 设备输出（sRGB/Rec709/显式 gamma）走的是 `FilmToneMap` 在 LUT 中的结果；**只有** `HDR_ACES_*` / scRGB 等设备才走 `ACESOutputTransform`（`PostProcessCombineLUTs.usf:367-391`）。默认 `r.HDR.Aces.Version=1` 用 ACES 1.3 的 `ACESOutputTransform`（`ACES_v1.3.ush:1026-1069`），`OutputTransform` 内含 `rrt_sweeteners`（RRT glow/red/saturation，`:883-909`）与 `ssts_f3` tone scale；这与 SDR 的 `FilmToneMap` 是两套函数，不要混用。HDR 分支还包含 `white_limiting`、`UE_ACES_EOTF`、`surround` 等（`TonemapCommon.ush:396-411,416-488`）。

### 4.4 TSR

**T1. Halton(2,3) Jitter、周期扩展与投影 NDC 偏移（direct-port）**

`SceneVisibility.cpp:10083-10127,10158-10282`；`SceneView.h:601-615`：

```
TemporalAASamples = TSR ? 8 : clamp(CVarTemporalAASamples,1,255)
if (bTemporalUpsampling && r.TemporalAAScaleSamples != 0)
    TemporalAASamples = RoundToInt(TemporalAASamples * max(1, 1/(EffectivePrimaryResolutionFraction²)))

// TSR 专用素数吸附：
for (PrimeNumberId = max(4,(TemporalAASamples-1)/5); ...; ++)
    if (kFirstPrimeNumbers[PrimeNumberId] >= TemporalAASamples) { TemporalAASamples = prime; break; }

// 低分辨率/上采样分支：
SampleX = Halton(TemporalSampleIndex + 1, 2) - 0.5
SampleY = Halton(TemporalSampleIndex + 1, 3) - 0.5
// 投影：
Projection.M[2][0] += SampleX * 2.0 / ViewRect.Width()
Projection.M[2][1] += SampleY * -2.0 / ViewRect.Height()       // Y 取负
```

- `EffectivePrimaryResolutionFraction = View.ViewRect.Width() / SecondaryViewRectSize().X`（`:10081`）。`View.ViewRect` 是低分输入视图，`SecondaryViewRectSize` 是全分输出。
- 以 TSR 强制 8、`r.TemporalAAScaleSamples=1`、`TemporalUpscale` 为例：
  - 50%：`Round(8*4)=32` → 素数 **37**
  - 67%：`Round(8/0.4444)=18` → **19**
  - 75%：`Round(8/0.5625)=14` → **17**
  - 100%：`Round(8)=8` → **11**（这个“100% 也吸附到 11”是 TSR 源码的直接结果）
- `TemporalSampleIndex` 从 `TemporalAASampleIndex+1` 开始，`>= TemporalAASamples` 或 `View.bCameraCut` 时归零（`:10139-10143`）。所以 **cut 时 jitter 相位必须重置**，只改 index 进位不够。
- TSR 的 `TemporalUpscale` 分支用均匀 `[-0.5,0.5]` 的 Halton；不是 TAA 的 Box-Muller 高斯分支（`else if (View.IsPerspectiveProjection())`，`:10237-10263`）。投影偏移对 perspective 写 `M[2][0]/M[2][1]`，对 ortho 写 `M[3][0]/M[3][1]`（`SceneView.h:601-615`）。

**T2. InputRect → OutputRect 与像素中心对齐（direct-port）**

`TemporalSuperResolution.cpp:1838-1868,2016-2033,3059-3064`；`TSRUpdateHistory.usf:660-700`：

```
InputRect = View.ViewRect                         // low-res primary
OutputRect = (0,0)..View.GetSecondaryViewRectSize()  // full output (MainUpsampling)
OutputRect = View.ViewRect.Size()                    // Main (no upscale)

InputInfo = Viewport(InputExtent, InputRect)
InputPixelPosMin = InputInfo.ViewportMin
InputPixelPosMax = InputInfo.ViewportMax - 1
InputPixelPosToScreenPos = (I + 0.5) * ChangeBasis(TexelPosition -> ScreenPosition)

ViewportUVToInputPPCo = I * InputInfo.ViewportSize + InputJitter + InputPixelPosMin
HistoryPixelPosToViewportUV = (I + 0.5) * HistoryInfo.ViewportSizeInverse
HistoryPixelPosToInputPPCo  = HistoryPixelPosToViewportUV * ViewportUVToInputPPCo

// 像素中心对齐：
InputPPCo = HistoryPixelPosToInputPPCo(HistoryPixelPos)
InputPKK  = floor(InputPPCo) + 0.5
dInputKO  = InputPPCo - InputPKK
```

- 关键点：`+0.5` 是 **像素中心**；`floor(InputPPCo)+0.5` 是最近的低分像素中心；`dInputKO` 是输出像素中心相对低分中心的亚像素偏移，范围约 `[-0.5,0.5]`。Jitter 加在 `ViewportUVToInputPPCo` 中（低分输入像素单位），因此输出采样位置包含本帧 jitter；历史查找另行使用 `ScreenPosToPrevHistoryBufferUV`，不重复扣 jitter（旧 jitter 由历史自然携带）。
- `InputPixelPosMin/Max` 是输入 viewport 的像素范围；`ClampPixelOffset` 用这个范围把采样点夹进有效输入（`TSRKernels.ush:101-180,259-282`）。

**T3. Reverse-Z 最近深度（direct-port，3x3 加载但十字比较）**

`TSRDepthVelocityAnalysis.ush:256-322`：

```
Pack(offset, z) = ((asuint(z) << 2) & ~0xF)
                | (uint(1+offset.x) << 0)
                | (uint(1+offset.y) << 2)
Unpack: z = asfloat((Packed & ~0xF) >> 2); offset = ((P>>0)&3)-1, ((P>>2)&3)-1

P = Pack((0,0), Z_center)
for i = 0, 2:                           // kPairOffsets[0]=(1,0), [2]=(0,1)
    Z0 = Z(+kPairOffsets[i]); Z1 = Z(-kPairOffsets[i])
    if (depth edge detection)
        DepthDiff = |Z1-Z0|; DepthVariation=(Z0+Z1)/2 - Z_center
        if (DepthVariation > max(DepthDiff*0.25, DeviceZError))
            P = max(P, Pack(+offset,Z0)); P = max(P, Pack(-offset,Z1))
    else
        P = max(P, Pack(+offset,Z0)); P = max(P, Pack(-offset,Z1))
Unpack(P) -> ReprojectionOffset, ClosestDeviceZ
```

- `max` 选择最近深度依赖 **Reverse-Z**：`DeviceZ` 越大越近；正浮点 `asuint` 保序；打包把深度放高位、偏移放低位，因此整数 `max` 先比深度、平局比偏移。**这只对 `[0,1]` 非负 DeviceZ 成立**；若使用标准 Z（近平面=0、远平面=1）或负值，`max` 语义会反向/错序（注释 `TSRDepthVelocityAnalysis.ush:270-317`）。
- `FetchDepthVelocity3x3` 加载完整 3x3，`FindClosestDepthOffset` 只比较中心 + `(±1,0)`、`(0,±1)`。如果移植时把 3x3 九个点都拿来选最近，会在对角前景上选到不该选的深度，速度膨胀行为不同。
- `CONFIG_DEPTH_EDGE_DETECTION` 只在 `DepthVariation > max(0.25*|Z1-Z0|, DeviceZError)` 时做膨胀；`DeviceZError` 是“一个像素世界宽度在该深度造成的 DeviceZ 变化”（`TSRDepthVelocityAnalysis.ush:39-47`），防止斜面误膨胀。

**T4. 5-tap Catmull-Rom 历史滤波与负瓣回退（direct-port）**

`TSRKernels.ush:355-395`；`TSRUpdateHistory.usf:962-1055`：

```
px = uv * Size
iuv = floor(px - 0.5) + 1
f = px - iuv
uv = (1.25 - f²)*f + 0.5
t0 = (0.25*f² - 0.0625) * (1.125 - 0.5*f².yx)
w0 = t0 - 2f*t0
w3 = t0 + 2f*t0
center = 1 - w0.x - w3.x - w0.y - w3.y
// 5 个 UV 相对 cuv=(iuv-0.5)*InvSize：
//  (cuv - x, uv.y), (cuv + 2x, uv.y), cuv+uv, (uv.x, cuv - y), (uv.x, cuv + 2y)
// 权重 (w0.x, w3.x, center, w0.y, w3.y)
```

- 每个 tap 先 clamp 到 `PrevHistoryInfo_UVViewportBilinearMin/Max`（`TSRUpdateHistory.usf:967-971`），再 bilinear 取样；`f=0` 时 `w0=w3=0, center=1`，整数对齐时退化为单 tap，静帧不因重采样变糊。
- `Catmull-Rom` 有负瓣；`TSRUpdateHistory.usf:1029-1055` 对 5-tap 累加结果检查 `AccumulateHighFrequency < 0`（含 NaN 比较为假的情况），如果任一通道为负则 **整像素回退到中心 tap（`RawHighFrequency[2]`）**，然后 `-min(-x,0)` 把结果钳到 ≥0。不要逐通道 clamp 再留负瓣；高光边缘会出现黑边/闪点。
- 负瓣保护是 **逐像素** 的，不是每个 tap 的 clamp；`BICUBIC_CATMULL_ROM_SAMPLES=5`（`Engine/Shaders/Private/TextureSampling.ush:128`）。Maho 已有等价类 `TaaCatmullRom5`（`KTaaMathGlsl.glsl:58-96`），其负瓣回退已实现；不要另写一套。

**T5. 低分输入重建核与亚像素权重（direct-port）**

`TSRKernels.ush:436-455`；`TSRUpdateHistory.usf:38-56,263-384,1109-1246`：

```
w(d; UpscaleFactor, MinimalContribution) =
    saturate((0.9 * saturate(UpscaleFactor² * |d|²) - 1.9) * saturate(UpscaleFactor² * |d|²) + (1 + MinimalContribution))
// 其中 d = InputPixelOffset - dInputKO
```

- `TSRUpdateHistory.usf` 在 Epic 质量下用 5 个样本（`CONFIG_SAMPLES_PLUS_MOVE_FAR`：中心 + 最近轴的 ±1 + 两个“方角”移动样本；`CONFIG_SAMPLES_COUNT=5`，`:38-56,73-82`）；Low/Medium 用 `CONFIG_SAMPLES_PLUS`（5 个“十字”样本）；High/Epic 开启 rejection anti-aliasing。`ComputeInputKernelSamplePosition` 根据 `dInputKO` 的符号选择方向（`KOSign`/`iKOSign`），并把样本夹到 `InputPixelPosMin/Max`（`:263-384`）。`bIsDuplicatedSample` 在方角重合时置 true，权重置 0（`:1171-1199`）。
- 当前帧滤波：
  ```
  for each sample: toneWeight = HdrWeight4(inputColor)
  filtered += spatialWeight * toneWeight * inputColor
  weightSum += spatialWeight * toneWeight
  filtered /= weightSum
  ```
  （`:1204-1246`）。`HdrWeight4` 见 T6；`MinimalContribution=0.005`（样本）来自 `:1187`。
- 内核被 `dInputKO` 的亚像素偏移驱动，而不是只乘一个整体 sharpness；因此它与 Maho 现有的 `PostProcessTsrReconstruct`（3x3 bilinear Catmull-Rom，按 `UpsampleSharpness` 混合）不是同一个核。Maho 的现有核在“均匀图像/线性斜坡”上有 partition-of-unity 和 first-moment 性质（`KPostProcessTsrGlsl.glsl:12-64` 注释），是一个合法方案；如果要的是 UE 5.6 等价，应使用上面的 `ComputeSampleWeigth` + `HdrWeight4` + 5 样本，而不是 Catmull-Rom 3x3。

**T6. GCS/SMCS 与 TSR Karis HDR 权重（direct-port）**

`TSRColorSpace.ush:41-238`：

```
LinearToGCS(C) = C / (C + 0.17)
GCSToLinear(G) = G * min(0.17 / (1-G), MaxHalfFloat)
LinearToSMCS(C) = LinearToGCS(C)^2
GCSToSMCS(G) = G^2
SMCSToGCS(S) = sqrt(S)
Luma4(C) = 2G + R + B
HdrWeightY(Luma) = max(0.0001, rcp(Luma + 4))
HdrWeight4(C) = HdrWeightY(Luma4(C))
```

- `Luma4` 是 4 倍真实 luma（`(R+2G+B)`），所以 `HdrWeight4=1/(1+Y)`；`HDR_WEIGHT_SAFE_MIN_VALUE=0.0001` 防止 FP16 下高光权重归零（`:52-53,190-238`）。
- `SMCS=(C/(C+0.17))²` 是“近似 tone curve 的感知域”；`GCS=C/(C+0.17)` 是存进 history 的 gamma 编码；`GCSToSMCS(G)=G²` 是性能路径。若移植 TSR 的 rejection/guide，必须同时移植这套域和 `BackbufferQuantizationError=0.5/1024`（`TSRColorSpace.ush:244-248`），否则阈值全部失去意义。
- UE 5.6 的 `TemporalAA.usf` 使用 YCoCg + Karis 方差裁剪，但 **TSR 不使用 YCoCg**；Maho 当前 TSR 的 YCoCg 方差裁剪需要与该事实区分（见 §5、§6）。

**T7. 历史样本上限与自适应 blend（direct-port）**

`TemporalSuperResolution.cpp:1797,1961-1968,3066-3071,2858`：

```
MaxHistorySampleCount = clamp(r.TSR.History.SampleCount, 8, 32)        // 默认 16
HistorySampleCount   = MaxHistorySampleCount / OutputToHistoryFraction²
HistoryHisteresis    = 1 / HistorySampleCount
WeightClampingRejection = 1 - (HistoryRejectionSampleCount / OutputToHistoryFraction²) * HistoryHisteresis
WeightClampingPixelSpeedAmplitude = clamp(1 - VelocityWeightClampingSampleCount*HistoryHisteresis, 0, 1)
InvWeightClampingPixelSpeed = 1 / (VelocityWeightClampingPixelSpeed * OutputToHistoryFraction)
TheoricBlendFactor = 1 / (1 + MaxHistorySampleCount / OutputToInputFraction²)
```

- 历史在 100% 输出时 `HistorySampleCount=16`；在 200% 历史时 `HistorySampleCount=4`（因为 4 个历史像素对应 1 个输出像素，需要降低单像素有效样本数）。`MaxHistorySampleCount` 是“每输出像素”的上限，不是每历史像素。
- `UpdateHistory` 的当前/历史权重（`TSRUpdateHistory.usf:1109-1168,1282-1298`）：
  ```
  CurrentWeight = InputPixelAlignment * HistoryHisteresis
  PrevWeight    = min( (CurrentWeight or CoarseCurrentContribution) * (1-MinRejectionBlendFactor)/MinRejectionBlendFactor,
                       ClampedPrevHistoryValidity )
  PrevWeight    = min(PrevWeight, 1 - CurrentWeight)
  OutputValidity = CurrentWeight + PrevWeight
  FinalValidity = ceil(255 * OutputValidity)/255
  ```
  不要只按 `1/16` 做固定 `lerp`；否则在拒绝/运动/200% 历史时稳定性不同。`PrevWeight` 还会再用 `MaxValidity`（速度 + luma 差）和 `MaxWeight` 限幅（`:1261-1279`）。
- `MaxHistorySampleCount` 的 8..32 clamp 是强制范围：小于 8 不稳定，大于 32 与 8-bit validity 编码冲突（源码注释 `:43-51`）。

**T8. Disocclusion / off-screen / camera cut（direct-port）**

`TSRCommon.ush:428-436`；`TSRUpdateHistory.usf:905-921`；`TemporalSuperResolution.cpp:1898-1903,3083-3090`：

```
bIsCameraCut = bCameraCut != 0
bIsOutOfBounds = max(|ScreenPos.x|, |ScreenPos.y|) >= 1.0
bIsOffScreen = bIsCameraCut || bIsOutOfBounds
bIsDisoccluded = !bIsOffScreen && bIsParallaxRejected
```

- `bCameraCut` 的 CPU 侧判定包括 `!InputHistory.IsValid()`、`View.bCameraCut`、历史格式 bit 变化（`TemporalSuperResolution.cpp:1898-1903`）；为真时历史纹理换成 black dummy，`PrevFrameIndex=0`（`:3083-3090`）。`TSRUpdateHistory.usf:939-946` 在 offscreen 时直接令 `PrevHighFrequencyColor=0, PrevHistoryValidity=0`；这正是“历史重置”的 shader 侧实现。
- 出屏比较是 `>=1`（不是 `>1`）；`ScreenPos` 是未乘 `w` 的 NDC 归一化屏幕位置。不要误写成 UV 的 `[0,1]` 比较。`bIsParallaxRejected` 由 `TSRClosestOccluder`/深度测试提供；`bIsDisoccluded` 只在非 offscreen 时成立（`TSRCommon.ush:429-436`）。
- `bCameraCut` 同时让 TSR 的 `SpatialAntiAliasingLerp=1`、`MinRejectionBlendFactor=1`、`KernelInputToHistoryLerp=0`（`TSRUpdateHistory.usf:1093,1115-1116,1160`），即完全不用历史。

**T9. 历史写回的 NaN/Inf/负值保护（direct-port）**

`TSRUpdateHistory.usf:1340-1351`：

```
FinalHighFrequencyColor = -min(-FinalHighFrequencyColor, 0)   // 逐通道把负值/NaN 变0
FinalHighFrequencyColor = min(FinalHighFrequencyColor, 64512) // Max10BitsFloat = 64512
// alpha：>0.995→1，<0.005→0（仅 SupportsAlpha）
```

- `Max10BitsFloat=64512.0` 在 `Engine/Shaders/Private/Common.ush:163`；`LargestSceneColorRGB = 65504*0.25 = 16376`（`TSRColorSpace.ush:42-43`）用于 `Luma4` 的 FP16 安全上界。历史写回的最大值用 64512 而非 65504，避免 R11G11B10F 的 10-bit 蓝通道在量化时溢出（与 Bloom 的 64000 一致思路）。
- 当前帧滤波后也 `min(FilteredInputColor, LargestSceneColorRGB)`（`:1238-1246`）；`SceneColor` 输入先 `min(..., ColorMax10BitsFloat)`（`:443-447`）。这些 clamp 应放在写回/滤波之后，而不是在读取时随手 clamp（否则会改变 5-tap 的权重）。

**T10. TSR 的 3x3 包围盒/拒绝（reference-only 完整版；Maho 当前用 YCoCg 版本）**

- UE 5.6 的 TSR rejection 以 `TSRShadingAnalysis.ush:458-590` 的 3x3 加权均值/包围盒 + `ClampError` 扩张 + `RawRejection`/`OutRejectionClampBlend` 为中心（详细公式见 `docs/ue_distill/RenderMotionVectorsTsr_UE56_DISTILL.md` 的 §4.3e）。它不是 `mu ± k sigma`。
- Maho 现有 TSR 的 YCoCg variance clip（`KTsrComputeBody.glsl:53-91`）是把 TAA 的邻域统计移植到 TSR；它可以作为高质量选项，但**不能与 UE 5.6 的 rejection 公式互换**。如果只补“历史 5-tap/低分重建/jitter”，可以保留；如果要做 UE 5.6 等价，必须先切到 GCS/SMCS 并移植完整 rejection/guide/moire/thin-geometry（工作量大，`TSRRejectShading.usf` 还依赖卷积网络/wave ops）。

**T11. TSR 输入/历史分辨率接口（adapt-interface）**

`TemporalSuperResolution.cpp:1838-1868,1921-1968,2060-2110,3066-3074`：

- `HistorySize` 由 `r.TSR.History.ScreenPercentage` 决定 100%/200%；`OutputToHistoryFraction²` 进入 `HistorySampleCount`；`InputToHistoryFraction²` 进入旧 `HistorySampleCount` 和 `TheoricBlendFactor`。这些系数必须全部由真实 `InputRect/OutputRect/HistorySize` 计算，不能写死 1。
- `InputToHistoryFactor = HistorySize.X / InputRect.Width()` 进入 `KernelInputToHistoryFactor` 的混合（`TSRUpdateHistory.usf:1109-1168`）；低分输入与 200% 历史同时开启时，该因子 = (2*OutputW)/(InputW)，核宽度和样本权重都会变。`ReprojectionFieldAntiAliasVelocityThreshold = Square(max(PixelSpeed/OutputToInputFraction, 1/64))`（`.cpp:2390-2393`）同样依赖比例；漏掉它会让低分输入的抗锯齿场过强/过弱。
- **低分历史是错误假设**：`History.ColorArray` 分配在 `HistoryExtent`（100%/200% output），不是 `InputExtent`；`TSRUpdateHistory` 的 dispatch 是 `HistorySize`（`:3208-3231`），`TSRResolveHistory` 负责回 output（`:3234-3317`）。如果为省内存把历史放到 low-res，就失去了 TSR 的核心 sharpness/temporal 细节。

**T12. 相机 cut / 分辨率变化 / 格式变化的重置（direct-port）**

- `bCameraCut` 还包括 `ETSRHistoryFormatBits(InputHistory.FormatBit) != HistoryFormatBits`（`:1900-1903`）与 `bCameraCutResurrection` 的 extent/format/array/mips 检查（`:2114-2129`）。切换 `r.TSR.History.R11G11B10`、alpha、flickering、分辨率、历史倍率时，旧历史与当前不兼容，必须走 black dummy/cut，而不是继续重投影。

## 5. 工业避坑与边界条件

### 5.1 Bloom

1. **阈值是曝光后空间，不是场景参考空间**：`Luma(Scene*OneOverPreExposure) * EyeAdaptation.x`。如果 Maho 的 SceneColor 已经乘了曝光（例如 FrameExport 的 binary16 安全缩放），必须确认 `ExposureScale` 不会二次乘；如果只把颜色乘了曝光而阈值又按场景 lum，Bloom 强度会随曝光变化（`PostProcessBloom.usf:39-66`）。
2. **`BloomThreshold=-1` 是“跳过 Setup”的哨兵**，不是物理阈值；`bThresholdEnabled = Inputs.Threshold > -1.0f`（`PostProcessBloomSetup.cpp:127`）。把 -1 当阈值（无论什么亮度都 bloom）会改变 `bBloomSetupRequiredEnabled` 和 chain 复用。默认 `FPostProcessSettings.BloomThreshold=-1`（`Scene.cpp:423`）。
3. **5.6 SOG 无 soft-knee**：`saturate((Luma*Exposure - Threshold)*0.5)` 的斜率固定 0.5、宽度 2.0；没有 `BloomKnee`。把 COD:AW 的 `Soft²/(4K)` 端口并宣称“UE 5.6 等价”是错误的；Maho 当前 `KPostProcessMathGlsl.glsl:124-132` 是 COD:AW 版。
4. **SOG 的 Stage 数必须与 `EBloomQuality::MAX` 一致**：`checkf(chain && GetStageCount()==EBloomQuality::MAX)`（`PostProcessBloomSetup.cpp:199`）；`BloomQualityToSceneDownsampleStage` 的 sentinel `-1` 只是索引占位（`:235-243`）。Q1/Q2 用 3 级，Q3 4 级，Q4 5 级，Q5 6 级；`r.BloomQuality` 默认 5。
5. **4-tap box 不是 13-tap**：4 个 bilinear tap 的足迹是 4×4；LOW 是 1 个 filtered sample。不要在被 5.6 代码覆盖前把 13-tap 当 5.6 的实现；如果保留 Maho legacy 13-tap，应和新的 5.6 SOG 分开 mip/资源/质量语义。
6. **Gaussian 核的常数与配对**：`-16.7` 是为了匹配旧观感的经验常数，不是标准高斯 `-0.5`；`CrossCenterWeight` 会改为 `(1-|x|)^c` 或 lerp；最后一个 tap 必须单独在中心；权重最终必须归一。漏掉最后 tap 规则/归一化会在高半径时产生能量漂移和 halo 离心（`PostProcessWeightedSampleSum.cpp:94-116,160-187`）。
7. **采样数有限**：unrolled 上限 32、dynamic 上限 128；`r.Filter.LoopMode` 默认 0；`r.Filter.SizeScale` clamp 0.1..10；`FastBlurThreshold=7` 时横向会降到半宽（`PostProcessWeightedSampleSum.cpp:118-136,149-155,486-489`）。如果 Maho 改为 GLSL 固定循环，必须把 `SampleCountMax`/半径上限写成显式常量并在 CPU 侧做同样的 clamp。
8. **FP16 溢出只对移动端 Karis**：`Luma4=R+B+2G` 在 FP16 下 HDR>16384 溢出；5.6 用 32-bit float 计算 Karis 并用 clamp 64000（`PostProcessTonemap.usf:900-927`）。桌面 SOG 的 `half BloomAmount`/half color 也要防御；BloomSetup 没有显式 `isfinite` clamp（`PostProcessBloom.usf:59-61`），应在 Maho 侧在 SceneColor/NaN 入口加 clamp，而不是依赖 Bloom 的后续 `max(0)`。
9. **严格能量守恒只在 FFT**：SOG 的每个 Gaussian kernel 归一，但 Stage 之间是 `Additive`，且 tint 是 `Intensity/6`，没有 `center+scatter=total` 的拆分（`PostProcessBloomSetup.cpp:253-270`）。如果规格写“能量守恒”，必须实现 FFT 的中心/散射拆分或明确声明是艺术加法 Bloom；不要用重标定常数伪装。
10. **FFT 循环终止与核能量前提**：`ScatterDispersionTexture` 循环条件为 `X>1 && Y>1`（`PostProcessFFTBloom.cpp:512`），假设近方形核；`FinalCenter=Total-FinalScatter` 在 scatter 强度>1 时可负，最后由 `saturate` 截断（`BloomFinalizeApplyConstants.usf:36-41`）。`Tint` 的 `max3` 若全 0 会除法；应在 Maho 实现时加 `max(MaxE, eps)`，但这不改变有能量 kernel 的 UE 结果。
11. **FFT 的 `SceneColorApplyParameters` 只在支持 buffer 的平台上可用**：`check(FTonemapInputs::SupportsSceneColorApplyParametersBuffer(...))`（`PostProcessFFTBloom.cpp:869`）；Maho 若没有这个 buffer 概念，必须定义等价 contract（SceneColor 乘数 vs Tonemap tint）。不要悄悄丢弃 `SceneColorApplyParameters`，否则 FFT 能量拆分会失效。

### 5.2 Histogram / EyeAdaptation

12. **默认 atomic 路径不是 legacy**：`r.Histogram.UseAtomic=1`（`PostProcessHistogram.cpp:16-19,455-473`）。atomic 路径 `HistogramConvertCS` 的 `Val *= 0.5` + `NormalizeFactor=1/(W*H)` 是兼容旧 reduce 的精确步骤（`Histogram.usf:390-435`）；自己实现时若省掉 0.5 或归一化，`LowPercent/HighPercent` 与 `HistogramSum` 都失真。
13. **桶位置用 `i/(N-1)`**：`ComputeAverageLuminanceWithoutOutlier` 用 `ComputeLogLuminanceFromHistogramPosition(i/(N-1))`（`PostProcessHistogramCommon.ush:148`），它与二进制桶时的 `fBucket=saturate(pos)*(N-1)` 相配。换成 `(i+0.5)/N` 会系统性改变平均值，尤其低亮度端。
14. **Low/High 是权重比例不是 bin 数**，且低端/高端按“部分 bin”裁剪（`:130-155`）；Low/High 先 clamp 1..99% 并保证 Low≤High（`PostProcessEyeAdaptation.cpp:391-392`）。不要把历史/直方图 Sum 不做面积归一就与 `LowPercent` 比较（atomic 路径已归一）。
15. **BlackHistogramBucketInfluence 默认 0**：bin0 被乘 0，纯黑像素不参与；editor 黑边依赖它。若项目画面真的包含大量黑像素/夜景区，需显式调到 1.0，并重新测试曝光收敛（`PostProcessEyeAdaptation.cpp:68-74`；`Histogram.usf:176-179`）。
16. **Histogram 第 1 行是旧曝光，不是第二直方图**：`EyeAdaptationCS` 读 `HistogramTexture.Load(int3(0,1,0)).x`（`PostProcessEyeAdaptation.usf:234`）。`FHistogramReducePS`/`HistogramConvertCS` 必须把旧 `EyeAdaptationBuffer[0]` 复制到该位置，否则适应会一直从 1.0 开始（`PostProcessHistogramReduce.usf:43-46`；`Histogram.usf:432-433`）。
17. **曝光缓冲是双缓冲，不是每帧清零**：`SwapEyeAdaptationBuffers` + 读 `LastExposure`（`.cpp:837-842,1146-1171`）；首建 buffer 初值全 1（`:1114-1117`）。多 view 只有 owner 更新（`:833,981`）。Maho 当前是单全局 buffer（`PostProcessModule.cpp:1468-1477`）；如果多 view 同帧渲染，曝光会串，需要在 slot/ViewId 上分散或明确只支持单 view。
18. **ForceTarget 的四个条件**：camera cut、manual、`MinBrightness>=MaxBrightness`、speed<0（`:511-517`）。不要只在 cut 时 snap；manual/无效范围同样要 snap。`ForceTarget` 是 shader uniform，不是 CPU 侧直接改 exposure。
19. **M 的 1/60**：`ExponentialUpM/DownM` 用 `kFrameTimeEps=1/60`（`:503-505`）；如果 Maho 改 DeltaTime 单位/固定步长，必须保持这个推导常数对应的帧长，否则指数段斜率在 StartDistance 处不连续。`StartTime` 用 `StartDistance/max(speed,0.001)`，speed=0 也不能除零。
20. **扩展亮度范围的单位**：开启 `ExtendDefaultLuminanceRange` 后 `AutoExposureMinBrightness/MaxBrightness`、`HistogramLogMin/Max` 都是 EV100，需经 `EV100ToLuminance/EV100ToLog2` 转换；不开启时是直接亮度和 log2 范围（`PostProcessEyeAdaptation.cpp:394-395,440-450`）。不要把 EV100 数值直接与 `exp2`/亮度混用。
21. **PreExposure 是复合量**：`PreExposure = SceneColorTint * GlobalExposure * VignetteMask * LocalExposure`（`PostProcessEyeAdaptation.cpp:1283-1284`）；`GlobalExposure` 对 manual 用 fixed，对自动用上一次 `LastExposure`。只改 `Exposure` 而不同步 PreExposure，会让 Bloom 阈值/场景预曝光与最终显示不一致；这也是 `PostProcessBloom.usf` 同时乘 `OneOverPreExposure` 与 `PreExposure` 的原因。
22. **readback 有一帧延迟**：`UpdateLastExposureFromBuffer` 取就绪的最旧/最新 readback（`.cpp:1123-1171`），不是 CPU 当帧拿到 GPU 新值；曲线补偿用的 `GetLastAverageSceneLuminance` 也是上一帧。不要在 CPU 侧用 readback 做“当帧曝光”控制，GPU 回路才是权威（`:173-175` 的注释）。

### 5.3 ACES / Film / LUT

23. **LUT 已经设备编码**：sRGB 输出分支在 LUT 生成时做 `LinearToSrgb`（`PostProcessCombineLUTs.usf:343-354`）；ToneMap 只 `OutDeviceColor`（`PostProcessTonemap.usf:740-766`）。LUT 后再套 sRGB 会双重编码（暗部尤其明显）；反之在 LUT 前套 sRGB 会让 log 解码错误。
24. **`FilmToneMap` 输入是 AP1**：`TonemapCommon.ush:159` 直接 `ColorAP1 = LinearColor`，sRGB→AP1 的转换在源码里是注释掉的实验（`:160`）。LUT 里调用前已经 `WorkingColorSpace.ToAP1`（`PostProcessCombineLUTs.usf:229`）；Maho 当前 `PostProcessFilmCurve` 从 sRGB 进入并转 AP1（`KPostProcessGlsl.glsl:109`），在 LUT 路径中会二次转换，必须用 AP1 入口版本。
25. **Blue Correction 是成对的**：`BlueCorrectAP1` 在 Film 前、`BlueCorrectInvAP1` 在 Film 后（`PostProcessCombineLUTs.usf:278-285`）；且矩阵包在 `AP0_2_AP1/AP1_2_AP0` 之间（`:274-275`）。只做前一半会在高饱和色/白点偏色；`ToneCurveAmount=0` 时两半应抵消。
26. **WhiteBalance 的单位/类型**：`TemperatureType` 默认 `TEMP_WhiteBalance`，`bIsTemperatureWhiteBalance=true`；若 false，`WhiteBalance` 会交换 `SrcWhite` 与 D65，相当于反向校正（`TonemapCommon.ush:691-696`）。`WhiteTint` 沿 `PlanckianIsothermal` 导数偏移（`:685-689`），不是简单的 RGB 增益。Maho 若继续用 Tanner 近似，必须与 UE 路径分开命名，不能同时启用两次。
27. **LUT 生成缓存的失效条件**：`FCachedLUTSettings` 比较 `UniqueID/ShaderPlatform/bUseCompute` 与参数（`PostProcessCombineLUTs.cpp:223-247`），`bHasChanged=false && OutputTexture && r.LUT.UpdateEveryFrame==0` 时直接复用（`:570-577`）。Maho 若把 LUT 做成常驻资源，必须按 `FPostProcessParams` 的**全部**输入做脏标记，否则调色/白平衡/曝光补偿曲线变化不生效。
28. **LUT 大小不是永远是 32**：`r.LUT.Size` 是 `ECVF_Scalability`（`PostProcessCombineLUTs.cpp:37-41`），`LUTSize` 来自 `CVarLUTSize`（`:560`）；ToneMap 的 `LUTSize` 来自实际纹理 `Extent.Y`（`PostProcessTonemap.cpp:1610`）。如果 Maho 固定 32，采样端必须与生成端使用同一常量；最好用单一命名常量/编译期断言，而不是在两个 shader 里各写 `32.0`。
29. **Dither 在UE 5.6 被关闭**：`#if (!USE_GAMMA_ONLY && 0)`（`PostProcessTonemap.usf:771-772`）；`BackbufferQuantizationDithering` 还在计算（`PostProcessTonemap.cpp:1705-1730`）但没有被使用。若要对齐UE 5.6，就不能声称“5.6 有 dither”；要实现画质可读的 8-bit 输出，按 `:771-810` 的三角分布逻辑在编码域恢复，并与 Maho 的 IGN dither 二选一（不要叠加）。
30. **sRGB OETF 阈值与 `USE_LINEAR_FLOAT_RT`**：UE 5.6 的 branchless sRGB 用 `0.00313067`；`sRGBToLinear` 用 `0.04045`（`GammaCorrectionCommon.ush:16-52`）。`PostProcessTonemap.usf:748-750` 的 `sRGBToLinear` 只在 `USE_LINEAR_FLOAT_RT` 时执行；不要对所有目标都做。Rec709/ACES/LinearEXR 的输出设备分支不同（`PostProcessCombineLUTs.usf:357-422`）。
31. **ACES 1.3 与 ACES 2.0**：UE 5.6 默认 `r.HDR.Aces.Version=1`；`USE_ACES_2=0`（`PostProcessCombineLUTs.cpp:595-596`）。ACES 2.0 走 `ACESOutputTransform.ush` 的 `ODTParams`/`Reach/Gamut/Gamma` 表（`TonemapCommon.ush:416-488`），不是 SDR `FilmToneMap`。不要把 2.0 的表参数塞进 SDR LUT 的默认路径。
32. **`ToneCurveAmount` 与 Blue Correction 的顺序**：`Blue -> FilmToneMap(lerp by ToneCurveAmount) -> BlueInv`（`:278-285`）。如果 Maho 在 LUT 外部调用 ToneMapper 再调用 FilmCurve，就无法得到 `ToneCurveAmount` 的“部分 tone curve”语义，且顺序与 UE 不同。

### 5.4 TSR

33. **Jitter 周期不是 8/16**：TSR 强制 8 后按 `1/f²` 放大、再吸附素数（`SceneVisibility.cpp:10086-10127`）。Maho 的 `KPostProcessMaxJitterPhases=16`（`IPostProcess.h:521-522`）会把 50% 所需的 37 相位截到 16，导致输出像素时间密度不足；扩展这个常量时，默认 TAA 仍应保持 8，不能改变现有 TAA 默认序列。
34. **Jitter 在 cut 时归零**：`TemporalSampleIndex = ...+1; if (>=period || View.bCameraCut) =0`（`SceneVisibility.cpp:10139-10143`）。Maho 的 jitter 用 `FrameIndex % Phases`（`IPostProcess.h:560-573`），没有内置 cut reset；host 必须在 cut/reset 时重置 TSR 的 jitter 相位（或增加 `TemporalSampleIndex` 状态），否则 cut 后 jitter 相位与历史重置不同步。
35. **投影 jitter 的 Y 符号**：UE 写 `M[2][1] += SampleY * -2 / ViewRect.Height()`（`SceneVisibility.cpp:10280`；`SceneView.h:601-615`）。Maho 现有 `PostProcessApplyProjectionJitter` 写 `+2*J.Y/H`（`IPostProcess.h:586-598`）；由于 Vulkan/相机约定可能与 UE 不同，不能只凭公式改符号。应先用 `+0.5 px` 的解析测试确认“投影偏移后屏幕上的像素位移方向”，再决定是否统一。**但 jitter 的周期/大小/重置必须一致**。
36. **低分历史不是省内存手段**：`HistorySize = OutputRect * 100%/200%`（`TemporalSuperResolution.cpp:1921-1945`），`TSRUpdateHistory` dispatch 在 `HistorySize`（`:3208-3231`）；低分的是输入。把历史改到 InputRect 会破坏 TSR 的高频细节和 reconstruction contract。
37. **`InputPPCo` 的像素中心**：`InputPKK = floor(InputPPCo)+0.5`、`dInputKO=InputPPCo-InputPKK`（`TSRUpdateHistory.usf:695-700`）。不要直接用 `UV*InputSize` 作为 filter 中心，也不要用 `floor(UV*Size)`（丢半像素）；那会引入半纹素偏移，让 50% 输出在静止画面下持续漂移。
38. **最近深度只比较十字，不是 3x3**：见 §1.2、§4.4 T3。完整 3x3 只用于 `FetchDepthVelocity3x3` 与 bilateral；把 9 点全部纳入 `max` 会改变 edge dilation 行为。
39. **Reverse-Z 的 `max` 定理只对正 DeviceZ**：`PackDepthAndOffset` 用 `asuint(DeviceZ)<<2` 丢掉最高两位并保留低 4 bit 给 offset（`TSRDepthVelocityAnalysis.ush:257-268`）。若 Maho 使用负值/非 Reverse-Z 深度，`max` 会选反；必须保证传入前是 `[0,1]` Reverse-Z，或者改用显式比较。`DeviceZError` 不能省，否则斜面上会错误扩张。
40. **Catmull-Rom 负瓣必须整像素回退**：见 §4.4 T4。UE 在 5-tap 累加后检查任一通道 `<0`，回退到中心 tap，再 clamp 到 0（`TSRUpdateHistory.usf:1029-1055`）。如果只对最终输出 `max(0)`，会残留负瓣导致的色边/黑点；如果逐 tap clamp，会改变核的频率响应。
41. **历史 RGB 需要预曝光校正，alpha 不需要**：`AccumulateHighFrequency` 的 RGB 乘 `PreExposureCorrection`，alpha 不乘（`TSRUpdateHistory.usf:1019-1024`）。Maho 历史 alpha 存 view depth（`KTsrComputeBody.glsl:43-50`）；如果要对齐 UE 的 alpha 语义/预曝光，必须区分通道，不要把整个 `float4` 乘同一个 correction。
42. **YCoCg 是 TAA 不是 TSR**：5.6 TSR 使用 GCS/SMCS；Maho 当前 TSR 的 YCoCg variance clip（`KTsrComputeBody.glsl:53-91`）是一种不同的机制。若切到 GCS/SMCS，历史 representation 变了，必须按“格式版本”重置历史（UE 的 `bCameraCut` 包含 FormatBit 变化，`:1900-1903`），不能把旧 YCoCg 历史直接当 GCS 历史读。
43. **历史样本上限随历史倍率变化**：`HistorySampleCount = 16 / OutputToHistoryFraction²`（`.cpp:3067`）；200% 历史时有效样本为 4，而不是 16。`TheoricBlendFactor = 1/(1 + 16/OutputToInputFraction²)`（`:2858`）是拒绝时的最低输入 blend，不是历史样本数。把两个公式混用会在 50%/200% 下稳定性错误。
44. **`bCameraCut`/格式变化必须换黑 dummy**：`TemporalSuperResolution.cpp:1898-1903,2114-2129,3083-3090`。只把 `PrevWeight` 清零而不替换历史纹理，shader 仍会读取旧 guide/metadata/color，且 `bIsOffScreen` 之外的部分可能继续使用；正确做法是让 shader 在 `bCameraCut` 下看到 offscreen（`TSRCommon.ush:428-436`）且 CPU 端 history 切片从 black dummy 开始。
45. **TSR 在 Vulkan 不使用 FP16 VALU**：`Supports16BitVALU` 对 `IsVulkanPlatform` 返回 `Unsupported`（`TemporalSuperResolution.cpp:458-466`），`r.TSR.16BitVALU` 默认 1 不会生效。Maho 的 GLSL 已经用 `float`；不要为了对齐 UE 去引入 `half`/`float16_t` 的 TSR 计算，Vulkan 上会走不同 arithmetic precision，破坏逐像素确定性与历史收敛。
46. **200% 历史的成本/上界**：`HistoryUpscaleFactor` 受 `GMaxTextureDimensions` 和 4 GB－64 KB 的资源上限保护（`:1921-1945`），8K×4K 级别会自动回落到 100%。`r.TSR.History.ScreenPercentage` 在 Epic/Cinematic 可由 Scalability 置 200；Maho 的 preset 若启用 200%，必须测显存/带宽和回退条件，不要在低端 Vulkan 设备默认开。
47. **Wave ops/16-bit 是 UE 优化，不是算法**：`TSR` 的 `CONFIG_BUTTERFLY_KERNEL`、`CONFIG_COMPILE_FP16`、`DPV_PIXEL_PER_LANE` 等是平台性能分支；移植到 Maho 的 GLSL 时先实现 9 样本/float 的语义版本，再加 wave/FP16 优化。不要在没有 Vulkan 保证的情况下依赖 UE 的 wave 内联/16-bit 行为（`TSRCommon.ush:28-50,136-138,246-287`；`TemporalSuperResolution.cpp:442-508`）。

## 6. 对 MahoEngine2 的落地裁剪与固化架构建议

### 6.1 不变式与接入点

**硬不变式（本轮）**

- `Plugins/WorldFX/PostProcess/Private/Shaders/Blocks/PostProcessBlock.block` 的 224 B（14×vec4）与 `TsrBlock.block` 的 224 B（2×mat4+6×vec4）**不新增、不删减、不重排**；`IPostProcess.h` 的 `static_assert` 继续钉死。新参数一律走 **追加的公开结构体末尾字段**（`FPostProcessParams` / `FPostProcessFrameDesc`）与 **新 `.block` 文件**；不得把新字段塞进旧 `.block`。
- 现有 8 个 `.block` 的绑定/槽位（uniform 0/1、storage 12/13、storage image 20、push constant 4 B）不变；新 pass 的新 binding 只能在未占用的 slot 上，且遵循 “storage buffer 16..19、storage image 20..23”的既有分区（`IPostProcess.h:390-419`；`Plugins/Rendering/RHI/Public/RHI/IRHI.h:608-612`）。
- 所有 shader 仍放 `Plugins/WorldFX/PostProcess/Private/Shaders/`（或 `Public/.../Shaders/`）的 `.glsl`；`maho_embed_shaders` 生成头；**不产生 `.glsl.h`**；新 shader 正文字段用 `//@MAHO_UBO_BLOCK@` 拼接，不要手写第二份 UBO。
- 新机制必须增加 CTest 长期用例（R15），并且同时满足 `runtime-debug/release/shipping`（R7）、`/W4` 0 Error/Warning（R5）、0 Vulkan Validation（R13）、0 GPU 句柄泄漏（R14）。本报告不修改任何源码/配置；实施时按 R0 的“最终效果”判断，不为了过测临时降精度。
- 旧路径必须保持字节等价：新机制以追加字段默认关闭/旧枚举值保留的方式接入，由 host 的 **显式 quality preset** 激活；preset 是一等产品配置，不是临时环境变量。若验收要求默认就是新效果，应另起一轮把默认切换并把旧路径降级为兼容层，不要长期保留两套默认分叉。

**当前链与落点**（`PostProcessModule.cpp:2545-2605`）：`TSR/TAA → Bloom → Exposure → ToneMap → FXAA`。本轮的推荐落点：

| 新能力 | 推荐落点 | 不改旧 `.block` 的做法 |
|---|---|---|
| UE 5.6 SOG Bloom / FFT 能量 | 新的 `PostProcess.BloomSetup` / `BloomDownsample` / `Gaussian`（或 FFT）程序，或 legacy 程序扩展 | 追加 `FBloomAdvancedParams`；新 `BloomFilterBlock`/`BloomAdvancedBlock`；旧 `KDownsample13Glsl`/`KUpsampleTentGlsl` 保留 |
| UE 5.6 Histogram/EyeAdaptation | 现有 Histogram/ExposureAdapt 程序的新 permutation 或新程序 | 新 `ExposureAdvancedBlock`（M/StartDistance/BlackBucket/ForceTarget），Histogram/Adapt 绑定到 binding 1；旧 `uPost` 不动 |
| FilmToneMap 完整版 + 32³ LUT | 新增 `PostProcess.CombineLUT`（compute），ToneMap 新增 LUT 采样 | 新 `ColorGradingBlock`；LUT 作为 ToneMap 的额外 sampled texture（binding 6）；`PostProcessBlock` 不动 |
| 真低分 TSR | 新 TSR pass 组（建议 `DilateVelocity` + `UpdateHistory` 两个起步） | 新 `TsrLowResBlock`；低分 Depth/Velocity 新 sampled binding（8/9）；History validity 新 R8 绑定（10）或新 storage image（21）；`TsrBlock` 不动 |

### 6.2 Bloom 的裁剪决策（必须先选路线）

5.6 源码给出两个互不相同的工业模型，**不能混着半套用**：

- **路线 A（推荐：UE 5.6 默认 SOG 等价）**：在 `new preset` 下实现 `BloomSetup → 6级 4-tap降采样链 → 可分离归一化 Gaussian（横/纵）→ additive tint`。这能对齐 `BM_SOG` 的画面，但：
  - 能量不是严格守恒（`Additive` + `Intensity/6`），报告与 UI 文案不得写“能量守恒”；
  - 需要 6 级链（Maho 当前 `KBloomMipCount=5`、4 次降采样 + 4 次 tent），因此新增资源/程序是更干净的做法，避免把旧 13-tap 的 mip 语义改坏；
  - 需要把 `Bloom` 的 6 组 Size/Tint、`BloomSizeScale`、`BloomQuality` 变成新参数（默认值取自 `Scene.cpp:420-437`）；只改 shader 不改数据，会让“质量档/尺寸/染色”不可配置。
  - Karis 平均只在 Maho 未来需要移动端 in-pass 时使用；桌面 SOG 不需要把 Karis 强塞进 4-tap，否则与 UE 5.6 不是同一曲线。
- **路线 B（只有它才是严格能量守恒：FFT Bloom）**：实现 kernel survey/FFT/卷积以及 §4.1 B6 的 `SceneColorMultiply/BloomMultiply` 拆分。工作量显著大于 SOG，但这是 5.6 唯一能把“总能量”明确拆成中心 + 散射的实现。若验收硬性要求“能量守恒 Bloom”，应选 B；不要给 SOG 链补一个全局 `1/(1+intensity)` 来冒充。
- **路线 C（保留 legacy Jimenez 13-tap/tent）**：继续作为默认/旧画面；**不要**在上面叠加 5.6 的 `BloomSetup`/6级链，变成“13-tap + SOG”双套 mip。若只是时间不足，应明确标注“非 5.6 等价”，而不是把 13-tap 说成 5.6。

**最低限度的 Bloom 修复（无论 A/B/C 都应做）**

1. 在 B 路径或 legacy 预过滤中补 **曝光域阈值**：绑定 `ExposureReadBuffer`（只读 SSBO，不改变 `.block`），按 `Luminance(scene) * exposure` 计算阈值；保持“只对阈值乘曝光，不把 Bloom 颜色再乘一次”。
2. 在 Maho 的 Karis 预过滤里把 `1/(1+Rec709 Luma)` 改为 UE 5.6 移动端公式 `Luma4=R+2G+B; 1/(Luma4+4)`，并加 `isfinite` + `clamp 64000`（若继续保留 Karis 路径）。注意这会改变权重，应在 preset 内切换并有截图回归，不要静默改旧默认。
3. 给 SOG/legacy 的 SceneColor 输入加 `isfinite`/上限 clamp（BloomSetup 或 scene color 材质出口）；5.6 桌面 SOG 没有这个保护，但 Maho 的 HDR 输入来源更多，NaN 一旦进入 Bloom 会污染 mip。
4. 若只保留 13-tap/tent，至少把每个 downsample/tent 的权重正常化并确保 `sum(weights)=1`（`KDownsample13Glsl.glsl:2-24` 已如此，`KUpsampleTentGlsl.glsl:2-14` 已如此）；不要把现有 `Fine + Coarse*weight` 称为能量守恒，因为它是 additive。若要严格守恒，采用 B 或把 `BloomIntensity` 改为能量分数并由 `SceneColor *= (1-f)` 配套（这是 Maho 设计，非 UE SOG 原样）。

### 6.3 Exposure 的裁剪决策

**必须移植的数学**（§4.2 E1–E6）：

- `pos = (log2(L) - HistMin) / (HistMax - HistMin)`，`fBucket = saturate(pos)*(N-1)` 的两桶分数累积；bin0 乘 `BlackHistogramBucketInfluence`（默认 0）；histogram 计数/权重按面积归一（或保持“只看比例”的实现，但 Low/High 的“像素比例”语义要一致）。
- `Low/High` 的部分 bin 裁剪 + `i/(N-1)` 的 log 桶位置 + **log2 域求均值**（`exp2(Σ logLum*weight/Σ weight)`），不是 Maho 当前的线性 bin 中心均值（`KExposureAdaptBody.glsl:61-69`）。
- EV100/白点：`MinWhite=2^MinEV`/`MaxWhite=2^MaxEV`（按 UE 的 EV100→亮度；`LuminanceMax` 默认 1.0），`MinAvg=0.18*MinWhite`、`MaxAvg=0.18*MaxWhite`，`TargetExposure=Avg/0.18`；Maho 的 `MinEV100/MaxEV100` 正好对应 UE 的 **曝光窗口** `[2^-MaxEV, 2^-MinEV]`，保持 Maho 现有字段语义即可，但要在文档里写清“Maho MinEV100 = 最亮曝光（2^-MinEV），MaxEV100 = 最暗曝光（2^-MaxEV）”，不要反相。
- `ComputeEyeAdaptation` 必须用 `1 - exp2(-dt*speed)`（不是 `1-exp`），并带 `M`、`StartDistance`、`ForceTarget`；`M` 用 CPU 的 1/60 公式算（`PostProcessEyeAdaptation.cpp:503-505`）。`ForceTarget=1` 用在 `Timing.y`/reset、manual 和无效参数；Maho 的 `Timing.y` 已经在 reset 时置 1（`PostProcessModule.cpp:2083`、`2643`），可直接复用，但为了“manual/无效范围”一致，建议在新 block 里再带一个 `ForceTarget`（或把 `Timing.y` 明确重定义为 UE ForceTarget，禁止另加第二个 reset 开关）。
- 输出 `ExposureBuffer.x` 保持 Maho 的“曝光倍率”语义（UE 的 `x = Comp/SmoothedExposure`）；`y` 保持“目标倍率”（UE 的 `Comp/TargetExposure`）；`z` 保持平均亮度；`w` 仍为 0（UE 的 `.w` 是补偿，但 Maho `ExposureBuffer` 是 16 B 4 float；若需要 `.w` 补偿，必须重新核对 `ExposureBuffer.block` 是否允许；它不能通过改旧 `.block` 实现，建议继续把补偿放在 `Timing.w`，由 CPU 传）。

**新增 GPU 数据**：一个 `ExposureAdvancedBlock`（建议 2×vec4）绑在 Histogram/Adapt 的 `binding 1`（`uPost` 仍是 0）：
```
vec4 Adapt;   // x = MUp, y = MDown, z = StartDistance, w = BlackHistogramBucketInfluence
vec4 Misc;    // x = ForceTarget, y = UseUEHistogram, z = UseLogMean, w = reserved
```
- 该块由 `maho_generate_ubo_layout` 生成，`static_assert` 钉死大小；不改 `PostProcessBlock`。默认值：`MUp/MDown` 由 CPU 按当前的 `AdaptSpeedUp/Down` 与 `StartDistance=1.5` 计算，`BlackHistogramBucketInfluence=0`，`UseUEHistogram=false`（legacy 默认）。新 preset 置 true。
- **不要**把 `M` 放进旧 `uPost` 的 `Misc`/`FilmExtra` 保留位来“省一个块”；这会破坏字段语义和未来兼容，也不符合 R0。新块是必要基础设施。
- `Maho` 现有 `KExposureAdaptBody` 的 manual 路径 `Target=exp2(-ManualEV100)*Compensation` 应保留；UE 的 manual 物理相机路径不同，但 Maho 的公开契约是 `ManualEV100`，不要在一个 preset 里偷偷改用 Fstop/ISO 语义。若未来要对齐 UE 物理相机，追加一个 `bUsePhysicalCamera` 和 Fstop/ISO/Shutter 字段，而不是改 `ManualEV100`。
- 补 `FPostProcessExposureState` 的 CPU 说明/测试：现有字段 `Exposure/AverageLogLuminance/LogExposure/Reserved`（`IPostProcess.h:1932-1968`）足够；不要为了新公式改它的 ABI（它是 16 B `ExposureBuffer.block`）。若要保存 `M` 等，不放这个 block。

**测试要求**：
- CPU `PostProcessMath.h` 与 GPU readback 的直方图/曝光用例：`LowPercent/HighPercent` 部分 bin、bin0 黑像素、log 均值 vs 线性均值、EV100 窗口、manual/auto 切换、camera cut/首帧 snap、`M` 在 StartDistance 两侧的连续性。
- 用 64-bin 的合成直方图做解析 golden：已知 bin 分布下手算 `AvgLum` 与 `TargetExposure`；不要只截屏看亮度。

### 6.4 ACES / Film / LUT 的裁剪决策

**推荐目标（新 preset）**：`PostProcess.CombineLUT` 生成 32³ LUT，ToneMap 只采样；**不再**在 `PostProcessResolve` 里做一遍 `PostProcessToneMap → LiftGammaGain → SaturationContrast → LinearToSrgb` 的逐像素链（`KPostProcessGlsl.glsl:146-173`）。理由：

1. 5.6 的 `FilmToneMap`、ColorCorrectAll、BlueCorrection、WhiteBalance 都在 LUT 里，且顺序是 `WB→AP1→Expand→ColorCorrect→Blue→Film→BlueInv→WCS→device`；逐像素链无法得到 `ToneCurveAmount` 的“部分 tone curve”，也会把 Saturation/Contrast 放到 Film 之后（UE 是之前）。
2. LUT 是设备编码结果；采样后直接得到 sRGB/Rec709，避免 Maho 现有的 `PostProcessToneMap`（Hill/AgX）与 `PostProcessFilmCurve` 的叠加/替换语义混乱。
3. 32³ 的 LUT 生成成本低（32768 个纹素，一次 compute），可常驻并在参数变化时重建；ToneMap 只多一次 3D 纹理采样。

**必须的组件与默认值**

- 新 `ColorGradingBlock`（std140）：
  - 复刻 `FCombineLUTParameters` 的字段（`PostProcessCombineLUTs.cpp:156-202`）：`WhiteTemp/Tint`、`ColorSaturation/Contrast/Gamma/Gain/Offset` 的 global+SMH 共 20 个 `vec4`、`BlueCorrection`、`ExpandGamut`、`ToneCurveAmount`、`Film*`、`ColorCorrection*`、`LUTSize`、`OutputDevice`/`OutputGamut`（可用 uint/float 编码）、`bIsTemperatureWhiteBalance`、`ColorScale`、`OverlayColor` 等。字段默认值全部取 `Scene.cpp:372-416`。它必须由 `.block` 生成，避免再次出现三份手写布局。
  - `LUTSize` 在 Maho 目标里固定 32，但建议仍从 block/命名常量读取；不要写死为 `32` 字面量的两份副本。
  - `WorkingColorSpace` 的 ToXYZ/FromXYZ/ToAP1/FromAP1/ToAP0 由 Maho 的工作色域决定。UE 默认的 sRGB/Rec709 与 `sRGB_2_XYZ` 宏一致；Maho 的 `PostProcessMath.h` 已有 Rec.709 权重，但**不要**直接用 `KPP_ACES_INPUT`（Hill fit 的矩阵）代替 AP1 矩阵；AP1 矩阵见 §4.3 A1。
- 新 `PostProcess.CombineLUT` compute：
  - 输出 3D `32×32×32`（Maho Vulkan 支持 3D storage image；不需要 UE 的 geometry shader 2D 展开路径，但保留 2D 采样公式给不支持 3D 的后端/测试）；
  - 写入格式按 UMA/PF 能力选 `A2B10G10R10`（UE 默认）或 `R8G8B8A8`（不支持时）或 `FloatRGBA`（HDR capture）；如果 Maho 只有 `R8G8B8A8`/`R16G16B16A16_SFloat`，优先 `R16G16B16A16_SFloat` 做生成，再考虑 bandwidth；**设备编码的 sRGB 结果放到 8-bit/10-bit 或 16F 都可，关键是采样端用同一格式和编码**。
  - 与 UE 一样，LUT 生成器内做 log/PQ 解码，但 Maho SDR 只走 `LogToLin` 分支；不要对 SDR 设备走 PQ。
- ToneMap 侧：
  - 新增 `ColorGradingLUT` sampled texture（建议 binding 6，源 4/5 已被 SceneColor/Bloom 占用；`KToneMapFragmentBody.glsl` 当前为 4/5）；使用 `LinearClamp` 3D sampler。
  - 采样公式 `LinToLog(LinearColor + LogToLin(0)) * (N-1)/N + 0.5/N`（与 UE 一致）；读出的设备编码颜色**不要再做 sRGB OETF**。
  - 现有 `PostProcessResolve` 在新 preset 里改为：`Scene*Tint + Bloom` → exposure/local exposure/vignette →（可选 film grain）→ LUT →（LUT 已含 gamma）→ IGN dither（1 LSB，编码域）。**去掉** LUT 后的 `PostProcessLiftGammaGain`/`PostProcessSaturationContrast`/`PostProcessLinearToSrgb`，否则双重调色/双重 OETF。
  - 旧 preset/legacy 仍保留 `PostProcessResolve` 旧链，不改字节；两条路径用一个明确 `bUseColorGradingLUT`（或 preset 枚举）切换，并在代码注释中写死“不可同时启用”。
- FilmToneMap 复用：
  - 把 Maho `PostProcessFilmCurve` 重构为纯 AP1 的 `PostProcessFilmToneMapAP1(AP1Color)`，包含 UE 的 AP1→AP0→glow/red→AP0→AP1→pre-desat 0.96→toe/shoulder→post-desat 0.93（§4.3 A2）。旧 `PostProcessFilmCurve(sRGB)` 保留为“sRGB→AP1 + AP1 core + AP1→sRGB”的 wrapper，保证 legacy 字节不变。
  - 当前 `KPostProcessGlsl.glsl:65-142` 只有 toe/shoulder 的 AP1 算术，**缺少 AP0 glow/red modifier**；且它从 sRGB 进入（`:109`）。不要声称它已经是 UE 5.6 完整 `FilmToneMap`。新 LUT 路径调用 AP1 core，绝不能再用 sRGB wrapper 二次转 AP1。
  - `IPostProcess.h:1232-1235` 的注释把 FilmCurve 描述为“applied on top of tone mapper”，但 shader 实际是 `if/else` 替换（`KPostProcessGlsl.glsl:156-163`）；这是一个文档/实现不一致点，实施时必须修正注释，避免以后误叠加。新 LUT 路径更应明确“tone curve 只出现一次”。
- 白平衡：
  - 新 LUT 路径使用 UE 的 `D_IlluminantChromaticity`/`PlanckianLocusChromaticity`/`PlanckianIsothermal` + Bradford `ChromaticAdaptation`；旧路径的 `WhiteBalance(Kelvin,Tint)`（Tanner + 亮度归一）继续保留给 legacy。两者不能在同一个像素链里先后启用。
  - 默认 `WhiteTemp=6500, Tint=0`，选择 `TemperatureType=TEMP_WhiteBalance`；Maho 当前只有 Kelvin/Tint 两个字段，映射到 `WhiteTemp/WhiteTint` 即可，但不要映射成“RGB 乘法”后再在 CPU 归一（会丢 Bradford/白点）。
- 新增 `EBloom` 无关的 `ColorCorrection` 参数：Maho 当前 `Contrast/Saturation/Lift/Gamma/Gain` 是显示线性，不是 UE AP1 ColorCorrectAll；新 preset 必须提供 AP1 的 Saturation/Contrast/Gamma/Gain/Offset（至少 global；SMH 可后续追加），默认 1/1/1/1/0；`Lift` 作为 legacy 保留，不要复用为 ColorOffset（语义不同：Lift 是 display-linear 的 ASC-CDL，UE 的 Offset 在 AP1 指数/线性段内）。
- Dither：Maho 现有 `PostProcessIgn` 在编码域加 1 LSB（`KPostProcessGlsl.glsl:168-172`）；新 LUT 路径保留它。UE UE 5.6 的 dither 被 `&& 0` 关掉；如果“对齐 5.6 源码”优先，可把 Maho 的 dither 也设为 preset 可关，但 8-bit 输出建议保留，否则会出现 banding。不要同时加 UE 的三角 dither 和 Maho 的 IGN。
- 缓存：Maho 没有 `FSceneViewState`；LUT 应作为 PostProcess module 的常驻 3D 纹理，按 `Params` 的 hash 或显式 dirty 标志更新；`Reset`/device lost 重建。每次 `SetParams` 改 WhiteTemp/Blue/Expand/Film/ColorCorrect 都必须标脏；不要每帧重新生成 32768 个纹素（虽然成本低，但会导致 GPU 提交上涨和参数/时序测试不稳定）。
- 测试：LUT 中性（所有参数默认）采样值在 32 个轴上与 CPU mirror 一致；`BlueCorrection=0` vs 1、`ToneCurveAmount=0`、`ExpandGamut=0/1`、WhiteTemp 6500/3000 的端点；白点 `(1,1,1)` 保持 `(1,1,1)`；LUT 采样半纹素偏移用解析 ramp 验证。

### 6.5 TSR 的裁剪决策

**目标态（“真低分→全分”）：低分输入，输出/历史分辨率**

- Host 侧目标：`SceneColor`、`SceneDepth`、`SceneVelocity` 都在 `InputRect = round/ceil(Extent*RenderScale)` 的低分目标生成；`LUT`/后处理仍在 `OutputRect`。Maho 原有 host（`RenderScenePipeline`/RenderKit）仅预留了低分 `TsrInternalColor`，Depth/Velocity 仍停留在目标级；必须把 Depth/Velocity 同步降到低分，TSR 的 dilation/reprojection 才能对齐。
- 插件侧：不要动 `TsrBlock`；新增 `TsrLowResBlock`（或更小的 `TsrAuxBlock`）保存 `InputRect/OutputRect/HistorySize`、`HistorySampleCount/HistoryHysteresis`、`InputToHistoryFactor`、`OutputToInputFraction`、`WeightClamping*`、`TheoricBlendFactor`、`bCameraCut` 等 5.6 公共量；`TsrBlock` 已有的 `Upscale.yzw` 由 CPU 填成 `bHasInternal/internal width/height`（`PostProcessModule.cpp:2030-2048`），新 shader 应直接读取，不再当死字段。
- 新 sampled textures：低分 Depth/Velocity 分别 bind 到 TSR 的新 slot（例如 8/9）；历史 validity 的 `R8` 新 slot（10）和新 storage image slot（21）。`TAA` 的 4 sampled 布局保持不变；TSR 的旧 4 sampled 布局继续支持 legacy。
- **历史不是低分**：保持 `TsrHistory` 在目标尺寸（100%）；如需对齐 5.6 的 200%，再增加 `HistoryScreenPercentage` 和 ResolveHistory，不要在 Wave2C 一开始就上 200% 和 resurrection。先保证 50/67/75/100 的“低分输入 + 目标历史”正确。
- **尺寸取整**：UE `ApplyResolutionFraction` 用 `CeilToInt`（`Engine/Source/Runtime/Renderer/Private/SceneRendering.cpp:3212-3220`）；Maho `RefreshTsrInternalExtent` 当前用 `+0.5` 的 round（`PostProcessModule.cpp:1126-1143`）。低分 TSR 的输入必须覆盖全分像素；在奇数/怪尺寸（例如 641×361）下，round 可能少 1 行/列。建议在 TSR 低分路径新增 `bUseCeilExtent`（或把 `RenderScale` 分支改成 ceil），并用 `641×361` 的 CTest 覆盖；不要静默改变非 TSR 路径。
- **Jitter**：
  - Maho `PostProcessHaltonJitter` 已经在 `(-0.5,+0.5)` 返回 Halton(2,3)-0.5（`IPostProcess.h:560-573`）；把它用于 TSR 时，需要按 UE TSR 的“8 强制 + 1/f² 放大 + 素数吸附”计算 period，并让 host 用 **独立 TSR 采样相位**（reset on cut）而不是只有 `FrameIndex % Phases`。
  - 扩展 `KPostProcessMaxJitterPhases` 到至少 37（或 64）以覆盖 50%；默认 TAA 仍 8。不要把 37 直接传给 TAA；只有 TSR 的 period 使用扩展后的值。
  - 投影偏移：UE 是 `(+2*Jx/W, -2*Jy/H)`；Maho 当前 `+2*Jy/H`。保留 Maho 现有矩阵约定，但用解析 CTest 验证“投影前/后 +0.5px 屏幕位移方向”；不要在不验证的情况下仅按 UE 公式翻转 Y（Maho 的 Vulkan NDC/UV 约定与 UE 不同）。如果最终约定不同，必须在 `PostProcessApplyProjectionJitter` 的注释中写清 `JitterPixels` 的 Y 方向，并让 `KPostProcessTsr` 的 jitter 加法与 TAA 共用同一约定。
- **输入重建**：
  - 新 TSR 路径用 UE 5.6 的 `ComputeSampleWeigth`（`1-1.9x²+0.9x⁴`，x²=saturate(UpscaleFactor²*|d|²)）和 5 样本位置（Epic `PLUS_MOVE_FAR`），再乘 `HdrWeight4`；不要用 Maho 现有 `PostProcessTsrReconstruct` 的 3x3 Catmull-Rom 冒充。现有 `PostProcessTsrReconstruct` 可保留为 legacy/移动低端质量档，但必须在参数里显式选，不与 UE 路径混合。
  - 低分样本的 `dKO`/`KOSign`/`ClampPixelOffset` 逻辑可移植；当前 Maho 已有 3x3 低分邻域用于方差裁剪，位置可复用。新的 `FilteredInput` 用 `ToneWeight` 归一并保存 `InputMin/InputMax` 给 history clamp（`TSRUpdateHistory.usf:1204-1256`），Maho 的低分 3x3 统计应改造成同一语义。
- **历史域**：新 TSR 路径切到 GCS/SMCS；保留 Maho 的 `TaaCatmullRom5` 作为历史 tap（它已是 5-tap + 负瓣回退），但把 history/current 的统计与混合都放到 GCS/SMCS；`TaaTonemapKaris`/`TaaYCoCg*` 仅用于 legacy TAA/TSR YCoCg 路径，不能在新路径同时使用。由于新旧历史表示不同，切换时必须重置 history（`bCameraCut`/format 版本），否则旧 YCoCg 数据会被当成 GCS。
- **历史 validity**：当前 `KTsrComputeBody` 把 view depth 存进 history alpha（`:43-50`）；这是 Maho 现有的 disocclusion contract（`KTsrComputeBody:166-206`）。为对齐 UE，需要额外的 validity/guide metadata；建议先加一个 `R8` validity 纹理，保留 alpha depth（不要在一次改动里同时改历史格式/alpha 语义），后续再评估“R11G11B10 color + 独立 depth”以减少带宽。任何格式变更都要走 history reset。
- **采样上限/权重**：新路径 `HistorySampleCount = 16 / OutputToHistoryFraction²`、`TheoricBlendFactor = 1/(1+16/OutputToInputFraction²)`、`HistoryHysteresis=1/HistorySampleCount`；Maho 当前是固定权重/固定 max（`KTsrComputeBody.glsl:222-233` 的 `HistoryWeight = mix(Min,Max,1/(1+Speed*0.125))`）。新路径不要直接沿用这个固定公式；否则低分/历史倍率变化时的稳定性会不同。
- **Cut/首帧**：host 必须在 `bResetTaaHistory`/首帧/camera cut/分辨率变化时同时重置 TSR 的 **jitter 相位**、history pair 和新 metadata；shader 端用 `bCameraCut`/offscreen 短路（§4.4 T8）。Maho 现有 reset 以 `Reprojection.w` 传入（`PostProcessModule.cpp:2044-2046`），低分路径应确保新 aux block 的 `bCameraCut` 与这个 reset 等价。
- **不建议 Wave2C 立即移植**：`TSRRejectShading` 的卷积网络、resurrection 多帧、flickering/moire、thin-geometry coverage、200% history、Nyquist 6x6 ResolveHistory、lens distortion。这些依赖 UE 的大量纹理/数组和 wave 优化；先把“低分输入 + target history + 5-tap + GCS/SMCS + jitter”做对，再逐项加。`RenderMotionVectorsTsr_UE56_DISTILL.md` 已给出速度/深度/负瓣等数学，可直接复用，不要重写。

**验收用例（R15）**

1. RenderScale=0.5/0.6667/0.75/1.0，输入 641×361 与 640×360：内部 extent 覆盖输出（ceil 用例），TSR 输出无半像素漂移；静止 32 帧后收敛。
2. Jitter period：50%→37、67%→19、75%→17、100%→11（默认 TAA scale samples=1、TemporalUpscale），首帧/cut 相位重置；与 `PostProcessHaltonJitter` 的序列一致性。
3. 低分不同步：只在低分 SceneColor 上做 TSR、Depth/Velocity 仍目标级，应有测试明确拒绝/回退（不能静默用错尺寸）。
4. 3x3 最近深度：Reverse-Z 下前景边缘速度扩散；斜面无误膨胀（`DeviceZError` 边界）；非 Reverse-Z 输入在接口处被拒绝或明确转换。
5. 5-tap 负瓣：HDR 高光/暗邻域回退中心 tap，输出非负；5-tap 与 3x3 bilinear 的差异用例。
6. `HistoryScreenPercentage=100/200` 的 `HistorySampleCount`/`TheoricBlendFactor` 数值与 GPU readback；200% 显存上限/回退。
7. cut/首帧：黑 history + offscreen，首帧输出=当前重建（没有上一帧拖影）。
8. 既有 100% TSR/TAA 用例（`MotionVectorTsrTests.cpp:1423-1433` 的 `TsrReconstructionPasses==0` 等）保持默认不变；新路径单独用例，不改旧断言。

### 6.6 新文件/程序/测试清单（实施时）

**建议新增（均不触碰旧 `.block`）**

| 类型 | 建议名 | 用途 |
|---|---|---|
| `.block` | `ExposureAdvancedBlock.block` | MUp/MDown/StartDistance/BlackBucket/ForceTarget/UseUEHistogram |
| `.block` | `BloomAdvancedBlock.block`（或 `BloomFilterBlock.block`） | SOG 的 6 stage size/tint/size scale/quality，或 Gaussian 的 SampleOffsets/SampleWeights；按路线 A/B 取舍 |
| `.block` | `ColorGradingBlock.block` | LUT 生成的 WhiteTemp/Tint、Color*、Blue/Expand/ToneCurve、Film*、OutputDevice/Gamut |
| `.block` | `TsrLowResBlock.block` | InputRect/OutputRect/HistorySize/SampleCount/TheoricBlend/Cut |
| shader | `PostProcess.CombineLUT`（compute） | 32³ LUT 生成；输出 3D image；source 与 `.block` 同源拼接 |
| shader | `BloomSetup`/`BloomDownsample`/`BloomGaussian`（或 FFT 组） | 路线 A/B；旧 13-tap/tent 保留 |
| shader | `TSR.DilateVelocity`、`TSR.UpdateHistory`（新） | 低分输入 + target history；旧 `PostProcess.Tsr` 保留 |
| 资源 | 3D LUT texture | `32×32×32`；常驻/脏更新；与 device loss 一起重建；采样/生成同一格式 |
| 资源 | TSR low-res depth/velocity + validity metadata | 新 sampled bindings；validity `R8`；不要改旧 history alpha 语义直到有测试 |
| 测试 | `PostProcess.BloomUe56*`、`PostProcess.ExposureUe56*`、`PostProcess.AcesLut*`、`PostProcess.TsrLowRes*` 等 | 加到 `Tests/Private` + `Tests/CMakeLists.txt` 的 `maho_add_contract_test`；覆盖 CPU mirror、GPU readback、边界/NaN/cut |

**必须同步的构建点**

- `Plugins/WorldFX/PostProcess/CMakeLists.txt` 的 `HEADERS`/shader 清单、`PostProcessShaders.h` 的 `FShaderProgramDesc`/`Parts`/`static_assert`、`PostProcessModule.cpp` 的 program manifest/descriptor、`cmake/MahoOfflineShaderPack.py` 的 `build_program_list` PostProcess 段（现有程序清单在 `:745-853`）必须一次性补齐；否则 ShaderLibrary.bin 会拒绝或漏打包。`.block` 走 `maho_generate_ubo_layout`（`PostProcess/CMakeLists.txt:214-230`），新增块也要进 `BLOCKS`，不能手写第二份布局。
- 公开头 `IPostProcess.h` 只做 **末尾追加**：`FPostProcessParams`、`FTsrAdvancedParams`、`FPostProcessFrameDesc` 的新字段必须在旧字段之后；不要插入中间。现有 `static_assert`/ABI 断言（`IPostProcess.h:1835-1968` 等）继续通过。
- 不新增 `IPostProcessService` 的虚函数（会破坏 plugin 二进制 ABI/现有 mock 实现）；新能力通过追加结构体和现有 `SetParams`/`RecordPostProcess` 暴露。若确实要暴露 CPU mirror 查询，优先新的非虚自由函数/新接口版本，而不是在旧接口中间插纯虚。
- 文档与验收记录一律保持相对路径（R11），不得写入任何本地绝对路径。

### 6.7 建议的实施顺序（按 R0 的“最终态”而不是临时绕过）

1. **先把基础设施做对**：新增块/程序 descriptor/offline pack/测试骨架；此阶段不改任何旧 `.block`，旧 preset 字节不变。
2. **Exposure**：先换精确的 histogram/percentile/EV100/眼适应公式（数学独立、可用 CPU/GPU 单测）；它会被 Bloom 的曝光阈值和 TSR 的曝光校正共同依赖，先做能避免“各自猜曝光”。
3. **ACES/LUT**：迁移 FilmToneMap AP1 core + CombineLUT + LUT 采样；先在测试里用 neutral LUT 验证恒等，再打开 WhiteBalance/Blue/Expand/Film。FilmToneMap 的 AP0 glow/red modifier 应在这一步补齐，而不是继续堆叠 Hill/AgX。
4. **TSR**：先做低分输入/target history、InputRect/OutputRect 映射、jitter 周期、输入重建和 GCS/SMCS 历史；最后再评估 rejection/200%/resurrection。保证 100% 旧路径与 `MotionVectorTsrTests` 的既有断言不变。
5. **Bloom**：最后选择 A/B/C；因为 Bloom 依赖曝光阈值，而 ACES/LUT 与 Bloom 的合成顺序也会影响视觉验收。若选择 A，先做 SOG 的 6 级链/4-tap/Gaussian；若选择 B，单独排期 FFT kernel/卷积，不要与 SOG 代码混写。
6. **全局**：三套 preset 构建（R7）+ `ctest --preset runtime-release --output-on-failure --no-tests=error`（R15）+ 0 Vulkan Validation（R13）+ 0 句柄泄漏（R14）+ `--demo` 48-cube 基线截图/数值回归；`git status` 保持干净，禁止在本轮 commit（R19），禁止用 `git restore <path>` 在脏树覆盖他人改动（R21）。

### 6.8 何时可以说“实现的是 UE 5.6 等价”

- **Bloom**：只有路线 A 才能说“UE 5.6 SOG 等价”；只有路线 B 才能说“能量守恒 FFT Bloom”；路线 C 只能标“legacy Jimenez / pre-5.6”。**不要**把 Maho 当前 13-tap/tent + additive 称为 UE 5.6 能量守恒。
- **Exposure**：说“UE 5.6 等价”必须同时用 `i/(N-1)` 桶位置、log2 均值、两桶累积、black bucket、EV100 白点窗口、`exp2` 非对称适应和 `ForceTarget`；只改其中两项仍不是等价。
- **ACES**：说“UE 5.6 FilmToneMap”必须包含 AP0 glow/red modifier、0.96 pre/post、0.93 post、AP1 入口、BlueCorrection 成对、ExpandGamut 和 LUT 内的 ColorCorrectAll；Maho 当前“ACESFitted + FilmCurve toe/shoulder”只能称为“部分/近似移植”。
- **TSR**：说“UE 5.6 真低分 TSR”必须把低分 Depth/Velocity、目标/200% 历史、GCS/SMCS、5 样本重建、Halton 周期扩展、历史样本缩放与负瓣保护全部纳入；只把 SceneColor 拿低分、History/Depth/Velocity 仍目标级，只能算“低分场景色 + 目标级 TSR 近似”（与 `SCOUT.md` 当前结论一致）。

---

### 附：本文引用到的关键文件（均相对路径）

- `Engine/Shaders/Private/PostProcessBloom.usf`
- `Engine/Shaders/Private/PostProcessDownsample.usf`
- `Engine/Shaders/Private/FilterPixelShader.usf`
- `Engine/Shaders/Private/PostProcessTonemap.usf`
- `Engine/Shaders/Private/PostProcessHistogramCommon.ush`
- `Engine/Shaders/Private/Histogram.usf`
- `Engine/Shaders/Private/PostProcessHistogram.usf`
- `Engine/Shaders/Private/PostProcessHistogramReduce.usf`
- `Engine/Shaders/Private/PostProcessEyeAdaptation.usf`
- `Engine/Shaders/Private/PostProcessCombineLUTs.usf`
- `Engine/Shaders/Private/TonemapCommon.ush`
- `Engine/Shaders/Private/ACES/ACESCommon.ush`
- `Engine/Shaders/Private/ACES/ACES_v1.3.ush`
- `Engine/Shaders/Private/GammaCorrectionCommon.ush`
- `Engine/Shaders/Private/PostProcessCommon.ush`
- `Engine/Shaders/Private/Bloom/BloomFinalizeApplyConstants.usf`
- `Engine/Shaders/Private/TemporalSuperResolution/*.usf`、`*.ush`
- `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessBloomSetup.cpp`
- `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessWeightedSampleSum.cpp`
- `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessDownsample.cpp`
- `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessHistogram.cpp`
- `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessEyeAdaptation.cpp`
- `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessCombineLUTs.cpp`
- `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessTonemap.cpp`
- `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessing.cpp`
- `Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp`
- `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessFFTBloom.cpp`
- `Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp`
- `Engine/Source/Runtime/Renderer/Private/SceneRendering.h`
- `Engine/Source/Runtime/Renderer/Private/SceneRendering.cpp`
- `Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.h`
- `Engine/Source/Runtime/Engine/Private/Scene.cpp`
- `Engine/Source/Runtime/Engine/Public/SceneView.h`
- `Engine/Source/Runtime/RenderCore/Public/RenderUtils.h`
- `docs/ue_distill/RenderMotionVectorsTsr_UE56_DISTILL.md`
- `Plugins/WorldFX/PostProcess/Public/PostProcess/IPostProcess.h`
- `Plugins/WorldFX/PostProcess/Private/PostProcessModule.cpp`
- `Plugins/WorldFX/PostProcess/Private/PostProcessShaders.h`
- `Plugins/WorldFX/PostProcess/Public/PostProcess/Shaders/KPostProcessGlsl.glsl`
- `Plugins/WorldFX/PostProcess/Public/PostProcess/Shaders/KPostProcessMathGlsl.glsl`
- `Plugins/WorldFX/PostProcess/Public/PostProcess/Shaders/KPostProcessTsrGlsl.glsl`
- `Plugins/WorldFX/PostProcess/Private/Shaders/KTsrComputeBody.glsl`
- `Plugins/WorldFX/PostProcess/Private/Shaders/KExposureAdaptBody.glsl`
- `Plugins/WorldFX/PostProcess/Private/Shaders/KHistogramBody.glsl`
- `Plugins/WorldFX/PostProcess/Private/Shaders/KBloomPrefilterBody.glsl`
- `Plugins/WorldFX/PostProcess/Private/Shaders/KBloomUpsampleBody.glsl`
- `Plugins/WorldFX/PostProcess/Private/Shaders/KTaaMathGlsl.glsl`
- `Plugins/WorldFX/PostProcess/Private/Shaders/KToneMapFragmentBody.glsl`
