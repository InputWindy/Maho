# UE 5.6 GTAO（Horizon Search / Spatial Denoise / Bent Normal 消费）与 Screen-Space Contact Shadows 蒸馏

本文只依据只读语料中的 UE 5.6 源码与 Shader 整理。

- 语料根：`Engine/Shaders`、`Engine/Source/Runtime/Renderer`、`Engine/Source/Runtime/Core/Public/Math`（只读）。
- 路径一律写作 `Engine/...` 相对路径；行号对应本次语料快照。
- 每条公式 / 常量 / 字段 / Pass 顺序都可在所标行号处复核；凡属“由代码推出”的结论均显式标注。

---

## 0. 命名核对与语料边界（先读，避免按记忆找错文件）

| 任务里提到的名字 | 语料中的实际情况 |
| --- | --- |
| `Engine/Shaders/Private/GTAOCommon.ush` | **不存在**。UE 5.6 的 GTAO 主体直接写在 `Engine/Shaders/Private/PostProcessAmbientOcclusion.usf`（约 `:538-1580`）。 |
| `AmbientOcclusionCommon.ush` | **不存在**。共享 HZB/SSAO 数学在 `Engine/Shaders/Private/PostProcessAmbientOcclusionCommon.ush`。 |
| `ScreenSpaceAmbientOcclusion.usf` | **不存在**。 |
| `ContactShadows.usf` / `ScreenSpaceRayCast.ush` | **不存在**。屏幕空间阴影射线是 `Engine/Shaders/Private/ScreenSpaceShadowRayCast.ush`；接触阴影的独立 pass 在 `Engine/Shaders/Private/ScreenSpaceShadows.usf`；逐像素内联路径在 `Engine/Shaders/Private/DeferredLightingCommon.ush`。 |
| `IntegrateArc_UniformWeight` / `IntegrateArc_CosWeight` | **语料中无此符号**。UE 5.6 用单一闭式 `ComputeInnerIntegral`（`PostProcessAmbientOcclusion.usf:771-795`）代替两种 arc 积分；它就是 Jimenez 2016 GTAO 的 cosine-weighted 内积分闭式（见 §4.9 的等价性推导）。 |
| GTAO 输出 Bent Normal | **UE 5.6 的 GTAO 只输出标量 AO（`PF_G8`），不输出 Bent Normal**（`PostProcessAmbientOcclusion.cpp:310-318,1136-1149,1231-1244`）。Bent Normal 由 DFAO / Lumen Short-Range AO / 材质 `GetBentNormal` 产出；它们的消费公式（SG 化、天空光、镜面遮蔽）在 §4.14-4.18 单独给出。 |
| `ComputeHorizonSpecularOcclusion` | **不存在**。UE 的镜面遮蔽有两套：Lagarde 式 `GetSpecularOcclusion`（`ReflectionEnvironmentShared.ush:131-134`）与基于 Bent Normal 的锥-锥交 `ApproximateConeConeIntersection`（`SkyLightingShared.ush:9-19,50-56` 与 `Lumen/LumenScreenSpaceBentNormal.ush:41-52`）。 |
| GTAO 默认启用 | **默认关闭**：`r.AmbientOcclusion.Method` 默认 `0`（SSAO），`1` 才是 GTAO（`PostProcessAmbientOcclusion.cpp:89-95`）。且 GTAO 只在非 Forward 路径赋值（`CompositionLighting.cpp:525-528`）。 |

**本报告不可断言的部分**：`FFinalPostProcessSettings` 里 `AmbientOcclusionRadius / FadeDistance / FadeRadius / TemporalBlendWeight` 等的默认值定义在 Engine 模块（不在本次只读范围），本报告只用 Renderer 侧实际读取方式与 CVar 默认值，不臆断那些字段的出厂默认。

### 0.1 路径简写

| 简写 | 完整路径 |
| --- | --- |
| `PPAO.usf` | `Engine/Shaders/Private/PostProcessAmbientOcclusion.usf` |
| `PPAOCommon.ush` | `Engine/Shaders/Private/PostProcessAmbientOcclusionCommon.ush` |
| `Common.ush` / `HZB.ush` | `Engine/Shaders/Private/Common.ush` / `Engine/Shaders/Private/HZB.ush` |
| `PostProcessAmbientOcclusion.cpp` | `Engine/Source/Runtime/Renderer/Private/CompositionLighting/PostProcessAmbientOcclusion.cpp` |
| `CompositionLighting.cpp` | `Engine/Source/Runtime/Renderer/Private/CompositionLighting/CompositionLighting.cpp` |
| `ScreenSpaceShadows.cpp` | `Engine/Source/Runtime/Renderer/Private/Shadows/ScreenSpaceShadows.cpp` |
| `LightRendering.cpp` / `ShadowRendering.cpp` | `Engine/Source/Runtime/Renderer/Private/LightRendering.cpp` / `.../ShadowRendering.cpp` |

---

## 1. 工业实践总览与 UE 5.6 源码索引

### 1.1 GTAO 家族（Shader 侧）

| 元素 | 位置 | 作用 |
| --- | --- | --- |
| `SHADER_QUALITY` → `GTAO_NUMTAPS` / `GTAO_BIASMIPLEVEL` / `GTAO_MAX_PIXEL_SCREEN_RADIUS` | `PPAO.usf:538-563` | 5 档质量：taps = 4/6/8/12/20，bias mip = 2/1/0/0/0，像素半径上限恒 256 |
| `GTAOParams[5]` | `PPAO.usf:566-571` | GTAO 参数数组（详见 §3） |
| `GetNormal` | `PPAO.usf:601-639` | 从 GBuffer 法线或由深度重构视图空间法线（`TakeSmallerAbsDelta` + `cross(Right,Down)`） |
| `SearchForLargestAngleDual` | `PPAO.usf:648-694` | 双侧地平线搜索，**全分辨率深度**版本 |
| `SearchForLargestAngleDual_HZB` | `PPAO.usf:697-768` | 双侧地平线搜索，**HZB + 显式 mip 调度**版本（GTAO 实际使用） |
| `ComputeInnerIntegral` | `PPAO.usf:771-795` | 切片平面内投影法线 + 闭式内积分 |
| `InterleavedGradientNoise`（文件内私有实现） | `PPAO.usf:799-802` | 无帧 id 的 IGN |
| `GetRandomVector` | `PPAO.usf:812-836` | 旋转方向 + 步进相位（含逐帧时间旋转） |
| `GTAOCombinedPSandCS` | `PPAO.usf:845-922` | 搜索 + 内积分合并 pass，多角度平均与距离淡出 |
| `GTAOInnerIntegratePSandCS` | `PPAO.usf:964-1012` | 拆分路径：消费已保存的 2 组地平线角并积分 |
| `HorizonSearchPSandCS` | `PPAO.usf:1054-1121` | 拆分路径：只产出 2 组角（写入 `PF_R8G8`） |
| `NeighbourhoodClamp` / `GTAOTemporalFilterPSAndCS` | `PPAO.usf:1218-1251` / `:1261-1308` | 时域：4 邻居方差裁剪 + 速度一致 History + 重投影 |
| `GTAOUpsamplePSAndCS` | `PPAO.usf:1350-1362` | 4 点 `min` 上采样 |
| `GTAOSpatialFilterCS` | `PPAO.usf:1421-1580` | 双边空间滤波（plane-aware）+ power/intensity 重映射 |

### 1.2 GTAO 家族（C++ 侧）

| 元素 | 位置 | 说明 |
| --- | --- | --- |
| `CVarAmbientOcclusionMethod` | `PostProcessAmbientOcclusion.cpp:89-95` | `0: SSAO（默认） / 1: GTAO` |
| `CVarGTAOUseNormals` | `:97-103` | 默认 0（用深度重构法线） |
| `CVarGTAOFilterWidth` | `:105-111` | 默认 5 → 5×5；4 → 4×4；3 → 3×3 |
| `CVarGTAOThicknessBlend` | `:113-120` | 默认 0.5 → shader 使用 `1 - t² = 0.75`（`:442-444`） |
| `CVarGTAOFalloffEnd` | `:122-126` | 默认 200.0；注意它在 shader 中**同时充当世界半径**（见 §4.5） |
| `CVarGTAOFalloffStartRatio` | `:128-133` | 默认 0.5，clamp 到 `[0,0.999]` |
| `CVarGTAONumAngles` | `:135-140` | 默认 2，clamp 到 `[1,16]` |
| `CVarGTAOPauseJitter` | `:142-146` | 默认 0；为 1 时把 Frame 置 0 |
| `CVarGTAOUpsample` | `:149-155` | 默认 1 |
| `GetAmbientOcclusionShaderLevel` | `:171-179` | quality% 过 5/25/55/75 得 0..4 档 |
| `FSSAOHelper::GetGTAOPassType` | `:284-308` | 依据 `Method/UseNormals/AsyncCompute` 选 `EAsyncHorizonSearch` / `EAsyncCombinedSpatial` / `ENonAsync` / `EOff` |
| `GetScreenSpaceAOTextureDesc` | `:310-318` | 最终 AO 目标 = `PF_G8`，`FClearValueBinding::White` |
| `FSSAOShaderParameters` / `FGTAOShaderParameters` | `:332-339` / `:410-414` | 参数结构体（§3） |
| `GetSSAOShaderParameters` | `:341-406` | 填充 5 个 `float4` |
| `GetGTAOShaderParameters` | `:416-472` | 填充 5 个 `float4`（旋转表、offsets、thickness、半径、falloff、angles） |
| `GetHZBParametersForAO` | `:476-509` | 取 Furthest HZB 并算 `ScreenPosToHZBUVScaleBias` |
| `FGTAOHorizonSearchAndIntegrateCS` + `AddGTAOHorizonSearchIntegratePass` | `:1084-1179` | 合并 pass，输出 `PF_G8` |
| `AddGTAOInnerIntegratePass` / `AddGTAOHorizonSearchPass` | `:1216-1271` / `:1313-1353` | 拆分路径两段 |
| `AddGTAOTemporalPass` | `:1405-1492` | 时域（输出 `PF_G8`，History 亦 `PF_G8`） |
| `FGTAOSpatialFilterCS` + `AddGTAOSpatialFilter` | `:1496-1611` | 空间滤波，输出 `PF_G8` |
| `CVarGTAODownsample / TemporalFilter / SpatialFilter` | `CompositionLighting.cpp:30-36 / 38-44 / 46-52` | 实际默认 **0 / 1 / 1**（Downsample 的说明文字写 “1: On (default)” 与默认值 0 不一致，以代码值为准） |
| `GetGTAOCommonParameters` | `CompositionLighting.cpp:143-166` | `DownscaleFactor = (Downsample>0)?2:1`；`DownsampledViewRect` |
| `AddPostProcessingGTAOAllPasses` | `CompositionLighting.cpp:220-306` | 合并 pass → Spatial → Temporal → Upsample |
| `AddPostProcessingGTAOAsyncPasses` / `PostAsync` | `CompositionLighting.cpp:171-217` / `:309-...` | 异步分支（Horizon 或 Horizon+Integrate+Spatial 在异步管线） |
| `FAOConfig` / `EGTAOType` | `CompositionLighting.h:54` / `PostProcessAmbientOcclusion.h:28` | 逐视图 GTAO 类型 |

### 1.3 AO 的消费端（间接光 / Bent Normal / 镜面遮蔽）

