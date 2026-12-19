# UE 5.6 实时 IBL、Hi-Z SSR 与单弹射 SSGI 工业实现蒸馏

> 调研方式：对 UE 5.6 的 `Engine/Source` 与 `Engine/Shaders` 只读核对（glob 定位目录/文件名，限路径 grep 定位符号，read 分段核对实现）。本文只记录相对路径与行号，不记录本机位置，不写入任何引擎源码目录。  
> 本文面向 Maho 渲染管线的 Wave 2A：实时环境 IBL、屏幕空间反射（SSR）和单弹射屏幕空间全局光照（SSGI）。  
> 结论以实际读到的 UE 5.6 代码为准；与任务书中旧符号名不一致之处，在 1.1 节逐项校正，不能据旧名称臆造文件或函数。  
> 路径书写约定：完整路径以 `Engine/`、`docs/` 或 `Plugins/` 开头；同一表格或段落内首次写出完整路径后，紧邻的 `.../File.ext:行号` 表示沿用该完整路径的目录前缀，避免重复长路径；任何一条都可按 1.3 的入口索引还原为完整相对路径。

---

## 1. 工业实践总览与 UE 5.6 模块入口索引

### 1.1 先校正任务书中的符号名

UE 5.6 的实时 SSR/SSGI 已经统一到 **Screen Space Ray Tracing（SSRT）** 体系。任务书里的一些名称来自较早版本或通用叫法，5.6 的实际入口如下；这也是后续所有移植的准绳。

| 任务书中的名称 | UE 5.6 实际情况 | 证据 |
|---|---|---|
| `ScreenSpaceReflections.usf` | 没有该文件；入口在 `SSRTReflections.usf`，其中函数仍名为 `ScreenSpaceReflections`、`ScreenSpaceReflectionsPS/CS` | `Engine/Shaders/Private/SSRT/SSRTReflections.usf:105-462` |
| `ScreenSpaceReflections.cpp` | 没有该文件；CPU 侧入口为 `ScreenSpaceRayTracing.cpp`，tile 分类在 `ScreenSpaceReflectionTiles.cpp` | `Engine/Source/Runtime/Renderer/Private/ScreenSpaceRayTracing.cpp:983-1405`，`.../ScreenSpaceReflectionTiles.cpp:133-220` |
| `ScreenSpaceRayCast.ush` | 没有该文件；核心为 `SSRT/SSRTRayCast.ush`，函数为 `InitScreenSpaceRayFromWorldSpace`、`CastScreenSpaceRay`、`RayCast` | `Engine/Shaders/Private/SSRT/SSRTRayCast.ush:69-168,255-672` |
| `RadicalInverse_VdC` | 全 `Engine/Shaders` 检索无该符号；5.6 以 `Hammersley`/`Hammersley16` + HLSL `reversebits` 实现低位反转 | `Engine/Shaders/Private/MonteCarlo.ush:58-70` |
| `SHDiffuseIrradiance` | 无该函数名；9 系数漫反射卷积在 `CalcDiffuseTransferSH3` 与 `ComputeSkyEnvMapDiffuseIrradianceCS` 中实现并直接烘焙进打包系数 | `Engine/Shaders/Private/SHCommon.ush:291-316`，`Engine/Shaders/Private/ReflectionEnvironmentShaders.usf:760-891` |
| `ComputeSkyEnvMapDiffuseIrradiance` | 实际是 compute shader 入口 `ComputeSkyEnvMapDiffuseIrradianceCS`；CPU 侧同名 shader 类见 `ReflectionEnvironmentRealTimeCapture.cpp:144-176` | `Engine/Shaders/Private/ReflectionEnvironmentShaders.usf:760-891` |
| `ClipAABB` | 5.6 的 SSR 默认时序路径不是 `ClipAABB`；该符号只出现在移动 SMAA。SSR 默认走 TSR/TAA 或 `ScreenSpaceDenoise` 的 `ClampSignal` / `HistoryClip` | `Engine/Shaders/Private/MobileSMAAShader.ush:1382-1396`，`Engine/Shaders/Private/TemporalAA.usf:656-682`，`Engine/Shaders/Private/ScreenSpaceDenoise/SSDSignalCore.ush:398-430` |

**结论：** 迁移时不能照文件名搜索，应围绕 `SSRT` 目录和 `CastScreenSpaceRay` 这一共享内核组织代码；否则会重复造一份与 5.6 脱节的实现。

### 1.2 三条主线的工业骨架

1. **实时 SkyLight IBL**：UObject/RDG 层负责调度，GPU 侧由四步组成：**6 面天空/云捕获 → 立方体 Mip 生成 → GGX 预滤波（粗糙度到 Mip 的卷积）→ 9 系数 SH 漫反射积分**。结果分别是预滤波 Specular Cubemap、9 系数 RGB SH（打包为 7 个方向向量 + 1 个平均亮度向量）和 SkyLight 平均亮度。
2. **SSR**：**上游 Furthest HZB（反向 Z 的最小深度） → HZB 层级步进 → 命中重投影/屏幕边缘淡出 → 可选 tile 分类、可选 stencil、可选去噪/TAA → 以 coverage alpha 与 IBL 做能量分账**。命中颜色并不是单独叠加，而是通过 `1 - SSR coverage` 回退到 Specular IBL。
3. **单弹射 SSGI**：**上一帧 SceneColor 降采样/重投影（leak-free） → Cosine 半球采样 + HZB 射线 → Hit/Miss 与 AO 输出 → 方差裁剪时域去噪 → 与直接光分离后按漫反射 albedo/能量保持项合成**。天空漫反射由独立的 SkyLight 漫反射通路负责；SSGI 在 miss 时输出 0，不做“天空回退”，从而避免与 SkyLight 重复计能。

### 1.3 模块入口索引

#### A. 实时 SkyLight / 环境 IBL

| 作用 | 相对路径:行号 | 说明 |
|---|---|---|
| 实时捕获触发与顺序 | `Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp:2500-2508` | `bRealTimeCaptureEnabled` 且非 path tracing 时，在 BasePass 前调用 `AllocateAndCaptureFrameSkyEnvMap` |
| 捕获主函数 | `Engine/Source/Runtime/Renderer/Private/ReflectionEnvironmentRealTimeCapture.cpp:340-375` | 每 GPU/每帧去重；`CaptureConvolveSkyEnvMap` scope |
| 分辨率与 Cube 分配 | `.../ReflectionEnvironmentRealTimeCapture.cpp:379-428` | `CubeWidth`、`CubeMipCount = ceil(log2(width))+1`、双缓冲 `ConvolvedSkyRenderTarget[0/1]` |
| 6 面 cube view | `.../ReflectionEnvironmentRealTimeCapture.cpp:383-410,548-572` | `CreateSnapshot`、90° FOV、`GetCubeProjectionMatrix`、`RenderingReflectionCaptureMask`、`RealTimeReflectionCapture=1` |
| 天空/云/雾捕获 | `.../ReflectionEnvironmentRealTimeCapture.cpp:446-1027` | 6 面期间按面渲染 SkyAtmosphere、Sky 材质、VolumetricCloud、高度雾、下半球覆盖 |
| Cube Mip 生成 | `.../ReflectionEnvironmentRealTimeCapture.cpp:1029-1085` | 对 mip1..LastMip 逐级 `DownsampleCS` |
| Specular 预滤波 | `.../ReflectionEnvironmentRealTimeCapture.cpp:1087-1133` | 按 mip/face 分块 `FConvolveSpecularFaceCS`（shader `FilterCS`） |
| Diffuse SH | `.../ReflectionEnvironmentRealTimeCapture.cpp:1135-1177` | `FComputeSkyEnvMapDiffuseIrradianceCS`，直接写 GPU SH buffer |
| 12 状态时间切片 | `.../ReflectionEnvironmentRealTimeCapture.cpp:1220-1440` | 首帧整份生成；之后每帧推进 12 状态之一 |
| 360 AP / SkyView LUT | `Engine/Source/Runtime/Renderer/Private/SkyAtmosphereRendering.cpp:1467-1604` | 为反射捕获视图生成/复用 SkyView LUT 与 360° 相机空间大气透视 LUT |
| 捕获入口是否启用 | `.../ReflectionEnvironmentRealTimeCapture.cpp:344-351` | SceneCapture family / Atmosphere showflag 不生成 |
| 相机 `RealTimeReflectionCapture` 标记 | `.../ReflectionEnvironmentRealTimeCapture.cpp:568-573` | 影响曝光与 SkyAtmosphere 噪声策略 |
| SH CPU 打包 | `.../ReflectionEnvironment.cpp:623-669` | 9 系数到 7 个 `float4` 的常量打包 |
| SH GPU buffer 上传 | `.../ReflectionEnvironment.cpp:671-715` | 8 个 `FVector4f`；第 7 个写平均亮度 |
| 静态/烘焙漫反射卷积 | `.../ReflectionEnvironmentDiffuseIrradiance.cpp:88-228` | 对 cubemap 做 SH 系数复制、mip 累积、6 面归约、读回 |
| 静态/实时共享的采样 | `Engine/Shaders/Private/ReflectionEnvironmentShared.ush:43-65,84-103` | `GetSkyLightReflection`、`GetSkySHDiffuse` |
| 最终合成 | `Engine/Shaders/Private/ReflectionEnvironmentComposite.ush:12-187` | 反射捕获 + SkyLight + 间接镜面遮蔽的合成 |
| 延迟反射/天空光合成 | `Engine/Shaders/Private/ReflectionEnvironmentPixelShader.usf:132-281` | SSR/planar/Lumen 结果与 SkyLight、`EnvBRDF`/能量项合并 |

#### B. SH、GGX、BRDF LUT 与随机数

| 作用 | 相对路径:行号 |
|---|---|
| 9 系数 SH 基函数 | `Engine/Shaders/Private/SHCommon.ush:232-249` |
| 3-band 漫反射传输系数 | `Engine/Shaders/Private/SHCommon.ush:291-316`；CPU 版 `Engine/Source/Runtime/Core/Public/Math/SHMath.h:310-342` |
| 9 系数基函数（C++ 特化） | `Engine/Source/Runtime/Core/Public/Math/SHMath.h:462-489` |
| 3-band SH RGB 结构与加减/乘法 | `Engine/Shaders/Private/SHCommon.ush:10-54,56-137` |
| 实时漫反射 SH 归约与打包 | `Engine/Shaders/Private/ReflectionEnvironmentShaders.usf:736-891` |
| 旧静态漫反射路径的 texel 权重与 mask | `Engine/Shaders/Private/ReflectionEnvironmentShaders.usf:663-681` |
| GGX 重要性采样 | `Engine/Shaders/Private/MonteCarlo.ush:347-363` |
| 可见法线 GGX（VNDF，Dupuy & Benyoub 2023） | `Engine/Shaders/Private/MonteCarlo.ush:374-393,421-451` |
| Hammersley / Hammersley16 | `Engine/Shaders/Private/MonteCarlo.ush:58-70` |
| Cosine/Concentric 半球 | `Engine/Shaders/Private/MonteCarlo.ush:248-271` |
| 均匀球面采样 | `Engine/Shaders/Private/MonteCarlo.ush:214-228` |
| Tangent basis（Duff 2017） | `Engine/Shaders/Private/MonteCarlo.ush:11-23` |
| Interleaved Gradient Noise | `Engine/Shaders/Private/RandomInterleavedGradientNoise.ush:11-18` |
| PCG 3D hash | `Engine/Shaders/Private/RandomPCG.ush:12-44` |
| Roughness→Cube Mip（环境贴图路径） | `Engine/Shaders/Private/CubemapCommon.ush:19-24` |
| Roughness→Reflection Capture Mip（Sky/Reflection 路径） | `Engine/Shaders/Private/ReflectionEnvironmentShared.ush:26-39` |
| Preintegrated GF LUT 生成 | `Engine/Source/Runtime/Renderer/Private/SystemTextures.cpp:603-737` |
| 运行时 GPU `IntegrateBRDF` 参考实现 | `Engine/Shaders/Private/AmbientCubemapComposite.usf:333-393` |
| Split-sum `EnvBRDF` / `EnvBRDFApprox` | `Engine/Shaders/Private/BRDF.ush:565-637` |
| 能量补偿（GGX multiple scattering） | `Engine/Shaders/Private/ShadingEnergyConservation.ush:54-115`；模板 `Engine/Shaders/Private/ShadingEnergyConservationTemplate.ush:46-80,126-143` |

#### C. SSR

| 作用 | 相对路径:行号 |
|---|---|
| SSR 主入口/质量控制 | `Engine/Source/Runtime/Renderer/Private/ScreenSpaceRayTracing.cpp:14-83,130-187,279-318,626-742` |
| SSR 渲染 pass | `.../ScreenSpaceRayTracing.cpp:983-1342` |
| SSR 主 shader | `Engine/Shaders/Private/SSRT/SSRTReflections.usf:29-49,105-462` |
| 射线构造、HZB 步进与命中 | `Engine/Shaders/Private/SSRT/SSRTRayCast.ush:69-168,255-672` |
| 屏幕边缘裁剪、Hit vignette、重投影 | `Engine/Shaders/Private/SSRT/SSRTRayCast.ush:46-56,674-714` |
| SSR/SSGI 共用射线条目 | `Engine/Shaders/Private/SSRT/SSRTRayCast.ush:630-672` |
| SSR 颜色/命中距离输出格式 | `.../ScreenSpaceRayTracing.cpp:1026-1042` |
| SSR 默认时序 | TAA 路径 `.../IndirectLightRendering.cpp:2066,2102-2121`；实验去噪 `.../IndirectLightRendering.cpp:72-75,2065,2081-2100` |
| SSR tile 分类与间接绘制 | `.../ScreenSpaceReflectionTiles.cpp:7-31,133-220`；`Engine/Shaders/Private/SSRT/SSRTTileClassification.usf:42-173` |
| SSR 共享 tile 宏与 mask | `Engine/Shaders/Private/ScreenSpaceReflectionTileCommons.ush`（由 `.../SSRTReflections.usf`、`.../DiffuseIndirectComposite.usf` 等包含） |

#### D. HZB、SSGI、去噪

| 作用 | 相对路径:行号 |
|---|---|
| HZB 构建 | `Engine/Shaders/Private/HZB.usf:183-312` |
| HZB 参数 | `Engine/Source/Runtime/Renderer/Private/HZB.cpp:13-51` |
| HZB 尺寸/格式 | `.../SceneTextureReductions.cpp:134-159`；格式 `.../SceneTextureReductions.h:19` |
| HZB Furthest/Closest 语义 | `Engine/Shaders/Private/HZB.usf:211-236` |
| Reverse-Z 远/近深度宏 | `Engine/Shaders/Private/Common.ush:133-134` |
| SSGI 是否支持/是否走上一帧 | `.../ScreenSpaceRayTracing.cpp:90-119,168-176` |
| SSGI 主 compute | `Engine/Shaders/Private/SSRT/SSRTDiffuseIndirect.usf:23-41,220-586` |
| SSGI 上一帧 SceneColor 降采样 | `.../ScreenSpaceRayTracing.cpp:745-920`；`Engine/Shaders/Private/SSRT/SSRTPrevFrameReduction.usf:1-353` |
| SSGI 光线投射入口 | `.../ScreenSpaceRayTracing.cpp:1356-1405` |
| SSGI 合成 | `Engine/Shaders/Private/DiffuseIndirectComposite.usf:482-490,580-597,603-624` |
| SSGI 去噪分派 | `.../ScreenSpaceDenoise.cpp:2942-2985` |
| 时域累积/方差裁剪 | `Engine/Shaders/Private/ScreenSpaceDenoise/SSDTemporalAccumulation.usf:897-987,1059-1121` |
| 去噪目标样本数 | `Engine/Shaders/Private/ScreenSpaceDenoise/SSDCommon.ush:31-32,52-53` |
| SSGI 半分辨率默认 | `.../IndirectLightRendering.cpp:57-60,802-872` |
| 间接光合成 pass | `.../IndirectLightRendering.cpp:1180-1215,1270-1473` |

### 1.4 关键开关与默认值（5.6 源码）

