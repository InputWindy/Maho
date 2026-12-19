# UE 5.6 GPU-Driven 可见性缓冲 → 材质 GBuffer → PBR 直接/间接着色蒸馏

> 只读语料：UE 5.6 的 `Engine/Shaders/Private` 与 `Engine/Source/Runtime/Renderer/Private`。行号对应本次快照；所有路径均为仓库相对路径 `Engine/...`。本文只记录实际读到的文件、公式、常量与行号；未读到的内容明确标为“未展开”。
>
> 与 [Nanite 延迟材质分类与着色调度](RenderSurfaceResolveBatch_UE56_DISTILL.md) 互补：那一篇记录 **谁在什么时候着色、如何按材质分箱**；本篇记录 **着色线程如何把材质写成 GBuffer、PBR 数学如何算、直接/间接光如何合成**。

## 0. 命名核对与语料边界

- **`Engine/Shaders/Private/Nanite/NaniteExportGBuffer.usf` 不写 GBuffer。** 它写的是 `SV_Depth`、可选的 `ShadingMask` 与速度（`Engine/Shaders/Private/Nanite/NaniteExportGBuffer.usf:69-150`），其中逐像素 `ShadingBin` 与 flags 打包在 `:108-119`。真正把材质结果写成 GBuffer MRT 的是材质基 pass：compute 路径经 `MainCS` → `ShadePixel` → `FPixelShaderInOut_MainPS` → `ExportPixel`（`Engine/Shaders/Private/ComputeShaderOutputCommon.ush:44-97,113-176,234-328`），基 pass 内部的 `EncodeGBuffer` 见 `Engine/Shaders/Private/BasePassPixelShader.usf:2569-2583`。
- **`Engine/Shaders/Private/Nanite/NaniteShadeCommon.ush` 在本快照只有两件事**：平台相关的 compute group 尺寸 `32/64`（`Engine/Shaders/Private/Nanite/NaniteShadeCommon.ush:12-16`）和 `PackQuadMask`（`:18-29`）。没有材质解算或光照函数；材质像素参数重建在 `Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush`。
- **没有 `DeriveNormalZ` 符号。** 在本次 Shader 语料中未检索到该函数；切线空间法线的 Z 重建内联在 `UnpackNormalMap` 里：`sqrt(saturate(1 - dot(NormalXY, NormalXY)))`（`Engine/Shaders/Private/Common.ush:1759-1772`）。虚拟纹理另有一套带 Z 符号的变体（`Engine/Shaders/Private/VirtualTextureCommon.ush:943-948`）。
- **没有 `ComputeDiffuseColor` 符号。** 标准的“Metallic 衰减漫反射”是内联的 `BaseColor - BaseColor * Metallic`（`Engine/Shaders/Private/DeferredShadingCommon.ush:786,1100`；`Engine/Shaders/Private/BasePassPixelShader.usf:1343`），并提供了 `ComputeDiffuseAlbedo`（`Engine/Shaders/Private/ShadingCommon.ush:181-184`）。`ComputeF0` 存在（`Engine/Shaders/Private/ShadingCommon.ush:171-174`）。
- **`AOMultiBounce` 不在 `Engine/Shaders/Private/ShadingCommon.ush`。** 它在 `Engine/Shaders/Private/DeferredShadingCommon.ush:1287-1294`。
- **`Engine/Shaders/Private/ShadingEnergyConservation.ush` 存在。** 但它默认走 **LUT 贴图**分支；纯解析近似是 `#elif USE_ENERGY_CONSERVATION == 2` 的实验分支（`Engine/Shaders/Private/ShadingEnergyConservation.ush:46-49,54-67`）。详见 §4.5。
- **本快照含工程修改。** `Engine/Shaders/Private/ShadingCommon.ush` 中 `SHADINGMODELID_CLOTH (8)` 被注释，8 复用为 `STYLIZE_FOLIAGE`，并追加 13/14 两个 Stylize 模型（`Engine/Shaders/Private/ShadingCommon.ush:28-43`）；`Engine/Shaders/Private/ShadingModels.ush:988-1028` 与 `Engine/Shaders/Private/ShadingModelsMaterial.ush:208-246` 有对应分支。引用这些行时按快照原文记录，不代表原版 UE 5.6 的模型编号表。本文重点的 `DEFAULT_LIT(1)`、`CLEAR_COAT(4)`、`TWOSIDED_FOLIAGE(6)` 不受影响。
- **渲染线程 CPU 侧**（`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteShading.cpp`）的完整调度见同目录的调度蒸馏文档；本文只在数据流里引用实际读到的片段。

## 1. 工业实践总览与源码索引

| 主题 | 关键文件与行号 | 作用 |
| --- | --- | --- |
| 可见性 → 着色分类 | `Engine/Shaders/Private/Nanite/NaniteShadeBinning.usf:33-39,137-163,225-305,754-760` | Count/Reserve/Scatter 三 pass；tile 8×8 或 32×32；per-bin 元素表 |
| 材质 compute 解算 | `Engine/Shaders/Private/ComputeShaderOutputCommon.ush:27-30,44-97,113-176,180-227,234-328` | root constant 定位 bin；VisBuffer 读回；四角/写掩码；UAV 写 MRT |
| 材质管线 CPU 侧 | `Engine/Source/Runtime/Renderer/Private/Nanite/NaniteShading.cpp:560-577,579-707,717-771` | 材质 flags、BasePass compute/WorkGraph shader 加载、间接派发 |
| 材质像素参数 | `Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:624-848,851-998,1007-1028` | 读 VisBuffer、透视重心、解析 UV 导数、隐式切线、正背符号 |
| 顶点属性解码 | `Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush:162-170,718-722,724-852` | 量化法线（八面体类）、切线、UV0 余切标架、回退基 |
| 法线贴图解码 | `Engine/Shaders/Private/Common.ush:1759-1772`；`Engine/Shaders/Private/VirtualTextureCommon.ush:943-948` | BC5/DXT5/LA 通道约定；Z 重建；VT 的 Z 符号 |
| TBN 组装与翻转 | `Engine/Shaders/Private/MaterialTemplate.ush:4177-4180,4278-4300,4642-4659,4707-4717` | 切线→世界、双面翻转、行列式/剔除符号 |
| GBuffer 数据定义 | `Engine/Shaders/Private/DeferredShadingCommon.ush:284-298,315-333,336-394` | ShadingModel/Selective 位、CustomData 使用条件、`FGBufferData` |
| GBuffer 编解码 | `Engine/Shaders/Private/DeferredShadingCommon.ush:881-976,1018-1126` | A–E + velocity 的编码、解码与派生量 |
| 材质→GBuffer | `Engine/Shaders/Private/ShadingModelsMaterial.ush:12-248` | 各 ShadingModel 对 CustomData 的语义 |
| 基 pass 合成 | `Engine/Shaders/Private/BasePassPixelShader.usf:1313-1383,1452-1486,1552-1559,1741-1769,2707` | F0/Diffuse、AO、间接漫反射、前向 IBL、Emissive、Emissive 上限 |
| 直接光逐灯 BRDF | `Engine/Shaders/Private/DeferredLightingCommon.ush:326-468`；`Engine/Shaders/Private/ShadingModels.ush:988-1042` | 从 GBuffer 取 N、每灯 `IntegrateBxDF`、阴影乘入 |
| 法线/切线/双面 | `Engine/Shaders/Private/MonteCarlo.ush:13-23`；`Engine/Shaders/Private/OctahedralCommon.ush:18-34` | Duff 正交基回退、八面体法线 |
| PBR 基础数学 | `Engine/Shaders/Private/BRDF.ush:9-60,82-157,177-266,282-383,523-637,706-741` | BxDFContext、Lambert/Burley/Chan、GGX、Smith、Schlick、EnvBRDF |
| 间接光 IBL | `Engine/Shaders/Private/ReflectionEnvironmentPixelShader.usf:132-281`；`Engine/Shaders/Private/ReflectionEnvironmentShared.ush:16-39,125-134` | 反射向量、AO、EnvBRDF、能量项、ClearCoat 双层、NaN 清理 |
| SH 天光扩散 | `Engine/Shaders/Private/ReflectionEnvironmentShared.ush:84-121` | 两片半球/球谐的漫反射读取（本仓库另有专门蒸馏） |

## 2. 核心架构与管线数据流

### 2.1 UE 5.6：可见性缓冲不是 GBuffer

```text
Nanite 光栅
  ├─ VisBuffer64 / Depth（胜出簇+三角形+深度）
  ├─ ShadingMask（每像素：是否 Nanite + shading bin + decal/DF/lighting channel）
  └─ Engine/Shaders/Private/Nanite/NaniteExportGBuffer.usf：只导出深度/速度/ShadingMask，不写材质

ShadeBinning（3 个轻量 pass）
  Count → Reserve（分配 per-bin 连续区间 + IndirectArgs）→ Scatter
  元素：pixel 模式 1 word；quad 模式 2 words（左上角+VRS shift+4 个写掩码）

每个可见 bin 一次 DispatchIndirect + 该材质的 BasePass compute shader
  MainCS（Engine/Shaders/Private/ComputeShaderOutputCommon.ush:234-328）
    ├─ 线程按 bin 的元素表取像素/quad（:265-297）
    ├─ 所有 lane 都执行材质（helper lane 保留 ddx/ddy 语义；:180-227）
    ├─ GetMaterialPixelParameters（Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:1007-1028）
    │    读 VisBuffer → 簇/三角形 → 透视重心 → 解析导数 + TBN
    ├─ 材质图求值：BaseColor / Metallic / Specular / Roughness / NormalMap ...
    ├─ SetGBufferForShadingModel → FGBufferData（Engine/Shaders/Private/ShadingModelsMaterial.ush:12-248）
    └─ 编码 → GBuffer A/B/C/D/E（UAV 写；Engine/Shaders/Private/BasePassPixelShader.usf:2569-2583）

间接/环境（基 pass 内）
  ├─ 预计算/天光漫反射：DiffuseColor += (DiffuseIndirect * DiffuseColorForIndirect
  │        + SubsurfaceIndirect * SubsurfaceColor) * AOMultiBounce(BaseColor, DiffOcclusion)
  │        （Engine/Shaders/Private/BasePassPixelShader.usf:1452-1486）
  └─ 前向路径的 IBL：ReflectionColor * IndirectOcclusion
           * AOMultiBounce(SpecularColor, SpecOcclusion)（:1552-1559）

延迟直接光（逐灯，读同一份 GBuffer）
  DecodeGBufferData → N = GBuffer.WorldNormal（Engine/Shaders/Private/DeferredLightingCommon.ush:334）
  L = LightData.Direction；V = -CameraVector（:333,341）
  NoL = max(0, dot(N,L))（:377）
  IntegrateBxDF（Engine/Shaders/Private/ShadingModels.ush:988-1028）
    DefaultLit → 漫反射 + 镜面 + 能量项
    ClearCoat → 双层
    TwoSidedFoliage → DefaultLit + 透射
  LightAccumulator_AddSplit( diffuse, specular, lightColor * Shadow.SurfaceShadow )
  transmission 用 Shadow.TransmissionShadow 单独累加（:459-460）

延迟反射环境（另一 pass）
  Decode GBuffer → R = reflect(-V,N) = 2*dot(V,N)*N - V
  GatherRadiance（SSR/Planar/Lumen/Captures）
  乘 EnvBRDF(SpecColor, Roughness, NoV)（或能量项 E）
  AO = GBufferAO * AmbientOcclusion；GetSpecularOcclusion(NoV, Roughness^2, AO)
  ClearCoat：底层衰减、顶层叠加、LayerAttenuation = 1 - F
  最后 -min(-Color.rgb, 0) 清理 NaN/负值
  （Engine/Shaders/Private/ReflectionEnvironmentPixelShader.usf:132-281）

最终线性合成：间接漫反射 + 环境镜面 + 逐灯直接（漫反射/镜面/透射）+ Emissive
```