| 元素 | 位置 |
| --- | --- |
| 采样 `ScreenSpaceAOTexture` → `FScreenSpaceData.AmbientOcclusion` | `DeferredShadingCommon.ush:1180-1190`、`:1274-1284` |
| `AOMultiBounce(BaseColor, AO)`（Jimenez 2016 三次多项式） | `DeferredShadingCommon.ush:1287-1294` |
| `ApplyBentNormal` / `BentNormalAO_ToSphericalGaussian` 的消费 | `BasePassCommon.ush:229-266`；调用点 `BasePassPixelShader.usf:1377-1382` |
| `BentNormalAO_ToSphericalGaussian` 本体 | `SphericalGaussian.ush:192-219` |
| `Hemisphere_ToSphericalGaussian`（参考半球） | `SphericalGaussian.ush:180-189` |
| 天空光漫反射 AO/Bent Normal 合成（`min` 或乘法两种模式） | `SkyLightingDiffuseShared.ush:32-83` |
| 锥-锥交 + DFAO 镜面遮蔽 | `SkyLightingShared.ush:9-19`、`:25-64` |
| Lagarde 式镜面遮蔽 `GetSpecularOcclusion` | `ReflectionEnvironmentShared.ush:131-134`；调用 `ReflectionEnvironmentPixelShader.usf:198-201` |
| Ambient Cubemap 的 AO | `AmbientCubemapComposite.usf:569`（`GBuffer.GBufferAO * AmbientOcclusionTexture`） |
| Lumen Short-Range AO / Bent Normal 生成 | `Lumen/LumenScreenSpaceBentNormal.usf:40-208` |
| Lumen 镜面遮蔽（锥-锥交）+ `Pack/UnpackScreenBentNormal` | `Lumen/LumenScreenSpaceBentNormal.ush:41-52` / `:54-62` |
| DFAO Bent Normal 重建 | `DistanceFieldAOShared.ush:83-104`（含 `BentNormalNormalizeFactor`） |

### 1.4 Screen-Space Contact Shadows

| 元素 | 位置 |
| --- | --- |
| 屏幕空间射线步进内核 `CastScreenSpaceShadowRay` | `ScreenSpaceShadowRayCast.ush:9-65` |
| 独立接触阴影 pass `ScreenSpaceShadowsCS` | `ScreenSpaceShadows.usf:123-152` |
| 接触阴影命中体判定 `GetContactShadowOcclusion` | `ScreenSpaceShadows.usf:92-121` |
| BEND 变体（`BEND_SSS`） | `ScreenSpaceShadows.usf:154-190` |
| 上采样 | `ScreenSpaceShadows.usf:200-209` + `ShadowFactorsUpsampleCommon.ush:14-91` |
| 逐像素内联路径 `ShadowRayCast` / `ApplyContactShadowWithShadowTerms` | `DeferredLightingCommon.ush:65-98` / `:161-235` |
| 入口 `GetShadowTerms` | `DeferredLightingCommon.ush:237-254` |
| 接触阴影投射者判定 `CastContactShadow` | `DeferredShadingCommon.ush:396-403` |
| 灯光数据字段 | `LightData.ush:169-177`；uniform 符号编码 `LightDataUniforms.ush:26-29` |
| Pass 调度 / 参数 | `ScreenSpaceShadows.cpp:84-95`、`:97-130`、`:217-284`、`:286-357`、`:462-526` |
| 灯光侧参数与 CVar | `LightRendering.cpp:157-185`、`:262-290`、`:638-657` |
| 调用时机与 blend 合成 | `ShadowRendering.cpp:2895-2916`、`:674-778` |

---

## 2. 核心架构、管线阶段与数据流图

### 2.1 GTAO 的三种执行形态

```text
r.AmbientOcclusion.Method == 1 (GTAO) 且 非 Forward 且 Levels>0
        │
        ├─ 异步可用 + UseNormals=1 → EAsyncHorizonSearch
        │        Async 管线:  HorizonSearchCS  ──▶ ScreenSpaceGTAOHorizons (PF_R8G8, 2 角度)
        │        Gfx  管线:  GTAOInnerIntegratePS/SpatialFilter/Temporal/Upsample
        │
        ├─ 异步可用 + UseNormals=0 → EAsyncCombinedSpatial
        │        Async 管线:  GTAOCombinedCS ─▶ (可选) GTAOSpatialFilterCS ─▶ ScreenSpaceGTAOHorizons
        │        Gfx  管线:  Temporal / Upsample
        │
        └─ 否则 → ENonAsync（整条 GTAO 栈走 Gfx 管线）
                 GTAOCombinedCS → [SpatialFilter] → [Temporal] → Upsample ─▶ ScreenSpaceAO(PF_G8)
```

依据：`PostProcessAmbientOcclusion.cpp:284-308`、`CompositionLighting.cpp:171-217, 220-306, 309-..., 640-666`。

分辨率与格式（全部由代码事实）：

| 资源 | 格式 | 分辨率 | 依据 |
| --- | --- | --- | --- |
| `ScreenSpaceAO`（最终） | `PF_G8`，Clear = White | 视口全分辨率 | `PostProcessAmbientOcclusion.cpp:310-318` |
| `GTAOCombined` | `PF_G8` | 按 `DownscaleFactor`（1 或 2） | `:1136-1149`、`:160` |
| `GTAOInnerIntegrate` | `PF_G8` | 同上 | `:1231-1244` |
| `GTAOTemporalOutput` | `PF_G8` | 同上 | `:1421-1436` |
| `GTAOFilter` | `PF_G8` | 同上 | `:1550-1558` |
| `ScreenSpaceGTAOHorizons`（拆分路径） | `PF_R8G8`，Clear = White | 半分辨率或全分辨率 | `CompositionLighting.cpp:713-718` |
| History | `PF_G8` | 上次视口尺寸 | `PostProcessAmbientOcclusion.cpp:1438-1467` |

采样器（照抄即可）：Horizon 读取用 `SF_Point, AM_Wrap`（`PostProcessAmbientOcclusion.cpp:1255`）；History 用 `SF_Point, AM_Border`（`:1465`）；Temporal Input / Upsample 用 `SF_Bilinear, AM_Clamp`（`:1461`、`:1659-1660`）。

### 2.2 GTAO 数据流（单像素视角）

```text
Depth(DeviceZ, Reverse-Z) ──ConvertFromDeviceZ──▶ SceneDepth(线性前向深度)
   │
   ├─ ViewSpacePos = ScreenToViewPos(UV, SceneDepth)                 [Common.ush:1720-1727]
   ├─ ViewDir      = normalize(-ViewSpacePos)                        [PPAO.usf:866]
   ├─ Normal       = GetNormal(UV)  ── 有 GBuffer 法线则用，否则深度重构 (PPAO.usf:601-639)
   │
   ├─ 像素半径     PixelRadius = clamp(WorldRadius*FOVScale/ViewZ, [NUMTAPS, 256])   [PPAO.usf:870-876]
   ├─ 步半径       StepRadius  = PixelRadius / (NUMTAPS+1)                          [PPAO.usf:876]
   ├─ 衰减系数     AttenFactor = 2 / WorldRadius²                                   [PPAO.usf:877]
   └─ 随机量       (RandomVec.xy, Offset) ← GetRandomVector(iPos)                    [PPAO.usf:812-836]
                       │
                       ▼  对 Angle = 0..NumAngles-1（默认 2）
              ┌─ 旋转 ScreenDir（Δ = π/NumAngles），Offset = frac(Offset + 0.617)
              │
              ├─ SearchForLargestAngleDual_HZB：双侧 HZB 地平线 → (h1, h2)（弧度）
              │     步偏移 = ScreenDir * max(StepRadius*(i+Offset), i+1)；Y 取反
              │     HZB mip = BIASMIP + (i==2) + (i>3 ? 2 : 0)
              │
              └─ ComputeInnerIntegral：切片平面法线 / 投影法线 / Γ / 半球 clamp → 闭式内积分
                       │
                       ▼
       AO = mean(Sum) * 2/π ；然后 lerp(AO, 1, saturate(SceneDepth*InvFadeRadius + FadeBias))
                       │
        [可选 SpatialFilter] 分区 20×12 LDS 双边滤波；SumAO *= π/2；power/intensity 重映射
        [可选 TemporalFilter] 4 邻居方差裁剪 + 速度一致 History
        [Upsample] 4 点 min
                       ▼
                  ScreenSpaceAO (PF_G8)  ──▶ 间接光 / 反射环境 / 天空光消费（§4.14-4.18）
```

### 2.3 Contact Shadows 的两条实现路径

```text
路径 A（独立 pass，写进 Light Attenuation / ScreenShadowMaskTexture）
  ShadowRendering.cpp:2910-2915  仅方向光且 DynamicShadowMapChannel != -1 时调用
        │
        ├─ RenderScreenSpaceShadows( ..., ScissorRect, ..., ScreenShadowMaskTexture )
        │     [ScreenSpaceShadows.cpp:286-357]
        │     每个 View：
        │       对 2×2 降采样后的每像素：
        │         SceneDepth ← CalcSceneDepth(UV)
        │         WorldPos   ← WorldPosFromClip(ScreenPos*SceneDepth, SceneDepth)
        │         ActualLength = ContactShadowLength * (InWS ? 1 : GetScreenRayLengthMultiplier(SceneDepth).y)
        │         Dither = InterleavedGradientNoise(pixel+0.5, StateFrameIndexMod8)
        │         HitDist = CastScreenSpaceShadowRay(WorldPos, LightDirection, ActualLength,
        │                                             8 steps, Dither, 2.0f, false, HitUV)
        │         Result = HitDist>0 ? 1 - GetContactShadowOcclusion(HitUV) : 1
        │         写 float2(Result, SceneDepth) 到 PF_G16R16F
        │
        ├─ Upsample：双线性 + 深度权重（ShadowFactorsUpsampleCommon.ush:37-90）
        │     输出 EncodeLightAttenuation(4 通道同值) 写 ScreenShadowMaskTexture，
        │     BlendState 由 GetBlendStateForProjection 给出：
        │     延迟路径 = `CW_BA, BO_Min`（即与 CSM/DF 阴影 **取 min** 合成）
        │     [ShadowRendering.cpp:745-774、ScreenSpaceShadows.cpp:249-258]

路径 B（逐像素内联，DeferredLighting 中直接调用）
  GetShadowTerms [DeferredLightingCommon.ush:237-254]
     ├─ GetShadowTermsBase（CSM/VSM/静态阴影）
     └─ ApplyContactShadowWithShadowTerms [DeferredLightingCommon.ush:161-235]
           ContactShadowLength = LightData.ContactShadowLength * (InWS ? 1 : ScreenRayLenScale)
           if (ContactShadowLength > 0):
               HitDist = ShadowRayCast(WorldPos, L, Length, 8, Dither, bHairNoShadowLight, Hit)
               if HitDist>0:  Occ = HitCast ? CastingIntensity : NonCastingIntensity
                              ContactShadow = 1 - Occ
                              SurfaceShadow *= ContactShadow ; TransmissionShadow *= ContactShadow
```

两条路径的压缩/降采样尺寸：`GetBufferSizeForScreenSpaceShadows` = 场景纹理尺寸 `DivideAndRoundDown(2)`（`ScreenSpaceShadows.cpp:84-95`），tile = 8×8（`:84-85`）。

---

## 3. 关键数据结构、输出布局与 Uniform 布局

### 3.1 `GTAOParams[5]`（`PPAO.usf:566-571` 的注释是权威布局）