| CVar / 属性 | 5.6 值 | 证据 |
|---|---:|---|
| `r.SSR.Quality` | 3（High） | `.../ScreenSpaceRayTracing.cpp:14-25` |
| `r.SSR.Temporal` | 0；TAA/TSR 开时不是“SSR 单独 TAA”的必要条件 | `.../ScreenSpaceRayTracing.cpp:35-40,178-187` |
| `r.SSR.Stencil` | 0 | `.../ScreenSpaceRayTracing.cpp:42-47` |
| `r.SSR.Compute` | 0（默认 PS；1 同步 compute，2 异步 compute） | `.../ScreenSpaceRayTracing.cpp:49-53` |
| `r.SSR.ExperimentalDenoiser` | 0 | `.../IndirectLightRendering.cpp:72-75` |
| `r.SSR.TiledComposite` | 0 | `.../ScreenSpaceReflectionTiles.cpp:7-10` |
| `r.SSR.HalfResSceneColor` | 0 | `.../ScreenSpaceRayTracing.cpp:27-33` |
| `r.SSGI.Quality` | 4（32 rays/tracing pixel） | `.../ScreenSpaceRayTracing.cpp:60-63` |
| `r.SSGI.RejectUncertainRays` | 1 | `.../ScreenSpaceRayTracing.cpp:70-73` |
| `r.SSGI.TerminateCertainRay` | 1 | `.../ScreenSpaceRayTracing.cpp:75-78` |
| `r.SSGI.SkyDistance` | 10000000（km 单位，用于把天空从上一帧源中剔除） | `.../ScreenSpaceRayTracing.cpp:80-83` |
| `r.SSGI.MinimumLuminance` | 0.5，但 shader 中 `CONFIG_COLOR_TILE_CLASSIFICATION=0`，实际被编译掉 | `.../ScreenSpaceRayTracing.cpp:65-68`；`SSRTPrevFrameReduction.usf:3,210-218` |
| `r.DiffuseIndirect.HalfRes` | 1（默认 SSGI 半分辨率） | `.../IndirectLightRendering.cpp:57-60` |
| `r.DiffuseIndirect.Denoiser` | 1 | `.../IndirectLightRendering.cpp:67-70` |
| `r.Reflections.Denoiser` | 2（默认 denoiser 可被第三方替换） | `.../ScreenSpaceDenoise.cpp:45-52` |
| `r.Reflections.Denoiser.TemporalAccumulation` | 1 | `.../ScreenSpaceDenoise.cpp:64-67` |
| `r.GlobalIllumination.Denoiser.TemporalAccumulation` | 1 | `.../ScreenSpaceDenoise.cpp:109-112` |
| `r.SkyLight.RealTimeReflectionCapture.TimeSlice` | 1 | `.../ReflectionEnvironmentRealTimeCapture.cpp:37-41` |
| `r.SkyLight.RealTimeReflectionCapture.TimeSlice.SkyCloudCubeFacePerFrame` | 2 | `.../ReflectionEnvironmentRealTimeCapture.cpp:42-46` |
| `r.SkyLight.RealTimeReflectionCapture.ResolutionOverride` | 0 | `.../ReflectionEnvironmentRealTimeCapture.cpp:67-72` |

---

## 2. 核心架构、管线 Pass 阶段与数据流

### 2.1 实时 SkyLight IBL：捕获—预滤波—SH—合成

#### 2.1.1 每帧顺序与前置条件

在 `DeferredShadingRenderer` 中，实时捕获发生在 **SkyAtmosphere LUT 生成之后、BasePass 之前**，这样 BasePass 与后续光照能读取同一帧的捕获结果。

```text
DeferredShadingRenderer
  ├─ RenderSkyAtmosphereLookUpTables (BeforeBasePass)
  ├─ ExternalAccessQueue.Submit
  ├─ AllocateAndCaptureFrameSkyEnvMap  (bRealTimeCaptureEnabled && !path tracing)
  ├─ BasePass
  ├─ RenderDiffuseIndirectAndAmbientOcclusion (GI)
  ├─ RenderLights
  ├─ RenderDiffuseIndirectAndAmbientOcclusion (Composite, 合成 GI)
  └─ RenderDeferredReflectionsAndSkyLighting
        ├─ SkyLightDiffuse (天空漫反射，独立)
        ├─ ReflectionEnvironment (SSR/Planar/Lumen 与 IBL 合成)
        └─ ...
```

证据：`Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp:2484-2508,2950-3037`；`Engine/Source/Runtime/Renderer/Private/IndirectLightRendering.cpp:1986-2014`；后者在 `DeferredShadingRenderer.cpp:3036-3037` 被调用。

捕获代码显式排除场景捕获视图和关闭 Atmosphere showflag 的 family；每个 GPU 每帧只处理一次：`ReflectionEnvironmentRealTimeCapture.cpp:344-372`。捕获与卷积记在 `CaptureConvolveSkyEnvMap` GPU scope 下：`...:374-377`。

#### 2.1.2 捕获阶段

```text
                MainView.CreateSnapshot
                         │
                         ▼
        FViewInfo CubeView (FOV 90°, cube projection, 6 faces)
        RenderState: RenderingReflectionCaptureMask=1
                     RealTimeReflectionCapture=1
                         │
        for each face:
          ├─ SkyAtmosphere (bForceRayMarching, no LUT, depth disabled)
          ├─ Sky material / sky mesh (若存在)
          ├─ VolumetricCloud (低分辨率云，按 divider)
          ├─ ExponentialHeightFog (可选)
          └─ lower hemisphere override (z<0 且 capture param)
                         ▼
              CapturedSkyRenderTarget (R11G11B10F, 6 faces, full mip chain)
                         │
        ┌────────────────┴─────────────────┐
        ▼                                  ▼
  GenCubeMips (mip1..N)          Specular Convolution
  DownsampleCS 8-tap+center      FilterCS (GGX, roughness→mip)
        │                                  │
        ▼                                  ▼
  CapturedSkyRenderTarget       ConvolvedSkyRenderTarget[ready/work]
                                           │
                                           ▼
                          ComputeSkyEnvMapDiffuseIrradianceCS
                          (8×8=64 方向，SH 9 系数，打包进 GPU buffer)
```

关键事实：

- 捕获 cubemap 的格式是 **`PF_FloatR11G11B10`**，6 faces，`CubeMipCount` 个 mip：`SkyPassRendering.cpp:271-276`。
- Cube view 由主视图 snapshot 产生，FOV 90°；`RealTimeReflectionCapture=1`：`ReflectionEnvironmentRealTimeCapture.cpp:383-410,568-573`。
- 捕获时 SkyAtmosphere 强制 raymarch，不走 SkyView LUT；`bForceRayMarching=true`、`bDepthReadDisabled=true`、`bDisableBlending=true`：`...:466-490`。
- 360° 大气透视 LUT 由 `SkyAtmosphereRendering.cpp:1467-1604` 生成并在捕获视图上绑定；若不可用则退回黑 dummy：`ReflectionEnvironmentRealTimeCapture.cpp:611-615`。
- 下半球覆盖：仅当 `SkyLightCaptureParameters.x > 0` 且 `CubeCoordinates.z < 0` 且 `SkyLightCaptureParameters.z >= 1` 时，执行 `lerp(OutColor.rgb, LowerHemisphereColor.rgb, LowerHemisphereColor.a)`；随后 alpha 强制 1 并乘 `ColorAlphaMultiplier`（`ReflectionEnvironmentShaders.usf:193-219`）。这个开关与 SkyLight 组件的下半球设置相关（项目应在自己的参数层保留独立存在位，不能用一个默认色替代缺失半球的语义）。
- 实时全量路径和 12 状态时间切片路径在 `...:1252-1438` 分开；首帧必须整份生成，之后由 `Capture.State` 控制 12 个状态。

#### 2.1.3 12 状态时间切片（避免一帧内做完整 GGX 卷积）

`TimeSliceCount = 12`，详见 `ReflectionEnvironmentRealTimeCapture.cpp:1293-1438`。状态与工作内容：

| State | 工作 |
|---:|---|
| 0 | 天空：按 `SkyCloudCubeFacePerFrame`（默认 2 面/帧）渲染天空面；完成后推进 |
| 1 | 云：按同一策略渲染云面；完成后推进 |
| 2 | 对刚捕获的 cube 生成 mip1..LastMip |
| 3 | Specular 卷积：mip0，face 0-1 |
| 4 | mip0，face 2-3 |
| 5 | mip0，face 4-5 |
| 6 | mip1，6 面 |
| 7 | mip2，6 面 |
| 8 | mip3，6 面 |
| 9 | mip4-5（或 mip4）6 面 |
| 10 | mip6..LastMip，6 面 |
| 11 | `ComputeSkyEnvMapDiffuseIrradianceCS`，写 SH buffer；完成后切换 ready index |

双缓冲 `ConvolvedSkyRenderTarget[0/1]`：`...:417-428,1330-1342`。`ConvolvedSkyRenderTargetReadyIndex` 在状态推进完成时翻转；PathTracing 的 SkyLight 纹理同步失效并在需要时重建：`...:1332-1335`。

> 设计价值：时间切片把 GGX 预滤波的 6 面 × 多 mip 工作摊到多帧，避免一帧内形成尖峰；代价是必须接受“光照切换有数帧延迟”，并严格区分 ready/work 两个缓冲。Maho 若模型更简单（例如两层常值半球），可以完全不采用此类切片；但若保留真实天空/云捕获，则应保留双缓冲与 ready 语义，不要直接原地覆盖正在被材质采样的 cubemap。

### 2.2 Specular 预滤波：Roughness→Mip、GGX 积分与 8-tap Mip 生成

#### 2.2.1 生成链条

- Mip 生成 `/DownsampleCS`：对每个输出 texel 读取 1 个中心 + 8 个方向样本，权重为 `1` 与 `0.375`，总和 4，故最后除以 4；8 个采样方向包含 4 个对角（偏移 0.7）和 4 个轴向。`ReflectionEnvironmentShaders.usf:256-317`。
- Specular 卷积入口是 `FilterCS`：`ReflectionEnvironmentShaders.usf:516-656`。
- Mip 到 Roughness 的反映射：`ComputeReflectionCaptureRoughnessFromMip`，`ReflectionEnvironmentShared.ush:35-39`：

```hlsl
float LevelFrom1x1 = CubemapMaxMip - 1 - Mip;
return exp2( ( REFLECTION_CAPTURE_ROUGHEST_MIP - LevelFrom1x1 ) / REFLECTION_CAPTURE_ROUGHNESS_MIP_SCALE );
// REFLECTION_CAPTURE_ROUGHEST_MIP = 1
// REFLECTION_CAPTURE_ROUGHNESS_MIP_SCALE = 1.2
```

- 输出 Mip 的 `Roughness` 在 `FilterCS` 开头用 `ComputeReflectionCaptureRoughnessFromMip(MipIndex, NumMips - 1)` 计算：`...:541`。
- 若 `Roughness < 0.01`，直接采样 mip0 并执行 `OutColor = -min(-OutColor, 0)`（负值截 0，NaN 由 HLSL `min` 语义处理）：`...:543-554`。
- 否则进行 GGX 预滤波：`...:607-648`。

#### 2.2.2 预滤波采样公式（5.6 实际代码）

```hlsl
uint NumSamples = Roughness < 0.1 ? 32 : 64;      // 移动端 16/32/64

float2 E = Hammersley( i, NumSamples, 0 );
E.y *= 0.995;                                     // 避免极点

float3 H = ImportanceSampleGGX( E, Pow4(Roughness) ).xyz;
float3 L = 2 * H.z * H - float3(0,0,1);

float NoL = L.z;
float NoH = H.z;

if (NoL > 0) {
    float PDF = D_GGX( Pow4(Roughness), NoH ) * 0.25;
    float SolidAngleSample = 1.0 / (NumSamples * PDF);
    float Mip = 0.5 * log2( SolidAngleSample / SolidAngleTexel );
    FilteredColor += SourceCubemapTexture.SampleLevel(SourceCubemapSampler, L, Mip) * NoL;
    Weight += NoL;
}
OutColor = FilteredColor / Weight;
```

来源：`ReflectionEnvironmentShaders.usf:577-648`。  
`SolidAngleTexel = 4π / (6 * CubeSize²) * 2`：`...:556-557`。  
`CubeSize = 1 << (NumMips - 1)`：`...:556`。

当 `Roughness > 0.99` 时，GGX 分布趋于常数，改用余弦半球采样，`PDF = NoL / π`，`Mip = 0.5 * log2((1/(N*PDF))/SolidAngleTexel)`：`...:584-606`。  
`FilterCS` 最后再次执行 `OutColor = -min(-OutColor, 0)`，防止负值/NaN 进入 cubemap：`...:650-651`。

> 边界注意：`D_GGX` 使用 `a2 = Pow4(R)`（即 α²=R⁴），`ImportanceSampleGGX` 的第二个参数同样传 `Pow4(R)`。这与 `MonteCarlo.ush:347-363` 的 `a2` 命名一致。SSR 的 `ImportanceSampleVisibleGGX` 则传 `a=R²`（函数内部用 α 并自行算 α²），两处参数语义不同，移植时不要互换。

#### 2.2.3 两个 Roughness→Mip 公式不能混用

- **环境贴图路径**：`ComputeCubemapMipFromRoughness(Roughness, MipCount)`：
  `Mip = MipCount - 1 - (3 - 1.15 * log2(Roughness))`，`CubemapCommon.ush:19-24`。该函数内部不做 `max(Roughness, ε)`，调用方必须先做安全 roughness；UE 提供了 `MakeRoughnessSafe`（`ShadingCommon.ush:186-189`）。
- **Sky/Reflection Capture 路径**：`ComputeReflectionCaptureMipFromRoughness(Roughness, CubemapMaxMip)`：
  `Mip = CubemapMaxMip - 1 - (1 - 1.2 * log2(max(Roughness, 0.001)))`，`ReflectionEnvironmentShared.ush:26-33`。这个函数内部自带 `max(...,0.001)`。
- 两者的“MipCount”和“CubemapMaxMip”参数语义也不同：前者是 mip 数量，后者源码注释是 max mip。5.6 在 `GetSkyLightReflection` 中传 `SkyLightParameters.x`，在 `.../ReflectionEnvironmentComposite.ush` 中对本地反射捕获传 `View.ReflectionCubemapMaxMip`，详见 `ReflectionEnvironmentShared.ush:41-49`、`...:12-25`。Maho 要么统一只保留一套映射，要么在参数名上显式区分 `MipCount` 与 `MaxMip`，避免 off-by-one。

### 2.3 9 系数（3-band）Diffuse Irradiance SH

#### 2.3.1 实时 SH 路径（GPU）

`ComputeSkyEnvMapDiffuseIrradianceCS`（`ReflectionEnvironmentShaders.usf:760-891`）：

1. 线程组 8×8=64：`ReflectionEnvironmentRealTimeCapture.cpp:149-154`，`...:1148-1149`。
2. 每线程取一个均匀球面方向：`UniformSampleSphere((thread.xy + 0.5)/64)`，`SHCommon` 的 `SHBasisFunction3` 求 9 基函数，乘 `UniformSampleSolidAngle = 4π/64` 和 cubemap 颜色：`...:766-768,747-756`。采样 mip 由 CPU 传 `MipIndex = log2(CubeWidth) - 4`：`...:1157-1161`。
3. 用 groupshared 做 64→32→16→8→4→2→1 的归约：`...:800-832`。
4. 归约完后打包 7 个 `float4` + 第 8 个平均亮度：`...:834-890`。

打包常量：

```hlsl
const float SqrtPI = sqrt(PI);
const float Coefficient0 = 1.0 / (2.0 * SqrtPI);
const float Coefficient1 = sqrt(3.0) / (3.0 * SqrtPI);
const float Coefficient2 = sqrt(15.0) / (8.0 * SqrtPI);
const float Coefficient3 = sqrt(5.0) / (16.0 * SqrtPI);
const float Coefficient4 = 0.5 * Coefficient2;
```

来源：`ReflectionEnvironmentShaders.usf:837-842`。  
CPU 侧 `SetupSkyIrradianceEnvironmentMapConstantsFromSkyIrradiance` 使用同一组系数与同一布局：`ReflectionEnvironment.cpp:623-669`。

实际 9 系数到 7 向量 + 平均亮度的映射（以 R 为例，G/B 同理）：