关键事实：

- **材质与几何身份不跨 pass 展开。** 着色线程从 64 位 VisBuffer 现取胜出三角形并插值，材质不把属性写成一份“128-word 表面记录”（`Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:851-998`，属性按需在 `GetAttributeData` 解码 `Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush:724-852`）。
- **compute 着色没有硬件屏幕导数。** UE 用两种方式解决：
  1. 材质本身不含需要硬件 `ddx/ddy` 的算子时走 pixel 分箱（1 word/像素）；否则走 quad 分箱，2×2 的 helper lane 都执行材质，只由写掩码对应的 lane 导出（`Engine/Shaders/Private/ComputeShaderOutputCommon.ush:180-227`；CPU 侧判断 `Engine/Source/Runtime/Renderer/Private/Nanite/NaniteShading.cpp:561-577`，`bNoDerivativeOps`）。
  2. Nanite 的 UV/位置导数在像素着色器内由 **解析重心导数** 得到（`Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:676-684,937-977`），不依赖 `ddx/ddy`；隐式切线由原角、局部边与 UV0 直接构造（`Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush:787-837`）。
- **四角着色位置取“第一个有效像素中心”**（`Engine/Shaders/Private/ComputeShaderOutputCommon.ush:311-313`），VRS 时同 quad 的 4 个 lane 用各自对应的 coarse 位置。写掩码控制 `PixelWriteMask` 的 4 位复制（`:203-226`），这是保持导数 lane 语义又只写有效像素的关键。
- **三角面正背不得用 `SV_IsFrontFace` 之类的硬件语义。** Nanite 由裁剪空间三角形绕序求符号（`Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:626-630`），然后统一在 `Engine/Shaders/Private/MaterialTemplate.ush:4642-4659` 与剔除/行列式符号合成 `TwoSidedSign`，并在 `:4297-4300` 翻转世界法线。

### 2.2 MahoEngine2 当前链路（与本任务相关的事实）

按仓库文档与着色器：

```text
深度/可见性 → Surface.Resolve（8 words：位置 3 + 未翻转法线 3 + flags + signature）
           → Surface.Sample（8 个纹理角色，只做驻留/反馈，不求值材质）
           → DirectEvaluate（per-light 的 N·L 加权照度，sun/local 两路求和）
           → IndirectEvaluate（两片常值半球的解析漫反射照度）
           → IndirectCompose（直接照度 + 间接照度，线性相加）
```

依据：
- 表面像素布局与“该步骤不求值材质、BRDF 或最终光色”：`docs/RENDER_SURFACE_RESOLVE.md:10-13,29-33`。
- 材质角色采样只更新反馈：`Plugins/Rendering/GpuScene/Private/Shaders/KSurfaceShadeMainGlsl.glsl:52-79`。
- 直接光逐灯照度：`Plugins/Rendering/GpuScene/Private/Shaders/KDirectLightGlsl.glsl:42-85`，其中方向光 `factor = clamp(dot(normal, -axis), 0, 1)`（`:80`），局部光的 `factor` 含 `n`（`:74-77`）与距离衰减；`KDirectEvaluateGlsl.glsl:41-83` 按灯求和为 `sun`/`local`。
- 间接半球照度与合成：`KIndirectEvaluateGlsl.glsl:89-108`、`KIndirectComposeGlsl.glsl:29-65`。

结论：**当前管线里没有“材质响应”这一步**，且现有直接光把 `N·L` 合进了一个和，无法还原每盏灯单独的 `(N,V,L)` 去算 GGX。PBR 直接/间接光必须在“取得 GBuffer 之后”做，见 §6。

## 3. 紧凑 Material GBuffer / `FGBufferData` 布局建议

### 3.1 UE 的 `FGBufferData`（`Engine/Shaders/Private/DeferredShadingCommon.ush:336-394`）

| 字段 | 类型 | 语义与来源 |
| --- | --- | --- |
| `WorldNormal` | half3 | 归一化世界法线；双面翻转之后的值（`Engine/Shaders/Private/MaterialTemplate.ush:4297-4300`） |
| `WorldTangent` | half3 | 仅 `HAS_ANISOTROPY_MASK` 有效（`:340-341`） |
| `DiffuseColor` | half3 | 由 BaseColor/Metallic 派生（`:343-344`） |
| `SpecularColor` | half3 | 由 Specular/BaseColor/Metallic 派生（`:345`） |
| `BaseColor` | half3 | 0..1；SubsurfaceProfile/Eye 在散射后应用（`:346-347`） |
| `Metallic` / `Specular` | half | 0..1（`:348-352`） |
| `CustomData` | float4 | 模型相关（`:353`，详见 §3.3） |
| `GenericAO` | half | 仅特定 GBuffer 布局的 AO 槽（`:354-355`） |
| `IndirectIrradiance` | half | 静态光/天光混合用（`:356-357`） |
| `PrecomputedShadowFactors` | half4 | 静态阴影通道（`:358-360`） |
| `Roughness` / `Anisotropy` | half | 0..1 / -1..1（`:362-364`） |
| `GBufferAO` | half | 经过多散射处理的 AO 槽；移动天光路径存 `AOMultiBounce(Luminance(SpecularColor), SpecOcclusion)`（`:366`；`Engine/Shaders/Private/BasePassPixelShader.usf:1379-1380`） |
| `DiffuseIndirectSampleOcclusion` | uint | 8 位逐采样遮挡掩码（`:367-368`） |
| `ShadingModelID` / `SelectiveOutputMask` | uint | 0..255（`:369-372`） |
| `PerObjectGBufferData` | half | 2 bit：接触阴影 / 动态间接阴影表示（`:371-374,396-409`） |
| `CustomDepth` / `CustomStencil` / `Depth` | float/uint/float | 自定义深度、模板、世界深度（`:375-381`） |
| `Velocity` | half4 | 仅写速度 GBuffer 时有效（`:382-383`） |
| `StoredBaseColor` / `StoredSpecular` / `StoredMetallic` | half3/half/half | SubsurfaceProfile/Eye 延迟应用 BaseColor/Specular/IrisDistance（`:385-390`） |
| `Curvature` | half | 移动 SubsurfaceProfile（`:392-393`） |

派生公式（读取 GBuffer 后立即计算，`Engine/Shaders/Private/DeferredShadingCommon.ush:1091-1100`）：

```text
SpecularColor = ComputeF0(Specular, BaseColor, Metallic)
              = lerp(0.08 * Specular, BaseColor, Metallic)     // Engine/Shaders/Private/ShadingCommon.ush:171-174
DiffuseColor  = BaseColor - BaseColor * Metallic                // = ComputeDiffuseAlbedo  :181-184
```

注意 `ComputeF0` 的输入是 **Specular（0..1）**，不是 F0 本身；`DielectricSpecularToF0 = 0.08 * Specular`（`Engine/Shaders/Private/ShadingCommon.ush:137-140`）。`F0RGBToF0` 取 RGB 最大值用于标量路径（`:127-135`）；`F0RGBToMicroOcclusion`（`:166-169`）即 `saturate(50 * max3(F0))`，是小 F0 的“微遮挡”归一。

### 3.2 UE 的 GBuffer MRT 编码（`Engine/Shaders/Private/BasePassPixelShader.usf:2569-2583`；`Engine/Shaders/Private/DeferredShadingCommon.ush:881-976,1018-1126`）

| 目标 | 编码内容 | 行号 |
| --- | --- | --- |
| GBufferA | `rgb = WorldNormal * 0.5 + 0.5`；`a = PerObjectGBufferData` | `Engine/Shaders/Private/DeferredShadingCommon.ush:938-939` |
| GBufferB | `r = Metallic`，`g = Specular`，`b = Roughness`，`a = (ShadingModelID & 0xF) \| SelectiveOutputMask`，整体 `/255` | `:950-953,284-298` |
| GBufferC | `rgb = BaseColor`（目标为 sRGB 格式）；`a =` AO / 编码后的 `IndirectIrradiance * AO` / 逐采样遮挡掩码 | `:955-963` |
| GBufferD | `CustomData`（仅 `HasCustomGBufferData` 的模型有效） | `:966,315-328,1066` |
| GBufferE | `PrecomputedShadowFactors` | `:967` |
| GBufferF | `WorldTangent` 编码 + `Anisotropy * 2 - 1`（仅各向异性） | `:1111-1121`；编码辅助 `:226-232` |
| Velocity | 速度（可选） | `:970-974,1123` |

关键编码细节：

- `EncodeShadingModelIdAndSelectiveOutputMask`：`Value = (ShadingModelId & SHADINGMODELID_MASK) | SelectiveOutputMask`，再 `/0xFF`；解码用 `round(Channel * 0xFF)` 后掩码（`Engine/Shaders/Private/DeferredShadingCommon.ush:284-298`）。`SHADINGMODELID_MASK = 0xF`（`Engine/Shaders/Private/ShadingCommon.ush:44`）。
- `SelectiveOutputMask` 的高 4 位语义在 `Engine/Shaders/Private/ShadingCommon.ush:48-52`：`HAS_ANISOTROPY_MASK = 1<<4`、`SKIP_PRECSHADOW_MASK = 1<<5`、`ZERO_PRECSHADOW_MASK = 1<<6`（与 `IS_FIRST_PERSON_MASK` 共用位）、`SKIP_VELOCITY_MASK = 1<<7`。基 pass 写 GBuffer 前先右移 4 位（`Engine/Shaders/Private/BasePassPixelShader.usf:1275-1287`），因为编码通道只有 8 bit。
- `IndirectIrradiance` 对数量化：`log2(L * PreExposure + 2^-8) / 16 + 0.5`（`Engine/Shaders/Private/DeferredShadingCommon.ush:210-216`），解码用 `exp2(LogL * 16 - 8) - 2^-8` 再乘 `OneOverPreExposure`（`:218-224`）。
- `EncodeBaseColor/DecodeBaseColor` 是恒等（`:181-191`）；BaseColor 的 sRGB 精度来自 **渲染目标格式**。compute 路径在非高精度 GBuffer 时显式 `LinearToSrgb(PixelShaderOut.MRT[3].rgb)`（`Engine/Shaders/Private/ComputeShaderOutputCommon.ush:89-94`）——这条对可写 UAV 的 GPU-Driven 路径至关重要。
- `Pack1212To888/Pack888To1212`（`:90-124`）是 12:12 与 8:8:8 的位重排，用于 YCoCg/法线等紧凑通道，可参考。