| 索引 | 分量 | 值来源（C++） |
| --- | --- | --- |
| `[0]` | `.x/.y` 时间旋转 cos/sin | `Rots[Frame%6] * PI/360` 的 `SinCos`（`PostProcessAmbientOcclusion.cpp:430-437`） |
| `[0]` | `.z` | `Offsets[(Frame/6)%4] * 0.25`（`:439`） |
| `[0]` | `.w` | `Offsets[Frame%4]`（**:shader 中未读取**，grep 证实） |
| `[1]` | `.y` Thickness | `clamp(1 - t*t, 0, 0.99)`，t 默认 0.5 → **0.75**（`:442-444`） |
| `[1]` | `.x` FrameNumber | 写入但 shader GTAO 分支不读取 |
| `[2]` | 目标尺寸与倒数 | `FVector4f(Fx, Fy, 1/Fx, 1/Fy)`（`:447-449`）；Compute 版用它算 `PixelCenter * GTAOParams[2].zw` |
| `[3]` | `.x/.y/.z/.w` | `FallOffStart, FallOffEnd, FallOffScale, FallOffBias`（`:452-461`）；**shader 只读 `.y` 当 `WorldRadius`**（`PPAO.usf:868,1075`），其余 3 个未被读取 |
| `[4]` | `.x` | `Settings.AmbientOcclusionTemporalBlendWeight`（`:469`，注意 `:463` 算出的 clamp 值 `TemporalBlendWeight` 没被使用，实际传入未 clamp 的原值） |
| `[4]` | `.y` NumAngles | clamp 到 `[1,16]`（`:465`） |
| `[4]` | `.z/.w` | `Sin(PI/NumAngles)`, `Cos(PI/NumAngles)`（`:466-467`） |

硬编码表：`Rots[6] = {60,300,180,240,120,0}`，乘 `PI/360` 后实际得到 0°/30°/60°/90°/120°/150° 六个朝向；`Offsets[4] = {0.1,0.6,0.35,0.85}`（`:430-433`）。

### 3.2 `ScreenSpaceAOParams[5]`（`PPAOCommon.ush:8-13` 的注释给出语义）

| 索引 | 语义 | 实际填法（`PostProcessAmbientOcclusion.cpp:396-400`） |
| --- | --- | --- |
| `[0]` | Power, Bias, 1/Distance, Intensity | `AmbientOcclusionPower`, `Bias/1000`, `1/max(AmbientOcclusionDistance_DEPRECATED, KINDA_SMALL_NUMBER)`, `AmbientOcclusionIntensity` |
| `[1]` | `ViewportUVToRandomUV.xy`, `AORadiusInShader`, `Ratio` | 见 `:350-373` |
| `[2]` | `ScaleToFullRes`, `InvThreshold`, `ScaleRadiusInWorldSpace`, `MipBlend` | `:398` |
| `[3]` | 时间随机偏移 `.xy`, `StaticFraction`, `.w = InvTanHalfFov` | `:399`；`:376` 取 `View.ViewMatrices.GetInvTanHalfFov().X` |
| `[4]` | `.x=InvFadeRadius`, `.y=FadeBias`, `.z=HzbStepMipLevelFactor`, **`.w=AmbientOcclusionFadeDistance`** | `:400`；`.w` 被 GTAO 用作“天空/远平面”阈值（`PPAO.usf:858,971,1065`） |

`InvFadeRadius = 1/max(1, AmbientOcclusionFadeRadius)`，`FadeBias = -(AmbientOcclusionFadeDistance - FadeRadius) * InvFadeRadius`（`:380-382, 400`）。因此完全展开后的淡出即 `saturate((SceneDepth - FadeDistance + FadeRadius) / FadeRadius)`。

### 3.3 HZB 参数

- `FHZBParameters.ScreenPosToHZBUVScaleBias`（Shader 声明 `HZB.ush:31`），由 `GetHZBParametersForAO` 填充（`PostProcessAmbientOcclusion.cpp:476-509`）：GTAO 走 `else` 分支，`Scale = InputTextureSize / (2 * HZBMipmap0Size)`，`Bias = 0`（`:491-500`）。读取链路：`GetHZBDepth(UV, Mip)` → `ApplyScreenTransform(UV, ScreenPosToHZBUVScaleBias)` → `Texture2DSampleLevel(HZBTexture, HZBSampler, HZBUV, MipLevel)` → `ConvertFromDeviceZ`（`PPAOCommon.ush:33-38`）。
- HZB 采样器：`SUPPORTS_INDEPENDENT_SAMPLERS` 时 `HZBSampler = GlobalPointClampedSampler`（`HZB.ush:38-42`）。
- AO 用的是 **Furthest HZB**（`EHZBType::FurthestHZB`，`PostProcessAmbientOcclusion.cpp:478`）。

### 3.4 Contact Shadows 参数

`FScreenSpaceShadowsCS::FParameters`（`ScreenSpaceShadows.cpp:102-114`）：
`RWTexture2D<float2> RWShadowFactors | View | SceneTextures | StencilTexture(SRV,uint2) | LightDirection(FVector3f) | ContactShadowLength(float) | bContactShadowLengthInWS(uint32) | ContactShadowCastingIntensity | ContactShadowNonCastingIntensity | ScissorRectMinAndSize(FIntRect) | DownsampleFactor(uint32)`。
上采样 PS 额外：`ShadowFactorsTexture/Sampler`、`ShadowFactorsUVBilinearMax`、`OneOverDownsampleFactor`（`:185-193`）。
BEND 变体额外：`ContactShadowIntensityFadeStart/OneOverLength`、`SurfaceThickness`、`InvDepthTextureSize`、`LightCoordinate`、`WaveOffset`、`OutputTexture`（`:137-156`、`ScreenSpaceShadows.usf:73-80`）。

灯光侧字段（`LightData.ush:169-177`）：`ContactShadowLength`、`ContactShadowCastingIntensity`、`ContactShadowNonCastingIntensity`、`ContactShadowLengthInWS`。符号编码：`LightDataUniforms.ush:26-28` 用 **负号** 表示“世界空间单位”（`ContactShadowLength < 0 → InWS=true`，长度取绝对值）；`LightRendering.cpp:652-654` 写 uniform 时按 `bInWS ? -1 : +1` 置号。默认值来自 `LightRendering.cpp:640-642`：`Length=0`、`CastingIntensity=1.0`、`NonCastingIntensity=0.0`。

屏幕空间单位的补偿：`LightRendering.cpp:285-289` 在 `!bInWS` 时把长度 `*= 2.0f`（注释说明是为兼容引入 `View.ClipToView[1][1]` 乘法之前的观感）。真正换算在 shader：`GetScreenRayLengthMultiplierForProjectionType(SceneDepth).y`（`Common.ush:1567-1570`，`View.ScreenRayLengthMultiplier.xy*SceneDepth + .zw`）。

UA 目标：`PF_G16R16F`（`ScreenSpaceShadows.cpp:298-300`），`x = shadow factor`、`y = SceneDepth`（`ScreenSpaceShadows.usf:151`），供上采样做深度权重。

### 3.5 参考：`PostProcessAmbientOcclusion` 的共享签名

- `LookupDeviceZ(UV)`：Point 深度采样（`SceneTexturesCommon.ush:74-93`）。
- `ConvertFromDeviceZ(DeviceZ)`：透视 `DeviceZ*I0 + I1 + 1/(DeviceZ*I2 - I3)`（`Common.ush:1427-1443`，含平台分支）。
- `ScreenToViewPos(UV, SceneDepth)`：`float3(GetScreenPositionForProjectionType(ProjViewPos, SceneDepth), SceneDepth)`，透视时 xy 乘 SceneDepth（`Common.ush:1720-1727`、`:1548-1553`）。

---

## 4. 可复用复杂数学工具与算法清单

> 复用级别：`direct-port` = 纯数学、零引擎依赖、可逐行等价移植；`adapt-interface` = 公式可复用但输入来自不同抽象；`reference-only` = 仅作对照/消费端语义参考。

### 4.1 深度 → 线性深度、屏幕 → 视图空间（`adapt-interface`）

- 位置：`Common.ush:1409-1422`（`ConvertToDeviceZ`）、`:1427-1443`（`ConvertFromDeviceZ`）、`:1548-1553`（`GetScreenPositionForProjectionType`）、`:1720-1727`（`ScreenToViewPos`）。
- 公式（透视）：

```hlsl
// PPAO.usf 使用的组合
SceneDepth   = ConvertFromDeviceZ(DeviceZ);                 // 前向线性深度（UE 视空间 -Z 方向取正）
ViewSpacePos = float3(GetScreenPositionForProjectionType(UV*View.ScreenToViewSpace...), SceneDepth);
// ScreenToViewPos 内部：
ProjViewPos.x = UV.x * View.ScreenToViewSpace.x + View.ScreenToViewSpace.z;
ProjViewPos.y = UV.y * View.ScreenToViewSpace.y + View.ScreenToViewSpace.w;
return float3(GetScreenPositionForProjectionType(ProjViewPos, SceneDepth), SceneDepth);
```

- 移植注意：UE 的 `InvDeviceZToWorldZTransform` 是 `CreateInvDeviceZToWorldZTransform()` 生成的引擎专用打包，**不要照搬**；MahoEngine2 已有自己的 Reverse-Z 对（`z = DepthB - p.z*DepthA`；重构 `d = DepthB/(depth + DepthA)`，见 `KDepthReceiverGlsl.glsl`）。两边的设备 Z 都是“近=1、远=0”，因此本报告里所有“比较/取反/阈值”的符号约定可直接复用，只有数值变换换成 Maho 的那一对。
- UE 与 Maho 的视图空间都是 `z = 线性深度、正前向`（`ScreenToViewPos` 返回 `z = SceneDepth`），所以 `ViewDir = normalize(-ViewSpacePos)` 两边完全一致，无需换手性。

### 4.2 屏幕空间射线长度换算（`adapt-interface`）

```hlsl
// Common.ush:1567-1570
float2 GetScreenRayLengthMultiplierForProjectionType(float SceneDepth)
{ return View.ScreenRayLengthMultiplier.xy * SceneDepth + View.ScreenRayLengthMultiplier.zw; }
```

用途：把“屏幕空间相对长度”换成世界单位（接触阴影，`DeferredLightingCommon.ush:174,179`、`ScreenSpaceShadows.usf:137-138`）。Lumen 里同类用法是 `MaxScreenTraceFraction * 2.0 * ...(SceneDepth).x`（`Lumen/LumenScreenSpaceBentNormal.usf:60`）。正交投影下用 `.zw` 常量项，透视下主要靠 `.xy*SceneDepth`；Maho 需要用 `FView` 换算（等价量：`SceneDepth * (2/tanHalfFov)/Height` 之类），这一点在 §6 给出做法。

### 4.3 Interleaved Gradient Noise（`direct-port`）

- 通用版：`RandomInterleavedGradientNoise.ush:11-18`

```hlsl
float InterleavedGradientNoise(float2 uv, float FrameId)
{
    uv += FrameId * (float2(47, 17) * 0.695f);
    const float3 magic = float3(0.06711056f, 0.00583715f, 52.9829189f);
    return frac(magic.z * frac(dot(uv, magic.xy)));
}
```

- GTAO 文件内私有版（**无帧项**，接收像素坐标）：`PPAO.usf:799-802`

```hlsl
float InterleavedGradientNoise(float2 iPos)
{ return frac(52.9829189f * frac((iPos.x * 0.06711056f) + (iPos.y * 0.00583715f))); }
```

- 移植注意：GTAO 版没有帧 ID，逐帧去噪完全靠 `GTAOParams[0]` 的时间旋转/偏移；接触阴影版用的是带 `View.StateFrameIndexMod8` 的通用版（`ScreenSpaceShadows.usf:140`）。两者不要混用。

### 4.4 GTAO 随机方向 + 步进相位（`direct-port`）

`PPAO.usf:812-836`（`GetRandomVector`）：

```hlsl
iPos.y = 16384 - iPos.y;                       // 变相打散空间相关性
float GradientNoise = InterleavedGradientNoise(float2(iPos));
float2 RandomTexVec = float2(cos(GradientNoise*PI), sin(GradientNoise*PI));
float ScaleOffset = (1.0/4.0) * ((iPos.y - iPos.x) & 3);   // {0,.25,.5,.75}
RandomVec.xy = 旋转 RandomTexVec by (TemporalCos, -TemporalSin / TemporalSin, TemporalCos);
RandomVec.z  = frac(ScaleOffset + GTAOParams[0].z);
```