```text
out[0].xyz = (-C1*V0[3], -C1*V0[1], C1*V0[2])
out[0].w   = C0*V0[0] - C3*V1[2]
out[3].xyz = ( C2*V1[0], -C2*V1[1], 3*C3*V1[2])
out[3].w   = -C2*V1[3]
out[6].xyz = ( C4*V2, C4*V2, C4*V2 )   // R/G/B 分别占 x/y/z
out[7].xyzw = averageSkyIrradiance
```

来源：`ReflectionEnvironmentShaders.usf:844-890`；CPU 版 `ReflectionEnvironment.cpp:635-668`。  
平均亮度：`1/(SHBasisL0Weight*4π) * V0[0]`，再乘 `0.3333` 求 R/G/B 平均：`ReflectionEnvironmentShaders.usf:879-890`。

对应的采样函数 `GetSkySHDiffuse`：

```hlsl
Intermediate0.x = dot(SkyIrradianceEnvironmentMap[0], float4(N,1));
Intermediate1.x = dot(SkyIrradianceEnvironmentMap[3], N.xyzz * N.yzzx);
Intermediate2   = SkyIrradianceEnvironmentMap[6].xyz * (N.x*N.x - N.y*N.y);
return max(0, Intermediate0 + Intermediate1 + Intermediate2);
```

来源：`ReflectionEnvironmentShared.ush:84-103`。  
注意这里返回的是**材质前的 E/π**（UE 的惯例），漫反射 albedo 再乘；不要把它再除以 π 一次。相关解释（本仓库已有蒸馏）见 `docs/ue_distill/RenderSkyIrradiance.md:11-23`。

#### 2.3.2 静态/烘焙 SH 路径（CPU 参考）

`ReflectionEnvironmentDiffuseIrradiance.cpp:88-228` 对非实时 cubemap 采用“每个 SH 系数一张 irradiance cubemap、逐 mip 累积、6 面归约、读回”的路径。其 copy pass 使用 `DiffuseIrradianceCopyPS`，把 `SHBasisFunction3` 的当前 mask 系数、cubemap texel 立体角权重乘进颜色：`ReflectionEnvironmentShaders.usf:663-681`。关键权重：

```hlsl
float SquaredUVs = 1 + dot(ScaledUVs, ScaledUVs);
float TexelWeight = 4 / (sqrt(SquaredUVs) * SquaredUVs);
```

即 `4 / (sqrt(1+u²+v²) * (1+u²+v²))`，与 `CubeTexelWeight` 同源：`ReflectionEnvironmentShaders.usf:166-185,663-681`。实时路径的 `ComputeSkyEnvMapDiffuseIrradianceCS` 使用均匀球面采样 + 统一立体角权重，不再用这个 UV 权重；两条路径的取舍不同，Maho 只能选一条作为权威实现，不能同时叠加。

#### 2.3.3 漫反射卷积常数与 9 阶含义

9 个系数对应 `l=0,1,2` 三个 band，共 1+3+5=9；`FThreeBandSHVector` 的 `V0` 4 个、`V1` 4 个、`V2` 1 个：`SHCommon.ush:37-54`。基函数常数：

```text
L0:  0.282095
L1: -0.488603*y,  0.488603*z, -0.488603*x
L2:  1.092548*x*y, -1.092548*y*z, 0.315392*(3z²-1), -1.092548*x*z, 0.546274*(x²-y²)
```

来源：`SHCommon.ush:232-249`；C++ 版 `SHMath.h:474-489`。  
B 带漫反射传输（截余弦核，指数 1）为 `L0=π, L1=2π/3, L2=π/4`：`SHMath.h:310-342`。`SHCommon.ush:291-316` 的 `CalcDiffuseTransferSH3` 给出一般 exponent 的闭式，但实时天空捕获实际使用的是 `ComputeSkyEnvMapDiffuseIrradianceCS` 内烘焙的打包常量，而不是调用这个通用函数。若 Maho 需要支持非均匀可见性/遮挡，应优先复用 `EvaluateSHIrradiance`（`SHCommon.ush:321-336`），而不是再加一个方向权重到已烘焙的打包 SH 上。

### 2.4 Split-Sum BRDF LUT

#### 2.4.1 生成

5.6 的 `PreIntegratedGF` 是在 C++ 初始化阶段一次性生成，而不是每帧渲染：

- 纹理尺寸 **128×32**；格式优先 `PF_G16R16`，不支持时 `PF_R8G8`：`SystemTextures.cpp:603-615`。
- 每个 texel 用 128 个样本积分 `A/B`；x 轴为 `NoV`，y 轴为 `Roughness`：`...:634-735`。
- 积分使用 `E1 = i/N`, `E2 = ReverseBits(i)/2^32`，即逐位反转的 Hammersley 序列；GGX 部分与余弦漫反射部分在同一个循环里分别累加 A/B/C：`...:654-710`。
- 实际的 GGX 采样式：

```cpp
float m = Roughness * Roughness;
float m2 = m * m;
float CosTheta = sqrt((1-E2) / (1 + (m2-1)*E2));
float3 H = {SinTheta*cos(Phi), SinTheta*sin(Phi), CosTheta};
float3 L = 2*(V|H)*H - V;

float Vis = 0.5 / (Vis_SmithV + Vis_SmithL);
float NoL_Vis_PDF = NoL * Vis * (4 * VoH / NoH);
float Fc = (1 - VoH)^5;
A += NoL_Vis_PDF * (1 - Fc);
B += NoL_Vis_PDF * Fc;
```

来源：`SystemTextures.cpp:654-686`（`m` 使用 R²，`m2` 使用 R⁴）。  
C 项（漫反射 FD90 形式）见 `...:688-706`。C 在 5.6 的 LUT 中未实际写入（只写 A/B），但作为算法参考保留。

#### 2.4.2 运行时采样与近似

- `EnvBRDF`：

```hlsl
float2 AB = Texture2DSampleLevel(PreIntegratedGF, PreIntegratedGFSampler, float2(NoV, Roughness), 0).rg;
float3 GF = SpecularColor * AB.x + saturate(50.0 * SpecularColor.g) * AB.y;
```

来源：`BRDF.ush:565-581`。  
`50*F0` 这个 clamp 是 UE 的“低于 2% 视为遮蔽”的微表面近似，不是物理 Fresnel 的另一套公式；F90 用 `saturate(50*F0.g)`：`ShadingCommon.ush:160-169`、`BRDF.ush:376-383`。

- 解析近似 `EnvBRDFApproxLazarov`：

```hlsl
const half4 c0 = { -1, -0.0275, -0.572, 0.022 };
const half4 c1 = {  1,  0.0425, 1.04,  -0.04 };
half4 r = Roughness * c0 + c1;
half a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
half2 AB = half2(-1.04, 1.04) * a004 + r.zw;
```

来源：`BRDF.ush:583-593`；`EnvBRDFApprox` 用 `F90 = saturate(50*SpecularColor.g)`，见 `...:595-604`。  
Fully rough 时可直接 `Diffuse += Specular * 0.45; Specular = 0`，这是 `EnvBRDFApprox(Specular,1,1) ≈ Specular*0.4524-0.0024` 的近似：`BRDF.ush:621-637`。

- 能量补偿（5.6 新路径）：`ComputeFresnelEnergyTerms` 先求 `W` 与 `E`：

```hlsl
W = 1 + F0 * ((1 - E.x) / E.x);
E = W * (E.x * F0 + E.y * (F90 - F0));
```

来源：`ShadingEnergyConservationTemplate.ush:46-64`。`ComputeGGXSpecEnergyTerms` 取 `GGXEnergyLookup(Roughness, NoV)` 后调用上式：`...:66-80`；`GGXEnergyLookup` 的表/解析两条路径见 `ShadingEnergyConservation.ush:54-67`。`ComputeEnergyPreservation` 返回 `1 - Luminance(E)`：`...:126-137`。  
解析近似（`USE_ENERGY_CONSERVATION == 2`）为：

```hlsl
const float r = Roughness;
const float c = NoV;
const float E = 1.0 - saturate(pow(r, c / r) * ((r * c + 0.0266916) / (0.466495 + c)));
const float Ef = Pow5(1 - c) * pow(2.36651 * pow(c, 4.7703 * r) + 0.0387332, r);
return float2(E, Ef);
```

来源：`ShadingEnergyConservation.ush:58-63`。这是拟合，不是物理闭式；`c/r` 与 `pow(c,4.7703*r)` 在 c=0、r=0 时需边界处理。Maho 若采用解析式，必须对 NoV=0、Roughness=0 做明确极限处理。
边界：`E.x` 理论上由 LUT/拟合产生，但当粗糙度与角度极端时可能接近 0；`1/E.x` 没有显式保护（`ShadingEnergyConservationTemplate.ush:55-58`）。移植到 GLSL 时必须显式 `max(E.x, ε)` 并处理 `isnan/isinf`，否则会产生 Inf 或 NaN。

### 2.5 SSR：Hi-Z 步进、粗糙度、时序与回退

#### 2.5.1 一帧内的 SSR 结构

```text
SceneDepth (Reverse-Z)
   │
   ▼
BuildHZB (Furthest, min depth)  ──────────────┐
   │                                          │
   ▼                                          ▼
SSR quality/gating                     Tile classification (可选)
   │                                      (8×8 tiles, default off)
   ▼                                          │
SSR ray pass: 1/4/12 rays per pixel           │
  - 1st ray: PS/CS, optional stencil           │
  - multi-ray: Compute, 8×8 or tile VS/PS      │
  - HZB mip increases with roughness          │
   │                                          │
   ▼                                          ▼
SSR Color + HitDistance ──► optional TAA or SSD denoise
   │
   ▼
ReflectionEnvironment 合成:
   SSR.rgb + (1 - SSR.coverage) * IBL/capture
   │
   ▼
EnvBRDF / EnergyTerms 乘入
```

入口与分派：`ScreenSpaceRayTracing.cpp:983-1342`；SSR 质量/光线数：`...:626-742`；TT 合成：`...:2066-2126`（包含 TAA 分支）。  
默认 `r.SSR.Quality=3`，shader 内 High 为 **8 个采样点 × 4 射线**；Medium 为 16 个采样点 × 1 射线、Low 为 8 个采样点 × 1 射线、Epic 为 12 个采样点 × 12 射线：`SSRTReflections.usf:198-218`。`SSRT_SAMPLE_BATCH_SIZE=4` 表示内层每批处理 4 个采样点；`NumSteps` 是每条射线的采样点总数，不是批次数（`SSRTRayCast.ush:5-6,385-428`）。

#### 2.5.2 射线构造与 HZB 步进

- 世界空间射线：

```hlsl
float3 ViewRayDirection = mul(float4(WorldRayDirection, 0), View.TranslatedWorldToView).xyz;
float RayEndWorldDistance = ViewRayDirection.z < 0
    ? min(-0.95 * SceneDepth / ViewRayDirection.z, WorldTMax)
    : WorldTMax;
RayStartScreen = clip(start);
RayEndScreen   = clip(end);
RayStepScreen  = RayEndScreen - RayStartScreen;
RayStepScreen *= GetStepScreenFactorToClipAtScreenEdge(RayStartScreen.xy, RayStepScreen.xy);
```

来源：`SSRTRayCast.ush:69-121`。  
`WorldTMaxClamp = 1000000`：`...:77-79`。  
`-0.95 / ViewRayDirection.z` 把射线限制在视图深度内，避免打到相机背后；这是 5.6 的“射线长度限制”的一个具体来源。

- 屏幕空间容差：

```hlsl
const float Step = 1.0 / NumSteps;
float CompareTolerance = Ray.CompareTolerance * Step;
```

`CompareTolerance` 来自 `InitScreenSpaceRayFromWorldSpace`：

```hlsl
Ray.CompareTolerance = max(abs(Ray.RayStepScreen.z),
                          (RayStartScreen.z - RayDepthScreen.z) * SlopeCompareToleranceScale);
```

其中 SSR 的 `SlopeCompareToleranceScale=4`，SSGI 为 2：`SSRTRayCast.ush:114-119,161-165,640-644`。  
**关键是：这个量不是“物体厚度”，而是沿射线每步的深度变化量加斜率容差。** 它按 `Step` 缩放后用于：

```hlsl
MultipleSampleDepthDiff = SamplesZ - SampleDepth;
bMultipleSampleHit = and(abs(MultipleSampleDepthDiff + CompareTolerance) < CompareTolerance,
                         SampleDepth != FarDepthValue);
```

命中条件等价于 `-2T < (rayZ - sceneZ) < 0`（反向 Z 下射线比场景更深、但未深过 2T），并显式排除远平面 `SampleDepth == FarDepthValue`。这是“厚度比较”的全部实际实现；不存在一个可以单独调的 `Thickness` 参数。`...:279,450-457`。  
若 `(diff + T) < -T`（即 `diff < -2T`），标记为 uncertain；在射线已命中之后不再累加 uncertain：`...:455-466`。当 batch 结束仍未命中，`OutHitUVz` 拉回到 `RayUVz + RayStepUVz * i` 的保守位置：`...:617-621`。

- HZB 采样：`SamplesZ` 与 `SampleDepth` 都来自 `Texture.SampleLevel(Sampler, UV, SamplesMip)`（点采样，HZB 为最小/最大深度金字塔）。HZB 的 `Level` 初始为 1（不从 mip0 开始），并随粗糙度逐步增大：`...:255-286` 中 `StartMipLevel` 由调用方传 1；`SSRTReflections.usf:660`。`Level += (8/NumSteps)*Roughness`：`SSRTRayCast.ush:424-428`。这一步是“粗糙度越大，画面越模糊”的工业近似：Roughness 不仅选 IBL mip，也选 SSR 的 HZB 采样 mip，从而减少对细碎表面的依赖。

- 命中细化：SSR 分支用相邻两个采样点的 `DepthDiff` 做线性插值：

```hlsl
float TimeLerp = saturate(DepthDiff0 / (DepthDiff0 - DepthDiff1));
float IntersectTime = Time0 + TimeLerp;
OutHitUVz = RayUVz + RayStepUVz * IntersectTime;
```

来源：`SSRTRayCast.ush:601-606`。SGI 分支不在此细化，直接取四个 batch 采样中的最小命中时刻：`...:501-510`。  
注意 `TimeLerp` 的分母未显式防 0；实际 `DepthDiff0/DepthDiff1` 一正一负时是安全的，但移植时必须 `max(abs(denom), ε)` 并处理 NaN。

#### 2.5.3 粗糙度门控与 SSR alpha

`SSRTReflections.usf`：

```hlsl
float GetRoughness(const in FGBufferData GBuffer) {
    float Roughness = GBuffer.Roughness;
    if (GBuffer.ShadingModelID == SHADINGMODELID_CLEAR_COAT) {
        Roughness = lerp(Roughness, GBuffer.CustomData.y, GBuffer.CustomData.x);
    }
    return Roughness;
}
float GetRoughnessFade(in float Roughness) {
    return min(Roughness * SSRParams.y + 2, 1.0);
}
```

来源：`SSRTReflections.usf:29-49`。  
`SSRParams.y` 由 CPU `ComputeRoughnessMaskScale` 给出：`-2/MaxRoughness`（High 及以上）或 `-4/MaxRoughness`（低/中）：`ScreenSpaceRayTracing.cpp:279-289`。因此 High 的 fade 为 `saturate(2 - 2*R/MaxR)`；Roughness 达到 `MaxRoughness` 时完全关闭，降到 `MaxRoughness/2` 时满权重。

早退：`RoughnessFade <= 0 || bNoMaterial` 时直接返回：`SSRTReflections.usf:173-179`。`bNoMaterial` 是 `ShadingModelID == 0`；Substrate 路径用 `IsSubstrateMaterial` 判断：`...:130-171`。  
命中输出：

```hlsl
float2 SampleUV; float Vignette;
ReprojectHit(PrevScreenPositionScaleBias, GBufferVelocityTexture, GBufferVelocityTextureSampler,
             HitUVz, SampleUV, Vignette);
float4 SampleColor = SampleScreenColor(SceneColor, SceneColorSampler, SampleUV) * Vignette;
```