### 3.3 CustomData 语义（`Engine/Shaders/Private/ShadingModelsMaterial.ush:12-248`；解码端 `Engine/Shaders/Private/DeferredShadingCommon.ush:1066`）

| 模型 | CustomData 语义 | 位置 |
| --- | --- | --- |
| Subsurface / PreintegratedSkin / TwoSidedFoliage | `rgb = sqrt(saturate(SubsurfaceColor))`，`a = Opacity`；读取时 `Square(rgb)` 还原 | `Engine/Shaders/Private/ShadingModelsMaterial.ush:42-55,120-126`；`Engine/Shaders/Private/DeferredShadingCommon.ush:193-196,1128-1131` |
| ClearCoat | `.x = saturate(ClearCoat)`，`.y = saturate(ClearCoatRoughness)`；`CLEAR_COAT_BOTTOM_NORMAL` 时 `.a/.z` 存底层法线与主法线八面体差（以 `128/255` 为零点） | `Engine/Shaders/Private/ShadingModelsMaterial.ush:86-118` |
| Hair | `.xy` = 法线的八面体编码，`.z` = Backlit | `:127-133` |
| SubsurfaceProfile | `rgb = EncodeSubsurfaceProfile(SubsurfaceProfile)`（ProfileId 在 `.r`），`a = Opacity`；`Opacity == 0` 时回退 DefaultLit | `:56-84`；`Engine/Shaders/Private/DeferredShadingCommon.ush:198-202,1133-1141` |
| Eye | `.x` = SubsurfaceProfile，`.w = 1 - IrisMask`，`.yz` = IrisNormal 八面体差，Metallic/Specular 槽存 CausticNormal 差 | `:145-207` |
| 通用 | `HasCustomGBufferData` 为假时，解码把 CustomData 置 0 | `Engine/Shaders/Private/DeferredShadingCommon.ush:315-328,1066` |

> 建议：紧凑布局里 `CustomData` 至少保留 2 个 half2（4 个半精度标量），并按模型解释；不要为每个模型各开一份字段。UE 的同一做法见 `Engine/Shaders/Private/ShadingModelsMaterial.ush:208-246` 中 Stylize 模型复用 CustomData 的写法。

### 3.4 对 Maho 的紧凑 Material GBuffer 建议（方案，不是 UE 源码事实）

前提：现有 8-word surface 记录（位置/法线/flags/signature）继续保留它的“证据/校验”语义；PBR 需要的**最终着色法线、BaseColor、粗糙度等**写入独立的 Material GBuffer，避免混入已发布表面记录。建议 5 × 32 bit = 20 B/像素：

| word | 位域 | 语义 |
| --- | --- | --- |
| 0 | `31:24 AO`；`23:16 BaseColor.B`；`15:8 BaseColor.G`；`7:0 BaseColor.R` | BaseColor 为 sRGB 编码的 8 bit（对应 UE GBufferC），AO 为材质 AO |
| 1 | `31:28 flags`（bit0 valid，bit1 twoSided，bit2 保留，bit3 保留）；`27:24 ShadingModel`；`23:16 Roughness`；`15:8 Specular`；`7:0 Metallic` | 对应 UE GBufferB |
| 2 | `31:16 oct normal Y`；`15:0 oct normal X` | 最终世界法线（含法线贴图与双面翻转），八面体 16:16 |
| 3 | `31:16 Custom1`；`15:0 Custom0` | 半精度；ClearCoat：`Custom0 = ClearCoat`，`Custom1 = ClearCoatRoughness`；Foliage：SubsurfaceColor 的 R/G |
| 4 | `31:16 Custom3`；`15:0 Custom2` | 半精度；Foliage：SubsurfaceColor 的 B、Opacity |

说明：

- 法线用八面体 16:16 的精度远高于 UE 的 12:12（`Engine/Shaders/Private/OctahedralCommon.ush:18-34` 与精度表 `:9-17`），也可以沿用 UE mobile 的八面体 8:8（`Engine/Shaders/Private/DeferredShadingCommon.ush:572,672`）；但要保证与法线贴图后的 `normalize` 结果一致，不能存“未归一化切线法线”。
- 若支持各向异性，加 1 个 word 存切线八面体与 `Anisotropy*0.5+0.5`（UE 的 GBufferF 做法，`Engine/Shaders/Private/DeferredShadingCommon.ush:226-232,1111-1121`），并通过 flags 表示是否有效。
- BaseColor 存 sRGB8 的前提是：采样 albedo 得到的是线性值，写入时做 `LinearToSrgb`，消费时做 `sRGBToLinear`（`Engine/Shaders/Private/GammaCorrectionCommon.ush:37-52` 的精确公式为 `color > 0.04045 ? pow(color/1.055 + 0.0521327, 2.4) : color/12.92`）。若直接用 RGBA16F，则存线性，不要多此一步。
- `CustomData` 若用 half2 存线性 SubsurfaceColor，就不需要 UE 的 `sqrt` 编码；`sqrt` 编码是为了 8 bit 存储精度（`Engine/Shaders/Private/DeferredShadingCommon.ush:193-196`），不要复制到半精度路径后忘记平方。
- 消费者需要：Direct 读 word1/2/3/4，Indirect 读 word0/1/2/3/4，反射读 word1/2。当前直接/间接 pass 已读 8-word surface 的位置与 flags，GBuffer 只需补充材质字段。

## 4. 可复用复杂数学与算法完整清单

> 标记：**direct-port** = 公式/常量可逐字移植；**adapt-interface** = 数学保留、接口换成本仓库数据；**reference-only** = 仅作语义参考。除特别注明外，所有“保护”均指 UE 源码原样；本文额外建议的数值保护单独标“移植建议”。

### 4.1 材质参数化（F0 / Diffuse / 微遮挡）

| 名称 | UE 位置 | 公式 | 级别 |
| --- | --- | --- | --- |
| `ComputeF0` | `Engine/Shaders/Private/ShadingCommon.ush:171-174` | `lerp(0.08*Specular, BaseColor, Metallic)` | direct-port |
| `ComputeF90` | `:176-179` | `lerp(1.0, EdgeColor, Metallic)` | direct-port |
| `ComputeDiffuseAlbedo` | `:181-184` | `BaseColor - BaseColor*Metallic` | direct-port |
| `DielectricSpecularToF0` | `:137-140` | `0.08 * Specular` | direct-port |
| `F0ToDielectricSpecular` | `:122-125` | `saturate(F0 / 0.08)` | direct-port |
| `DielectricF0ToIor` | `:143-146` | `2/(1 - sqrt(min(F0,0.99))) - 1` | direct-port |
| `DielectricIorToF0` | `:153-158` | `((Ior-1)/(Ior+1))^2`（IOR=1.5 → 0.04） | direct-port |
| 微遮挡阈值 | `:160-169` | 阈值 `0.02`；`F0ToMicroOcclusion = saturate(50 * F0)`；RGB 版取 `max3` | direct-port |
| `MakeRoughnessSafe` | `:186-189` | `clamp(Roughness, 0.001, 1)` | adapt-interface |

**微遮挡**不是额外乘 `AO`：它是把 F0 低于 2% 的部分当作“阴影归属”，体现在 `F_Schlick`/`EnvBRDF` 的 `saturate(50*SpecularColor.g)` 上（`Engine/Shaders/Private/BRDF.ush:381-382,599-603`；`Engine/Shaders/Private/ShadingCommon.ush:160-163`）。Maho 若用标量 F0，直接 `saturate(50*F0)`；用 RGB F0 则取绿通道或 `max3` 保持一致。

### 4.2 法线贴图解码与 TBN

| 名称 | UE 位置 | 精确公式 | 级别 |
| --- | --- | --- | --- |
| `UnpackNormalMap` | `Engine/Shaders/Private/Common.ush:1759-1772` | 通道选择：`DXT5_NORMALMAPS → sample.ag`，`LA_NORMALMAPS → sample.ra`，否则 `sample.rg`；`xy = xy*2 - 1`；`z = sqrt(saturate(1 - dot(xy,xy)))`；返回 `(xy,z,1)` | direct-port |
| VT 法线 | `Engine/Shaders/Private/VirtualTextureCommon.ush:943-948` | `xy = PackedXY*(255/127) - 1`；`z = sqrt(saturate(1 - dot(xy,xy))) * (PackedSignZ*2 - 1)` | reference-only（VT 打包格式） |
| Nanite 顶点法线 | `Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush:162-170` | 由 `Bits` 量化两分量重建 `N.z = 1 - |x| - |y|` 的八面体折叠，再 `normalize`（顶点法线，不是切线法线贴图） | reference-only |
| `TransformTangentNormalToWorld` | `Engine/Shaders/Private/MaterialTemplate.ush:4177-4180` | `normalize(TransformTangentVectorToWorld(TangentToWorld, TangentNormal))` | direct-port |
| `TransformTangentVectorToWorld` | `Engine/Shaders/Private/Common.ush:2039-2044` | `mul(TangentVector, TangentToWorld)` | direct-port |
| `AssembleTangentToWorld` | `Engine/Shaders/Private/MaterialTemplate.ush:4707-4717` | `T = TangentToWorld0`；`B = cross(TangentToWorld2.xyz, T) * TangentToWorld2.w`；矩阵列 `(T,B,N)` | direct-port |
| 双面翻转 | `Engine/Shaders/Private/MaterialTemplate.ush:4297-4300`；`4642-4659` | 仅切线空间法线或双面世界空间 SLW 时 `WorldNormal *= TwoSidedSign`；`TwoSidedSign = 1 * CullingSign * DeterminantSign * FacingSign` | adapt-interface |
| Duff 正交基（隐式切线回退） | `Engine/Shaders/Private/MonteCarlo.ush:13-23`；`Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush:816-826` | `Sign = N.z >= 0 ? 1 : -1; a = -rcp(Sign + N.z); b = N.x*N.y*a; Tx = (1 + Sign*a*N.x², Sign*b, -Sign*N.x); Ty = (b, Sign + a*N.y², -N.y)` | direct-port |
| 切线空间拐角 | `Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush:787-815` | 用 `PointLocal10/20` 与 `TexCoord10/20` 构造切向：`Perp2 = cross(N, e20)`, `Perp1 = cross(e10, N)`, `U = Perp2*du10.x + Perp1*du20.x`，`V = Perp2*du10.y + Perp1*du20.y`；`Tx = normalize(U)`，`Ty = cross(N,Tx)`；手性 = `dot(V,Ty) < 0 ? -1 : 1` | direct-port（法线贴图的隐式切线） |