多角度循环（`PPAO.usf:892-904`）：每次用 `(SinDeltaAngle, CosDeltaAngle)` 把 `ScreenDir` 旋转 `Δ = π/NumAngles`，并 `Offset = frac(Offset + 0.617)`。

### 4.5 屏幕空间半径、步半径、距离衰减、厚度（`direct-port`）

`PPAO.usf:868-877`：

```hlsl
const float WorldRadius = GTAOParams[3].y;                 // 即 r.GTAO.FalloffEnd（默认 200）
float InvTanHalfFov = ScreenSpaceAOParams[3].w;
float FOVScale      = AOSceneViewport_Extent.y * InvTanHalfFov;
float WorldRadiusAdj= WorldRadius * FOVScale;
float PixelRadius   = max(min(WorldRadiusAdj / ViewSpacePos.z, 256.0), (float)GTAO_NUMTAPS);
float StepRadius    = PixelRadius / ((float)GTAO_NUMTAPS + 1);
float AttenFactor   = 2.0 / (WorldRadius * WorldRadius);
```

- 世界半径取 `GTAOParams[3].y` 这一点是**非平凡事实**：`FallOffStart/Scale/Bias` 在 5.6 的 GTAO shader 中未被读取（只有 `.y` 被读）。
- `AttenFactor` 的物理含义：样本距离平方小于半径时 `FallOff<1`（`saturate(LenSq * AttenFactor)`，`PPAO.usf:740,754`），距离判据与半径一致。
- 400-unit 归一化：`GetSSAOShaderParameters` 中当 `AmbientOcclusionRadiusInWS == false` 时半径先除 400（`PostProcessAmbientOcclusion.cpp:361-366`）——这是 SSAO 遗留语义，GTAO 的实际半径来自 `FalloffEnd`，移植时不要把两条混起来。
- 厚度：`Thickness = GTAOParams[1].y`（`PPAO.usf:705`），在“未超过最佳角”分支执行 `lerp(Ang, BestAng, Thickness)`（`:746,760`）。默认值 `1 - 0.5² = 0.75`：越大越偏向旧最佳值，即越不容易被薄物体压暗（与 CVar 注释 `Bigger values lead to reduced occlusion` 一致）。

### 4.6 双侧地平线搜索（`direct-port`）

`PPAO.usf:697-768`（HZB 版，实际生效的实现）：

```hlsl
float2 BestAng = float2(-1,-1);
for (uint i = 1; i < NumSteps+1; i++) {
    float fi = (float)i;
    float2 UVOffset = ScreenDir * max(SearchRadius * (fi + InitialOffset), (fi+1));
    UVOffset.y *= -1;                                            // BufferUV 的 V 方向
    float4 UV2 = BaseUV.xyxy + float4(UVOffset.xy, -UVOffset.xy); // 两侧对称
    ... // 采样深度（HZB 或全分辨率）
    // 正方向
    V = ScreenToViewPos(UV2.xy, SceneDepths.x) - ViewPos;
    LenSq = dot(V,V);  OOLen = rsqrtFast(LenSq + 0.0001);
    FallOff = saturate(LenSq * AttenFactor);
    if (FallOff < 1.0) {
        Ang = dot(V, ViewDir) * OOLen;
        Ang = lerp(Ang, BestAng.x, FallOff);                     // 距离衰减
        BestAng.x = (Ang > BestAng.x) ? Ang : lerp(Ang, BestAng.x, Thickness);
    }
    // 负方向同理（BestAng.y）
}
BestAng = acosFast(clamp(BestAng, -1.0, 1.0));                  // 余弦 → 地平线角（弧度）
```

要点：
- 两个方向是“沿同一 ScreenDir 的正、负两侧”，所以每步一次采样同时更新 `h1/h2`；`UVOffset` 的最小值是 `(i+1)` 像素，确保不落在原点。
- 距离衰减 `FallOff = saturate(LenSq * 2/R²)`：样本在半径内时角度按权重混合，出圈直接跳过（`FallOff < 1.0` 才更新）。`FallOff` 同时是“衰减权重”与“是否出圈”的门。
- 角度用 `dot(V,ViewDir)`（余弦）而不是 `atan2`，最后统一 `acosFast`；`rsqrtFast(LenSq + 0.0001)` 的 1e-4 epsilon 防 `LenSq=0`。
- `acosFast` 的可移植性：Maho 若无同名 intrinsic，可用 `acos`（HLSL `acos`）或自备近似；但**归一区间必须仍是 [0, 0.999]**，因为下游按弧度做 `cos(2h-Γ)` 与 `h*sinΓ`。

### 4.7 HZB mip 调度（`direct-port`，但要注意死分支）

`PPAO.usf:707-733`：

```hlsl
for (uint i = 1; i < NumSteps+1; i++) {
    if ((i==0) && (GTAO_BIASMIPLEVEL==0)) { /* 全分辨率 LookupDeviceZ */ }
    else {
        MipLevel = GTAO_BIASMIPLEVEL;
        if (i==2) MipLevel++;
        if (i>3)  MipLevel += 2;
        SceneDepths.x = GetHZBDepth(UV2.xy, MipLevel);
        SceneDepths.y = GetHZBDepth(UV2.zw, MipLevel);
    }
    ...
}
```

- 源码事实：循环从 `i=1` 开始，而分支判断 `i==0`，所以 **全分辨率那一支在 5.6 中不可达**，GTAO 实际总是走 HZB。
- 这是“随步数增大采更高 mip”的显式阶梯，不是自动由半径求 mip。移植时若要“按屏幕半径选 mip”，必须自己替换该阶梯，并保持“越远越粗、不超过可用级数”的单调性。
- 质量档 → bias：Q0 4taps/mip2、Q1 6/1、Q2 8/0、Q3 12/0、Q4 20/0（`PPAO.usf:538-563`）。
- 一致性要求：HZB 必须是 **FurthestHZB**（取最远深度）。Maho 的 `FDepthFrame.Pyramid` 是 reverse-Z raw bits 取 min（= 最远），与“Furthest”语义一致（见 `KDepthReduceGlsl.glsl`）。

### 4.8 切片平面、投影法线与 `Γ`（`direct-port`）

`PPAO.usf:771-795`：

```hlsl
float3 PlaneNormal = normalize(cross(float3(ScreenDir.xy,0), ViewDir));
float3 Perp        = cross(ViewDir, PlaneNormal);
float3 ProjNormal  = ViewSpaceNormal - PlaneNormal * dot(ViewSpaceNormal, PlaneNormal);
float LenProjNormal= length(ProjNormal) + 0.000001f;
float RecipMag     = 1.0 / LenProjNormal;
float CosAng       = dot(ProjNormal, Perp) * RecipMag;
float Gamma        = acosFast(CosAng) - PI_HALF;
float CosGamma     = dot(ProjNormal, ViewDir) * RecipMag;
float SinGamma     = CosAng * -2.0f;
```

由代码可推出的几何意义（非源码注释，属推导）：`ProjNormal ∈ span{Perp, ViewDir}`，写成 `n = cosα·Perp + sinα·ViewDir`，其中 `α = acos(n·Perp)`；`Γ = α − π/2`。于是 `cosΓ = n·ViewDir = sinα`、`sinΓ = −cosα = −CosAng`，与代码的 `CosGamma/SinGamma` 一致。`SinGamma = CosAng * -2` 是 `2 sinΓ`，用于下面闭式。

`LenProjNormal` 即“法线在切片平面内的投影长度”：法线几乎平行于切片平面法线时会趋近 0（这时 AO 也趋近 0 的乘子），代码用 `+1e-6` 防除零。

### 4.9 内积分闭式（`direct-port`，**这是 UE 的 `IntegrateArc` 等价物**）

`PPAO.usf:786-794`：

```hlsl
// clamp 到法线半球
Angles.x = Gamma + max(-Angles.x - Gamma, -(PI_HALF));
Angles.y = Gamma + min( Angles.y - Gamma,  (PI_HALF));

float AO = LenProjNormal * 0.25 *
    ( (Angles.x * SinGamma + CosGamma - cos((2.0 * Angles.x) - Gamma)) +
      (Angles.y * SinGamma + CosGamma - cos((2.0 * Angles.y) - Gamma)) );
```

- 记 `h1 = Angles.x`、`h2 = Angles.y`（均已 clamp 到 `[Γ−π/2, Γ+π/2]`）。把 `SinGamma = 2 sinΓ` 代入，单侧就是 `0.5*Len*( h*sinΓ + 0.5*(cosΓ − cos(2h−Γ)) )`，与 Jimenez 2016 GTAO 的 “cosine-weighted inner integral” 闭式 `0.25*(2h·sinγ − cos(2h−γ) + cosγ)` 完全一致（UE 把两侧一起乘了 0.25）。
- 对 `h` 求导可验证：`d/dh [h·SinGamma + CosGamma − cos(2h−Γ)] = SinGamma + 2 sin(2h−Γ) = 2[sinΓ + sin(2h−Γ)] = 4 sin(h) cos(h−Γ)`，即 `0.25*Len` 乘上后为 `Len·sin(h)·cos(h−Γ)`；这正是余弦加权的弧内积分核（乘 `sin(h)` 来自半球参数化，`cos(h−Γ)` 是法线投影）。这一行是推导，不是注释。
- 参数 `SceneDepth` 在此函数签名里传入但在 5.6 的实现体内**未被使用**（`:771-795`），移植时可删。
- 归一：`GTAOCombined` 最后 `AO = (Sum/NumAngles) * (2/PI)`（`PPAO.usf:906-909`）；空间滤波再乘 `PI/2`（`:1571`）。**默认（SpatialFilter=1）两者相消，无遮挡基线为 1**（把 `h1=h2=Γ∓π/2`、无遮挡时的数值代进去可得 1；这一步是推导）。若移植裁掉 Spatial，必须自己补 `×π/2`，否则无遮挡也会掉到 `2/π ≈ 0.637`。

### 4.10 多角度平均与距离淡出（`direct-port`）

`PPAO.usf:906-915, 1004-1009`：

```hlsl
AO  = Sum / (float)NumAngles;
AO *= 2.0 / PI;
float Mul = ScreenSpaceAOParams[4].x;   // InvFadeRadius
float Add = ScreenSpaceAOParams[4].y;   // FadeBias
AO = lerp(AO, 1, saturate(SceneDepth * Mul + Add));
```

`SceneDepth > ScreenSpaceAOParams[4].w` 时直接返回 1（`PPAO.usf:858-862, 971-974, 1065-1069`）——注意这是“深度大于 FadeDistance”判定，不是 `DeviceZ == 0` 精确判定。

### 4.11 时域：方差裁剪 + 速度一致性（`reference-only`，一期可不做）

- 4 邻居采样半径 `GTAOTemporalInputPixelSize * 1.5`（`PPAO.usf:1218-1229`）。
- 方差裁剪（`GTAO_VARIANCE_CLIPPING`，`:1232-1246`）：`Mu = mean(4)`、`Sigma = sqrt(mean(x²) − Mu²)`、`Min = max(Mu − 0.8σ, 0)`、`Max = min(Mu + 0.8σ, 1)`。非方差分支用 5 点 min/max。
- History 读取：4 点双线性手工权重 + 逐点 clamp 到 `[MinAO, MaxAO]`（`ReadHistoryClamp`，`:1178-1212`）；History 采样器是 `SF_Point, AM_Border`。
- 速度一致性：`CompareVeloc(v1,v2) = 1 − saturate(|Δv.x+Δv.y| * 100)`（`:1254-1259`）；`VelocityMag = saturate(|pixV|*100)`；`RangeVal = lerp(0.1, 0.0, VelocityMag)`；`Out = lerp(HistoryAO, NewAO, BlendWeight)`（`:1280-1307`）。
- 重投影用 `View.ClipToPrevClip` 与 `DecodeVelocityFromTexture`（`:1158-1176`）。