来源：`SSRTReflections.usf:312-318,389-397`。`SampleScreenColor` 在 `SSRTRayCast.ush:727-737` 中把 NaN/负值变为 0，并强制 alpha=1。  
`OutColor *= RoughnessFade; OutColor *= SSRParams.r;`：`SSRTReflections.usf:401-404`。由于 `SampleScreenColor` 的 alpha=1，多射线路径中 alpha 是“命中比例”，单射线路径中 alpha 是 0 或 1；再乘 fade/intensity，就得到最终 SSR coverage。  
`ReprojectHit` 的 vignette 使用命中屏幕位置和其上一帧位置的最小值：`SSRTRayCast.ush:683-714`。

SSR 采样的颜色来源不是“当前帧半成品”：`RenderScreenSpaceReflections` 按优先级使用 `View.PrevViewInfo.CustomSSRInput`、半分辨率 TAA history、TAA history；三者都无效时才用 `CurrentSceneColor`：`ScreenSpaceRayTracing.cpp:994-1022`。如果没有历史却把当前颜色当作上一帧，代码会把 velocity 纹理替换成 MidGrey dummy（`...:1051-1056`），让重投影退化为不重投影。SSR 命中色随后还要乘 `PrevSceneColorPreExposureCorrection`：`SSRTReflections.usf:404`。Maho 若没有 TAA/TSR 历史，应显式定义 `SSRSource`（建议单独保留上一帧 direct-only/前帧合成 color），不要把本帧尚未完成的颜色写进去。

#### 2.5.4 SSR 命中后的能量分账

`ReflectionEnvironmentPixelShader.usf`：

```hlsl
Color = CompositeReflections(ReflectionInput, BufferUV, GBuffer.Roughness, ShadingModelID);
...
float3 R = 2 * dot(V,N)*N - V;
R = GetOffSpecularPeakReflectionDir(N, R, GBuffer.Roughness);
Color.rgb += View.PreExposure * GatherRadiance(Color.a, ...);
...
Color.rgb *= EnvBRDF(SpecularColor, GBuffer.Roughness, NoV);   // 或能量项
```

来源：`ReflectionEnvironmentPixelShader.usf:149-221,270-281`。`CompositeReflections` 设置 `Lighting.a = 1 - ReflectionInput.a`：`...:124-129`。  
`GatherRadiance` 调 `CompositeReflectionCapturesAndSkylightTWS`，后者用 `ImageBasedReflections = float4(0,0,0,CompositeAlpha)` 初始化，并在 SkyLight 分支中把 `SkyLighting` 乘以 `ImageBasedReflections.a`：`ReflectionEnvironmentComposite.ush:12-25,152-187`。  
因此：

```text
specular = SSR.rgb + (1 - SSR.coverage) * IBL_or_capture.rgb
```

SSR 命中率越高，IBL 权重越低；不会出现“SSR 与 IBL 都满权重相加”。这就是 UE 5.6 的 SSR 未命中/粗糙度回退机制。  
`GetOffSpecularPeakReflectionDir` 用粗糙度把反射向量向法线偏转：`ReflectionEnvironmentShared.ush:124-129`。`GetSpecularOcclusion = saturate(pow(NoV+AO, R²) - 1 + AO)`：`...:131-134`，它乘在 `Color.a` 上，只降低 IBL/捕获权重，不应误乘到 SSR 原始命中颜色上；实际语义见 `ReflectionEnvironmentPixelShader.usf:198-221` 的 `Color.a *= SpecularOcclusion`。

### 2.6 SSGI：上一帧源、Half-Res 射线、去噪、独立天空

#### 2.6.1 SSGI 执行顺序

```text
Previous frame:
  SceneColor + Depth
        │
        ▼
ReducePrevSceneColorMip (SSRTPrevFrameReduction):
  - camera/velocity reprojection
  - leak-free 深度一致性权重
  - sky（WorldDepth > SkyDistance）置 0
  - vignette
  - 5 mip R11G11B10 + R8 alpha
        │
        ▼
SSRTDiffuseIndirect (HalfRes default):
  - CosineSampleHemisphereConcentric + Hammersley16
  - FurthestHZB 步进
  - Hit: sample reduced prev color (Level)
  - Miss: 0
  - AO mask: 1 - hitFraction
        │
        ▼
DenoiseScreenSpaceDiffuseIndirect (SSD signal processing):
  - variance clamp / history rejection / temporal accumulation
  - output Diffuse + AO
        │
        ▼
DiffuseIndirectComposite:
  - Diffuse = SSGI * DiffuseColor * AO * (1 - spec energy)
  - Specular = ...
        │
        ▼
SceneColor
  （SkyLight 漫反射独立在 SkyLightDiffuse 路径，不在此叠加）
```

证据：`ScreenSpaceRayTracing.cpp:1035-1056`，`...:1356-1405`；`IndirectLightRendering.cpp:1180-1215`；`DiffuseIndirectComposite.usf:580-597`；`SkyLightingDiffuseShared.ush:85-141`；`DeferredShadingRenderer.cpp:3036-3037`。

#### 2.6.2 上一帧源

`ReducePrevSceneColorMip` 默认 `DownSamplingMip=1`（半分辨率），`kNumMips=5`，格式 `PF_FloatR11G11B10`；同时为 leak-free 生成 `PF_R8` 的 alpha/权重：`ScreenSpaceRayTracing.cpp:745-783`。  
`SSRTPrevFrameReduction`：

- 由当前屏幕位置和 `ClipToPrevClip` 求上一帧屏幕位置；若速度纹理有效，用 `DecodeVelocityFromTexture` 覆盖：`SSRTPrevFrameReduction.usf:139-155`。
- leak-free 时，用当前世界位置与上一帧深度重投影位置的世界距离，生成权重 `saturate(1 - distSq / WorldBlurringRadius²)`：`...:160-185`。`WorldBlurringRadius = GetDepthPixelRadiusForProjectionType(WorldDepth) * 100`：`...:163-165`。这个 100 是与 UE 世界单位相关的常数；Maho 米制必须重新标定或改成尺寸无关的像素半径。
- 天空：`bool bIsSky = WorldDepth > SkyDistance && SkyDistance > 0`；若命中，`PrevColor=0`：`...:147,195-199`。`SkyDistance` 从 CVar 传入，单位 km；UE 此处的 WorldDepth 与 SkyDistance 的量纲要按 UE 单位核对（`ReflectionEnvironment` 使用厘米世界单位，CVar 注释写 km；代码没有做换算，直接比较。移植时不能照抄这个比较，必须统一单位）。
- `PrevColor.rgb *= PrevSceneColorPreExposureCorrection`；然后乘 vignette（当前/上一帧的最小值）：`...:201-208`。
- `MinimumLuminance` 只影响上一帧颜色的亮度 mask，且在 `CONFIG_COLOR_TILE_CLASSIFICATION=0` 下不编译：`...:3,210-218`。

`SSRTPrevFrameReduction` 后面的 5 mip 用 groupshared 归约，并且 leak-free 归约用 `FurthestDepth = max(neighbor depths)` 作为模糊半径参考：`...:260-286,309-323`。这是有意的：HZB 用 Furthest HZB 避免自交，上一帧降采样也要匹配“最远深度”的保守语义，否则会出现源颜色穿透近处几何。

#### 2.6.3 SSGI 光线与命中

- 质量：`QUALITY 1..4` 对应 4/8/16/32 rays；步数 8/8/8/12：`SSRTDiffuseIndirect.usf:23-41`。线程组二维布局随 ray 数变化，总线程数 256：`...:43-73`。
- 输入：half-res 默认；`PixelPositionToFullResPixel`、`FullResPixelOffset` 用于把 tracing pixel 映射回全分辨率：`ScreenSpaceRayTracing.cpp:258-267`；`SSRTDiffuseIndirect.usf:183-194`。
- 漫反射射线：

```hlsl
float2 E = Hammersley16(RaySequenceId, CONFIG_RAY_COUNT, RandomSeed);
float3 TangentL = CosineSampleHemisphereConcentric(E).xyz;
float3 ViewL = mul(TangentL, GetTangentBasis(ViewN));
Ray = InitScreenSpaceRay(ScreenPos, DeviceZ, ViewL);
RayRoughness = 1.0;
```

来源：`SSRTDiffuseIndirect.usf:410-420,220-229`。注意它使用 `ViewN`（视图空间法线）和 `CosineSampleHemisphereConcentric`，不是世界空间余弦采样。`GetTangentBasis` 的 frame 以 Z 为 up，移植时要统一法线空间。
- 步进用 `FurthestHZBTexture`，`StartMipLevel=1`，斜率容差 `SlopeCompareToleranceScale=2`：`...:432-438,453-463` 与 `SSRTRayCast.ush:640-644`。
- StepOffset：

```hlsl
float StepOffset = InterleavedGradientNoise(PixelPosition + 0.5, View.StateFrameIndexMod8);
StepOffset -= 0.9;
```

来源：`SSRTDiffuseIndirect.usf:396-400`。SSR 则减 0.5：`SSRTReflections.usf:348-353`。这个差异影响走样与采样分布，移植时不要统一成一个值。
- Hit：采样上一帧 reduced color，`Level` 作为 mip，`SampleColorWeight = 1/(1+Luminance)`（Karis 权重）再乘颜色：`...:485-508`。Miss 输出压缩 `uint2(0,0)`：`...:509-517`。
- 聚合：按 `CONFIG_RAY_COUNT` 平均，乘 `1/(1 - Luminance(DiffuseColor))` 反演 Karis 权重：`...:562-573`。AO 为 `1 - 平均命中率`：`...:577-584`。

> **重要事实（与任务书的期望不同）**：SSGI 在 `SSRTDiffuseIndirect.usf` 中 **没有** 显式的距离衰减、厚度参数或屏幕边缘 vignette。只有 `InitScreenSpaceRay` 的屏幕边缘裁剪（`GetStepScreenFactorToClipAtScreenEdge`）和基于斜率的 `CompareTolerance`。`bRayWasClipped` 在漫反射路径被强制设为 `true`（`...:417`），但 `bUncertain` 之后只参与 `bRejectUncertainRays`/终止逻辑的中间结果，当前 shader 并未把 `bUncertain` 用于最终颜色剔除（`...:450-471`；`bRejectUncertainRays` 声明在 `...:114`，但在该文件内没有读取它的分支）。Maho 若要求稳定的边缘/厚度表现，需要自己补充，但应明确这是 Maho 扩展，不能冒充 UE 5.6 的原样实现。

#### 2.6.4 时序与去噪

SSR 的默认时序不是 `ClipAABB`：

- 若 `bDenoise=false` 且需要时序，UE 用 `AddTemporalAAPass`，`ETAAPassConfig::ScreenSpaceReflections`：`IndirectLightRendering.cpp:2102-2121`；`TemporalAA.cpp:538` 有该 pass 配置。
- 实验性 SSR 去噪使用 `DenoiseReflections`，内部 `SignalProcessing=Reflections`，默认 `r.Reflections.Denoiser.TemporalAccumulation=1`：`ScreenSpaceDenoise.cpp:45-67,2683-2728`。
- SSGI 默认使用 `DenoiseScreenSpaceDiffuseIndirect`，`bUseTemporalAccumulation = CVarGITemporalAccumulation`（默认 1），目标样本数 128：`ScreenSpaceDenoise.cpp:2942-2985`；`SSDCommon.ush:52-53`。
- 方差裁剪：`StdDev = sqrt(abs(Moment2 - Moment1²))`，`StdDevMultiplier=1.25`（AO 为 6），`NeighborMin/Max = Moment1 ± 1.25σ`；历史先 `TransformInputBufferForPreRejection`，`ClampSignal`，再 `TransformSignalForPostRejection`：`SSDTemporalAccumulation.usf:897-987`。  
  历史拒绝因子在 Reflections 路径取 `Luma_To_LumaLog` 差与颜色差的最大值；SSGI 路径取 `abs(ClampedHistory.MissCount - History.MissCount)`：`...:936-963`。
- 历史权重：`FinalHistoryWeight = HistorySample.SampleCount * saturate(1 - RejectionFactor)`，并至少保留当前帧权重、邻居权重的 0.1；有效深度/材质过滤可进一步清零：`...:965-987`。
- 目标样本数：`TargetedSampleCount = clamp(OutputPixelRadius² * (π*ToleratedNoiseRatio), 1, TARGETED_SAMPLE_COUNT)`，Reflections=1024、SSGI=128；最后按 `PreviousFrameWeight = min(HistorySample.SampleCount, TargetedSampleCount - CurrentFrameSample.SampleCount)` 混合：`SSDTemporalAccumulation.usf:1059-1121`；`SSDCommon.ush:31-32,52-53`。
- 通用 TAA 的 `HistoryClip` 是“线段与邻域包围盒求交”的版本，不是 `ClipAABB`；`TemporalAA.usf:656-682`。`ClipAABB` 的公式只在 `MobileSMAAShader.ush:1382-1396`，仅可作为数学参考，不是 SSR 的默认路径。

#### 2.6.5 SSGI 与天空的分工（能量不双计）

- SSGI shader 的 miss 分支输出 0：`SSRTDiffuseIndirect.usf:509-517`。  
- `DiffuseIndirectComposite` 的 diffuse 只加 `DiffuseIndirectLighting * DiffuseColor * AO * EnergyPreservationFactor`：`DiffuseIndirectComposite.usf:580-597`。在这里没有 SkyLight 项。  
- SkyLight 漫反射单独在 `SkyLightDiffuse` 中，通过 `SkyLightingDiffuseShared.ush:85-141` 计算并乘 `View.SkyLightColor.rgb`。  
- 因此 Maho 应把“天空漫反射”和“SSGI 屏幕空间漫反射”当成两个独立项相加（或按材质/遮挡策略合成），不能把 sky IBL 作为 SSGI miss 的回退塞进 SSGI shader，否则会与 SkyLight 通路重复计能。这是 UE 5.6 的实际分工。

### 2.7 延迟渲染帧内的 Pass 顺序

在 5.6 中，SSR/SSGI 的关键顺序是：**BasePass → 第一轮 GI → 直接光 → 第二轮 GI 合成 → SkyLight/反射合成**。

- `DeferredShadingRenderer.cpp:2961-2968` 第一轮 `RenderDiffuseIndirectAndAmbientOcclusion`；`:3010` `RenderLights`；`:3027-3034` 第二轮（`bCompositeRegularLumenOnly=true`）；`:3037` `RenderDeferredReflectionsAndSkyLighting`。
- SSR 在 `IndirectLightRendering.cpp:2058-2126` 中，于合成前采样上一帧/当前颜色、执行 trace、可选 denoise/TAA，然后由 `RenderDeferredReflectionsAndSkyLighting` 合成。
- SSGI 在 `IndirectLightRendering.cpp:1036-1056` 中调用 `CastStandaloneDiffuseIndirectRays`，再在 `:1203-1214` 做去噪，最后在 `:1421-1436` 的 permutation 中把 `DIM_APPLY_DIFFUSE_INDIRECT=1` 用于 SSGI。
- 实时 SkyLight 捕获在 BasePass 之前（2.1.1）；这样可以保证同一帧 BasePass 和后续光照使用新捕获。

---

## 3. 关键数据结构与 GPU Buffer/Texture 布局

> 本章只描述 5.6 实际读到的布局；若某个资源是 RDG 临时纹理，其名字和格式只作为语义参考，不要求 Maho 复刻 RDG 的抽象。

### 3.1 SkyIrradianceEnvironmentMap（9 系数 SH + 平均亮度）

- 结构：`RWStructuredBuffer<float4> OutIrradianceEnvMapSH`：`ReflectionEnvironmentShaders.usf:741`。
- CPU 描述：`FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), SKY_IRRADIANCE_ENVIRONMENT_MAP_VEC4_COUNT)`：`ReflectionEnvironment.cpp:682`。
- 实际写入 **8 个 `FVector4f`**（`[0..7]`）：`ReflectionEnvironment.cpp:635-668,704-709`；实时 compute 写 `[0..7]`：`ReflectionEnvironmentShaders.usf:844-890`。
- 第 `[7]` 是平均亮度（R=G=B=A=`AverageBrightness`）：`ReflectionEnvironment.cpp:708-709`；实时路径的 `[7]` 是 `SkyAverageIrradiance`（R=G=B=A 同值）：`ReflectionEnvironmentShaders.usf:879-890`。
- `GetSkyLightCubemapBrightness` 读 `[7].x`：`ReflectionEnvironmentShared.ush:11-14`。
- 采样时 `[0..6]` 按 `GetSkySHDiffuse` 的布局解释：`ReflectionEnvironmentShared.ush:84-103`。