**TBN 关键**：`AssembleTangentToWorld` 明确注释“插值后不保证正交，与 xNormal 完全一致；任何不一致都会导致烘焙法线失真”（`Engine/Shaders/Private/MaterialTemplate.ush:4708-4711`）。因此不要在顶点/像素里提前正交化切线，而应在**变换后**再 `normalize`（`Engine/Shaders/Private/MaterialTemplate.ush:4287-4289` 的注释）。一旦 UV 雅可比为零，隐式切线必须走回退基或把切线标记为无效，不能编造轴（`Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush:798-826`；仓库侧已有 `srDerivedTangent` 的失败位约定，见 `docs/RENDER_SURFACE_RESOLVE.md:22`）。

**双面 + 镜像**：本快照的 `GetFloatFacingSign` 在 `COMPILER_DXC && (VULKAN || GLES)` 下把前/背面符号反转（`Engine/Shaders/Private/MaterialTemplate.ush:4570-4580`）；Nanite 与 raytracing 不走这个特判（`:4572-4575` 的注释）。Maho 是 Vulkan/GLSL，**不要直接照抄 `gl_FrontFacing` 的布尔含义**，应使用自己 surface 记录里的正面/镜像标志（`KSurfaceFlagsGlsl.glsl:4-7` 已区分 front 与 `GS_MIRRORED`）。且镜像已通过绕序处理，**不要为了镜像再翻一次法线**；双面翻转与镜像翻转是两个独立维度（`docs/RENDER_SURFACE_RESOLVE.md:22`；`docs/RENDER_DIRECT_LIGHTING.md` 的接收域小节）。

### 4.3 微表面 BRDF：GGX / Smith / Fresnel

```glsl
// Engine/Shaders/Private/BRDF.ush:284-288
float D_GGX(float a2, float NoH) {
    float d = (NoH * a2 - NoH) * NoH + 1.0;
    return a2 / (PI * d * d);
}
```

- `a2` 是 **`Roughness^4`**（`Engine/Shaders/Private/ShadingModels.ush:220` 的 `Pow4(Roughness)`、`:353`），不是 Roughness²。这是最高频的移植错误。
- 各向异性版 `D_GGXaniso`（`Engine/Shaders/Private/BRDF.ush:292-305`）使用 `ax/ay`，`a2 = ax*ay`、`V = (ay*XoH, ax*YoH, a2*NoH)`、`(1/PI)*a2*Square(a2/dot(V,V))`。
- 各向异性 roughness 转换（Kulla 2017）：`GetAnisotropicRoughness` 取 `ax = max(Alpha*(1+Aniso), 0.001)`、`ay = max(Alpha*(1-Aniso), 0.001)`（`Engine/Shaders/Private/BRDF.ush:523-536`），或 roughness 版 `max(Roughness*sqrt(1±Aniso), 0.001)`（`:538-548`）。
- 可见性项：

```glsl
// Engine/Shaders/Private/BRDF.ush:346-352  Vis_SmithJointApprox
float Vis_SmithJointApprox(float a2, float NoV, float NoL) {
    float a = sqrt(a2);
    float VisV = NoL * (NoV * (1.0 - a) + a);
    float VisL = NoV * (NoL * (1.0 - a) + a);
    return 0.5 / (VisV + VisL);
}
// Engine/Shaders/Private/BRDF.ush:355-360  Vis_SmithJoint
float Vis_SmithJoint(float a2, float NoV, float NoL) {
    float VisV = NoL * sqrt(NoV * (NoV - NoV * a2) + a2);
    float VisL = NoV * sqrt(NoL * (NoL - NoL * a2) + a2);
    return 0.5 / (VisV + VisL);
}
```

- Fresnel：

```glsl
// Engine/Shaders/Private/BRDF.ush:376-383
float3 F_Schlick(float3 SpecularColor, float VoH) {
    float Fc = Pow5(1.0 - VoH);
    // Anything less than 2% is physically impossible and is instead considered to be shadowing
    return saturate(50.0 * SpecularColor.g) * Fc + (1.0 - Fc) * SpecularColor;
}
```

- `F_Schlick(F0,F90,VoH)` 版本是 `F90*Fc + (1-Fc)*F0`（`Engine/Shaders/Private/BRDF.ush:385-389`）；`F_None` 直接返回 SpecularColor（`:370-373`），用于 Lumen 的简化着色。
- 单次镜面片元：

```glsl
// Engine/Shaders/Private/ShadingModels.ush:218-229
float3 SpecularGGX(float Roughness, float3 SpecularColor, BxDFContext C, float NoL, FAreaLight A) {
    float a2 = Pow4(Roughness);
    float Energy = EnergyNormalization(a2, C.VoH, A);
    float D = D_GGX(a2, C.NoH) * Energy;
    float Vis = Vis_SmithJointApprox(a2, C.NoV, NoL);
    float3 F = F_Schlick(SpecularColor, C.VoH);
    return (D * Vis) * F;
}
```

- `BxDFContext` 的 `Init`（`Engine/Shaders/Private/BRDF.ush:24-60`）用
  `InvLenH = rsqrt(2 + 2*VoL)`，`NoH = saturate((NoL+NoV)*InvLenH)`，`VoH = saturate(InvLenH + InvLenH*VoL)`，并保存 `X/Y` 方向点积供各向异性；`Init` 本身不钳制 `VoL`。**移植建议**：在 `rsqrt(2+2*VoL)` 前 `clamp(VoL,-1,1)`，否则 `V = -L` 时 `InvLenH = inf`，后续 `NoH` 可能出现 `0*inf`。UE 只在 `SphereMaxNoH` 的 Substrate 分支里做了这一钳制（`Engine/Shaders/Private/BRDF.ush:140-145`，注释明确说明避免 NaN）。
- `SphereMaxNoH`（`Engine/Shaders/Private/BRDF.ush:82-157`）是“把 N 向着 L/V 的球面法线峰值方向旋转”的面积光近似（de Carpentier 2017）；点光源 `SphereSinAlpha = 0` 时 `:85` 直接跳过。Maho 若只做点/方向光，不需要移植。
- `NoV` 的必做保护：`Context.NoV = saturate(abs(Context.NoV) + 1e-5)`（`Engine/Shaders/Private/ShadingModels.ush:300,529,657,747,864`；`DeferredShadingCommon` 的移动路径同）。它同时避免 `NoV=0` 时 `Vis` 的除零。

### 4.4 DefaultLitBxDF 完整流程（`Engine/Shaders/Private/ShadingModels.ush:248-341`）

```glsl
if (NoL <= 0.0) { return 0; }                    // :264-265，NoL 是调用方 max(0,dot(N,L))
// 各向异性路径：C = Init(N, X=WorldTangent, Y=normalize(cross(N,X)), V, L)（:275-284）
// 否则：C = Init(N,V,L)；SphereMaxNoH(C, AreaLight.SphereSinAlpha, true)（:290-297）
C.NoV = saturate(abs(C.NoV) + 1e-5);             // :300
Diffuse = Diffuse_Lambert(GBuffer.DiffuseColor); // :306-308；MATERIAL_ROUGHDIFFUSE 时换 Diffuse_Chan
Diffuse *= AreaLight.FalloffColor * (Falloff * NoL);       // :309
Specular = FalloffColor * (Falloff * NoL)
         * SpecularGGX(Roughness, SpecularColor, C, NoL, AreaLight);  // :325（rect 光走 LTC，:319-322）
EnergyTerms = ComputeGGXSpecEnergyTerms(GBuffer.Roughness, C.NoV, SpecularColor); // :329
Diffuse  *= ComputeEnergyPreservation(EnergyTerms);   // :332  (1 - E)
Specular *= ComputeEnergyConservation(EnergyTerms);   // :335  (W)
```

其中 `Diffuse_Lambert = DiffuseColor / PI`（`Engine/Shaders/Private/BRDF.ush:177-180`），`Falloff` 是灯光衰减（不是 `NoL`）。

可选的粗糙漫反射：`Diffuse_Burley`（`Engine/Shaders/Private/BRDF.ush:182-189`，`FD90 = 0.5 + 2*VoH²*Roughness`，`FdV = 1+(FD90-1)*Pow5(1-NoV)`）、`Diffuse_OrenNayar`（`:191-202`）、`Diffuse_Chan`（`:232-266`，内部全部 `saturate` 输入，`Lobe = min(1, Lobe)` 并说明高粗糙度下防止边缘过亮/节能；`MATERIAL_ROUGHDIFFUSE` 使用它）。默认 `DEFAULT_LIT` 用 Lambert（`Engine/Shaders/Private/ShadingModels.ush:302-308`）。

### 4.5 能量补偿/能量守恒（Kulla-Conty 思路的 UE 实现）

来源：`Engine/Shaders/Private/ShadingEnergyConservation.ush` 与 `Engine/Shaders/Private/ShadingEnergyConservationTemplate.ush`。

**开关与语义**（`Engine/Shaders/Private/ShadingEnergyConservation.ush:5-20,42-49`）：

```text
USE_ENERGY_CONSERVATION:
  0 = 关闭；所有 BxDF 假设已经单位反照率
  1 = 用烘焙纹理存方向反照率（默认）
  2 = 解析拟合，不需要纹理（实验/WIP）
默认定义：SUBSTRATE_ENABLED || LEGACY_MATERIAL_ENERGYCONSERVATION 且平台支持独立 sampler 时为 1，否则 0。
```

- `Engine/Shaders/Private/ShadingEnergyConservation.ush:8-20`：没有独立 sampler 的平台（如 GLES）为省 sampler 强制关闭。
- `Engine/Shaders/Private/ShadingModels.ush:13` 引入该文件；`Engine/Shaders/Private/ShadingModels.ush:329` 在 DefaultLit 中使用。

**能量项结构**（`Engine/Shaders/Private/ShadingEnergyConservationTemplate.ush:38-42`）：

```text
FBxDFEnergyTerms { W: 补偿权重；E: 该 lobe 的方向反照率 }
```

**含 Fresnel 的补偿**（`:46-64`）：

```glsl
// E = (E.x, E.y) 为 BxDF 的 split-sum 方向反照率（F0/F90 系数）
W = 1.0 + F0 * ((1.0 - E.x) / E.x);        // 恢复多次散射丢失的能量，并考虑 F 吸收
E_out = W * (E.x * F0 + E.y * (F90 - F0)); // 该镜面 lobe 反射的总能量（供下层衰减/多 lobe 采样）
```