### 4.12 空间双边滤波（5×5 / 4×4 / 3×3，`adapt-interface`）

- 线程组：Shader 写死 `[numthreads(16,8,1)]`（`PPAO.usf:1421`），LDS `20×12`，每线程读 2 像素（`:1380-1388, 1438-1468`）。**⚠ 与 C++ 不一致**：`FGTAOSpatialFilterCS::ModifyCompilationEnvironment` 设的是 `THREADGROUP_SIZEX=8, SIZEY=8`（`PostProcessAmbientOcclusion.cpp:1511-1512`），dispatch 也用 8×8（`:1608`）。Shader 里没有用宏、是硬编码，所以这是 5.6 的源码不一致点——**移植时不要照抄线程组尺寸**，按“LDS tile 覆盖 + 边界 halo”自定。
- 深度平面拟合（`PPAO.usf:1471-1524`）：在当前像素处用左右各 2 个**线性深度**（`ConvertFromDeviceZ`）做一阶外推，选两个方向中外推误差更小的那个作为梯度 `ZDiff.x`；Y 方向同理（步长 `LDS_WIDTH`）。随后 `DepthBase = ThisZ + (ZDiff.x + ZDiff.y) * FilterMin`，双层循环里 `PlaneZ += ZDiff.x; DepthBase += ZDiff.y`（`:1534-1568`）。
- 权重：`Weight = 1 − saturate(|PlaneZ − SampleZ| * 20000)`（`:1557-1558`），归一化 `SumAO /= SumWeight`（`:1569`）。
- 重映射（`:1571-1576`）：

```hlsl
SumAO *= (PI / 2.0);
float AmbientOcclusionIntensity = ScreenSpaceAOParams[0].w;
float AmbientOcclusionPower     = ScreenSpaceAOParams[0].x * 0.5;
SumAO = 1 - (1 - pow(abs(SumAO), AmbientOcclusionPower)) * AmbientOcclusionIntensity;
```

- 滤波宽度：`GTAOSpatialFilterWidth = (-2,+2)` 对应默认 5×5；4×4 → `(-1,+2)`；3×3 → `(-1,+1)`（`PostProcessAmbientOcclusion.cpp:1572-1590`）。
- **⚠ 第二个 5.6 源码不一致**：`GTAOSpatialFilterParams.x`（DownsampleFactor）在 C++ 被写死为 `1.0`（`:1592-1594`，注释 `// JDW TODO`），而 shader 用它把 AO 坐标乘成深度坐标（`ReadXYZ = ReadXYAO * DownsampleFactor`，`PPAO.usf:1451-1452`）。开启 `r.GTAO.Downsample=1` 时该系数与实际半分辨率不一致。移植半分辨率时必须自己把它对齐。
- 像素着色器路径的 `GTAOSpatialFilterPS` 是单轴 3 点版本（`PPAO.usf:1588-1664`），且末尾 `OutColor = AO_C;`（`:1663`）——即只做采样不做结果写回，属未完成/占位实现，**不要参考**。

### 4.13 深度感知上采样（`direct-port`，`reference-only`）

`GTAOUpsamplePSAndCS`（`PPAO.usf:1350-1362`）对 4 个半像素偏移点采样后取 `min`（不是平均）：`Offset = GTAOUpsamplePixelSize * 0.25`，对 4 点 `saturate` 后 `min`。这是“最暗值上采样”策略，避免半分辨率漏掉遮挡。

### 4.14 `AOMultiBounce`（`direct-port`）

`DeferredShadingCommon.ush:1287-1294`（Jimenez 2016 多项式，**精确系数**）：

```hlsl
half3 AOMultiBounce(half3 BaseColor, half AO)
{
    half3 a = 2.0404 * BaseColor - 0.3324;
    half3 b = -4.7951 * BaseColor + 0.6417;
    half3 c = 2.7552 * BaseColor + 0.6903;
    return max(AO, ((AO * a + b) * AO + c) * AO);
}
```

使用点：`BasePassPixelShader.usf:1486,1559,2206`（间接漫反射乘 `AOMultiBounce(BaseColor, DiffOcclusion)`，间接镜面乘 `AOMultiBounce(SpecularColor, SpecOcclusion)`），`BasePassPixelShader.usf:1380` 把 `AOMultiBounce(Luminance(SpecularColor), SpecOcclusion).g` 塞进 `GBufferAO`。`Lumen/LumenScreenProbeGather.usf:1250,1341` 还加了 `MaxAOMultibounceAlbedo` 上限。**注意**：没有 BaseColor 时不能套这个多项式，直接乘 AO 会偏暗（这是 §6 的关键约束）。

### 4.15 Lagarde 式镜面遮蔽（`direct-port`）

`ReflectionEnvironmentShared.ush:131-134`：

```hlsl
half GetSpecularOcclusion(half NoV, half RoughnessSq, half AO)
{ return saturate(pow(NoV + AO, RoughnessSq) - 1 + AO); }
```

调用点 `ReflectionEnvironmentPixelShader.usf:198-201`（`AO = GBuffer.GBufferAO * AmbientOcclusion; SpecularOcclusion = GetSpecularOcclusion(NoV, RoughnessSq, AO);`），`Substrate/SubstrateLightingCommon.ush:287`、`MobileLightingCommon.ush:547` 同样使用。该公式只需要 `NoV`、roughness² 和 AO——**Maho 当前的 surface 输出里没有 roughness**（见 `ISurfaceResolve.h`），所以这条同样要在有材质数据以后才能用。

### 4.16 Bent Normal ↔ Spherical Gaussian（`reference-only`，消费端协议）

`SphericalGaussian.ush:192-219`：

```hlsl
FSphericalGaussian BentNormalAO_ToSphericalGaussian(float3 BentNormal, float AO)
{
    FSphericalGaussian G;
    G.Axis = BentNormal;
    G.Sharpness = (0.75 + 1.25 * sqrt(1 - AO)) / AO;   // 近似：无 acos
    // AO=1 时与 Hemisphere_ToSphericalGaussian 对齐（HemisphereSharpness=0.81）
    ...
}
```

参考半球：`Hemisphere_ToSphericalGaussian`（`:180-189`）：`Axis=Normal, Sharpness=0.81, Amplitude=0.81/(1−exp(−2·0.81))`。消费端 `BasePassCommon.ush:229-266`（`ApplyBentNormal`）：

```hlsl
FSphericalGaussian NormalSG  = ClampedCosine_ToSphericalGaussian(WorldNormal);
FSphericalGaussian VisibleSG = BentNormalAO_ToSphericalGaussian(Out.BentNormal, Out.DiffOcclusion);
FSphericalGaussian DiffuseSG = Mul(NormalSG, VisibleSG);
Out.BentNormal    = DiffuseSG.Axis;
Out.DiffOcclusion = saturate(Integral(DiffuseSG) * 0.42276995);   // 归一常数
Out.SpecOcclusion = saturate( DotSpecularSG(Roughness,N,V,VisibleSG) / DotSpecularSG(Roughness,N,V,HemisphereSG) );
```

`BentNormalAO_ToSphericalGaussian` 的 `1/AO` 在 AO→0 时发散是它的已知行为；消费端只在 `AO>0` 有意义（Lumen 侧有 `AO > 0 ? BentNormal/AO : WorldNormal` 分支，`Lumen/LumenScreenProbeGather.usf:1189-1191`）。

### 4.17 Bent Normal 的生成（`direct-port` / 累积式）

- Lumen Short-Range AO（`Lumen/LumenScreenSpaceBentNormal.usf:40-200`）：

```hlsl
UnoccludedSum += RayDirection;
BentNormal    += RayDirection * DirectionVisible;   // 可见射线方向求和
AmbientOcclusion += DirectionVisible;
...
float NormalizeFactor = length(UnoccludedSum);
if (NormalizeFactor > 0) BentNormal /= NormalizeFactor;   // 以“未遮挡球面张角”归一
AmbientOcclusion /= NumPixelSamples;
输出：PackScreenBentNormal(BentNormal)  或  标量 AO
```

  这里 `DirectionVisible = bHit ? 0 : 1`（`:175`），射线方向是余弦半球采样 `CosineSampleHemisphere(UniformRandom)` 后由切线基变换（`:74-75`）；`NumPixelSamples = NUM_PIXEL_RAYS`（`:62`）。
- 打包/解包：`PackScreenBentNormal` = `PackRGB111110(BentNormal*0.5+0.5)`，解包再 `*2-1`（`Lumen/LumenScreenSpaceBentNormal.ush:54-62`）。RPF111110 是 UE 的通用压缩（复用已有实现）。
- DFAO 版（`DistanceFieldAOShared.ush:83-104`）是 cone-visibility 加权和再乘 `BentNormalNormalizeFactor * 1/NUM_CONE_DIRECTIONS`，切线基由 `FindBestAxisVectors2` 构造（`:76-81`）。
- 天空光消费（`SkyLightingDiffuseShared.ush:32-83`）：`SkyVisibility = length(BentNormal)`；`NormalizedBentNormal = BentNormal/max(SkyVisibility,1e-5)`；`SkyLightingNormal = lerp(NormalizedBentNormal, WorldNormal, SkyVisibility)`（越暗越信 Bent Normal）；`DotProductFactor = lerp(dot(NormalizedBentNormal,WorldNormal),1,SkyVisibility)`；最后与其它 AO 组合由 `OcclusionCombineMode` 决定 `min` 还是 `mul`（`:64-74`）。

### 4.18 AO 与其它遮蔽源的组合策略（`direct-port`）

- 天空光：`OcclusionCombineMode == 0` → `min(SkyVisibility, min(GBufferAO, ScreenAO))`；否则相乘（`SkyLightingDiffuseShared.ush:64-74`）。UE 默认用 min 以避免强 DFAO + SSAO 叠加过暗（注释原文）。
- 反射环境：`GBufferAO * AmbientOcclusion` 相乘（`ReflectionEnvironmentPixelShader.usf:198`）。
- Ambient Cubemap：`GBuffer.GBufferAO * AO 贴图`（`AmbientCubemapComposite.usf:569`）。

### 4.19 接触阴影射线步进内核（`direct-port`，**核心可复用件**）

`ScreenSpaceShadowRayCast.ush:9-65`（逐行要点）：

```hlsl
const float4 RayStartClip = mul(float4(RayOriginTranslatedWorld,1), View.TranslatedWorldToClip);
const float4 RayDirClip   = mul(float4(RayDirection * RayLength, 0), View.TranslatedWorldToClip);
const float4 RayEndClip   = RayStartClip + RayDirClip;
const float3 RayStart = RayStartClip.xyz / RayStartClip.w;   // NDC，线性步进
const float3 RayEnd   = RayEndClip.xyz   / RayEndClip.w;
const float3 RayStep  = RayEnd - RayStart;

const float4 RayDepthClip = RayStartClip + mul(float4(0,0,RayLength,0), View.ViewToClip);
const float3 RayDepth = RayDepthClip.xyz / RayDepthClip.w;   // “沿视深走”的参照点

const float StepOffset = Dither - 0.5f;
const float Step       = 1.0 / NumSteps;
const float CompareTolerance = abs(RayDepth.z - RayStart.z) * Step * CompareToleranceScale;
float SampleTime = StepOffset * Step + Step;                 // 首样本 ∈ [0.5,1.5]·Step

const float StartDepth = LookupDeviceZ(RayStart.xy * View.ScreenPositionScaleBias.xy + View.ScreenPositionScaleBias.wz);
for (int i = 0; i < NumSteps; i++) {
    const float3 SamplePos = RayStart + RayStep * SampleTime;
    const float2 SampleUV  = SamplePos.xy * View.ScreenPositionScaleBias.xy + View.ScreenPositionScaleBias.wz;
    const float  SampleDepth = LookupDeviceZ(SampleUV);
    if (SampleDepth != StartDepth || bHairNoShadowLight) {          // 起点自遮挡保护
        const float DepthDiff = SamplePos.z - SampleDepth;
        const bool  bHit = abs(DepthDiff + CompareTolerance) < CompareTolerance;
        if (bHit) {
            HitUV = SampleUV;
            bool bValidPos = all(and(-1.0 < SamplePos.xy, SamplePos.xy < 1.0));   // NDC 边界
            return bValidPos ? (RayLength * SampleTime) : -1.0;
        }
    }
    SampleTime += Step;
}
return -1;
```