Maho 建议：若保留 UE 兼容布局，就按 **8×float4** 存储；如果只做材质前积分、不需要在着色器内联，至少保留 `[0..6]` 的打包格式与 `[7]` 平均亮度，以便以后接 Material GBuffer 时无需改布局。

### 3.2 Specular Cubemap

- 捕获目标：`FRDGTextureDesc::CreateCube(CubeWidth, PF_FloatR11G11B10, ClearBlack, TargetArraySlicesIndependently | ShaderResource | UAV | RenderTargetable, CubeMipCount)`：`SkyPassRendering.cpp:271-276`。
- 静态反射捕获 cubemap：`FReflectionCubemapTexture` 使用 `PF_FloatRGBA`、`TexCreate_DisableDCC`、`NumReflectionCaptureMips`：`ReflectionEnvironmentCapture.cpp:261-275`。
- Cube Mip 数：`CubeMipCount = ceil(log2(CubeWidth)) + 1`：`ReflectionEnvironmentRealTimeCapture.cpp:379-381`；对 128 宽 cube，即 8 级 mip（0..7）。
- 捕获双缓冲：`ConvolvedSkyRenderTarget[0/1]`：`ReflectionEnvironmentRealTimeCapture.cpp:417-428`。
- 结束条件：`ConvolvedSkyRenderTargetReadyIndex`；切换时机在 12 状态完成时：`...:1327-1338`。

### 3.3 PreIntegratedGF LUT

- 尺寸 128×32；x=NoV、y=Roughness：`SystemTextures.cpp:615,634-643`。
- 格式优先 `PF_G16R16`，不支持则 `PF_R8G8`：`...:608-613`。
- 只写入 A/B（GGX 的 split-sum 两项）；C 在循环中计算但没有写入 LUT：`...:712-733`。  
- 采样方式：`float2(NoV, Roughness)`，使用 clamp+bilinear（`IndirectLightRendering.cpp:648-649,1365-1366` 等绑定处；`BRDF.ush:568` 用 `PreIntegratedGFSampler`）。

### 3.4 HZB（Furthest / Closest）

- 基础尺寸：视图矩形向上取 Power-of-Two 后右移 1（半分辨率），至少 1：`SceneTextureReductions.cpp:134-137`。
- Mip 数：`max(floor(log2(max(HZBSize.X, HZBSize.Y))), 1)`：`...:138`。
- 默认格式：`PF_R16F`：`SceneTextureReductions.h:19`；`DeferredShadingRenderer.cpp:462` 传入 `BuildHZBDefaultPixelFormat`。
- 构建：对每个 2×2 采样 `MinDeviceZ` 与 `MaxDeviceZ`：`HZB.usf:201-212`；Furthest 输出 `MinDeviceZ`，Closest 输出 `RoundUpF16(MaxDeviceZ)`：`...:228-236`。  
  `RoundUpF16` 通过 `f16tof32(f32tof16(DeviceZ)+1)` 把最近深度向上取整到 fp16 的下一格，保证最近 HZB 保守：`HZB.usf:58-62`。
- 后续 mip 用 groupshared 逐级 min/max 归约：`HZB.usf:243-312`。
- 5.6 的 `FurthestHZB` 用于 SSR/SSGI 射线步进；`ClosestHZB` 用于接触阴影、GTAO、tile classification 等。SSR 的 `GetHZBParameters(..., EHZBType::FurthestHZB)`：`ScreenSpaceRayTracing.cpp:234`；SSGI 同理：`...:898`。  
- `SSRT` 的 `CompareTolerance` 与 `SampleDepth != FarDepthValue` 是基于 Furthest HZB 的保守命中：`SSRTRayCast.ush:450-457`；`SSRTPrevFrameReduction.usf:260` 的注释明确“against FurthestHZB to avoid self intersections”。

### 3.5 SSR 输出与去噪输入

- `DenoiserInputs->Color`：`PF_FloatRGBA`，`TexCreate_RenderTargetable | ShaderResource | UAV | NoFastClear`，带 `GFastVRamConfig.SSR`：`ScreenSpaceRayTracing.cpp:1026-1042`。
- 可选 `RayHitDistance`：`PF_R16F`：`...:1037-1041`。
- 多射线 SSR 的 alpha 为命中比例，单射线为 0/1；最终进入 `DenoiserInputs` 后，TAA/SSD 分别消费颜色与命中距离。
- `ComputeDenoiserConfusionFactor = ClosestHitDistance / (DistanceCameraToPixel + ClosestHitDistance)`（有效时），无效为 -1：`SSDPublic.ush:14-18,46-50`。SSR shader 用 `ComputeRayHitSqrDistance` 计算命中距离：`SSRTRayCast.ush:716-725`；输出在 `SSRTReflections.usf:407-414`。

### 3.6 SSGI 上一帧降采样与输出

- `SSRTReducedSceneColor`：`PF_FloatR11G11B10`，5 mip，`PF_R8` alpha；`DownSamplingMip=1`，输出 mip1..mip4，基尺寸为半分辨率并向 2 的幂对齐；`ScreenSpaceRayTracing.cpp:745-783`。
- `CastStandaloneDiffuseIndirectRays` 输出：
  - `Color`：`PF_FloatRGBA`（半分辨率，默认）；`AmbientOcclusionMask`：`PF_R16F`：`...:1371-1384`。
- 全分辨率 upsample：`FDiffuseIndirectCompositePS::FUpscaleDiffuseIndirectDim`，当输出尺寸不等于 SceneColor 尺寸时开启：`IndirectLightRendering.cpp:1431-1439`；合成默认 `1/DownscaleFactor` 的 kernel：`...:1388-1392`。
- SSGI 的 AO 输出与 Diffuse 一起经过同一个去噪器，`InputSignal.Textures[1] = AmbientOcclusionMask`：`ScreenSpaceDenoise.cpp:2956-2959`。

### 3.7 随机数与采样布局

- `Hammersley(Index, NumSamples, uint2 Random)`：`E1 = frac(Index/N + (Random.x & 0xffff)/65536)`，`E2 = (reversebits(Index) ^ Random.y) * 2.3283064365386963e-10`：`MonteCarlo.ush:58-63`。
- `Hammersley16`：`E1 = frac(Index/N + Random.x/65536)`，`E2 = ((reversebits(Index)>>16) ^ Random.y) / 65536`：`...:65-70`。
- `RandomPCG`：`Rand3DPCG16` 以 `uint3 v = uint3(p)`，LCG `v = v*1664525 + 1013904223`，两次 Feistel MAD 迭代，返回 `v >> 16`：`RandomPCG.ush:12-44`。如果要在 GLSL 里保持相同点列，必须完整保留无符号溢出语义与 `>> 16`。
- `InterleavedGradientNoise`：`uv += FrameId * (47,17)*0.695`，`frac(52.9829189 * frac(dot(uv, (0.06711056,0.00583715))))`：`RandomInterleavedGradientNoise.ush:11-18`。

---

## 4. 可复用复杂数学工具与算法清单

> 复用级别：  
> **direct-port**：纯数学/纯函数，无 UE 运行时依赖，可直接等价移植。  
> **adapt-interface**：数学核心可复用，但输入输出/调度依赖 RDG、UniformBuffer、TextureCube 等，需适配 Maho RHI/构图。  
> **reference-only**：逻辑正确但耦合过大，或默认路径不适合 Maho；只作算法参考，不建议首版照搬。

### 4.0 通用 GLSL 移植约定（所有条目适用）

1. **矩阵与向量约定**：UE 的 HLSL 常用行向量 `mul(Vec, Matrix)`；GLSL 是列主序 `Matrix * Vec`。搬运矩阵时需转置，并用基向量探针验证（X/Y/Z 轴与一个斜方向）；不要直接复制 `View.ViewToClip` 等元素。`GetTangentBasis` 返回的 3×3、`TransformTangentToWorld` 等同样需要验证乘法方向。
2. **世界轴**：UE 为 Z-up，Maho 为 +Y up（`docs/RENDER_INDIRECT_LIGHTING.md:13`、`docs/ue_distill/RenderSkyIrradiance.md:42`）。SH 基、Tangent basis、Cube 6 面映射、`GetOffSpecularPeakReflectionDir`、`SkyLightingNormal` 全部与轴绑定。移植可在统一入口做一次轴交换/旋转，或把 Maho 方向转换到 Z-up 后再调用纯数学函数；不要在多个 shader 里各自改一个分量（会破坏能量/法线手性）。
3. **单位**：UE 世界单位通常为厘米，Maho 为米。射线最大距离、`-0.95*SceneDepth` 的系数、`WorldBlurringRadius*100`、`SkyDistance` 等都要按单位重标定；不能把厘米常数直接放进米制（例如 UE 的 `WorldBlurringRadius` 乘 100 是厘米相关的像素半径近似）。
4. **深度**：UE 当前为反向 Z；`FarDepthValue=0`。Maho 也按反向 Z 处理，但投影矩阵/UV 原点/Y 方向不同，所有 `ConvertFromDeviceZ`、`GetScreenPositionForProjectionType`、`ClipToPrevClip` 必须换成 Maho 的等价函数。
5. **HLSL→GLSL 名称**：`saturate(x)` → `clamp(x,0,1)`（但 NaN 语义不同，关键路径要显式 `isnan/isinf`）；`rcp` → `1/x`；`frac`→`fract`；`reversebits`→`bitfieldReverse`；`select`→`mix`/三元；`half`→`float`（Vulkan 可用 float16 扩展但不建议在核心数学里混用）；`Texture2D.SampleLevel` → `textureLod`；`TextureCube` → `samplerCube`。
6. **采样器状态**：UE 的 HZB/前一帧/深度通常用 point+clamp；若 Maho 的 sampler 无法独立绑定，应在 descriptor layout 中显式预留，或统一用 `texelFetch` 做整数坐标采样，避免线性过滤破坏 HZB/深度一致性。
7. **Cube 约定**：UE 的 6 面 `GetCubemapVector` 与硬件 `samplerCube` 的面序/UV 手性不一定等价。若用硬件 cube，必须用 6 个轴方向 + 斜方向 probe 逐面校验；若用 6 面 atlas，则必须保留 `GetCubemapVector` 的映射。不要同时混用两套。
8. **NaN/Inf**：GLSL 不保证 `saturate/clamp/min/max` 的 NaN 行为与 D3D 一致；对来自上一帧、cubemap、depth 的数据，先 `isnan/isinf` 再参与数学。UE 的 `SafeSaturate` 是一个范式（`Common.ush:2257-2271`）。

### 4.1 列表