- 注释明确：`F90` 若未给，用 `F0RGBToMicroOcclusion(F0)`（`:82-86`），即 `saturate(50*max3(F0))`。
- `ComputeEnergyPreservation = 1 - Luminance(E_out)`（`:126-137`），只在 `USE_ENERGY_CONSERVATION > 0` 时非 1。
- `ComputeEnergyConservation = W`（`:140-143`）。
- **默认关闭时**：`ComputeGGXSpecEnergyTerms` 返回 `W=1, E=F0`（`:66-79`），且 `ComputeEnergyPreservation` 返回 1（`:126-137`）。也就是说，UE 老材质路径默认**不做**多次散射补偿，也不因镜面而衰减漫反射。Maho 要做“白炉测试守恒”，必须显式打开一个等价开关，并知道这会改变画面。
- 直接光的能量项调用点在 `DefaultLitBxDF`（`Engine/Shaders/Private/ShadingModels.ush:329-335`）；间接反射的能量项在 `Engine/Shaders/Private/ReflectionEnvironmentPixelShader.usf:216-218`（`Color *= EnergyTerms.E`，或非守恒时 `EnvBRDF`）。

**纯解析拟合**（`Engine/Shaders/Private/ShadingEnergyConservation.ush:54-67`，`#elif USE_ENERGY_CONSERVATION == 2`）：

```glsl
// GGXEnergyLookup(Roughness, NoV)
// 注意：这里的 r 是 Roughness，不是 alpha/a2；方向反照率查询域是 (NoV, Roughness)。
const float r = Roughness;
const float c = NoV;
float E  = 1.0 - saturate(pow(r, c / r) * ((r * c + 0.0266916) / (0.466495 + c)));
float Ef = Pow5(1.0 - c) * pow(2.36651 * pow(c, 4.7703 * r) + 0.0387332, r);
return float2(E, Ef);
```

- 这是 **实验分支**（文件头 `:49` 写明 WIP）；不是 UE 默认路径，精度也没有 LUT 保证。若 Maho 没有 LUT 贴图，这是源码内唯一不需要纹理的 GGX 方向反照率公式。
- 移植建议：`r` 下限 clamp（如 0.001），避免 `c/r` 除零；`E.x` 在 `ComputeFresnelEnergyTerms` 的 `(1-E.x)/E.x` 前也必须 guard（CPU 侧已有 `EvaluateMaterialMultiScatterCompensation` 用 `1e-6` 下限，见 `Plugins/Rendering/Material/Public/Material/IMaterial.h:317-326`）。
- Cloth 的解析拟合在 `:83-99`（公式见 `:92-95`），`DiffuseEnergyLookup` 直接返回 1（`:101-115`，注释说明 Chan 的 F0=0.04 假设会让环境漫反射在掠射角变暗，因此不对漫反射做能量保持）。这些是“可移植但需标注精度来源”的备选。
- 玻璃的 `GGXEnergyLookup(Roughness, NoV, Eta)` 只支持 Eta ∈ [1,3]（`:69-81`）且无解析拟合（返回 1）。不适用于本任务的主路径。

**白炉检查公式**（移植验证用）：

```text
镜面能量 = W * (E.x*F0 + E.y*(F90-F0))；F0=F90=1 时 W*(E.x) = (1 + (1-E.x)/E.x)*E.x = 1
```

这正是 `Engine/Shaders/Private/ShadingEnergyConservationTemplate.ush:57-62` 的代数结果；CPU 侧 `IMaterial.h:328-340` 已实现同一公式，可作为 GPU 侧数值对照。

### 4.6 TwoSidedFoliage（`Engine/Shaders/Private/ShadingModels.ush:816-833`）

```glsl
// 先执行 DefaultLitBxDF，得到 Lighting（直接漫反射 + 镜面 + 能量项）
SubsurfaceColor = Square(GBuffer.CustomData.rgb);      // ExtractSubsurfaceColor, Engine/Shaders/Private/DeferredShadingCommon.ush:1128-1131
Wrap      = 0.5;
WrapNoL   = saturate((-dot(N, L) + Wrap) / Square(1 + Wrap));   // = 2.25 分母
VoL       = dot(V, L);
Scatter   = D_GGX(0.6 * 0.6, saturate(-VoL));          // a2 = 0.36
Lighting.Transmission = AreaLight.FalloffColor * (Falloff * WrapNoL * Scatter) * SubsurfaceColor;
```

- 透射项没有额外的能量归一化；`WrapNoL` 的 `(1+Wrap)^2` 归一化是 Steve McAuley 的 wrapped diffuse（源码注释 `:822`）。
- `Scatter` 用**固定粗糙度 0.6**，且把 `-VoL` 传进 `D_GGX`，因此在太阳位于叶片背面时达到峰值。`D_GGX` 的 `a2 = 0.36`，不是 `0.6^4`；这里不是材质 Roughness，不能替换。
- 调用方先把 `NoL = max(0, dot(GBuffer.WorldNormal, L))`（`Engine/Shaders/Private/DeferredLightingCommon.ush:377`）。`DefaultLitBxDF` 在 `NoL <= 0` 时提前返回（`Engine/Shaders/Private/ShadingModels.ush:264-265`），但 `TwoSidedBxDF` 仍会继续算 `Transmission`（`Engine/Shaders/Private/ShadingModels.ush:818-830`）。**所以叶子的逆光透射不依赖正面 `NoL`；直接光 pass 不能因为 `NoL <= 0` 跳过整盏灯的透射项。**
- 透射用 `Shadow.TransmissionShadow` 单独累加（`Engine/Shaders/Private/DeferredLightingCommon.ush:459-460`），表面光用 `Shadow.SurfaceShadow`。若 Maho 没有独立的透射阴影，至少不能把透射乘上表面阴影后“假装正确”，需在文档/契约里标明缺失的透射阴影语义（§6）。
- 双面模型要求背面也执行光照：`Engine/Shaders/Private/ShadingCommon.ush:112-117` 的 `SHADINGMODEL_REQUIRES_BACKFACE_LIGHTING` / `GetShadingModelRequiresBackfaceLighting`；`Engine/Shaders/Private/BasePassPixelShader.usf:1450` 的 `bEvaluateBackface` 用于天光/间接。

### 4.7 ClearCoat（`Engine/Shaders/Private/ShadingModels.ush:404-622`）

关键公式/常量：

```glsl
ClearCoat        = GBuffer.CustomData.x;
ClearCoatRoughness = max(GBuffer.CustomData.y, 0.02);      // :406-407
// 顶层：IOR 1.5 的硬编码 Fresnel（Disney 引用的 polyurethane）
F0coat = 0.04;                                             // :452-455
Fc = Pow5(1.0 - Context.VoH);
F  = Fc + (1.0 - Fc) * F0coat;
// 顶层 GGX 的 a2：Alpha = ClearCoatRoughness^2（:443），a2 = Alpha^2 = ClearCoatRoughness^4（:466）
// 顶层 GGX + 能量项
EnergyTermsCoat = ComputeGGXSpecEnergyTerms(ClearCoatRoughness, Context.NoV, F0coat); // :457
// 顶层：Lighting.Specular = ClearCoat * FalloffColor * (Falloff * NoL) * D*Vis*F;
//       然后 Lighting.Specular *= ComputeEnergyConservation(EnergyTermsCoat);          // :459-473
// 下层衰减（能量守恒时）
FresnelCoeff = ComputeEnergyPreservation(EnergyTermsCoat); // :482-483
// 关闭能量守恒时的旧行为：FresnelCoeff = 1 - F（:485-487）；两种分支都在 :488 平方
FresnelCoeff *= FresnelCoeff;                               // :488
// 折射上下文（Eta = 1/1.5）
// RefractBlendClearCoatApprox(VoH) = (0.63 - 0.22*VoH)*VoH - 0.745   // :369-373
// Context.NoV2 = clamp(Eta*NoV - blend*NoH, 0.001, 1.0)              // :396
// Context.NoL2 = clamp(Eta*NoL - blend*NoH, 0.001, 1.0)              // :397
// VoH2 = saturate(Eta*VoH - blend); VoL2 = 2*VoH2*VoH2 - 1; NoH2 = NoH // :398-400
```

完整数据流（`Engine/Shaders/Private/ShadingModels.ush:404-622`）：

1. 顶层镜面：`Init` 顶层法线 `Nspec`（若 `CLEAR_COAT_BOTTOM_NORMAL` 用 GBuffer 底层法线，`:416-421`）；修正面积光 `SphereSinAlpha`（`:441-447`）；`F` 用上面的硬编码，顶层 D/Vis 为 `D_GGX(a2, NoH)*Vis_SmithJointApprox(a2, NoV, NoL)`（`:466-472`）。顶层没有各向异性（`:436`）。
2. 下层折射：`RefractClearCoatContext(Context)`（`:548`）保留 `NoH`，钳制 `NoV/NoL ∈ [0.001,1]`；`BottomContext.VoH` 对 rect light 用 `NoV`（`:549`）。
3. 下层能量项 `ComputeGGXSpecEnergyTerms(GBuffer.Roughness, BottomContext.NoV, GBuffer.SpecularColor)`（`:551`）。
4. 金属吸收：`SimpleClearCoatTransmittance(BottomContext.NoL, BottomContext.NoV, GBuffer.Metallic, GBuffer.BaseColor)`（`:554`）；该函数（`Engine/Shaders/Private/BRDF.ush:706-741`）具体为：
   - `ClearCoatCoverage = Metallic`（只有金属做透射，`:710`、注释 `:735-739`）；
   - `LayerThickness = 1`；`ThinDistance = 1/NoV + 1/NoL`（`:713-717`）；
   - `TransmittanceColor = Diffuse_Lambert(BaseColor) = BaseColor/PI`（`:720`）；
   - `Extinction = -log(max(transmittanceColor, 0.0001)) / 2`；`OpticalDepth = Extinction * max(ThinDistance - 2, 0)`（`:723-727`）；
   - `Transmittance = exp(-OpticalDepth)`，再 `lerp(1, Transmittance, Metallic)`（`:729-732`）。
   - 该函数把金属底的 BaseColor 当作“透射色”，只对金属做透射，是 UE 特定艺术语义，不是通用物理模型。
5. 下层漫反射：`DefaultDiffuse = Falloff*NoL*FalloffColor * Diffuse_Lambert(GBuffer.DiffuseColor) * ComputeEnergyPreservation(EnergyTermsBottom)`（`:557`）；`RefractedDiffuse = FresnelCoeff * Transmission * DefaultDiffuse`（`:558`）；`Lighting.Diffuse = lerp(DefaultDiffuse, RefractedDiffuse, ClearCoat)`（`:559`）。
6. 下层镜面：rect 用 `RectGGXApproxLTC`（`:561-567`）；否则
   `Vis2 = Vis_SmithJointApprox(a2, BottomContext.NoV, NoL)`（注意 `NoL` 用的是外层值，`:607`），`D2 = D_GGX(a2, BottomContext.NoH)`（`:608`），
   `F_Bot = F_Schlick(GBuffer.SpecularColor, BottomContext.VoH)`、`F_DefaultLit = F_Schlick(GBuffer.SpecularColor, Context.VoH)`（`:610-611`），
   `CommonSpecular = (Energy * Falloff * NoL * D2 * Vis2) * FalloffColor`（`:615`），
   `Lighting.Specular += CommonSpecular * lerp(DefaultSpecular, RefractedSpecular, ClearCoat)`，其中 `RefractedSpecular = FresnelCoeff * Transmission * F_Bot`（`:616-618`）。