- 步进在 **NDC 线性**（`RayStart → RayEnd`），不是 UV 线性；UV 经 `View.ScreenPositionScaleBias` 换算。
- 深度比较是 **Reverse-Z 语义**：`bHit = |Δz + Tol| < Tol` ⇒ `−2·Tol < SamplePos.z − SampleDepth < 0`，即只有“射线点被场景表面挡在后方（更远）”才算命中，`SampleDepth` 为 0 的天空不会成为遮挡体。
- `CompareTolerance` 是“沿视深方向走一个 step 所扫过的 DeviceZ × 缩放”，因此它是**随 ray 长度与步数自适应的厚度阈值**，不是固定 bias。
- `CompareToleranceScale` 在两处调用都是 `2.0`（`DeferredLightingCommon.ush:73`、`ScreenSpaceShadows.usf:143`）；源码注释说明 `*2` 是为减少极端情况下的摩尔纹、更大值会让物体在反射里“不贴地”（`DeferredLightingCommon.ush:72`）。
- 自遮挡防御只有 3 条：起点深度精确相等跳过、`bHairNoShadowLight` 例外、`SamplePos.z` 必须更远。**没有 `NdotL` 相关门控**（语料里也没有），掠射角问题由上面的厚度阈值承担；如需 `NdotL` 闸门，属自研增量（见 §5.3）。
- 边界保护缺口：**`RayStartClip.w` / `RayEndClip.w` 没有 `<= 0` 的检查**（直接除 w）；屏幕外的采样在命中前也不裁剪（只在命中时判 `SamplePos.xy ∈ (-1,1)`）。远平面/背景起点（DeviceZ=0）也没有显式跳过。移植时应补齐（见 §5.3）。

### 4.20 接触阴影的灯光/材质判定（`direct-port`）

- 命中像素是否“投射接触阴影”：`CastContactShadow(FGBufferData)`（`DeferredShadingCommon.ush:396-403`）：`PerObjectGBufferData` 打包的 bit0 且 `ShadingModelID != EYE`。
- BEND / Substrate 的对应判定：`Lumen/LumenScreenSpaceBentNormal.usf` 无关；接触阴影的 Substrate 在 `DeferredLightingCommon.ush:81-89` 用 `SubstratePixelHeader.DoesCastContactShadow()`。
- 非投射者强度：`ContactShadowNonCastingIntensity`（默认 0），所以默认情况下只有投射者产生接触阴影。

### 4.21 接触阴影的合成（`direct-port` 语义）

- 独立 pass：写 `1 − Occ` 到 Light Attenuation 通道，和 CSM/DF 用 **MIN** 合成（`ShadowRendering.cpp:758,772`；延迟路径 `ScreenSpaceShadows.cpp:249-258`）。
- 内联路径：`SurfaceShadow *= (1 − Occ)`、`TransmissionShadow *= (1 − Occ)`（`DeferredLightingCommon.ush:224-228`），并对 SSS（非 hair/eye/SSS-profile）用 `1 − saturate(exp(−Density·HitDistance))` 衰减强度（`:210-222`）。
- Hair 特殊：无阴影光源时对 hair 强制 `ContactShadowLength = 0.2 * ScreenRayLenScale`（`:182-185`）；Eye 强制 `0.5`（世界单位，`:187-191`）；`MATERIAL_CONTACT_SHADOWS` 宏开启时强制 `0.2 * scale`（`:193-195`）。

### 4.22 阴影因子上采样（`adapt-interface`）

`ShadowFactorsUpsampleCommon.ush:37-90`：2×2 低分辨率 4 点，手工双线性权重，深度权重 `1/(|CornerDepth − SceneDepth| + 1e-4)`，并把“无阴影且深度在有效范围外”的角点按 `ShadowFactors<1` 放行；`TotalWeight==0` 时返回 1。输出 `float2(ShadowFactor, SceneDepth)` 配对。Maho 若要做半分辨率接触阴影，可直接复用“双线性 + 深度权重 + 无权重回退 1”的结构。

---

## 5. 工业避坑与边界条件

### 5.1 GTAO 侧

1. **Sky / 远平面**：`SceneDepth > AmbientOcclusionFadeDistance` 直接输出 1（`PPAO.usf:858-862`）。这是“淡出距离”判定，不是 `depth==0`；在 Reverse-Z 下 `DeviceZ=0 → SceneDepth=远`，所以天空自动命中。移植时务必保证“深度 0 → 线性深度为远”的这一步正确，否则天空会被算成极近。
2. **Radii 与步数的下限/上限**：`PixelRadius` 下限是 `GTAO_NUMTAPS`（保证 `StepRadius ≥ 1px 左右`），上限 256（`PPAO.usf:875`）。半径归一化用 `AOSceneViewport_Extent.y * InvTanHalfFov`，**用的是场景视口高度而不是 AO 目标高度**（`PPAO.usf:870-871`），半分辨率时这一步决定“世界半径在各分辨率下一致”，不要改成输出高度。
3. **`FalloffEnd` 兼作 WorldRadius**（`PPAO.usf:868`）。想调半径只能改 `r.GTAO.FalloffEnd`；`FalloffStart/Scale/Bias` 是死参数。
4. **Thickness 语义与数值**：CVar 是 `t`，shader 用 `1 − t²`，默认 0.75（`PostProcessAmbientOcclusion.cpp:442-444`）。`Thickness` 越大越“忽略薄遮挡”；不要和“厚度阈值（距离）”混淆——UE 这里是“角度保留系数”。
5. **角度归一**：`BestAng` 初始化为 `-1`，每侧独立；最后 `acosFast(clamp(...))`。若初始化为 0 会丢失“无遮挡”的基线。（`PPAO.usf:654, 704, 764-765`）
6. **半径内/外**：`FallOff = saturate(LenSq * 2/R²)`；`FallOff < 1` 才更新。`FallOff` 既做权重又做门。样本出圈不算遮挡（这是“距离衰减”，不是“钳制样本”）。
7. **HZB mip 阶梯**是硬编码的 `BIASMIPLEVEL + (i==2) + (i>3 ? 2 : 0)`；`i==0` 分支不可达。半分辨率/高分辨率切换时 mip 可能越界，`GetHZBDepth` 没有 clamp（`PPAOCommon.ush:33-38`）——移植时要把 `min(MipLevel, Levels-1)` 补上。
8. **`2/π` 与 `π/2` 的抵消**：只存在于“Spatial 开启”路径（§4.9）。裁掉 Spatial 必须自带归一。
9. **Spatial 的两个 5.6 不一致**：线程组 `16×8`（shader 硬编码）vs C++ `8×8` dispatch；`GTAOSpatialFilterParams.x`（DownsampleFactor）写死 1.0 而 shader 用它做 AO→深度坐标；半分辨率模式下的深度对齐因此不可靠（§4.12）。`GTAOSpatialFilterPS` 是未完成实现（`OutColor = AO_C`）。
10. **AO 与直接光**：AO 只在 `GetScreenSpaceData`（间接/天空/反射）里被消费；`DeferredLighting` 的直接光不从 AO 取衰减。不要把它乘到 direct 上。
11. **法线来源**：默认 `r.GTAO.UseNormals=0` → 深度重构法线；`GetNormal` 的重构用 5 点 `TakeSmallerAbsDelta` 选较小差分的邻点（`PPAO.usf:618-635` / `PPAOCommon.ush:75-94`），避免在深度边缘把两层表面平均。若 Maho 直接用 surface 法线，则不存在这个问题，但要注意法线是否已按 flags 翻转、是否已归一。
12. **`r.AmbientOcclusion.Method` 默认 0**：不显式打开 GTAO 时跑的是 SSAO；`r.GTAO.*` 那些 CVar 读的是 GTAO 分支，改了不生效属正常。
13. **`GTAOParams[4].x` 用的是未 clamp 的原始设置值**（`PostProcessAmbientOcclusion.cpp:463` 的局部变量没被使用，`:469` 直接用 `Settings.AmbientOcclusionTemporalBlendWeight`）——如果 temporal 关掉，该值不影响；开启时它直接就是 `lerp(History, New, BlendWeight)` 的权重，最大 1。
14. **时域历史**需要 `ViewState`（`GetGTAOShaderParameters` 里 `ViewState` 为空时 Frame=0，`PostProcessAmbientOcclusion.cpp:420-426`）；无 TAA 时 History 是 `WhiteDummy`（`CompositionLighting.cpp:266-268`），BlendWeight=1 时等价于不用 History。

### 5.2 接触阴影侧

1. **起点自遮挡**：`SampleDepth != StartDepth`（精确比较，Point 采样）是唯一起点保护（`ScreenSpaceShadowRayCast.ush:43-45`）；Hair 无阴影光源是显式例外。
2. **厚度/容差**：`CompareTolerance = |RayDepth.z − RayStart.z| * Step * 2`（`ScreenSpaceShadowRayCast.ush:29`+`DeferredLightingCommon.ush:73`）。它随 ray 长度和步数缩放，因此**改步数会改变厚度阈值**——不能只改 `NumSteps` 不动 `CompareToleranceScale`。
3. **Reverse-Z 符号**：命中要求 `SamplePos.z < SampleDepth`（更远），即 `DepthDiff ∈ (−2·Tol, 0)`。若移植时把 z 取反，会变成“命中有东西在前面”，表现为整屏黑。
4. **`Clip.w <= 0`**：UE 5.6 **没做保护**（`ScreenSpaceShadowRayCast.ush:18-19` 直接除 w）。射线朝相机方向走、穿过近裁剪面时 w 可能 ≤0，NDC 会翻转，产生伪命中。移植必须补：`if (min(RayStartClip.w, RayEndClip.w) <= 0) 截断射线`（或在端点处截断）。
5. **屏幕边界**：命中时检查 `SamplePos.xy ∈ (-1,1)`；命中在屏幕外直接返回 −1（`ScreenSpaceShadowRayCast.ush:54-57`）。行进过程不判边界，最后一步之外的采样由 Point+Clamp 采样器钳制到边缘，边缘处可能产生伪命中——如需要，可自行加行进中边界丢弃。
6. **天空/背景**：`SampleDepth == 0` 不会命中（因为 `SamplePos.z − 0 > 0`），所以天空不会当遮挡体；但 **起点** 是天空（StartDepth=0）时 `SampleDepth != StartDepth` 恒真，射线从远平面出发，理论上有伪命中风险。移植时建议对 `StartDepth == 0` 或 `SceneDepth > FadeDistance` 直接返回 1（UE 5.6 未做）。
7. **步数**：独立 pass 与内联路径都是 8（`ScreenSpaceShadows.usf:143`、`DeferredLightingCommon.ush:202`）；BEND 变体是 60 个采样（`ScreenSpaceShadows.usf:16`，`#define SAMPLE_COUNT 60`，仅 `BEND_SSS` 打开时）。原生的“8 步 + 每像素 dither + 2×2 降采样 + 双边上采样”组合在低分辨率下已能压住噪点。
8. **Dither**：`InterleavedGradientNoise(pixel+0.5, View.StateFrameIndexMod8)`（`ScreenSpaceShadows.usf:140`），没有 dither 时 8 步带状明显。
9. **降采样与上采样**：`DownsampleFactor = 2`（`ScreenSpaceShadows.cpp:87-95`），深度存在 `.y` 通道供上采样（`ScreenSpaceShadows.usf:151`）；上采样用深度加权双线性（§4.22）。不做这一步，2×2 采样会糊。
10. **范围/亮度**：只有方向光且 `GetDynamicShadowMapChannel() != -1` 才走屏幕空间阴影（`ShadowRendering.cpp:2910-2915`）；`r.ContactShadows` 与 show flag 有双重门（`ScreenSpaceShadows.cpp:470-475, 487-490`；`LightRendering.cpp:638-644`），CVar 定义为外部（不在本次可读范围），别在文档里写它的默认值。
11. **强度默认**：`Casting=1.0`、`NonCasting=0.0`（`LightRendering.cpp:640-642`）。因此未设置 non-casting 强度时，“命中非投射者”等于无接触阴影。`r.ContactShadows.NonShadowCastingIntensity` 在 `SceneRendering.cpp:4440-4441` 被引用，说明它另有 CVar 入口。
12. **SSS 不要直接乘**：内联路径对 SSS 用 `exp(−Density·HitDistance)` 近似以保持次表面透光（`DeferredLightingCommon.ush:208-222`）。Maho 若没有 SSS，可只做不透明分支。
13. **Hair / Eye 特判**（`DeferredLightingCommon.ush:182-195`）与 `MATERIAL_CONTACT_SHADOWS`——这些都是 UE 材质耦合的兜底，Maho 目前无材质系统，第一阶段不应复制。