| # | 工具/算法 | UE 相对路径:行号 | 精确公式 / 关键片段 | 边界保护 | GLSL 移植注意 | 复用级别 |
|---:|---|---|---|---|---|---|
| 1 | 9 系数 SH 基 | `Engine/Shaders/Private/SHCommon.ush:232-249`；C++ `SHMath.h:474-489` | 见 2.3.3 的 9 行常数式 | `SHBasisFunction3` 对 `half3` 求平方，未归一化；输入须为单位方向 | GLSL 用 `vec3`；`half`→`float`；`VectorSquared` 注意不要提前归一化/截断 | direct-port |
| 2 | 3-band 漫反射传输 | `SHCommon.ush:291-316`；`SHMath.h:310-342` | `L0=2π/(1+E)`, `L1=2π/(2+E)`, `L2=2πE/(3+4E+E²)`, `L3=2π(E-1)/(8+6E+E²)`；E=1 时 `π, 2π/3, π/4` | E=1 时 L3 为 0；无除零；`SHCommon` 在 Vulkan profile 上把 multiply 转 float 以规避移动精度问题 | GLSL 直接用 float；若用 `half` 扩展需验证精度；E=1 时 L3=0 可折叠 | direct-port |
| 3 | 打包 SH 求值 | `ReflectionEnvironmentShared.ush:84-103` | 7 个 `float4` 点积 + `N.xyzz*N.yzzx` + `N.x²-N.y²` | 末尾 `max(0, ...)` 防负色 | GLSL `dot` 对 `vec4` 可用；布局与 CPU 写端必须逐字一致；`View.SkyLightColor` 另乘 | direct-port |
| 4 | CPU 端 SH 打包 | `ReflectionEnvironment.cpp:623-669` | 见 2.3.1 的映射 | 第 [7] 平均亮度；无 NaN 防护，输入必须 finite | Maho 可用 struct 数组；如未来放 GPU 常量，注意 16B 对齐 | adapt-interface |
| 5 | 实时 SH 积分 | `ReflectionEnvironmentShaders.usf:760-891` | 8×8 均匀球面、`4π/64` 权重、mip 采样、groupshared 归约、打包 | 只支持 64 线程组；`#error` 保护；采样 mip 由 `log2(CubeWidth)-4` 决定 | GLSL 用 `shared` 与 `barrier()`；`reversebits` 不需要；均匀球面采样用 `UniformSampleSphere`；需处理 `log2` 的整数/浮点 | adapt-interface |
| 6 | Cube 面坐标映射 | `ReflectionEnvironmentShaders.usf:99-130` | Face 0..5 的 6 个 `float3` 映射（见 4.2） | `ScaledUVs` 在 [-1,1]；face 索引外部保证 | **不要直接喂给 GLSL `samplerCube`**：UE 的面序/UV 手性与 Vulkan 约定的 handness 可能不同。Maho 若用 `TextureCube` 需做面序/轴重映射；若用 6 面 atlas 则原样保留 | adapt-interface |
| 7 | Cube 面切线与 texel 权重 | `ReflectionEnvironmentShaders.usf:132-185` | `CubeTexelWeight = 4/(sqrt(1+dot(UV,UV))*(1+dot(UV,UV)))` | 先取最大轴；UV 可能大，使用 `sqrt`/`dot` | 若以方向向量积分，立体角权重必须与面映射一致 | direct-port |
| 8 | Cube Mip 生成 8-tap | `ReflectionEnvironmentShaders.usf:256-317` | 中心 1 + 8 个偏移（4 对角×0.7，4 轴向）各 0.375，最后 `/4` | 采样偏移随 mip 尺寸缩放 `2*2/MipSize`；索引按 face | 可在 GLSL 用显式 `textureLod` 点采样，保证 9 次采样；注意 face 边界不要跨 face | adapt-interface |
| 9 | GGX 重要性采样 | `MonteCarlo.ush:347-363` | `Phi=2πE.x`, `CosTheta=sqrt((1-E.y)/(1+(a2-1)E.y))`, `H=(sinθcosφ,sinθsinφ,cosθ)`, `PDF=D*NoH`（代码返回 `D*CosTheta`） | `a2` 是 α²；E.y 应 clamp 或保证 [0,1)；NoH=cosθ；a2=0 时 `(1+(a2-1)E.y)` 为 0 | 用 float；E.y 越界会产生 NaN；GLSL `fract`/`sqrt` 相同；注意 `a2=R⁴` 参数语义 | direct-port |
| 10 | 可见法线 GGX（VNDF） | `MonteCarlo.ush:374-393,421-451` | 见 4.3；含 `k=(s²-a²s²)/(s²+a²V.z²)` 的 bounded VNDF 修正 | `saturate(1-Z²)`；`normalize` 前 `max(0,H.z)`；`a=saturate(min(Alpha.x,Alpha.y))` | 复现 Vh stretch/unstretch 与 `lerp(1, -k*Vh.z, E.y)`；不要与普通 GGX 采样混用参数；需注意 GLSL `normalize` 零向量 | direct-port |
| 11 | Hammersley / 低位反转 | `MonteCarlo.ush:58-70` | 见 3.7；`reversebits` 是核心 | `Random` 是 16 位随机量；`E2` 用 `2.3283064365386963e-10`（1/2^32） | GLSL 用 `bitfieldReverse`；`uint` 位移要显式无符号；不要用 `(1<<16)` 导致 32 位溢出 | direct-port |
| 12 | Tangent basis | `MonteCarlo.ush:11-23` | Duff 2017：`Sign = z>=0?1:-1`, `a=-rcp(Sign+z)`, `b=x*y*a`, `Tx=(1+Sign*a*x², Sign*b, -Sign*x)`, `Ty=(b, Sign+a*y², -y)` | `z` 接近 -1 时 `Sign+z` 接近 0，`rcp` 可能爆炸；Z=-1 精确时退化 | GLSL 用 float；建议在 `abs(z+1)` 极小时换 fallback basis；不要用 `normalize(cross(...))` 随便替代 | direct-port |
| 13 | Cosine 半球（极坐标/同心） | `MonteCarlo.ush:248-282` | `phi=2πE.x`, `cosθ=sqrt(E.y)`, `sinθ=sqrt(1-cos²)`，`PDF=cosθ/π`；concentric 用 `ConcentricDiskSamplingHelper` | `E.y` 在 [0,1]；concentric 用 `Epsilon=2^-64` 防 0/0；`UniformSampleSphere` 的 `1-2E.y` | Maho 若以 +Y 为世界 up，需统一半球方向；GLSL `sqrt` 防负 tiny epsilon | direct-port |
| 14 | IGN / PCG hash | `RandomInterleavedGradientNoise.ush:11-18`；`RandomPCG.ush:12-44` | 见 3.7 | `Rand3DPCG16` 依赖 uint32 溢出；`>>16` | GLSL `uint` 无符号溢出语义明确；`bitfieldExtract` 可替代移位；`Rand3DPCG16` 的 `int3` 转 uint 要保留 | direct-port |
| 15 | Roughness→Mip 两套映射 | `CubemapCommon.ush:19-24`；`ReflectionEnvironmentShared.ush:26-39` | 见 2.2.3 | `ComputeCubemapMipFromRoughness` 没有 clamp；`MakeRoughnessSafe` 在 `ShadingCommon.ush:186-189`；ReflectionCapture 版本自带 0.001 clamp | 选一套；参数单位不同；GLSL `log2` 对 R=0 为 -inf，必须 clamp | direct-port |
| 16 | Specular 预滤波 `FilterCS` | `ReflectionEnvironmentShaders.usf:541-654` | 见 2.2.2 | R<0.01 直接 copy；R>0.99 余弦；`-min(-OutColor,0)`；`E.y*=0.995` | 需计算 `SolidAngleTexel` 与 `Mip`；GLSL 的 `textureLod`；采样点跨面时用 `TextureCube` 或显式 face 选择；`Weight` 为 0 时防除零 | adapt-interface |
| 17 | `IntegrateBRDF`（GPU 参考） | `AmbientCubemapComposite.usf:333-393` | 64 Hammersley；GGX + 余弦；`NoL_Vis_PDF=NoL*Vis*(4VoH/NoH)`；A/B/C | `NoL>0` 才累加；`NoH` 防 0；A/B/C 归一化 /64 | 实际发布 LUT 在 `SystemTextures.cpp`；GPU 版本适合当测试参考，不建议运行时每帧算 | reference-only |
| 18 | Split-sum `EnvBRDF` | `BRDF.ush:565-581` | `F0*A + saturate(50*F0.g)*B` | 2% 物理阈值；`AB` 在 LUT 中 | LUT 采样坐标是 `(NoV,R)`；Maho 若 LUT 坐标系不同必须换序；`F0` 需 clamp | direct-port |
| 19 | `EnvBRDFApproxLazarov` | `BRDF.ush:583-604` | 见 2.4.2 | `exp2(-9.28*NoV)`；`min`；`saturate(50*F0.g)` | GLSL 可用；`half`→float；若能绑 LUT，优先 LUT | direct-port |
| 20 | Energy compensation | `ShadingEnergyConservationTemplate.ush:46-80,126-143`；`ShadingEnergyConservation.ush:54-67` | 见 2.4.2；`W=1+F0*(1-E.x)/E.x` | `E.x` 可能 0；必须加 ε/NaN 检查；`USE_ENERGY_CONSERVATION` 默认在 legacy 材质下可能为 0 | Maho 若首版不做 energy LUT，至少实现 `ComputeEnergyPreservation` 的 `1 - luminance(E)` 以避免 diffuse+specular 过亮；用解析拟合时注意其非互易 | adapt-interface |
| 21 | 屏幕边缘裁剪因子 | `SSRT/SSRTRayCast.ush:46-56` | 见 4.4 | `RayStepScreenInvFactor=0.5*length(step)`；若 step=0 除零；需对 `length`/`abs` 做 epsilon | GLSL 用 `length`/`abs`；与 Y 翻转无关但必须同时处理 NDC 到 UV 的 `0.5,-0.5` | direct-port |
| 22 | SSR 射线初始化 | `SSRTRayCast.ush:69-121` | 见 2.5.2 | `WorldTMaxClamp=1e6`；`ViewRayDirection.z<0` 时 `-0.95*SceneDepth/z`；`SlopeCompareToleranceScale` | 若 Maho 是反向 Z 且右手/左手不同，`z<0` 的前向判断必须重新核对；`rcp` 对 w=0 需防 NaN | adapt-interface |
| 23 | `CastScreenSpaceRay` | `SSRTRayCast.ush:255-627` | 4 采样 batch；`CompareTolerance*Step`；HZB `Level` 递增；hit 条件；4 点线性细化；未命中拉回 | `SampleDepth != FarDepthValue`；uncertain 处理；`Weight`/`denom` 防 0；`Level` 需 clamp 到 HZB mip | HZB 需 `R16F`/min 语义；GLSL 可用 `texelFetch`/`textureLod`；`Level` 是 float，注意 glsl `textureLod` 的 LOD 类型 | adapt-interface |
| 24 | `ComputeHitVignetteFromScreenPos` | `SSRTRayCast.ush:674-681` | `V=saturate(abs(screenPos)*5-4)`, `1-saturate(dot(V,V))` | `SafeSaturate` 防 NaN（D3D saturate 吞 NaN，其他平台需显式） | GLSL 必须自己实现 `safeSaturate`；NaN 不能直接 `clamp` 后继续 | direct-port |
| 25 | `ReprojectHit` | `SSRTRayCast.ush:683-714` | 由 `HitUVz` 反算 screen，`mul(ThisClip, ClipToPrevClip)`，速度纹理覆盖，`min(vignette)` | 上一帧 UV 可能越界；依赖 `PrevScreenPositionScaleBias`；`PrevClip.w` 可能 0 | 速度纹理约定（Maho 是 `PrevUv - UnjitteredUv`，见 `IMotionVectorExport.h:7-13`）与 UE 不同，必须重写 UV 恢复式 | adapt-interface |
| 26 | `SampleScreenColor` NaN/负值清理 | `SSRTRayCast.ush:727-737` | `out.rgb = -min(-rgb,0)` | HLSL `min` 对 NaN 的语义；alpha 强制 1 | GLSL `min` 对 NaN 行为不完全一致，需显式 `isnan`/`isinf`；不要仅依赖 `max(0,x)` | direct-port |
| 27 | SSR 粗糙度门控 | `SSRTReflections.usf:29-49`；`ScreenSpaceRayTracing.cpp:279-289` | `saturate(2 - 2R/MaxR)` 或 `saturate(2 - 4R/MaxR)`；ClearCoat `lerp(R, coatR, coat)` | `Roughness` 为 0（clearcoat 未混）时满权重；`bNoMaterial` 早退 | 与材质 GBuffer 的 roughness 来源绑定；Maho 应把 MaxRoughness 作为服务参数而非硬编码 | direct-port |
| 28 | SSR 多射线 Karis 权重 | `SSRTReflections.usf:320,344`；SSGI `SSRTDiffuseIndirect.usf:491-496,571` | 每个命中 `c *= 1/(1+Lum)`；平均后 `c *= 1/(1-Lum(avg))` | `1-Lum(avg)` 接近 0 时会爆炸；UE 未显式保护 | Maho 应加 `max(1-L,ε)` 并考虑输出上限/与源能量绑定；不要原样移植不稳定逆变换 | reference-only |
| 29 | 上一帧 leak-free 降采样 | `SSRT/SSRTPrevFrameReduction.usf:60-71,139-185,195-208,260-323` | 世界距离权重 `saturate(1 - dist²/radius²)`，天空置 0，vignette，FurthestDepth 最大 | `WorldBlurringRadius` 依赖投影/单位；sky 比较缺单位换算；`dst` 权重为 0 时颜色为 0 而非 fallback | Maho 是米制、+Y up、Y-down UV；重投影矩阵与速度需按 `IMotionVectorExport.h:7-13` 重算 | adapt-interface |
| 30 | 方差裁剪去噪 | `SSDTemporalAccumulation.usf:897-987,1059-1121`；`SSDCommon.ush:31-32,52-53` | `StdDev=sqrt(abs(M2-M1²))`；`min/max=M1±1.25σ`；`historyWeight=count*saturate(1-rejection)` | `SafeRcp`；`SqrtSignal(AbsSignal(...))` 防负；`E.x`/sample count 为 0；`TARGETED_SAMPLE_COUNT` 有上限 | Maho 可只用 3×3 方差 + 历史拒绝的紧凑版，不必移植整个 SSD；注意 color 空间/YCoCg 差异 | adapt-interface |
| 31 | TAA `HistoryClip` 线段裁剪 | `TemporalAA.usf:656-682` | `RayDir=Filtered-History`；`RayDir=select(abs(RayDir)<1/65536, 1/65536, RayDir)`；与 Box 求交取 max3 | 保护了 `RayDir` 的 0；但 `EnterIntersect` 可负 | 可作为“历史裁剪”的数学参考；SSR 默认不保证走此函数，需确认自身时序 pass | reference-only |
| 32 | `ClipAABB` | `MobileSMAAShader.ush:1382-1396` | 以 AABB 中心/半长为量，`ma=max(abs((prev-center)/half))`，`ma>1` 则拉回 `center+v/ma` | `e_clip` 为 0 时 div0；仅用于 SMAA 的 YCoCg | 仅作参考；不要称其为 UE SSR 实现；Maho 若自写时间滤波可改用方差裁剪以更稳定 | reference-only |
| 33 | 能量保持系数 | `DiffuseIndirectComposite.usf:580-597` | `IndirectLighting.Diffuse = (SSGI*DiffuseColor + ...) * AO * (1 - Luminance(E))` | `E` 为镜面方向 albedo；若 `E` 非有限值需拒绝；`BackfaceDiffuse` 另加 | Maho 材质若只做单散射，可先不用 `E`，但 SSR/IBL 与直接光相加时仍要避免过亮；后续接 material GBuffer 时再启用 | adapt-interface |

### 4.2 Cube 6 面映射（`GetCubemapVector`）

```hlsl
if (face == 0)      C = ( 1, -u, -v);
else if (face == 1) C = (-1, -u,  u);
else if (face == 2) C = ( u,  1,  v);
else if (face == 3) C = ( u, -1, -v);
else if (face == 4) C = ( u, -v,  1);
else                C = (-u, -v, -1);   // face 5
```

来源：`ReflectionEnvironmentShaders.usf:99-130`；`GetCubemapTangent` 见 `...:132-164`。  
如果 Maho 使用 6 面 atlas 或自己生成 cube，这个映射是生成端的唯一权威；读取时若用硬件 `samplerCube`，应做一次方向/面序/UV 手性的移植验证（用 6 个轴方向探针和 1 个斜方向探针做数值对比），不要假设 GLSL 的约定与 UE 一致。Maho 的 `ERHITextureDimension::TextureCube` 已存在（`Plugins/Rendering/RHI/Public/RHI/IRHI.h:517-522`），但硬件采样约定仍需单独验证。

### 4.3 可见法线 GGX（VNDF）的关键代码

```hlsl
float3 Vh = normalize(float3(Alpha * V.xy, V.z));
float Phi = 2*PI*E.x;
float k = 1.0;
float a = saturate(min(Alpha.x, Alpha.y));
float s = 1.0 + length(V.xy);
float a2 = a*a, s2 = s*s;
k = (s2 - a2*s2) / (s2 + a2*V.z*V.z);

float Z = lerp(1.0, -k * Vh.z, E.y);
float SinTheta = sqrt(saturate(1 - Z*Z));
float3 H = float3(SinTheta*cos(Phi), SinTheta*sin(Phi), Z) + Vh;
H = normalize(float3(Alpha * H.xy, max(0.0, H.z)));
return float4(H, VisibleGGXPDF_aniso(V, H, Alpha));
```

来源：`MonteCarlo.ush:421-451`；PDF `...:374-393`。  
`VisibleGGXPDF` 的 `PDF = 2*VoH*D/(k*NoV + sqrt(NoV*(NoV-NoV*a2)+a2))`：`MonteCarlo.ush:391-392`。  
边界：
- `Alpha` 需为正；`Vh.z` 可接近 0；`s2 + a2*V.z²` 不能为 0（V.z=0 且 s2=0 不会发生，s≥1）。
- `H.z` 被 `max(0)` 后再归一化，避免反射向量落到半球下。
- GLSL：`normalize` 对 0 向量未定义；`V` 应已归一化；`Alpha` 是 `float2` 时使用 `min` 的标量；`bLimitVDNFToReflection` 的默认值是 true，容易漏。

### 4.4 屏幕边缘裁剪因子

```hlsl
float RayStepScreenInvFactor = 0.5 * length(RayStepScreen);
float2 S = 1 - max(abs(RayStepScreen + RayStartScreen*RayStepScreenInvFactor)
                 - RayStepScreenInvFactor, 0.0) / abs(RayStepScreen);
float RayStepFactor = min(S.x, S.y) / RayStepScreenInvFactor;
```

来源：`SSRTRayCast.ush:46-56`。  
它让从屏幕内某点出发的有限步长刚好落在屏幕边缘；用于 `InitScreenSpaceRay` 和 `InitScreenSpaceRayFromWorldSpace`。`RayStepScreenInvFactor` 若为 0（射线步长为 0）会除零；调用前应保证 `length(RayStepScreen)>ε`，或显式处理 `S`。这个函数是 SSR/SSGI 共用的，移植一次即可。

### 4.5 HZB 构建的关键归约

```hlsl
float MinDeviceZ = min(min3(DeviceZ.x, DeviceZ.y, DeviceZ.z), DeviceZ.w);
float MaxDeviceZ = max(max3(DeviceZ.x, DeviceZ.y, DeviceZ.z), DeviceZ.w);
FurthestHZBOutput_0[OutputPixelPos] = MinDeviceZ;
ClosestHZBOutput_0[OutputPixelPos] = RoundUpF16(MaxDeviceZ);
```

来源：`HZB.usf:201-236`。  
`RoundUpF16` 是 `f16tof32(f32tof16(z)+1)`：`...:58-62`。  
后续用 groupshared 逐级归约：`...:243-312`。HZB 的 mip 尺寸、填充与奇数边界的处理在 `SceneTextureReductions.cpp:134-159` 和 `HZB.usf:197-209`；Maho 的 `KDepthReduceGlsl.glsl:1-28` 已按“反向 Z furthest = minimum”实现，并明确覆盖奇数行列与无 padding 的布局，可以直接作为 HZB 基座复用（但仍需核对 mip 0 是否半分辨率、是否同时提供 Closest）。

---

## 5. 工业避坑与边界条件

### 5.1 Reverse-Z 深度

- UE 用 `HAS_INVERTED_Z_BUFFER` 定义 `NearDepthValue=1`、`FarDepthValue=0`：`Common.ush:133-134`。SSR 命中判定显式排除 `SampleDepth != FarDepthValue`：`SSRTRayCast.ush:453`。Maho 当前是反向 Z（见 `docs/RENDER_SURFACE_RESOLVE.md:9` 的“反向 Z 为零仍要重建”与 `docs/ue_distill/RenderSkyIrradiance.md` 的约定），因此移植时要保留这一命中排除；否则会把天空当成“命中”。
- `CompareTolerance` 的符号依赖反向 Z。若未来切换非反向 Z，hit 条件必须整体翻转，不能只改深度重构函数。
- 深度重构：UE 用 `ConvertFromDeviceZ` 与 `GetScreenPositionForProjectionType`，见 `SSRTRayCast.ush:716-725` 的命中距离计算和 `SSRTDiffuseIndirect.usf:196-213` 的视图/世界转换。GLSL 中要使用 Maho 的投影矩阵/深度约定重写，不能直接套 `View.ScreenToTranslatedWorld`。

### 5.2 HZB Min/Max 语义