7. `Roughness` 被钳到 `254/255` 以保证 `SphereSinAlpha` 的逆运算有效（`Engine/Shaders/Private/ShadingModelsMaterial.ush:94-95`）。
8. `MaterialTypes.h` 里 Maho 的 ClearCoat 是 DefaultLit 的可选 slab 层（`Plugins/Rendering/Material/Public/Material/MaterialTypes.h:111`），不是单独 ShadingModel；若移植，可沿用 UE 的双层数据流，但外层材质 API 映射到本仓库的层栈。

### 4.8 环境镜面 BRDF（`EnvBRDF` / `EnvBRDFApprox` / 反射环境）

```glsl
// Engine/Shaders/Private/BRDF.ush:583-604  Lazarov 2013 近似（无 LUT）
vec2 EnvBRDFApproxLazarov(float Roughness, float NoV) {
    const vec4 c0 = vec4(-1.0, -0.0275, -0.572, 0.022);
    const vec4 c1 = vec4(1.0, 0.0425, 1.04, -0.04);
    vec4 r = Roughness * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
    return vec2(-1.04, 1.04) * a004 + r.zw;
}
vec3 EnvBRDFApprox(vec3 SpecularColor, float Roughness, float NoV) {
    vec2 AB = EnvBRDFApproxLazarov(Roughness, NoV);
    float F90 = saturate(50.0 * SpecularColor.g);
    return SpecularColor * AB.x + F90 * AB.y;
}
// Engine/Shaders/Private/BRDF.ush:565-573  LUT 版
vec3 EnvBRDF(vec3 SpecularColor, float Roughness, float NoV) {
    float2 AB = Texture2DSampleLevel(PreIntegratedGF, PreIntegratedGFSampler, float2(NoV, Roughness), 0).rg;
    return SpecularColor * AB.x + saturate(50.0 * SpecularColor.g) * AB.y;
}
// Engine/Shaders/Private/BRDF.ush:612-619  非金属近似（等价 F0=0.04）
float EnvBRDFApproxNonmetal(float Roughness, float NoV) {
    const vec2 c0 = vec2(-1.0, -0.0275);
    const vec2 c1 = vec2(1.0, 0.0425);
    vec2 r = Roughness * c0 + c1;
    return min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
}
```

- `EnvBRDFApproxFullyRough`（`Engine/Shaders/Private/BRDF.ush:621-637`）：`DiffuseColor += SpecularColor * 0.45; SpecularColor = 0;`（由 `EnvBRDFApprox(Spec,1,1) ≈ Spec*0.4524 - 0.0024` 推导，注释 `:623`）。Maho 的“全粗糙/反射捕获”模式可复用，但 0.45 是近似常数，不能用于正常材质。
- 反射环境（`Engine/Shaders/Private/ReflectionEnvironmentPixelShader.usf:132-281`）：
  - `R = reflect(-V, N) = 2*dot(V,N)*N - V`，`NoV = saturate(dot(N,V))`（`:149,159-160`）；
  - 各向异性先改 N/R（`:155-157`，`Engine/Shaders/Private/BRDF.ush:504-521` 的 `ModifyGGXAnisotropicNormalRoughness`）；
  - `R = GetOffSpecularPeakReflectionDir(N,R,Roughness)`（`Engine/Shaders/Private/ReflectionEnvironmentShared.ush:125-129`：`a=roughness²; lerp(N,R,(1-a)*(sqrt(1-a)+a))`）；
  - `AO = GBufferAO * AmbientOcclusion; RoughnessSq = Roughness²; SpecularOcclusion = GetSpecularOcclusion(NoV, RoughnessSq, AO)`（`:198-201`），`GetSpecularOcclusion = saturate(pow(NoV + AO, RoughnessSq) - 1 + AO)`（`Engine/Shaders/Private/ReflectionEnvironmentShared.ush:131-134`）；
  - Gather 到的辐射度再乘 `EnvBRDF(SpecularColor,Roughness,NoV)`（`:272-276`）；开启能量守恒时乘 `EnergyTerms.E`（`:216-218,238-245,272-274`）；
  - ClearCoat：底层按 `1-ClearCoat` 混合、顶层 F0=0.04、`LayerAttenuation = 1-F`、顶层再 gather 一次（`:184-196,223-268`）；
  - 末尾 `return -min(-Color.rgb, 0.0);`，注释明确“NaN 与负值转 0”（`:279-280`）。

### 4.9 间接光、AO 多散射与最终合成

```glsl
// Engine/Shaders/Private/DeferredShadingCommon.ush:1287-1294  [Jimenez et al. 2016]
half3 AOMultiBounce(half3 BaseColor, half AO) {
    half3 a = 2.0404 * BaseColor - 0.3324;
    half3 b = -4.7951 * BaseColor + 0.6417;
    half3 c = 2.7552 * BaseColor + 0.6903;
    return max(AO, ((AO * a + b) * AO + c) * AO);
}
```

- 多项式对 `BaseColor` 逐通道应用；`max(AO, ...)` 保证多散射后不会比单散射 AO 更暗。
- 调用点与对象（`Engine/Shaders/Private/BasePassPixelShader.usf`）：
  - 漫反射间接：`DiffuseIndirectLighting * DiffuseColorForIndirect * AOMultiBounce(GBuffer.BaseColor, ShadingOcclusion.DiffOcclusion)`（`:1486`）；另有 subsurface 项 `SubsurfaceIndirectLighting * SubsurfaceColor`；
  - 镜面间接（前向路径）：`GetImageBasedReflectionLighting(...) * IndirectOcclusion * AOMultiBounce(GBuffer.SpecularColor, ShadingOcclusion.SpecOcclusion)`（`:1552-1559`）；
  - 存给后续的镜面 AO 槽：`GBuffer.GBufferAO = AOMultiBounce(Luminance(GBuffer.SpecularColor), ShadingOcclusion.SpecOcclusion).g`（`:1379-1380`）。
- `GetImageBasedReflectionLighting`（`Engine/Shaders/Private/ForwardLightingCommon.ush:756-771`）：`R = 2*dot(V,N)*N - V`，`NoV=saturate(dot(N,V))`，`SpecularLighting = GetImageBasedReflectionSpecular(...)`，再乘 `EnvBRDF/EnvBRDFApprox(SpecularColor, Roughness, NoV)`。这与延迟反射环境是同一个 BRDF 抽象。
- `ApplyBentNormal`（`Engine/Shaders/Private/BasePassCommon.ush:229-266`）：默认 `DiffOcclusion=SpecOcclusion=MaterialAO`、`BentNormal=WorldNormal`；有 bent normal 时用球面高斯：
  - `HemisphereSG = Hemisphere_ToSphericalGaussian(WorldNormal)`，`NormalSG = ClampedCosine_ToSphericalGaussian(WorldNormal)`，`VisibleSG = BentNormalAO_ToSphericalGaussian(BentNormal, AO)`，`DiffuseSG = Mul(NormalSG, VisibleSG)`；
  - `BentNormal = DiffuseSG.Axis`；`DiffOcclusion = saturate(Integral(DiffuseSG) * 0.42276995)`（`:241-254`）；
  - `SpecOcclusion = saturate(DotSpecularSG(Roughness,N,V,VisibleSG) / DotSpecularSG(Roughness,N,V,HemisphereSG))`（`:257-263`）；`DotSpecularSG` 的 `a = Pow2(max(0.02, Roughness))`（`:139-142`）。
- 直接光合成（`Engine/Shaders/Private/DeferredLightingCommon.ush:326-468`）：`V = -CameraVector`，`N = GBuffer.WorldNormal`，`L = LightData.Direction`，`NoL = max(0,dot(N,L))`；`IntegrateBxDF` 返回 `Diffuse/Specular/Transmission`；`LightAccumulator_AddSplit(..., MaskedLightColor * Shadow.SurfaceShadow, ...)`（`:459`），透射用 `Shadow.TransmissionShadow`（`:460`）；`Shadow.SurfaceShadow` 在无阴影分支保留调用方传入的 `AmbientOcclusion` 初值（`:361`），有阴影时由 `GetShadowTerms` 覆盖（`:366-367,104-149`）。
- `ApplyBentNormal` 的 `DotSpecularSG` 与 SH 环境光读取（`Engine/Shaders/Private/ReflectionEnvironmentShared.ush:84-121`）是“环境与材料 AO 之间的桥”；Maho 现有 indirect 只有两片半球照度（`docs/RENDER_INDIRECT_LIGHTING.md:11-16`），若只做漫反射，可以直接 `irradiance * DiffuseColor / PI * AOMultiBounce(...)`，但**不能**把两片半球照度当作镜面辐射度。
- 最终加法顺序（`Engine/Shaders/Private/BasePassPixelShader.usf:1741-1769`）：间接漫反射进 `DiffuseColor`，`Color += DiffuseColor`，之后 `Color += Emissive`；直接光在延迟 pass 另行累加；没有在本层做曝光/色调映射（曝光在 `Engine/Shaders/Private/BasePassPixelShader.usf:2634-2636` 等位置以 `ViewPreExposure` 处理）。
- Emissive 上限：`Out.MRT[0].xyz = min(Out.MRT[0].xyz, View.MaterialMaxEmissiveValue.xxx)`（`Engine/Shaders/Private/BasePassPixelShader.usf:2707`）。

### 4.10 数值保护清单（源码依据）

| 位置 | 保护 | 说明 |
| --- | --- | --- |
| `Engine/Shaders/Private/ShadingModels.ush:300,529,657,747,864` | `NoV = saturate(abs(NoV)+1e-5)` | 防止 `NoV=0` 的 Vis 除零 |
| `Engine/Shaders/Private/BRDF.ush:322` | `Vis_Kelemen = rcp(4*VoH*VoH + 1e-5)` | 常量防 NaN（注释 :321） |
| `Engine/Shaders/Private/ShadingModelsMaterial.ush:95` | `GBuffer.Roughness = clamp(Roughness, 0, 254/255)` | ClearCoat 的 `SphereSinAlpha` 可逆性 |
| `Engine/Shaders/Private/ShadingModels.ush:407` | `ClearCoatRoughness = max(CustomData.y, 0.02)` | 顶层粗糙度下限 |
| `Engine/Shaders/Private/RectLightIntegrate.ush:259-262` | 距离 `>0.001` 且 `Roughness = max(Roughness, 0.02)` | rect/面积光 LTC 数值稳定 |
| `Engine/Shaders/Private/DeferredLightingCommon.ush:536` | `SimpleShading(..., max(Roughness, 0.04f), ...)` | 简单延迟路径的下限 |
| `Engine/Shaders/Private/ReflectionEnvironmentShared.ush:31` | `log2(max(Roughness,0.001))` | 反射 mip 映射防 log(0) |
| `Engine/Shaders/Private/ReflectionEnvironmentShared.ush:133` | `saturate(pow(NoV+AO,RoughnessSq)-1+AO)` | 镜面遮挡 |
| `Engine/Shaders/Private/BasePassCommon.ush:141` | `Pow2(max(0.02,Roughness))` | `DotSpecularSG` |
| `Engine/Shaders/Private/ReflectionEnvironmentPixelShader.usf:279-280` | `-min(-Color.rgb,0)` | NaN/负值清理 |
| `Engine/Shaders/Private/ReflectionEnvironmentShared.ush:101-102,119-120` | `max(0, SH result)` | SH 漫反射防负色 |
| `Engine/Shaders/Private/ShadingModels.ush:263` | `Lobe = min(1, Lobe)` | Chan 粗糙漫反射上限（注释说明边缘过亮与 furnace test） |
| `Engine/Shaders/Private/BRDF.ush:381-382` | `saturate(50*SpecularColor.g)` | F0<2% 视为微遮挡 |
| `Engine/Shaders/Private/ShadingEnergyConservationTemplate.ush:57-62` | `W = 1 + F0*(1-E.x)/E.x` | 需在移植时补 `E.x` 下限（GPU 例：`IMaterial.h:322-326`） |