### 5.3 通用

- **Reverse-Z**：UE 与 Maho 都是近=1/远=0，但数值变换不同（§4.1）。所有“比较更远/更近”的符号判断可共用。
- **半分辨率**：GTAO 半分辨率时 `PixelRadius` 用场景视口高度（不是目标高度），contact shadows 的降采样 2 与 GTAO 的 `r.GTAO.Downsample` 是两套独立开关。
- **采样点偏移**：GTAO 在 UV 上加 `AOSceneViewport_ExtentInverse * 0.125`（即 1/8 像素）以避免半分辨率落到像素缝上（`PPAO.usf:850-852, 1059-1060`），这个 1/8 像素在移植时必须保留（与 jitter 不同，它是固定的）。

---

## 6. 对 MahoEngine2 渲染管线的零材质耦合独立 RDG Pass 落地裁剪建议

以下建议基于 MahoEngine2 当前 GpuScene 渲染管线既定契约整理：

### 6.1 现状对齐（必须遵守的既有约定）

| 项目 | MahoEngine2 现状（源码契约） | 对移植的约束 |
| --- | --- | --- |
| 表面记录 | SSBO，8 words/px：相机相对世界位置 xyz + 世界空间 float32 法线 xyz + flags（`ISurfaceResolve.h`） | 无法线编码解码问题；**没有 albedo/roughness/metallic** → `AOMultiBounce`、`GetSpecularOcclusion` 在一期都不能用 |
| 深度 | SSBO，Reverse-Z、相机相对、正前向深度；HZB 为 `FDepthFrame.Pyramid`，level 0 即半分辨率，raw float bits 取 min（`IDepthRaster.h`） | 与 UE `FurthestHZB` 语义一致；HZB 是 buffer，不是 Texture，需要 `FDepthLayout` 计 offset |
| 重建 | `d = DepthB/(depth + DepthA)`、`ndc` 像素式、`basis * vec3(d*(ndc/scale), d)`（`KDepthReceiverGlsl.glsl`） | 与 UE `ScreenToViewPos` 结构同构（z = 线性深度、正前向），GTAO 的 `ViewDir = normalize(-p)`、切片平面公式可直接用 |
| 视图空间基 | `basis` 的列为 Right/Up/Forward（世界空间），`point = basis * viewLocal`（`KDepthReceiverGlsl.glsl`） | 世界法线 → 视图法线：`viewNormal = transpose(basis) * worldNormal`（basis 正交） |
| 法线翻转 | `if ((flags&2)==0) normal = -normal`（`KDirectEvaluateGlsl.glsl:39-40`） | AO pass 必须复用同一条规则 |
| 绑定 | storage buffer 12..19，每 pass 最多 8 个 SSBO（`DirectPasses.h`） | AO/Contact 新增 pass 必须在 8 个以内 |
| Shader 打包 | `.glsl` 一律 `K<Name>Glsl.glsl`、`#version 450`，`.block` 生成 UBO 布局；新 program 必须登记 `cmake/MahoOfflineShaderPack.py:build_program_list` | 新增 pass 的 program ID 与 block 都要登记；不要引入 `.glsl.h` |
| Pass 计划 | 每个 view 的 plan 必须累加进 `FRenderScenePipeline` 与测试夹具的计划计数 | 新 plan 必须同步累加 |
| 后处理/导出 | `FrameExport` 只读 `Indirect.Pixels` 与 Depth 高字（`FrameExport.cpp`） | AO/接触阴影必须进入 `Indirect.Pixels` 之前生效，否则 TAA/导出看不到 |

### 6.2 建议的 Pass 分层（零材质耦合）

```text
（既有）Depth.Reduce → FDepthFrame.Depth/Pyramid
（既有）Surface.Shade  → FSurfaceFrame.Pixels（8 words/px）
（新增）ScreenSpace.AO.Reset      : 清 AO buffer（可用 pass 合并）
（新增）ScreenSpace.AO.Horizon    : (可选拆分) 只写 2 组角，若单图做完可直接省略
（新增）ScreenSpace.AO.Integrate  : GTAOCombined，写 1 word/px AO
（新增）ScreenSpace.AO.Spatial    : 5×5 深度双边（首期可选；若做，务必自带 ×π/2 归一）
（既有）Indirect.Evaluate / Compose
（新增）ScreenSpace.Contact       : 方向光屏幕空间短射线，写 1 word/px 或每灯槽因子
（既有）Shadow.Apply              : 合成接触阴影后再产 Direct.Pixels
（既有）Indirect.Compose          : 合成 AO；Indirect.Pixels 是最终出口
```

放置理由（对应既有管线顺序）：Depth → Surface → LightScene/LightGrid → Direct → Indirect；AO 只依赖 Depth + Surface，放在 Surface 之后、Indirect 之前；接触阴影只依赖 Depth + LightTable（+ 屏幕空间），放在 `Direct.Evaluate` 之后、`Shadow.Apply` 之前或作为独立 pass 供下游合成。

**首期不做**：时域滤波（需要历史/重投影）、Bent Normal 输出（无消费端，暂不定义格式）、AO 的 base-color 多反弹、SSS/hair/eye 特判、半分辨率（全分辨率就能在 CTest 里用小数像素覆核；半分辨率放到后续 wave）。

### 6.3 数学复用清单（明确“从哪行抄”）

| Maho 需要的量 | 复用 UE 的哪段 | 换算 |
| --- | --- | --- |
| 线性深度 | `PPAO.usf:855-856` 的 `ConvertFromDeviceZ` 调用位置 | 换成 `d = DepthB/(depth + DepthA)`（Maho 的逆变换），不要移植 `InvDeviceZToWorldZTransform` |
| 视图空间位置 | `Common.ush:1720-1727` 的结构 | 换成 `basis * vec3(d*(ndc/scale), d)`；`ndc` 与 jitter 按 `KDepthReceiverGlsl.glsl:4-10` |
| 视图方向 | `PPAO.usf:866` 的 `normalize(-ViewSpacePos)` | 直接可用（z 正前向一致） |
| HZB 采样 | `PPAOCommon.ush:33-38` 的 `GetHZBDepth(UV, Mip)` | 换成 buffer 读取：`level = FDepthLayout(Width,Height)` 的第 Mip 级、`pixel = clamp(floor(UV*levelSize), 0, levelSize-1)`，读 raw float bits 再按 Maho 的逆变换 |
| HZB mip 阶梯 | `PPAO.usf:723-729` | 直接搬，补 `min(Mip, Levels-1)` |
| 步进偏移 | `PPAO.usf:712-714` | 直接搬（注意 Y 方向的取反要和 Maho 的 Y-down 约定对齐） |
| 地平线搜索 | `PPAO.usf:697-768` | 整段可搬，但把 `LookupDeviceZ`/`ConvertFromDeviceZ` 换成 Maho 的深度读取与重构；`ScreenToViewPos` 换 `basis * ...` |
| 内积分 | `PPAO.usf:771-795` | **逐行等价移植**，含 `+1e-6`、`Gamma = acosFast(CosAng) - PI/2`、`SinGamma = CosAng * -2` |
| 半径/步长/衰减 | `PPAO.usf:868-877` | 直接搬；`FOVScale` 用 Maho 的 `Height * InvTanHalfFov`（`ScaleY` 可从 `FView::Matrices` 取，等价于 `-1/tan(fovY/2)` 的绝对值） |
| 厚度 | `PostProcessAmbientOcclusion.cpp:442-444` + `PPAO.usf:746,760` | 默认 0.75，做成参数 |
| 随机 | `PPAO.usf:799-802, 812-836` | 直接搬；Maho 无逐帧 StateFrameIndex 时，首期固定 Frame=0 或把帧号放进 push constant |
| 距离淡出 | `PostProcessAmbientOcclusion.cpp:380-382, 400` + `PPAO.usf:913-915` | 直接搬语义；`FadeDistance/FadeRadius` 作为 pass 参数 |
| 空间双边 | `PPAO.usf:1471-1576` | 只搬数学（平面拟合、`*20000`、`π/2`、power/intensity）；**不要搬 16×8 线程组与写死的 downsample** |
| 上采样 | `PPAO.usf:1350-1362` | 若只做全分辨率则不需要 |
| `AOMultiBounce` | `DeferredShadingCommon.ush:1288-1294` | **一期不可用**（无 BaseColor） |
| `GetSpecularOcclusion` | `ReflectionEnvironmentShared.ush:131-134` | **一期不可用**（无 Roughness）；等 Surface 扩展出材质字段后直接接 |
| 接触阴影射线 | `ScreenSpaceShadowRayCast.ush:9-65` | 核心可搬；把 `View.TranslatedWorldToClip/ScreenPositionScaleBias` 换成 Maho 的 camera-relative 变换（见 6.4）；**补 `w<=0` 与背景起点保护** |
| 接触阴影强度语义 | `DeferredLightingCommon.ush:198-229` | 搬 `Hit ? 1 − CastingIntensity : 1 − NonCastingIntensity`、`SurfaceShadow *= …` 的“乘法衰减”语义；SSS 分支不做 |
| 接触阴影边界/起点保护 | `ScreenSpaceShadowRayCast.ush:43-59` | 直接搬；额外补 `SceneDepth > FadeDistance` 早退 |
| 二次阴影上采样 | `ShadowFactorsUpsampleCommon.ush:37-90` | 半分辨率时再考虑；首期全分辨率不需要 |

**复用级别建议**：`direct-port`：IGN、步进偏移、`ComputeInnerIntegral` 闭式、半径/衰减、厚度、`AOMultiBounce`（留待）、`GetSpecularOcclusion`（留待）、`CastScreenSpaceShadowRay` 主体；`adapt-interface`：深度变换、`ScreenToViewPos`、HZB 读取、接触阴影的 clip/UV 变换、上采样；`reference-only`：时域、空间 LDS 线程组、BENT/SSS/hair 分支。

### 6.4 接触阴影在 MahoEngine2 的接入方式