- 5.6 的 **Furthest HZB 存 `MinDeviceZ`**（反向 Z 下最小=最远），**Closest HZB 存 `MaxDeviceZ` 并向上取 fp16**：`HZB.usf:211-236`。
- SSR/SSGI 使用 Furthest HZB，是为了**避免自交/假命中**，不是“取最近表面”：`SSRTPrevFrameReduction.usf:260` 的注释直接说明“Ray marching against FurthestHZB to avoid self intersections”。这会让射线步进偏保守：会漏掉比最远表面更近的薄层，但不会把自身表面当反射面。
- `HZB` 的 mip 0 是半分辨率、由 2×2 深度聚合；SSR 从 `StartMipLevel=1` 开始，而不是从 mip0 开始：`SSRTReflections.usf:660`。如果 Maho 的 HZB 从全分辨率开始，`StartMipLevel` 要相应调整，否则会整体偏模糊/偏保守。
- `ClosestHZB` 的 fp16 向上取整是保守性的一部分：`RoundUpF16`。Maho 若用 fp32 HZB，仍需保证“最近深度”用于遮挡测试时不会低估遮挡物。

### 5.3 厚度比较、自交与 `CompareTolerance`

- 5.6 的 SSR/SSGI **没有** 独立的“物体厚度”常量；`CompareTolerance` 是射线步进斜率 × 步长得到的容差，不能误当作固定厚度调参：`SSRTRayCast.ush:114-119,279`。Maho 若需要厚度语义，应该新增一个显式的 `Thickness` 参数并说明它是对 `CompareTolerance` 的补充，而不是冒充 UE 参数。
- 自交的防护来自：Furthest HZB、`-0.95*SceneDepth` 射线端限制、`StepOffset` 抖动、以及每步的保守容差。`InitScreenSpaceRayFromWorldSpace` 的 `bExtendRayToScreenBorder=true` 用于把射线延伸到屏幕边缘，配合 clip 因子；`bRayWasClipped` 会标记截断：`SSRTRayCast.ush:100-119,158`。
- SSGI 漫反射的 `bRayWasClipped` 被硬编码为 true（`SSRTDiffuseIndirect.usf:417`），但当前未将其用于 reject；如果 Maho 要使用不确定性，必须显式接入，不要假设 UE 的 `r.SSGI.RejectUncertainRays=1` 已生效。该 CVar 在 5.6 的 SSGI shader 中只有声明/绑定，未读取：`SSRTDiffuseIndirect.usf:114`；CPU 绑定在 `ScreenSpaceRayTracing.cpp:245`。

### 5.4 屏幕边缘与 Vignette

- SSR 的命中重投影用当前/上一帧屏幕位置的 vignette 最小值：`ComputeHitVignetteFromScreenPos` 只在屏幕边缘 20% 区域开始衰减（`abs(screenPos)*5-4`）：`SSRTRayCast.ush:674-681,692,712`。该函数用 `SafeSaturate` 防 NaN：`Common.ush:2257-2271`。
- `GetStepScreenFactorToClipAtScreenEdge` 会把射线截到屏幕边缘，且 `bExtendRayToScreenBorder` 为 true 时标记 clipped：`SSRTRayCast.ush:46-56,100-109`。Maho 若照搬，需确认屏幕坐标的 Y 方向（Maho 是 Vulkan Y-down；UE 的 `SvPosition` 也是 Y-down，但 NDC 到 UV 的符号不同）。
- SSGI 没有 hit vignette；其 `HitUVz` 在屏幕边缘被 clip，但不会因边缘而衰减颜色。这是 5.6 的现状，不应在报告中声称有“SSGI 屏幕边缘衰减”。

### 5.5 天空/远平面

- SSR：`SampleDepth != FarDepthValue` 是硬性过滤：`SSRTRayCast.ush:453`。同时，`SSRTReflections` 对无材质/unlit 像素直接早退：`SSRTReflections.usf:169-179`。
- SSGI 上一帧源：`bIsSky` 时把 `PrevColor` 清 0：`SSRTPrevFrameReduction.usf:147,195-199`。这样天空辐亮度不会通过屏幕空间间接进入下一帧，而是由 SkyLight 漫反射单独贡献。
- 射线起点必须在场景深度上，而不是相机；`InitScreenSpaceRayFromWorldSpace` 用 `RayOriginTranslatedWorld` 与 `SceneDepth`：`SSRTRayCast.ush:69-98`。SSGI 用 `DeviceZ` 重构起点：`SSRTDiffuseIndirect.usf:383-393`。任何“从相机原点打屏幕射线”的简化都会破坏屏幕空间几何。

### 5.6 能量守恒与不双计

1. **SSR 与 Specular IBL**：用 alpha 分账，`SSR.rgb + (1 - SSR.a) * IBL`；见 2.5.4。不要额外用 SSR 命中率乘 IBL，也不要把 SSR 结果作为新的 `IndirectSpecular` 再采一次 SkyLight。  
2. **SSGI 与 SkyLight 漫反射**：SSGI miss=0；SkyLight 漫反射在独立 `SkyLightDiffuse` 通路；`DiffuseIndirectComposite` 只加 SSGI 部分。见 2.6.5。  
3. **直接光/间接光**：Maho 应在“材质前”保留线性量，不要在间接光阶段乘曝光、显示变换或额外的 Lambert `1/π`。UE 的 `GetSkySHDiffuse` 返回 E/π；若 Maho 的 `IIndirectLighting` 返回的是 E（照度），与 UE 的打包语义差 π，接入时必须显式对齐，不能混用。
4. **能量补偿**：`ComputeEnergyPreservation` 的 `1 - luminance(E)` 用于高处镜面能量后的漫反射衰减，避免漫反射+镜面相加超过 1。5.6 的 `USE_ENERGY_CONSERVATION` 在 legacy 材质下可关闭；Substrate 默认开启。`ShadingEnergyConservation.ush:5-20`。Maho 若材质首版只做单散射 GGX，可先按 5.6 的 legacy 路径不启用，但一旦改多散射/解析拟合，必须同时启用并验证。
5. **F0 的 2% 下限**：`F_Schlick` 用 `saturate(50*F0.g)` 作为 F90；`EnvBRDF` 同理。这是 UE 的“物理不可能低于 2%，当作遮蔽”约定，不是可随意调的美术参数：`ShadingCommon.ush:160-169`、`BRDF.ush:376-383,565-581`。

### 5.7 NaN / Inf 防御

- `SafeSaturate`：`Common.ush:2257-2271`。D3D 的 `saturate` 通过 `max(0,x)` 先把 NaN 变 0；其他平台/GLSL 不保证。Maho 必须显式 `isnan`/`isinf` 后再 clamp。  
- `SampleScreenColor` 的 `-min(-rgb,0)`：`SSRTRayCast.ush:727-737`；`FilterCS` 的 `-min(-OutColor,0)`：`ReflectionEnvironmentShaders.usf:547-548,650-651`。GLSL 的 `min` 对 NaN 的传播规则与 HLSL 不完全一致，建议显式 `isnan(x) ? 0 : max(0,x)`。  
- `EnvBRDF` 的 `AB` 是 LUT 采样，若 LUT 未初始化或 UV 越界可能读出 NaN；`PreIntegratedGF` 的采样用 clamp 采样器，绑定处已用 `SF_Bilinear, AM_Clamp`（`IndirectLightRendering.cpp:648-649`）。Maho 的 LUT 采样必须 clamp，且初始化阶段写满。  
- 能量补偿的 `1/E.x`、SSR 的 `DepthDiff0/(DepthDiff0-DepthDiff1)`、`1/(1-Luminance)`、`rcp(length)`：都要显式 epsilon 与 finite 检查。UE 的许多 `rcp` 依赖输入本身由几何/PDF 保证非零；Maho 不应假设这一点。  
- 捕获/卷积中的负值/NaN：`-min(-OutColor,0)`；如果未来用 fp16 存储，额外注意 `max` 在负零上的行为（UE 也处理了 `ClampToFP16`，`ReflectionEnvironmentShaders.usf:217-219`）。

### 5.8 Roughness / Metallic 缺失与未来 MaterialGBuffer

UE 5.6 的 GBuffer 解码：

```hlsl
GBuffer.Metallic  = InGBufferB.r;
GBuffer.Specular  = InGBufferB.g;
GBuffer.Roughness = InGBufferB.b;
GBuffer.SpecularColor = ComputeF0(GBuffer.Specular, GBuffer.BaseColor, GBuffer.Metallic);
GBuffer.DiffuseColor = GBuffer.BaseColor - GBuffer.BaseColor * GBuffer.Metallic;
```

来源：`DeferredShadingCommon.ush:1040-1100`；`ComputeF0` = `lerp(0.08*Specular, BaseColor, Metallic)`：`ShadingCommon.ush:137-140,171-174`。  
UE 没有为“缺失 roughness”设计一个独立默认：它假设 GBuffer 总是写了 `Roughness`。未写或 unlit 时依赖 `ShadingModelID` 的早退（`SSRTReflections.usf:169-179`）。因此：

- **不要**在 Maho 把“Roughness 缺失”静默当作 0（会变成完美镜面）；应使用一个明确的材质有效性位。
- 建议的显式回退（Maho 设计，不是 UE 原值）：若整个材质记录无效 → 不计算镜面 IBL/SSR/SSGI 的材质相关项；若材质有效但 roughness 未绑定 → `Roughness=1.0`（直接关闭 SSR/高光 IBL），`Metallic=0`，`Specular=0.5`（F0=0.04）。这样“缺失”是保守且可观测的，不会凭空产生镜面。
- 未来 `MaterialGBuffer` 应把 `Roughness`、`Metallic`、`Specular`、`BaseColor`、`Normal`、`AO`、`Emissive` 作为版本化记录，并带每通道 validity/源标志。Maho 当前 `FMaterial` 只有 `BaseColor` 与纹理角色（Roughness/Metallic/ORM 等），尚无求值后的 roughness/metallic：`Plugins/Rendering/GpuScene/Public/GpuScene/IGpuScene.h:46-57`；当前表面解析明确“不求值材质、BRDF 或最终光色”：`docs/RENDER_SURFACE_RESOLVE.md:11`。因此 Wave 2A 应先补“材质求值 → GBuffer”的发布契约，再让 IBL/SSR/SSGI 只读 GBuffer，不能从 `FMaterial.Textures` 直接猜值。
- ClearCoat 的 SSR 处理：`GetRoughness` 用 `lerp(R, CustomData.y, CustomData.x)`：`SSRTReflections.usf:29-43`。Maho 若首版只有 DefaultLit，可先不实现 ClearCoat，但要在接口上保留 `Roughness` 单值，后续再扩展。

### 5.9 时序稳定性与“默认路径”陷阱

- SSR 默认（TAA/TSR 开启）不再单独跑 `r.SSR.Temporal` 的 TAA；只有非 temporal AA 才需要 `IsSSRTemporalPassRequired` 返回 true：`ScreenSpaceRayTracing.cpp:178-187`，`IndirectLightRendering.cpp:2066`。因此“SSR 是否有时序”取决于 AA 方法，不是只看 SSR 开关。Maho 如果没有 TAA/TSR，必须自己决定是否加 SSR 去噪；不能以为 SSR 自带时域滤波。
- `r.SSR.ExperimentalDenoiser` 默认 0。UE 的工业默认仍然是“多射线 + TAA”，不是“1 射线 + SSD 去噪”。`ScreenSpaceDenoise` 的完整框架很大，首版不建议照搬。
- SSGI 默认走半分辨率 + 去噪：`r.DiffuseIndirect.HalfRes=1`，去噪输入为 128 目标样本；不要把全分辨率 + 每像素 32 射线当作默认性能预算：`IndirectLightRendering.cpp:57-60,802-872`；`SSDCommon.ush:52-53`。  
- 时间累积的历史权重要有上限/目标样本数，否则会无限累积；`SSDTemporalAccumulation.usf:1059-1121`。Maho 应显式定义 `TargetedSampleCount` 与 `MaxHistory`，并在相机 cut/重置时清空历史；Maho 已有 `ResetHistory`/`HistoryValid` 语义（`IGpuScene.h:79-87,126`），可复用。

### 5.10 性能与 pass 预算

- 实时 SkyLight 捕获在 128×128×6、默认设置下的注释成本（不是跨机器保证）：首帧整份约 `0.60ms` 天空/云 + `0.05ms` mip + `0.80ms` specular + `0.015ms` SH；时间切片可摊薄：`ReflectionEnvironmentRealTimeCapture.cpp:1258-1274`。  
- SSR 质量：`r.SSR.Quality=3` 为 8 步 × 4 射线（每射线 4 采样 batch），实际每 tracing pixel 32 个深度采样；Epic 为 12×12=144 个采样。`SSRTReflections.usf:198-218`。  
- SSGI 质量 4 为 32 rays/tracing pixel，但默认 tracing 分辨率为半分辨率（`r.DiffuseIndirect.HalfRes=1`）；去噪器目标 128 样本。`SSRTDiffuseIndirect.usf:35-37`；`IndirectLightRendering.cpp:57-60`。  
- Tile 化 SSR 默认关闭；开启后有 mark + build list 两个 compute pass，并以 indirect draw 只画需要 SSR 的 8×8 tile：`ScreenSpaceReflectionTiles.cpp:7-10,133-220`。若 Maho 首版不需要，可完全裁剪；不要为了“对齐 UE”默认开启。
- HZB 的 R16F 半分辨率金字塔比全分辨率 FP32 省带宽；UE 注释说明 Furthest/Closest 分开存储，避免同时生成时缓存翻倍：`SceneTextureReductions.cpp:150-159`。Maho 当前 `KDepthReduceGlsl.glsl` 也是无 padding 的紧凑金字塔；若同时需要 Closest，建议也分开或按需求只生成 Furthest，不要默认双份。

---

## 6. 对 Maho Wave 2A 的落地裁剪建议

> 本节以 Maho 当前代码/文档为基线；路径引用为仓库相对路径。目标是保留 UE 5.6 的工业内核（能量分账、Hi-Z、粗糙度/时序、上一帧隔离），同时裁掉 UObject/RDG/Substrate/Lumen/移动端兼容/TAA 巨系统等重度耦合。所有新能力必须可开关，关闭时零额外 pass、零额外资源、既有输出逐字节不变。

### 6.1 当前基线（必须尊重的既有契约）

- 世界是 **+Y up**，渲染管线的既有约定见 `docs/RENDER_INDIRECT_LIGHTING.md:13`、`docs/ue_distill/RenderSkyIrradiance.md:42` 与 `docs/RENDER_SURFACE_RESOLVE.md:9-23`。UE 的 SH 基、`GetTangentBasis`、Cube 面映射都默认 **Z-up**；直接移植会把方向搞反。  
- 表面解析只发布位置/法线/UV/源属性与纹理角色访问，**不求值材质**：`docs/RENDER_SURFACE_RESOLVE.md:11`；`ISurfaceResolve.h:9-25`。  
- 现有 `IIndirectLighting` 只有“两片常值半球”的解析漫反射积分，没有实时天空捕获、没有局部间接反弹、没有多跳：`docs/RENDER_INDIRECT_LIGHTING.md:13-16`；其两半球精确公式见 `docs/ue_distill/RenderSkyIrradiance.md:17-23`。  
- HZB 已有“Furthest = 反向 Z 下最小深度”的实现，且处理奇数行列/无 padding：`Plugins/Rendering/GpuScene/Private/Shaders/KDepthReduceGlsl.glsl:1-28`。  
- 已有速度纹理与“`PrevUv - UnjitteredUv`”约定，且相机 cut 时输出零：`Plugins/Rendering/GpuScene/Public/GpuScene/IMotionVectorExport.h:7-13,33-40`。  
- RHI 支持 `TextureCube`（6 layers）：`Plugins/Rendering/RHI/Public/RHI/IRHI.h:513-522`。  
- 已有“特性关闭时 `Plan` 返回空、无 pass”的服务契约范式：`Plugins/Rendering/GpuScene/Public/GpuScene/IScreenSpaceOcclusion.h:53-75`。

### 6.2 分层建议：不要把 IBL/SSR/SSGI 塞进现有 IndirectLighting

建议新增四个相互独立、可分别启用的服务/接口（均位于 `Plugins/Rendering/GpuScene/Public/GpuScene/`）：