## 5. 工业避坑与边界条件

1. **`a2 = Roughness^4`，不是 `Roughness^2`。** `Engine/Shaders/Private/ShadingModels.ush:220,353,570,883` 都用 `Pow4`；D_GGX 的 `a2` 是粗糙度平方的平方。Roughness=0 时 `a2=0`、`d=(NoH*0-NoH)*NoH+1 = 1-NoH²`；当 `NoH=1` 时 `d=0`，`D=0/0` 产生 NaN/Inf。UE 在 ClearCoat/rect 光处做了下限，但通用 D_GGX 没有；**Maho 必须在材质采样/GBuffer 写入时钳制 Roughness（`MakeRoughnessSafe` 的 0.001，或项目已有的 CPU `EvaluateMaterialDggx` 的 `A2>=1e-6`/`NoH<=0.9999`，`IMaterial.h:346-352`）**。
2. **`NoV=0` 的直接除零。** `Vis_SmithJointApprox` 的“返回 `0.5/(NoV*(1-a)+...)`”在 `NoV=0, NoL=0` 时会除零；`DefaultLitBxDF` 用 `NoL > 0` 早退并 `NoV = saturate(abs(NoV)+1e-5)` 挡住（`Engine/Shaders/Private/ShadingModels.ush:300`）。任何自研 BxDF 都必须复制这两个保护。
3. **`V=-L` 时 `Init` 的 `rsqrt(2+2VoL)`。** `InvLenH` 会 Inf；`NoH = saturate((NoL+NoV)*Inf)` 若 `NoL+NoV=0` 为 NaN。UE 只在 `SphereMaxNoH` 的 Substrate 分支钳制 `VoL`（`Engine/Shaders/Private/BRDF.ush:140-145`）。移植到 GLSL 时把 `VoL` 钳到 `[-1,1]` 并处理退化情形。
4. **NormalMap 的通道约定。** BC5 是 RG；DXT5 法线是 `.ag`；LA 是 `.ra`（`Engine/Shaders/Private/Common.ush:1761-1767`）。不要在 BC5 上读 `.b` 或再次做 `*2-1`；Z 重建用 `sqrt(saturate(1-dot(xy,xy)))`（`:1770`），对 xy 长度大于 1 的坏数据必须 `saturate` 而不是出 NaN。VT 法线的 `255/127` 缩放与 Z 符号是另一套打包（`Engine/Shaders/Private/VirtualTextureCommon.ush:945-948`），不要混用。
5. **TBN 不能提前正交化。** `AssembleTangentToWorld` 保留插值后的非正交基以对齐 xNormal 烘焙（`Engine/Shaders/Private/MaterialTemplate.ush:4708-4717`）；只在变换后 `normalize`（`:4287-4289`）。UV 雅可比为零时必须标记切线无效或走 Duff 基，不能 `normalize(zero)`（`Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush:798-826`；`Engine/Shaders/Private/MonteCarlo.ush:13-23`）。
6. **双面翻转与镜像翻面是两件事。** `TwoSidedSign` 已经合成 `CullingSign * DeterminantSign * FacingSign`（`Engine/Shaders/Private/MaterialTemplate.ush:4642-4659`），`WorldNormal *= TwoSidedSign` 只在切线空间法线或双面 SLW 时执行（`:4297-4300`）；镜像已由绕序处理，不能再翻一次。Vulkan/DXC 的 `SV_IsFrontFace` 还有反向特判（`GetFloatFacingSign`，`:4570-4580`），移植时以项目自己的 front/mirror 标志为准。
7. **sRGB 只做一次。** 颜色贴图由硬件 sampler 做 sRGB→线性，`ProcessMaterialColorTextureLookup` 原样返回（`Engine/Shaders/Private/MaterialTexture.ush:144-147`）；VT 打包的 BaseColor 才在 shader 内 `sRGBToLinear`（`Engine/Shaders/Private/VirtualTextureCommon.ush:988-992`）。写入 sRGB 编码的 GBuffer 时，compute 路径要显式 `LinearToSrgb`（`Engine/Shaders/Private/ComputeShaderOutputCommon.ush:89-94`），消费时只解码一次。法线/ORM/遮罩是线性数据（`Engine/Shaders/Private/MaterialTexture.ush:227-234` 的 `SAMPLERTYPE_Normal` 才走 `UnpackNormalMap`）。
8. **Metallic/Specular/BaseColor 必须饱和。** `GetMaterialBaseColor/Metallic/Specular/Roughness/Anisotropy` 都 `saturate`/`clamp`（`Engine/Shaders/Private/MaterialTemplate.ush:3751-3806`）。Metallic > 1 会使 `BaseColor - BaseColor*Metallic` 变成负漫反射；Specular > 1 会使 F0 > 0.08。从 8-bit GBuffer 解码通常自动在范围，但 `CustomData`/材质参数直传路径必须自己保证。Metallic=1 时 `DiffuseColor` 精确为 0、`SpecularColor = BaseColor`；BaseColor/Metallic 都在 [0,1] 时不会产生负能量。若开启 §4.5 的补偿，F0=BaseColor 会进入 `W` 与 `E`；F0=1 时 `W * E.x = (1 + (1-E.x)/E.x) * E.x = 1`，白炉闭合（`Engine/Shaders/Private/ShadingEnergyConservationTemplate.ush:57-62`）。不要因为“金属不漫反射”就跳过 `DiffuseColor` 的置零，或给金属额外加一份漫反射能量。
9. **Specular=0 是合法的，且会关闭掠射 Fresnel。** `F_Schlick` 的 `saturate(50*Spec.g)` 同时承担“微遮挡”与“specular show flag”；`SpecularColor=0` 时第二项为 0（`Engine/Shaders/Private/BRDF.ush:599-603` 的注释专门说明这一点）。不要把 `saturate(50*F0)` 误写成 `saturate(50*F0)+0.04`。
10. **能量守恒的默认状态。** 老材质默认 `USE_ENERGY_CONSERVATION=0`（`Engine/Shaders/Private/ShadingEnergyConservation.ush:5-20`），所以默认 `DefaultLitBxDF` 的 `ComputeEnergyPreservation/Conservation` 实际是恒等；解析拟合只在 `==2`（非默认）。Maho 若要“白炉闭合”必须显式开一个等价开关，并把这个状态写进材质/视图契约；不要以为 UE 默认就在补偿多次散射。
11. **AO 的种类别混。** 材质 AO → 间接漫反射 `AOMultiBounce(BaseColor, DiffOcclusion)`；镜面 → `AOMultiBounce(SpecularColor, SpecOcclusion)` 或延迟反射的 `GBufferAO * AmbientOcclusion` 再 `GetSpecularOcclusion`；直接光阴影来自 `FShadowTerms`（`:104-149,459-460`），不是材质 AO 的简单复制。`GBufferAO` 存的是 `AOMultiBounce(Luminance(SpecularColor), SpecOcclusion).g`，不是原始 `MaterialAO`（`Engine/Shaders/Private/BasePassPixelShader.usf:1379-1380`）。
12. **两片半球照度不能当镜面辐射度。** Maho 的 `Indirect.Evaluate` 输出的是照度 `E = π[U*(1+N.y)/2 + D*(1-N.y)/2]`（`docs/RENDER_INDIRECT_LIGHTING.md:13`）；镜面需要的是方向辐射度（做 `EnvBRDF` 乘法的对象）。直接用 `E * EnvBRDF` 会多出 π 且丢失方向性。漫反射才用 `E * DiffuseAlbedo / PI`。
13. **`N·L` 只能乘一次。** UE 的 `DefaultLitBxDF` 内部乘 `Falloff * NoL`（`Engine/Shaders/Private/ShadingModels.ush:309,325`）；Maho 现有 `dlTerm` 已经把余弦乘进 `factor`（`KDirectLightGlsl.glsl:77-80,82`）。若直接拿现有 `sun/local` 和再套 `EvaluateBxDF`，会双乘余弦。要么把直接光改为“提供未乘余弦的灯色与衰减，BSDF 内部乘 NoL”，要么保留现有余弦并把 BRDF 的 `(Falloff*NoL)` 去掉；前者与 UE 一致，且能给叶片透射保留 `-NoL` 信息。
14. **镜面/透射的阴影项不同。** 直接表面乘 `SurfaceShadow`，透射乘 `TransmissionShadow`（`Engine/Shaders/Private/DeferredLightingCommon.ush:459-460`）；ClearCoat/金属吸收在 `Lighting.Specular` 内、再由调用方统一乘阴影。Maho 若只有一条阴影，需在契约中明确“叶片透射是否受表面阴影遮挡”，不要悄悄乘同一个阴影。
15. **Emissive 在光照后加，且有上限。** `Color += Emissive`（`Engine/Shaders/Private/BasePassPixelShader.usf:1767-1769`）且 `min(..., MaterialMaxEmissiveValue)`（`:2707`）。不要把 Emissive 混进 `DiffuseColor` 后再乘 AO/BRDF。
16. **用 `-min(-x,0)` 做 NaN 清理时要知道依赖 HW 的 min/max 语义。** UE 注释（`Engine/Shaders/Private/ReflectionEnvironmentPixelShader.usf:279-280`）说明这是 NaN→0；在 GLSL 上 `min(NaN,0.0)` 的结果不保证同 HLSL 一致。移植建议用显式 `isnan/isinf` 判断或 `max(x, 0)` 加有限性检查（本仓库现有 indirect 路径已用 `ilEnergy`/`lgFinite` 显式检查，可复用其风格）。

## 6. 对 MahoEngine2 GPU-Driven 管线的落地裁剪建议

### 6.1 现状与真正的缺口