1. **光源选择**：`LightTable` 没有“主光”标记（见 `ILightScene.h`），所以按 `type == 0`（`LG_DIRECTIONAL`）遍历，方向取 words 28..30（unit emission），强度 word 32，cast shadow 看 word 0 bit1；不触碰 VSM 路径。
2. **起点**：复用 `F.Surface.Pixels` 的相机相对位置（word 0..2），或由 Depth 重建；两者必须一致，建议与 `KIndirectEvaluateGlsl` 一致地用 Surface 位置（省一次重构），但要处理 `flags` 缺失像素回退到深度重构。
3. **射线方向**：UE 中方向光 `LightParameters.Direction` 就是“指向光源的 L”（`DeferredLightingCommon.ush:341-342` 直接把 `LightData.Direction` 当 `L`）。Maho 的 word 28..30 是 emission axis，**方向符号必须先确认**（若 emission 远离光源，需要取负）；建议在单测里用“光源在上方、平面在下”的构造钉死符号。
4. **屏幕空间长度**：UE 的 `ContactShadowLengthInWS` 与“屏幕空间相对长度”两种模式。Maho 没有 `View.ScreenRayLengthMultiplier`，等价量为“该深度处 1 像素对应的世界长度”乘像素数；用 Maho 的投影参数（`ScaleY`、`DepthA/B`）自行推导，或者在 push constant 里直接传“世界长度”单一语义（**建议一期只做世界长度**，避免两套语义 + 倍率补偿的坑）。
5. **输出与合成**：首选“每像素 1 个 float 乘子”写进新的 transient buffer，再与方向光项相乘（等价于 UE 的 `SurfaceShadow *= (1−Occ)`）；如果要在每灯槽 16-bit occlusion 里合成，则注意现有布局是 `visibility = 1 − occlusion/65535`（`IDirectLighting.h`），接触阴影的 `1−Occ` 因子必须换算成 occlusion 的 min 组合（UE 的延迟路径就是 `BO_Min` 合成）。两条路都不需要修改 VSM 文件。
6. **第一步不做**：2×2 降采样/双边上采样、BEND、hair/eye/SSS、非投射者强度 CVar 语义（先固定 Casting=1、NonCasting=0，和 UE 默认一致）。

### 6.5 AO 的消费方式（零材质耦合，建议方案）

- **AO 放置**：`Indirect.Compose` 现在只有 5 个绑定（12..16，`IndirectPasses.h:99-100`），还有 17..19 余量可挂一个新增 `ScreenSpaceAO` buffer。把 `combined = direct + sky`（`KIndirectComposeGlsl.glsl:25-47`）改为 `combined = direct + sky * ao`，保证：
  - 只衰减间接（与 UE 的 AO 消费面一致：`ScreenSpaceAO` 只进间接/反射/天空，不进直接光）；
  - `Direct.Pixels` 语义与 `Indirect` 的 flags/计数/fault 语义不变（`KIndirectEvaluateGlsl.glsl:36-43` 的 fault 仍然只看 Evaluate）；
  - `FrameExport` 自动看到结果（它读 `Indirect.Pixels`）。
- **AO 格式建议**：每像素 `4 words/px`（世界空间单位 `BentNormal.xyz` + 标量 `AO` float bits，与既有 `FIndirect` 的“float bits 无偏置”风格一致，零量化、便于间接天光与精确单测消费）。
- **AO 的计算**：GTAO 用 Maho 的 `FDepthFrame.Depth`（high word = reverse-Z float bits）+ `Pyramid` + `Surface.Pixels`（法线、flags）+ `FView`（jitter/投影/尺寸）。全分辨率，`NUMTAPS=8`、`NumAngles=2`、`BiasMip=0`（对应 UE `SHADER_QUALITY==2`），厚度 0.75，Fade 距离作为预算字段追加在 `FSceneViewBudget` 末尾。
- **不能直接用 UE 的 `AOMultiBounce` / `GetSpecularOcclusion`**：因为 Surface 不产出 BaseColor/Roughness。这一点必须写进设计文档，不要让执行器用“近似 albedo”糊过去（R0 的“不要用兜底掩盖缺失机制”）；等材料求值进入 GpuScene 后再接。

### 6.6 参数与预算建议（首期）

| 参数 | 建议值 | UE 出处 |
| --- | --- | --- |
| NumAngles | 2（可调 1..16） | `PostProcessAmbientOcclusion.cpp:135-140, 465` |
| NumTaps / 质量档 | 8 / 档 2（或 12 / 档 3） | `PPAO.usf:538-563` |
| BiasMip | 0 | `PPAO.usf:550-552` |
| Thickness | 0.75（即 CVar 0.5） | `:442-444` |
| WorldRadius（GTAO） | 由图元尺度定；UE 默认 `FalloffEnd=200`（cm） | `:122-126, 468` |
| FadeDistance | 与可见距离同量级（UE 由设置提供，本报告不臆断默认） | `PPAOCommon.ush:8-13` |
| 接触阴影步数 | 8 | `ScreenSpaceShadows.usf:143` |
| 接触阴影 CompareToleranceScale | 2.0 | `DeferredLightingCommon.ush:73` |
| 接触阴影强度 | Casting=1、NonCasting=0、Length=0（关闭） | `LightRendering.cpp:640-642` |
| 像素半径上限 | 256 | `PPAO.usf:542` |

### 6.7 验收与单测建议

1. **独立参考**：在 CTest 里用 double 手算 `ComputeInnerIntegral`（取一组手工 `h1/h2/Γ/Len`）与 GLSL 输出比对；对“无遮挡平面”断言 AO = 1（需要带 Spatial 或自带 ×π/2）。
2. **边缘场景**：天空像素 AO=1；法线与 view 平行/垂直；HZB mip 越界 clamp；半径小于 1 像素时 `PixelRadius` 下限生效。
3. **接触阴影**：平面 + 上方遮挡体 + 已知光源方向的解析期望值；无遮挡时接触阴影必须恒为 1（防“所有像素被压暗”的自遮挡事故）；射线端点 w<=0 的构造用例；`depth==0` 起点用例。
4. **开关等价**：新机制关闭时不分配新 buffer、不记录新 pass、既有帧逐字节一致（`FSceneViewBudget` 末尾追加字段 + `EnableViews` 校验）。
5. **R13/R14**：用现有 fixture 的 `Stop()` 自动获得 0 validation / 0 leak 断言。

### 6.8 迁移风险清单

- 5.6 的两个不一致（Spatial 线程组、DownsampleFactor 写死 1.0）是**不要照抄**的典型。
- 接触阴影缺少 `w<=0`/背景起点保护，是**必须补**的缺口。
- Maho 的 HZB 在 SSBO 里：`GetHZBDepth` 不能照搬成 Texture 采样，要按 `FDepthLayout` 做 level 偏移与边界 clamp。
- View 空间基与 UE 一致（都是 +Forward 为 z），但世界→视图的变换在 Maho 是 `transpose(basis)`，不要漏掉。
- `r.ContactShadows` 与 `AmbientOcclusion*` 的部分默认值不在本次可读范围，落地时以项目自身预算结构为准，不要在实现里硬编码本报告没有给出出处的数值。

---

## 附：本报告引用的关键源码行号速查

| 内容 | 路径:行 |
| --- | --- |
| GTAO 质量档（taps / bias mip / 半径上限） | `Engine/Shaders/Private/PostProcessAmbientOcclusion.usf:538-563` |
| `GTAOParams[5]` 布局注释 | `.../PostProcessAmbientOcclusion.usf:566-571` |
| 地平线搜索（HZB 版） | `.../PostProcessAmbientOcclusion.usf:697-768` |
| mip 阶梯 | `.../PostProcessAmbientOcclusion.usf:716-733` |
| 内积分闭式 | `.../PostProcessAmbientOcclusion.usf:771-795` |
| 内积分半球 clamp | `.../PostProcessAmbientOcclusion.usf:786-788` |
| 多角度平均 / 2π 归一 / 淡出 | `.../PostProcessAmbientOcclusion.usf:906-915` |
| 空间滤波平面拟合 + 权重 20000 | `.../PostProcessAmbientOcclusion.usf:1471-1576` |
| 空间滤波 `×π/2` + power/intensity | `.../PostProcessAmbientOcclusion.usf:1571-1576` |
| `ScreenSpaceAOParams[5]` 语义注释 | `Engine/Shaders/Private/PostProcessAmbientOcclusionCommon.ush:8-13` |
| `GetHZBDepth` | `.../PostProcessAmbientOcclusionCommon.ush:33-38` |
| `TakeSmallerAbsDelta` | `.../PostProcessAmbientOcclusionCommon.ush:65-71` |
| `LookupDeviceZ` | `Engine/Shaders/Private/SceneTexturesCommon.ush:74-93` |
| `ConvertFromDeviceZ` / `ScreenToViewPos` | `Engine/Shaders/Private/Common.ush:1427-1443` / `:1720-1727` |
| `GetScreenRayLengthMultiplierForProjectionType` | `Engine/Shaders/Private/Common.ush:1567-1570` |
| IGN（带帧） | `Engine/Shaders/Private/RandomInterleavedGradientNoise.ush:11-18` |
| `AOMultiBounce` | `Engine/Shaders/Private/DeferredShadingCommon.ush:1288-1294` |
| `ApplyBentNormal` | `Engine/Shaders/Private/BasePassCommon.ush:229-266` |
| `BentNormalAO_ToSphericalGaussian` | `Engine/Shaders/Private/SphericalGaussian.ush:192-219` |
| 天空光 AO/BentNormal 合成 | `Engine/Shaders/Private/SkyLightingDiffuseShared.ush:32-83` |
| 锥-锥交 + DFAO 镜面遮蔽 | `Engine/Shaders/Private/SkyLightingShared.ush:9-19,25-64` |
| Lagarde 镜面遮蔽 | `Engine/Shaders/Private/ReflectionEnvironmentShared.ush:131-134` |
| Lumen 镜面遮蔽 + BentNormal 打包 | `Engine/Shaders/Private/Lumen/LumenScreenSpaceBentNormal.ush:41-62` |
| Lumen Short-Range AO/BentNormal 累积 | `Engine/Shaders/Private/Lumen/LumenScreenSpaceBentNormal.usf:40-200` |
| 接触阴影射线内核 | `Engine/Shaders/Private/ScreenSpaceShadowRayCast.ush:9-65` |
| 接触阴影独立 pass | `Engine/Shaders/Private/ScreenSpaceShadows.usf:123-152` |
| 接触阴影内联路径 | `Engine/Shaders/Private/DeferredLightingCommon.ush:161-235` |
| `ShadowRayCast` 封装 | `Engine/Shaders/Private/DeferredLightingCommon.ush:65-98` |
| `CastContactShadow` | `Engine/Shaders/Private/DeferredShadingCommon.ush:396-403` |
| 接触阴影上采样 | `Engine/Shaders/Private/ShadowFactorsUpsampleCommon.ush:14-91` |
| GTAO CVar 默认值 | `Engine/Source/Runtime/Renderer/Private/CompositionLighting/PostProcessAmbientOcclusion.cpp:89-155` |
| `GetGTAOShaderParameters` | `.../PostProcessAmbientOcclusion.cpp:416-472` |
| `GetHZBParametersForAO` | `.../PostProcessAmbientOcclusion.cpp:476-509` |
| GTAO 三种执行形态选择 | `.../PostProcessAmbientOcclusion.cpp:284-308` |
| 接触阴影 pass 参数/调度 | `Engine/Source/Runtime/Renderer/Private/Shadows/ScreenSpaceShadows.cpp:97-130,286-357` |
| 接触阴影 blend 合成 | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:674-778,2910-2915` |
| 灯光侧接触阴影参数 | `Engine/Source/Runtime/Renderer/Private/LightRendering.cpp:157-185,262-290,638-657` |