1. **材质 GBuffer 生产者**（名称可讨论；关键是发布契约）：  
   读取 surface 的材质槽/纹理角色，求值出 `BaseColor/Normal/Roughness/Metallic/Specular/AO/Emissive` 以及 validity 位，版本化发布。  
   - 它必须独立于 IBL/SSR/SSGI；后三者只读 GBuffer，不读 `FMaterial`。  
   - 无材质/未实现材质时，用 validity 位明确表示；不要用默认值冒充有效材质。  
   - 若本轮暂不做材质求值，则 IBL 只做“材质前环境积分”；SSR/SSGI 的镜面/漫反射材质项保持 disabled，不以假 roughness 出图。
2. **环境 IBL 服务**：  
   - 输入：Sky/环境描述；输出：9 系数 SH、预滤波 Specular Cube、平均亮度、可选 BRDF LUT。  
   - 对当前“两片常值半球”环境，**不要每帧做实时 Cube 捕获**：直接解析 SH（`docs/ue_distill/RenderSkyIrradiance.md:17-23`），并为 Specular 生成/更新一次 Cube（天空变化才更新）。这比照搬 UE 12 状态捕获更符合 R0/R1。  
   - 若以后接入真实天空/云，再启用 6 面捕获与时间切片；保留双缓冲 ready/work 语义。  
   - LUT：启动时 CPU 生成 128×32 的 A/B 表（`SystemTextures.cpp:603-737` 的算法），或首版用 `EnvBRDFApprox`（`BRDF.ush:583-604`）以省一张纹理；在材质 GBuffer 成熟后切换 LUT。  
   - 采样：`GetSkySHDiffuse` 的 7 向量 + 平均亮度布局、`EnvBRDF` 的 LUT 语义、`GetOffSpecularPeakReflectionDir`、`GetSpecularOcclusion`。
3. **SSR 服务**：  
   - 输入：GBuffer（Roughness/Normal/Depth）、当前/上一帧 SceneColor、Furthest HZB、速度/相机矩阵。  
   - 输出：`SSRColor` + `Coverage`（alpha）；可选 `HitDistance` 供去噪。  
   - 首版：**不加 SSR 独立时序**；先用高质量单帧（1 或 4 射线）+ 法线/粗糙度相关的采样；若必须有时间稳定性，再接入独立的轻量时域（见 6.4）。  
   - 核心：复用 `CastScreenSpaceRay` 的 HZB 步进、`CompareTolerance`、`GetRoughnessFade`、`ComputeHitVignetteFromScreenPos`、`ComputeRayHitSqrDistance`；输出用 alpha 分账。  
   - 不移植：stencil prepass、tile classification/indirect draw、compute/PS 双路径、Substrate、ClearCoat/anisotropy、Mobile、water、Lumen 回退。
4. **SSGI 服务**：  
   - 输入：GBuffer、上一帧 **direct-only radiance**（见 6.4）、Furthest HZB、速度/相机矩阵、半分辨率 tracing 配置。  
   - 输出：`DiffuseIndirect` + `AO`（与 SkyLight 漫反射分开）。  
   - 首版：半分辨率 + 4/8 射线（quality 1/2），CosineSampleHemisphereConcentric + Hammersley16 + IGN；Hit 采上一帧 direct-only；Miss=0。  
   - 去噪：可以先做 3×3 方差裁剪 + 历史拒绝的紧凑时域（见 6.4），不要直接移植整个 SSD。

### 6.3 数据契约与默认回退

| 字段 | 缺失时的规则 | 依据/理由 |
|---|---|---|
| `MaterialValid` | false → 跳过 Specular IBL/SSR/SSGI 的材质项；不把默认值当真实材质 | UE 用 `ShadingModelID` 早退；Maho 需要更明确的 validity 位 |
| `Roughness` | 材质有效但未绑定 → 1.0（关闭 SSR/高光 IBL） | 0 会变镜面，违背“缺失不虚构” |
| `Metallic` | 未绑定 → 0.0 | UE ComputeF0 的 dielectric 分支 |
| `Specular` | 未绑定 → 0.5（F0=0.04） | `ComputeF0 = lerp(0.08*Specular, BaseColor, Metallic)`，`ShadingCommon.ush:137-140,171-174` |
| `Normal` | 无有效法线 → 不参与 IBL/SSR/SSGI，沿用 Maho 的表面 flags | `docs/RENDER_SURFACE_RESOLVE.md:21` 强调无可用法线时失效位如实传给下游 |
| `F0` | `0.08*Specular` 或 `lerp(dielectric, BaseColor, Metallic)`，再按需要 clamp | UE `ShadingCommon.ush:171-174` |
| `MaxRoughness` | 由服务参数给出，不写死；默认建议 0.6–0.8，避免和 `GetRoughnessFade` 冲突 | UE 用 postprocess 的 `ScreenSpaceReflectionMaxRoughness`，不是常量 |
| `Sky` | 存在位 + 上下半球颜色/强度；缺失时不做 SkyLight 项，不代表黑色有效天空 | Maho 已有 `bHasSkyLight` 语义：`docs/RENDER_INDIRECT_LIGHTING.md:7-9` |

### 6.4 时序方案（先简单，后工业）

**SSR：**
- 若本轮没有 TAA/TSR，建议先让 SSR 单帧可接受：High 质量 4 rays、8 steps；镜面/粗糙度 fade；不再额外建时序。
- 若需要时间稳定，建议做 **独立的 SSR temporal**，而不是把 SSR 结果塞进现有后处理历史：
  1. 用 Maho 速度纹理重投影（`HistoryUv = Uv + VelocityUv`，见 `IMotionVectorExport.h:7-13`；注意 Maho 速度是 `PrevUv - UnjitteredUv`，与 UE 的写法不同）；
  2. 3×3 邻域方差边界（1.25σ，参考 `SSDTemporalAccumulation.usf:897-909`）；
  3. 目标样本数上限（可先取 64/128，而不是 UE Reflections 的 1024；以实际收敛结果为准，但必须有上限）；
  4. 相机 cut / 历史无效时清零；历史权重 `count * saturate(1 - rejection)`，并保底当前帧权重；
  5. 历史拒绝可先用“颜色/命中距离差异”或“miss count 差异”，不要一开始就接完整的 LCoCg/SSD 信号框架。
- 如果未来接入 TAA/TSR，需重新评估：UE 默认让主 TAA 承担 SSR 时序，不重复跑 SSR TAA。

**SSGI：**
- 用上一帧 **direct-only radiance** 作为源，而不是上一帧已合成 GI 的 SceneColor。  
  这是 Maho 相对 UE 的一点强化：UE 5.6 的 `ScreenSpaceRayTracingInput` 保存的是 `SceneTextures.Color.Resolve`（`DeferredShadingRenderer.cpp:3549-3553`），其中包含上一帧 GI/SSR；在无额外策略时可能形成多帧反馈。Maho 若把上一帧缓存定义为“直接光 + 必要直接反射，但不含 SSGI/SSR”的 `DirectRadiance`，就可以从源头切断多帧回环能量。若为了兼容 Unity 式渲染需要采样最终色，则至少要做源能量 clamp（见下）。
- 源降采样：可参考 UE 的 5 mip R11G11B10 + R8 alpha，以及 leak-free 深度一致性；但必须使用 `IMotionVectorExport.h` 的 UV 约定，并去掉 UE 的 `WorldBlurringRadius * 100` 厘米常数，改成 Maho 米制/像素半径。
- miss=0，天空由 SkyLight 漫反射单独提供；不要在 SSGI shader 里做 sky fallback。
- 时域去噪：首版用 3×3 方差/历史拒绝，历史样本上限 128（参考 SSGI target）。如果后续要更高质量，再引入 5×5 空间核、sample count 目标；不要一开始上完整 SSD 框架。
- **能量 clamp**：建议使用“源能量约束 + Karis 权重”的组合，而不是一个拍脑袋的常数：
  - 每个命中样本用 `1/(1+L)` 降权（UE 同款，`SSRTDiffuseIndirect.usf:491-500`），聚合后逆变换时分母用 `max(1 - L, ε)`；
  - 一帧的 SSGI 颜色与 `DirectRadiance` 的局部上限绑定（例如用同像素/同邻域的上一帧直接光亮度做上限），或至少 clamp 到有限值，防止多帧迭代放大；
  - 若输出用于下一帧源（UE 式），必须加 `DirectRadiance` 隔离；若 Maho 使用 direct-only 源，则仍应保留最终 clamp 作为故障保险，但不以 clamp 代替机制。

### 6.5 Pass 计划（建议）

关闭时：`Desc.AnyEnabled()==false`，`Plan()` 返回 `{}`，不分配额外 `FRDGBufferHandle`/`FRDGTextureHandle`，不记录 pass；既有 `IIndirectLighting`/表面/直接光字节级结果不变。参考 `IScreenSpaceOcclusion.h:53-75` 的写法。

启用时（每视图）：

```text
1. Depth/HZB（复用既有；只需 Furthest；如未来需要 Closest 再增加）
2. Material GBuffer（if enabled）
3. IBL capture/更新（if env dirty；非每帧自动重算）
   - 6-face capture（可选）→ mip → specular prefilter
   - SH 9（解析或 64 方向 GPU）
   - BRDF LUT（启动/热重载）
4. Direct lighting（既有）
5. SSGI:
   - reduce prev direct-only radiance (5 mip)
   - trace (half-res, 4/8 rays)
   - denoise (variance/history)
   - composite diffuse indirect
6. SSR:
   - trace (1/4 rays) using Furthest HZB and prev/current color policy
   - optional SSR temporal (if enabled)
   - composite: SSR + (1 - coverage) * Specular IBL
7. Export diagnostics: pass name, enabled flags, histories valid, sample counts, energy invariants
```

建议的默认预算：
- Cube: 128 或 256 面；128 时 8 mips；仅天空变化时重建。
- SH：如果环境只是两片半球，解析 9 系数；如果是 cubemap，64 方向 GPU（`ReflectionEnvironmentShaders.usf:760-891`）。
- LUT：128×32；首版 can use `EnvBRDF` 或近似。
- SSR：8 steps × 4 rays（UE High）；MaxRoughness 作为参数，`GetRoughnessFade`。
- SSGI：半分辨率 × 4-8 rays × 8 steps；denoise target 128；无天空 fallback。
- 采样：`Hammersley16`、`Rand3DPCG16`、`InterleavedGradientNoise`；每帧 seed 与 Maho 的 frame counter 绑定。

### 6.6 对 UE 的裁剪清单

**保留（内核）**
- 9 系数 SH 基/打包/卷积常数/平均亮度；`GetSkySHDiffuse`。
- Cube 6 面映射/切线/texel 权重、Roughness→Mip 映射、GGX 预滤波的数值方法。
- `EnvBRDF`/`EnvBRDFApprox`/`ComputeF0`/F0 2% 阈值；可选能量补偿。
- HZB Furthest min 语义、`CastScreenSpaceRay` 的步进/容差/命中、`CompareTolerance`、`FarDepthValue` 过滤。
- `GetRoughnessFade`、`ComputeHitVignetteFromScreenPos`、SSR alpha 分账、SSGI miss=0、上一帧 leak-free/sky 剔除。
- Hammersley/PCG/IGN/TangentBasis；如有 VNDF 需求，使用 `ImportanceSampleVisibleGGX`。

**适配（接口层）**
- `FRDGBuilder`/RDG 资源生命周期 → Maho `IRDGBuilder` + `FRDG*Handle`。
- UE `View` uniform → Maho `FView`/camera 矩阵；反向 Z、Y-up、Y-down UV、米制。
- UE `TextureCube`/`R11G11B10` → Maho 现有 `TextureCube` + `ERHIFormat`；需验证面序/UV。
- UE `ScreenSpaceDenoise` → Maho 的紧凑时序或已有去噪设施；不要一开始接整个 SSD。

**不移植（首版）**
- UObject/SkyLightComponent/ReflectionCapture 数组、RDG 外部纹理/资源提取、Substrate、Lumen、Nanite、TAA/TSR 巨系统、移动端/ES3_1、Water、Planar、PathTracing、VolumetricCloud、清晰的 360 AP LUT、Sky material 捕获、12 状态时间切片（除非打开真实天空捕获）、SSR tile indirect draw、stencil prepass、Compute/PS 双路径、`ScreenSpaceDenoise` 全框架、Material ClearCoat/anisotropy/Hair/Subsurface、Reflection capture box/sphere 投影（首版只做 SkyLight IBL，暂不做本地捕获）。

> 注意：HZB 和速度纹理是 Maho 已有能力，属于“复用底座”，不应在新服务里再造一份；否则会产生两套语义不一致的 Furthest/Closest 与速度约定，违反 R0/R2。

### 6.7 验收与零回归建议

1. **关闭路径**：新增 `FEnvironmentIblDesc`、`FSsrDesc`、`FSsgiDesc` 均 `Enabled=false`；`Plan()` 为空；既有 `IIndirectLighting`/直接光/表面输出逐字节相同；CTest 增加“关闭不改输出”用例。
2. **解析 SH**：在上下半球常值场景，将 Maho 解析公式 `E = π[U(1+N·A)/2 + D(1-N·A)/2]` 与 9 系数 SH 采样结果逐像素对比（误差阈值按 `docs/ue_distill/RenderSkyIrradiance.md:23` 的经验设置）；测试轴/近极点/负零/NaN。
3. **BRDF**：对 MaxRoughness、R=0、R=1、NoV=0、F0=0、F0=1 做 LUT 边界测试；验证 `EnvBRDF` 与 `EnvBRDFApprox` 的差异范围；确认不产生 NaN/Inf。
4. **SSR 能量**：构造“SSR coverage=1/0/0.5”的合成输入，断言 `SSR + (1-a)*IBL` 无重复计能；验证 `Roughness=MaxR` 时 SSR=0、IBL 满权重；验证 `SampleDepth=FarDepth` 不命中；验证屏幕边缘/近裁剪/反Z。
5. **SSGI**：miss=0；天空像素不进入上一帧源；SSGI 与 SkyLightDiffuse 同时开启时无重复 sky 贡献；direct-only 源隔离后连续帧能量不增长；半分辨率到全分辨率合成无边缘泄漏。
6. **默认 48-cube + 全量 CTest + 三套 Runtime 构建**：按仓库既有验收靶场执行；不要用一次性截图替代。  
7. **所有路径无绝对路径、无本机目录/代号**；新 shader 采用 `Shaders/<VarName>.glsl`，由构建期生成头，不入库 `.glsl.h`（R22）；核心/运行时零改动（R1），单测（R15）、`/W4` 0 警告（R5/R6）按仓库红线执行。

---

## 附录 A：关键行号速查

- SkyLight 实时捕获总入口：`ReflectionEnvironmentRealTimeCapture.cpp:340-375`；12 状态：`...:1220-1440`。
- 实时 SH：`ReflectionEnvironmentShaders.usf:760-891`；CPU 打包：`ReflectionEnvironment.cpp:623-669`；采样：`ReflectionEnvironmentShared.ush:84-103`。
- Specular 预滤波：`ReflectionEnvironmentShaders.usf:541-654`；Mip 生成：`...:256-317`。
- Cube 面：`ReflectionEnvironmentShaders.usf:99-185`。
- BRDF LUT：`SystemTextures.cpp:603-737`；`EnvBRDF`：`BRDF.ush:565-604`；`IntegrateBRDF` 参考：`AmbientCubemapComposite.usf:333-393`。
- HZB：`HZB.usf:201-236`；`HZB.cpp:13-51`。
- SSR：`SSRTReflections.usf:105-415`；`SSRTRayCast.ush:255-627`；`ScreenSpaceRayTracing.cpp:983-1342`。
- SSR 合成：`ReflectionEnvironmentPixelShader.usf:182-281`；`ReflectionEnvironmentComposite.ush:152-187`。
- SSGI：`SSRTDiffuseIndirect.usf:234-586`；上一帧：`SSRTPrevFrameReduction.usf:139-208`；合成：`DiffuseIndirectComposite.usf:580-614`。
- 去噪：`ScreenSpaceDenoise.cpp:2683-2728,2942-2985`；方差裁剪：`SSDTemporalAccumulation.usf:897-987`。
- 延迟帧顺序：`DeferredShadingRenderer.cpp:2961-3037`。