- 现在 `Surface.Sample` 只做纹理角色采样与反馈，不产出材质值（`KSurfaceShadeMainGlsl.glsl:52-79`）。
- Direct 只产出 `sun/local` 两个三通道 **N·L 加权照度和**（`KDirectLightGlsl.glsl:77-82`；`KDirectEvaluateGlsl.glsl:41-84`）。
- Indirect 只产出两片常值半球的 **漫反射照度**（`KIndirectEvaluateGlsl.glsl:89-108`）。
- 因此：**没有材质响应 pass；没有每灯 `(N,V,L)`；没有方向辐射度输入**。要正确实现 GGX 直接镜面与 PBR 间接镜面，这三项都必须补齐，不能用“把照度再乘一个系数”替代。

### 6.2 建议的最小闭环（按依赖顺序）

1. **新增 `MaterialGBuffer` pass（位于 Surface.Consume 之后、Direct/Indirect 之前）。**
   - 输入：8-word surface（世界位置/未翻转法线/UV 导数/flags/材质身份）与已驻留的纹理角色。
   - 做：BaseColor/Albedo、ORM 或独立 roughness/metallic/AO、NormalMap 解码 + `TransformTangentNormalToWorld` + 双面翻转、F0/Diffuse 派生、Emissive；按 §3.4 写 5-word GBuffer。
   - 保留现有 surface 记录不可变（它是校验/证据链）；`Direct`/`Indirect` 改为读 GBuffer 的 N/材质。不要在同一次 pass 里既采样又着色，否则材质会被两个消费者重复求值。
   - 材质求值只做一次；法线贴图后的最终 N 写 GBuffer，直接/间接/反射全部用同一 N。对应 UE：`GBuffer.WorldNormal` 是翻转后的值（`Engine/Shaders/Private/MaterialTemplate.ush:4297-4300`），光照读同一份（`Engine/Shaders/Private/DeferredLightingCommon.ush:334`）。
2. **Direct 改为“读 GBuffer、逐灯求 BRDF”，不再只消费照度和。**
   - 每盏灯保留 `L`（单位方向）、灯色、距离/锥窗/衰减、阴影；`V=-CameraVector`；`NoL=max(0,dot(N,L))`（`Engine/Shaders/Private/DeferredLightingCommon.ush:333-341,377`）。
   - 用 §4.3/§4.4 的流程计算漫反射 + 镜面；`Falloff * NoL` 只乘一次（在 BSDF 内，对应 `Engine/Shaders/Private/ShadingModels.ush:309,325`）。
   - 光源列表已经按 tile 组织；把灯色/衰减/阴影与 GBuffer 的读取合并到同一个循环，避免为了 BRDF 再保存一份逐灯的照度和。
   - 若暂时不能改 light grid，至少必须保留**未加权余弦的灯色与衰减**，以及对叶片的“逆光”信息；现有 `dlTerm` 的 `factor` 把余弦并进去后不可逆。
3. **Indirect 分成漫反射与镜面两条**：
   - 漫反射：`E * DiffuseColor / PI * AOMultiBounce(BaseColor, DiffOcclusion)`（`Engine/Shaders/Private/BasePassPixelShader.usf:1486` 的结构，`E` 为现有半球照度）。
   - 镜面：需要辐射度。当前环境只有 `U/D` 两片常值半球（`docs/RENDER_INDIRECT_LIGHTING.md`），可先用“按反射方向选半球（或按 `R.y` 混合）的辐射度 × `EnvBRDFApprox(F0,Roughness,NoV)` × 材质 AO/镜面遮挡”作为**明确标注的 fallback**；它没有方向性捕获、没有粗糙度卷积（除 EnvBRDF 近似外），掠射和近地平处误差最大。若要最终形态，应扩展输入为环境立方体/反射捕获/探针，而不是继续调 fallback 常数。将这条缺口写进执行单与单测报告。
   - AO：遵循 UE 的“间接漫反射用 multi-bounce（BaseColor），间接镜面用 multi-bounce（SpecularColor）/GetSpecularOcclusion”；`GetSpecularOcclusion` 的 `pow(NoV+AO, Roughness²)-1+AO` 可直接移植（`Engine/Shaders/Private/ReflectionEnvironmentShared.ush:131-134`）。
4. **能量守恒开关显式化。** 如果目标是 UE 老材质默认观感，保持 `W=1`（不做多次散射补偿）；如果要白炉闭合，按 §4.5 接入解析拟合，并注明它是 `USE_ENERGY_CONSERVATION==2` 的实验分支（UE 默认是 LUT 分支），且 `DiffuseEnergyLookup` 目前返回 1。CPU 侧 `IMaterial.h` 已有 `EvaluateMaterialEnvBrdfApprox`/`EvaluateMaterialMultiScatterCompensation`/`EvaluateMaterialDggx` 的等价实现，GPU 侧应与之逐位对照，避免第二套数学。
5. **先 DefaultLit，再 TwoSidedFoliage，最后 ClearCoat。**
   - `SubsurfaceFoliage` 已在项目材质枚举中（`MaterialTypes.h:113`）；透射是独立累加项，需要保留 `Scatter/WrapNoL` 的每灯求值与 TransmissionShadow 语义（`Engine/Shaders/Private/ShadingModels.ush:816-833`；`Engine/Shaders/Private/DeferredLightingCommon.ush:459-460`）。**不要**把叶片透射做成“反向着色再 clamp”。
   - ClearCoat 在本仓库是 DefaultLit 的层栈（`MaterialTypes.h:111`），而不是独立 shading model；如果做，只需额外 4 个 half 的 CustomData，不要为此重做整套 GBuffer。其 F0=0.04、IOR 1.5、`FresnelCoeff = preservation²`、金属吸收透射是 UE 特定语义（§4.7），移植时保持原常数与层次顺序。
   - 其余模型（Hair/Eye/SubsurfaceProfile/SLW/Substrate）不建议在本轮 GBuffer 里占字段；缺省为 DefaultLit，保持紧凑。
6. **数值与测试（R15 / 数值稳定性）**：
   - 单测覆盖：Roughness ∈ {0, 0.02, 0.5, 1}、NoV/NoL ∈ {0, 1e-5, 1}、Metallic/Specular ∈ {0, 1}、F0=0/0.04/1 的 white-furnace；AOMultiBounce 在 AO ∈ {0,1} 的端点（AO=0 时多项式乘以 AO 后为 0、`max(0,0)=0`；AO=1 时 `max(1, ...)=1`）；八面体 normal 16:16 编解码往返（`Engine/Shaders/Private/OctahedralCommon.ush:18-34`）；sRGB 编解码往返（`Engine/Shaders/Private/GammaCorrectionCommon.ush:37-52`）；`D_GGX` 在 a2=0/NoH=1 的有限性；`Init` 在 VoL=-1 的有限性；叶片 `-NoL` 透射（N·L<0 仍出能量）；clear coat coverage 0/1 的两层能量和与 `FresnelCoeff`；背景/无有效法线像素保持零；`isnan/isinf` 注入。
   - 输出必须与 CPU 参考公式（`IMaterial.h`）在给定的 sRGB/NormalMap 输入下对齐；不要以“看起来更亮/更暗”验收。
   - 纹理采样应使用 surface 的解析 UV 导数（Maho 已有 `dx/dy`），与 UE compute 路径的解析导数策略一致；若未来加入需要屏幕 ddx/ddy 的算子，必须走 quad 并以写掩码限制导出（`Engine/Shaders/Private/ComputeShaderOutputCommon.ush:180-227`），不能把有导数的材质塞进 pixel 分箱。

### 6.3 不建议照搬的 UE 部分

- 不需搬运 `FGBufferData` 的全部 34 个字段、`GBufferE/GBufferF`、velocity GBuffer、SubsurfaceProfile/Eye 的 checkerboard 重组合；Maho 当前数据模型没有这些输入。
- 不需要 `SphereMaxNoH`/`RectGGXApproxLTC`/面积光 LTC，除非后续引入面光源；点/方向光 `SphereSinAlpha=0` 时这些分支不生效（`Engine/Shaders/Private/BRDF.ush:85`）。
- 不需要 `USE_ENERGY_CONSERVATION` 的 LUT 纹理绑定；没有 LUT 时只能走解析分支并承担其精度/WIP 状态（`Engine/Shaders/Private/ShadingEnergyConservation.ush:46-49`）。
- 不需要 `Nanite` 的逐像素属性重解码/分箱架构——Maho 的可见性→surface→sample 链路已有等价物，见 [表面重建](RENDER_SURFACE_RESOLVE.md) 与 [Nanite 调度蒸馏](RenderSurfaceResolveBatch_UE56_DISTILL.md)；本轮只借用其“材质求值一次、分消费者读紧凑记录”的分层与 §4 的数学。

## 7. 一页索引（按复用优先级）

| 优先级 | 内容 | 立即复用位置 |
| --- | --- | --- |
| P0 | `ComputeF0`/`ComputeDiffuseAlbedo`/微遮挡 | `Engine/Shaders/Private/ShadingCommon.ush:160-189` |
| P0 | `D_GGX`/`Vis_SmithJointApprox`/`F_Schlick`/`Diffuse_Lambert` | `Engine/Shaders/Private/BRDF.ush:177-180,284-288,346-352,376-383` |
| P0 | `DefaultLitBxDF` 的能量项与流程 | `Engine/Shaders/Private/ShadingModels.ush:248-341` |
| P0 | `UnpackNormalMap` + Z 重建 + 变换后归一化 | `Engine/Shaders/Private/Common.ush:1759-1772`；`Engine/Shaders/Private/MaterialTemplate.ush:4177-4180,4287-4300` |
| P0 | `AOMultiBounce` | `Engine/Shaders/Private/DeferredShadingCommon.ush:1287-1294` |
| P1 | `EnvBRDFApprox`（无 LUT） | `Engine/Shaders/Private/BRDF.ush:583-604` |
| P1 | `GetSpecularOcclusion`/反射 mip/off-specular | `Engine/Shaders/Private/ReflectionEnvironmentShared.ush:16-39,125-134` |
| P1 | 延迟反射环境的能量项/AO/ClearCoat 分层/NaN 清理 | `Engine/Shaders/Private/ReflectionEnvironmentPixelShader.usf:132-281` |
| P1 | `TwoSidedBxDF` 的 WrapNoL/Scatter | `Engine/Shaders/Private/ShadingModels.ush:816-833` |
| P2 | ClearCoat 双层与折射上下文 | `Engine/Shaders/Private/ShadingModels.ush:369-402,404-622`；`Engine/Shaders/Private/BRDF.ush:706-741` |
| P2 | 解析多次散射补偿（标注实验） | `Engine/Shaders/Private/ShadingEnergyConservation.ush:54-67`；`Engine/Shaders/Private/ShadingEnergyConservationTemplate.ush:46-64` |
| P2 | 八面体法线编解码 | `Engine/Shaders/Private/OctahedralCommon.ush:18-34` |
| P3 | 各向异性、面积光近似、Burley/Chan、FullyRough | `Engine/Shaders/Private/BRDF.ush:182-266,523-548`；`Engine/Shaders/Private/ShadingModels.ush:151-190`；`Engine/Shaders/Private/BRDF.ush:621-637` |
