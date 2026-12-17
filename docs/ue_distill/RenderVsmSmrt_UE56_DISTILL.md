# UE 5.6 方向光 VSM SMRT (Shadow Map Ray Tracing) 工业方案蒸馏

> 范围：本报告只蒸馏 **方向光 Virtual Shadow Map 的 SMRT 软阴影路径**，包括射线生成、步进状态机、斜率/容差保护、蓝噪声/圆盘采样、Renderer C++ 的 CVar 与 Uniform 传递，以及向 MahoEngine2 移植时的单位/深度空间换算与裁剪建议。
>
> 取证约定：本报告只引用实际读到的 UE 5.6 源码相对路径与行号；不包含本机绝对路径。所有源码引用都落在 `Engine/Shaders/...` 与 `Engine/Source/...`。未读到源码的结论一律不写。
>
> 本文档是唯一输出文件：`docs/ue_distill/RenderVsmSmrt_UE56_DISTILL.md`。

---

## 0. 先读结论：这份实现的“骨架”与最容易误读的 6 个点

1. **SMRT 主路径在方向光 per-light 投影 Compute Shader 中执行**。`ProjectLight()` 对方向光调用 `TraceDirectional()`；`TraceDirectional()` 内部用固定模板 `SMRTRayCast()` 逐条射线步进。模板通过 `#define SMRT_TEMPLATE_RAY_STRUCT` 二次 include 做“HLSL 模板”。证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:269-289`、`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:147-150`、`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTTemplate.ush:17-24`。

2. **方向光通常不经过 OnePassProjection**。`ShouldCompilePermutation()` 明确禁止 `DIRECTIONAL_LIGHT && ONE_PASS_PROJECTION`；方向光走 per-light 分支并写 `OutShadowFactor`。因此 `FilterVirtualShadowMapSampleResult()` 只在一遍式投影循环里被调用，方向光 SMRT 结果**没有**这道过滤。证据：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapProjection.cpp:179-188`、`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:817-892`、`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionFilter.ush:12-27`。

3. **`Pow2(x)` 在 UE Common.ush 里是 `x*x`，不是 `2^x`**。SMRT 的 `SampleTime` 是二次曲线，不是指数曲线。把它误读成 `exp2` 会完全改变采样分布。证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTTemplate.ush:41-55`、`Engine/Shaders/Private/Common.ush:1130-1133`。

4. **SMRT 的射线方向只由光源圆盘决定，texel dither 只扰动射线起点，不扰动方向**。`TexelOffset` 被加到 `RayStartUVZ.xy` 和 `RayStartUVZ.z`，`RayStepUVZ` 不变。证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:94-118`、`:240-256`。

5. **方向光 SMRT 实际用的是 shading normal（G-Buffer WorldNormal），不是几何法线**。`GetEstimatedGeoWorldNormal()` 虽然存在，注释写着“Not currently used”，全 VSM Shader 内只有定义没有调用；`GetProjectionShadingInfo()` 从 G-Buffer/Substrate 取 WorldNormal。证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:56-100`、`:114-137`、`:222`。这是“微三角形几何法线噪点 vs 着色法线”问题的关键事实。

6. **`SMRTDirectionalGetInitialBias` 这个名字在本源码树中不存在**。实际逻辑是 `ComputeOptimalSlopeBiasDirectional()` + `SMRTClipmapRayInitialize()` 里的 `OptimalBias` 扣除。且扣除的是 **RayStartOffset（屏幕空间射线偏移）已产生的深度偏置**，不是 `NormalBias`。证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:31-36`、`:84-122`；在 VirtualShadowMaps 目录检索没有 `SMRTDirectionalGetInitialBias`。

---

## 1. 工业实践总览与模块入口索引

### 1.1 在 VSM 中的位置

方向光 VSM 的 CPU 侧由 `FVirtualShadowMapClipmap` 建立 clipmap，GPU 投影 Shader 在 `VirtualShadowMapProjection` 中按像素读取 G-Buffer/深度，计算屏幕射线偏移、NormalBias、SMRT 参数，然后执行 SMRT。SMRT 的职责是：**不止比较单点深度，而是在 shadow map 里沿“接收点 → 光源”的射线做有限步进，用多条圆盘采样射线估计半影亮度，并输出 `ShadowFactor`（0=全遮挡，1=无遮挡）与 `OccluderDistance`。**

主入口：

| 环节 | 文件与行号 | 符号/作用 |
|---|---|---|
| 投影 Compute Shader 入口 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:770-893` | `VirtualShadowMapProjection`，8×8 tile、Morton 重排、读 SceneDepth 与 G-Buffer |
| 每个光源投影 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:179-319` | `ProjectLight()`，方向光分支、backface、NormalBias、屏幕射线、SMRT |
| 方向光 SMRT 主函数 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:175-319` | `TraceDirectional()` |
| 射线状态 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:73-82` | `FSMRTClipmapRayState` |
| 射线起点与偏置 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:84-122` | `SMRTClipmapRayInitialize()` |
| 单步采样 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:124-145` | `SMRTFindSample()` |
| 通用步进模板 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTTemplate.ush:26-137` | `SMRTRayCast()` |
| 光线追踪参数 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTCommon.ush:44-88` | `VirtualShadowMapGetRandomSample()`、`GetSMRTTraceSettingsDirectional()` |
| 屏幕空间射线 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapScreenRayTrace.ush:12-61` | `VirtualShadowMapScreenRayCast()` |
| clipmap 选择 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:38-71` | `GetMappedClipmapId()` |
| clipmap 采样/回退 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:191-264` | `SampleVirtualShadowMapClipmap()` |
| 非 SMRT 单点采样回退 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:365-442` | `SampleVirtualShadowMapDirectional()` |
| 最优斜率偏置 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:266-297` | `ComputeVirtualShadowMapOptimalSlopeBias()` |
| 投影数据 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionStructs.ush:10-116` | `FVirtualShadowMapProjectionShaderData` 解码 |
| 蓝噪声 | `Engine/Shaders/Private/BlueNoise.ush:1-28` | `BlueNoiseScalar()`、`BlueNoiseVec2()` |
| 圆盘采样 | `Engine/Shaders/Private/MonteCarlo.ush:113-135` | `UniformSampleDiskConcentric()` |
| 切线基 | `Engine/Shaders/Private/MonteCarlo.ush:11-23` | `GetTangentBasis()`（方向光主路径不用，局部光用） |
| 蓝噪声纹理参数 | `Engine/Source/Runtime/Renderer/Private/BlueNoise.cpp:26-55` | 从纹理尺寸计算 `Dimensions` 与 2 的幂 `ModuloMasks` |
| CVar 定义与默认值 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:118-157, 399-513` | 所有 SMRT、NormalBias、ScreenRayLength、PageDilation CVar |
| Uniform 填报 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:561-657` | 送入 `FVirtualShadowMapUniformParameters` |
| Uniform 声明 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:145-213` | Shader 全局参数结构 |
| clipmap 配置/分辨率/Z 范围 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:29-76, 230-239, 283-306, 334-447` | 分辨率偏置、FirstLevel、ZRangeScale、投影矩阵 |
| 光源角度 → `SourceRadius` | `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:415-446` | `sin(0.5 * DegToRad(LightSourceAngle))` |
| 投影 Shader 宏/排列 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapProjection.cpp:95-210, 294-307` | `SMRT_EXTRAPOLATE_SLOPE`、`SMRT_TEMPLATE_STATIC_SAMPLES_PER_RAY` 等 |

### 1.2 方向光 SMRT 的完整链路（一图先览）

```
CPU: FVirtualShadowMapClipmap
  ├─ LightDirection = Proxy->GetDirection()                       (Clipmap.cpp:199)
  ├─ ResolutionLodBias = interpolate + log2(LodScale) + light bias (Clipmap.cpp:230-239)
  ├─ FirstLevel / LastLevel / ZRangeScale                         (Clipmap.cpp:44-76)
  ├─ Level.ViewToClip = FReversedZOrthoMatrix(...)                (Clipmap.cpp:334-447)
  └─ ProjectionData: matrices / PackedClipmapLevel / TexelDitherScale / LightSourceRadius
                                                                  (Clipmap.cpp:516-567)
GPU: VirtualShadowMapProjection CS
  ├─ 读 SceneDepth → ConvertFromDeviceZ → TranslatedWorldPosition (usf:789-804)
  ├─ ScreenRayLengthWorld = (0.015 * SceneDepth * tanHalfFOV.y)    (usf:806; Common.ush:1565-1570)
  ├─ Noise = BlueNoiseScalar(pixel, StateFrameIndex)              (usf:807)
  ├─ ProjectLight()
  │   ├─ 方向光: L = Light.Direction; backface test               (usf:199-206)
  │   ├─ NormalBias: position += WorldNormal * biasLength         (usf:245-250; Common.ush:139-145)
  │   ├─ ScreenRayCast(SMRTRayOffset) (非 hair、非 subsurface)      (usf:254-267; ScreenRayTrace.ush:12-61)
  │   ├─ RayCount > 0 ? TraceDirectional() : SampleVirtualShadowMapDirectional()
  │   │   ├─ GetMappedClipmapId → 选择射线起点映射到的 clipmap      (Directional.ush:38-71, 193-202)
  │   │   ├─ ComputeDepthSlopeDirectionalUV(WorldNormal)           (Directional.ush:222)
  │   │   ├─ RayLength = 1.5 * DistanceFromViewOrigin              (Directional.ush:229)
  │   │   ├─ for ray i in 0..RayCount-1:
  │   │   │    ├─ BlueNoiseVec2 → 圆盘 E; BlueNoiseVec2 → texel jitter
  │   │   │    ├─ GetRandomDirectionalLightRayDir(Light, E)        (Directional.ush:153-164)
  │   │   │    ├─ SMRTClipmapRayInitialize(...)                    (Directional.ush:84-122)
  │   │   │    ├─ SMRTRayCast(RayState, SamplesPerRay, Noise)      (Template.ush:26-137)
  │   │   │    └─ Hit → OccluderDistance；Miss → RayMissCount++
  │   │   └─ ShadowFactor = RayMissCount / RayCount                (Directional.ush:315-317)
  │   └─ 可选 FirstPerson 合并、subsurface transmission、hair voxel
  └─ 输出 OutShadowFactor (per-light) 或 ShadowMask (one-pass)      (usf:817-892)
```

---

## 2. 方向光 SMRT 完整数据流与状态机

### 2.1 入口与逐像素数据准备

`VirtualShadowMapProjection.usf:770-809`：

1. `WORK_TILE_SIZE` 为 8（`VirtualShadowMapProjection.cpp:75-77`），`MortonDecode(GroupIndex)` 重排 tile 内像素，目的是让页表访问与 wave 梯度更一致（`usf:781-783`）。
2. `DeviceZ = SceneDepthTexture.Load(PixelPos).r`，`SceneDepth = ConvertFromDeviceZ(DeviceZ)`（`usf:789-801`）。
3. `SvPosition = (PixelPos + 0.5, DeviceZ, 1)`，`TranslatedWorldPosition = SvPositionToTranslatedWorld(SvPosition)`（`usf:803-804`）。
4. `ScreenRayLengthWorld = GetScreenRayLengthMultiplierForProjectionType(VirtualShadowMap.ScreenRayLength * SceneDepth).y`（`usf:806`）。透视投影下该函数返回 `View.ScreenRayLengthMultiplier.xy * SceneDepth + zw`，而 `ScreenRayLengthMultiplier.xy = (tanHalfFOV.x, tanHalfFOV.y)`，`zw=0`（`Engine/Source/Runtime/Engine/Private/SceneView.cpp:2643-2652`、`Engine/Shaders/Private/Common.ush:1565-1570`），因此
   ```
   ScreenRayLengthWorld = ScreenRayLengthCVar * SceneDepthView * tanHalfFOV.y
   ```
   `ScreenRayLengthCVar` 默认 0.015，量纲是“屏幕空间比例 × 视图深度 × tan(FOV/2)”。
5. `Noise = BlueNoiseScalar(SvPosition.xy, View.StateFrameIndex)`（`usf:807`）。此标量同时用来抖动屏幕空间射线和 SMRT `SMRTRayCast` 的 `StepOffset`，见 2.3。
6. `ShadingInfo = GetProjectionShadingInfo(PixelPos)`（`usf:809`）取得 G-Buffer 的 `WorldNormal`、是否 subsurface/hair、是否禁止 backface cull（`usf:56-100`）。

### 2.2 `ProjectLight()` 方向光分支

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:179-319`。

```text
ProjectLight(VirtualShadowMapId, Light, ShadingInfo, PixelPos, SceneDepth,
             ScreenRayLengthWorld, TranslatedWorldPosition, Noise, SubsurfaceOpacityMFP)

bIsHairInput = (InputType == INPUT_TYPE_HAIRSTRANDS)                  // usf:190
bBackfaceCull = bCullBackfacingPixels > 0 && !bIsHairInput
                && !ShadingInfo.bDisableBackFaceCulling              // usf:192

#if DIRECTIONAL_LIGHT
  L = Light.Direction                                                  // usf:200
  bInLightRegion = true
  if (bBackfaceCull && IsBackfaceToDirectionalLight(
        ShadingInfo.WorldNormal, Light.Direction, Light.SourceRadius))
      bInLightRegion = false                                          // usf:203-206
#endif

Result = InitVirtualShadowMapSampleResult()                           // usf:239
bValidPixel = bIsHairInput || ShadingInfo.bIsValid

if (bInLightRegion && bValidPixel):
    WorldNormal = (bIsHairInput || ShadingInfo.bIsHair) ? L : ShadingInfo.WorldNormal // usf:245
    if (!ShadingInfo.bIsSubsurface):
        TranslatedWorldPosition += WorldNormal
            * VirtualShadowMapGetNormalBiasLength(TranslatedWorldPosition)               // usf:247-250

    SMRTRayOffset = ScreenRayLengthWorld                               // usf:254
    if (!bIsHairInput && !ShadingInfo.bIsSubsurface):
        if (ScreenRayLengthWorld > 0):
            SMRTRayOffset = VirtualShadowMapScreenRayCast(
                TranslatedWorldPosition, L, ScreenRayLengthWorld, Noise)                 // usf:255-267

    if (GetSMRTRayCount() > 0)
        Result = TraceDirectional(VirtualShadowMapId, Light, PixelPos, SceneDepth,
                                  TranslatedWorldPosition, SMRTRayOffset, Noise, WorldNormal)
    else
        Result = SampleVirtualShadowMapDirectional(
            VirtualShadowMapId, TranslatedWorldPosition, SMRTRayOffset, WorldNormal)     // usf:269-289
```

要点：

- **Backface cull**：方向光用 `IsBackfaceToDirectionalLight()`，`SinAlpha = max(abs(LightSourceRadius), 0.1)`，`dot(Normal, LightDirection) < -SinAlpha` 判为背对光（`Directional.ush:166-173`）。`0.1` 约为 5.7°，注释说为了给法线问题留约 5° 余量。
- **NormalBias 只对非 subsurface 生效**；hair 的 `WorldNormal` 被替换成 `L`，所以 hair 的 NormalBias 是沿光源方向（`usf:245-250`）。
- **ScreenRay** 只在非 hair、非 subsurface 且 `ScreenRayLengthWorld > 0` 时执行；hair/subsurface 直接保留 `SMRTRayOffset = ScreenRayLengthWorld`（`usf:254-267`）。也就是说，它们不是“无偏移”，而是“用完整屏幕射线长度作为射线起点偏移，但不做屏幕空间检测”。
- `TraceDirectional` 的 `TranslatedWorldPosition` 已经是 NormalBias 后的位置；`SMRTRayOffset` 是之后才叠加的独立偏移，所以 **NormalBias 会影响 clipmap 选择，而 SMRTRayOffset 不会**（`SampleVirtualShadowMapDirectional` 的参数注释也说明了这一点：`ProjectionCommon.ush:369-376`）。

### 2.3 NormalBias 公式

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:139-145`。

```glsl
float DistanceToCamera = GetDistanceToCameraFromViewVector(
    TranslatedWorldPosition - View.TranslatedWorldCameraOrigin);
float NormalBiasLength = max(0.02,
    VirtualShadowMap.NormalBias * DistanceToCamera
    / GetCotanHalfFieldOfView().x);
```

- `VirtualShadowMap.NormalBias` 在 C++ 侧是 `CVarNormalBias / 1000`（`VirtualShadowMapArray.cpp:561-564`），CVar 默认 `0.5`，所以 Shader 收到 `0.0005`。
- `GetDistanceToCameraFromViewVector()` 对正交投影有特殊处理：先把长度平方除以视图前向点积，使“相机距离”变成视图平面距离，不是径向长度（`Common.ush:1502-1513`）。但 `TraceDirectional` 里的 `DistanceFromViewOrigin` 用的是 `length(ViewPosition)`，没有正交修正（`Directional.ush:186-187`）。这是移植正交相机时要注意的差异。
- 最小值 `0.02` 是 **UE 世界单位**；UE 世界单位是厘米，Maho 用米时必须换算为 `0.0002 m`。
- 该公式中的 `CotanHalfFOV.x` 是 `1/tan(FOV/2)`（`CommonViewUniformBuffer.ush:22-27`）。

### 2.4 屏幕空间射线 / RayStartOffset

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapScreenRayTrace.ush:12-61`。

```glsl
// usf:806 传入的 RayLength = ScreenRayLengthWorld
// Dither = Noise = BlueNoiseScalar(pixel, frame)

RayStartClip = mul(float4(RayOriginTranslatedWorld, 1), View.TranslatedWorldToClip);
RayDirClip   = mul(float4(RayDirection * RayLength, 0), View.TranslatedWorldToClip);
RayEndClip   = RayStartClip + RayDirClip;

RayStartScreen = RayStartClip.xyz / RayStartClip.w;
RayEndScreen   = RayEndClip.xyz / RayEndClip.w;
RayStepScreen  = RayEndScreen - RayStartScreen;

RayStartUVz = RayStartScreen.xy * View.ScreenPositionScaleBias.xy
            + View.ScreenPositionScaleBias.wz;
RayStepUVz  = RayStepScreen.xy * View.ScreenPositionScaleBias.xy;
// RayStepUVz.z 保留屏幕裁剪空间 z 的步长，xy 来自屏幕 UV 步长

Steps = SCREEN_RAY_SAMPLES (= 4, usf:43 定义)
StepOffset = Dither - 0.5;
Step = 1.0 / Steps;
SampleTime = StepOffset * Step + Step;

StartDepth = SceneDepthTexture.Load(RayStartUVz.xy);

for i = 0..Steps-1:
    SampleUVz = RayStartUVz + RayStepUVz * SampleTime;
    SampleDepth = SceneDepthTexture.Load(SampleUVz.xy);
    if (SampleDepth != StartDepth):                    // 跳过起始像素自交
        if (SampleUVz.z < SampleDepth):              // 屏幕射线跑到几何体后面
            return RayLength * max(0, SampleTime - 1.5 * Step);
    SampleTime += Step;

return RayLength;
```

- 作用：从接收点沿 `L` 方向走一小段屏幕空间，跳过接收者表面附近的自遮挡，再从返回的距离处开始 VSM 射线（`ScreenRayTrace.ush:10-11` 注释）。
- 若遇到几何体背后，会回退 1.5 步，避免正好踩在深度边界上（`ScreenRayTrace.ush:51-53`）。
- `SCREEN_RAY_SAMPLES` 在 `VirtualShadowMapProjection.usf:43` 被定义成 4，优先于 `VirtualShadowMapScreenRayTrace.ush:6-8` 的默认值。
- 失败时（没有遇到背面）返回完整的 `RayLength`，即退化为“完全跳过这段屏幕射线”。
- `SMRTRayOffset` 是沿 `L` 的世界距离，不是投影深度。最终在 `SMRTClipmapRayInitialize` 中被用作 `RayStart = origin + RayDir * RayStartOffset`（`Directional.ush:94`）。

### 2.5 clipmap 起始级选择与映射

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:15-29`、`VirtualShadowMapProjectionDirectional.ush:38-71`。

```glsl
// Common.ush:15-21
float CalcAbsoluteClipmapLevel(BaseProjectionData, TranslatedWorldPosition) {
    ViewToShadowTranslation = PreViewTranslation(shadow) - PreViewTranslation(primary);
    TranslatedWorldOrigin = -ClipmapWorldOriginOffset + ViewToShadowTranslation;
    DistanceToClipmapOrigin = length(TranslatedWorldPosition + TranslatedWorldOrigin);
    return log2(DistanceToClipmapOrigin);
}

// Common.ush:24-29
AbsoluteLevel = CalcAbsoluteClipmapLevel(...) + ResolutionLodBias;

// Directional.ush:38-71
BaseProjectionData = GetVirtualShadowMapProjectionData(VirtualShadowMapId);
ClipmapLevelFloat = CalcBiasedAbsoluteClipmapLevelForSampling(Base, origin);
ClipmapIndex = max(0, int(floor(ClipmapLevelFloat)) - Base.ClipmapLevel);
if (ClipmapIndex >= Base.ClipmapLevelCountRemaining) return INDEX_NONE;

ClipmapId = VirtualShadowMapId + ClipmapIndex;
ProjectionData = GetVirtualShadowMapProjectionData(ClipmapId);
ViewToShadowTranslation = ProjectionData.PreViewTranslation - PrimaryView.PreViewTranslation;
RayOriginShadowTranslatedWorld = origin + ViewToShadowTranslation;
RayStartUVZ = mul(float4(RayOriginShadowTranslatedWorld, 1), ProjectionData.TranslatedWorldToShadowUVMatrix).xyz;

ShadowSample = SampleVirtualShadowMapClipmap(ClipmapId, RayStartUVZ.xy);
if (ShadowSample.bValid && ShadowSample.VirtualShadowMapId > ClipmapId)
    ClipmapIndex += (ShadowSample.VirtualShadowMapId - ClipmapId);

return VirtualShadowMapId + ClipmapIndex;
```

- `ClipmapLevel` 是**绝对虚拟级**，可以是负数；`ClipmapLevelCountRemaining` 是相对当前级的剩余级数（`ProjectionStructs.ush:26-27`、`VirtualShadowMapArray.h:117-120`）。
- 距离到 clipmap 原点用 `length()`，不是 `SceneDepth`；所以 SMRT clipmap 选择是围绕 clipmap 世界原点的，不是围绕相机前向深度。
- `ResolutionLodBias` 已在 `Clipmap.cpp:230-239` 中合并了三项：光的移动/静止分辨率偏置、视口/投影尺度 `Log2(LodScale)`、光源自身的 `GetVSMResolutionLodBias()`，最后 `max(0.0f, ...)`。
- 如果按距离选出的级超出有效级数，返回 `INDEX_NONE`；`TraceDirectional` 对 `INDEX_NONE` 直接返回 `ShadowFactor=1`（全亮），并保持 `bValid=true`（`Directional.ush:193-200`）。
- 随后用 `SampleVirtualShadowMapClipmap()` 在实际 UV 上探测是否有更粗的映射页；若返回了更粗的 `VirtualShadowMapId`，把起始级也退到那一级（`Directional.ush:57-68`）。注释明确说：这是为了避免在 SMRT 循环内被迫使用 fallback levels，fallback 会伤害性能（`Directional.ush:62-64`）。
- `SampleVirtualShadowMapClipmap` 的页表回退与深度归一化见 3.3。

### 2.6 一条 SMRT 射线的状态机

`FSMRTClipmapRayState` 字段（`Directional.ush:73-82`）：

| 字段 | 含义 |
|---|---|
| `ClipmapId` | 初始化时的虚拟 shadow map ID，固定不变 |
| `RayStartUVZ` | 经过 RayStartOffset、texel dither、slope bias 后的起点 UVZ |
| `RayStepUVZ` | 每条射线方向的 UVZ 步长（`RayDir * RayLength` 变换） |
| `ExtrapolateSlope` | 经过 `abs(_33)` 缩放后的最大深度斜率 |
| `PhysicalTexelAddress` | 最近一次有效采样物理地址（调试） |
| `VirtualTexelAddress` | 最近一次有效采样虚拟地址（调试） |
| `SampledClipmapId` | 最近一次有效采样的实际 VSM ID（可能来自更粗级回退） |

```
SMRTClipmapRayInitialize:
    RayStart = origin + RayDir * RayStartOffset
    RayVector = RayDir * RayLength
    RayStartUVZ = RayStart * TranslatedWorldToShadowUVMatrix
    RayStepUVZ  = RayVector * TranslatedWorldToShadowUVMatrix

    OptimalBias = ComputeOptimalSlopeBiasDirectional(DepthSlopeUV, TexelOffset)
    OptimalBias = max(0, OptimalBias - abs(RayStartOffset * _33))
    RayStartUVZ.xy += TexelOffset
    RayStartUVZ.z  += OptimalBias
    ExtrapolateSlope = abs(Settings.ExtrapolateMaxSlope * _33)
    // addresses = 0xffffffff

SMRTRayCast:
    for i = 0..SamplesPerRay:
        t_i = (i == SamplesPerRay) ? 0 : Pow2(TimeScale*i + TimeBias)
        Sample = SMRTFindSample(RayState, t_i)
        // 第一有效样本；第三类容差比较；bBehind；斜率更新；命中/未命中
```

**步进方向**：`SampleTime` 从接近 1 的远端点开始，逐步降到 0，然后最后再采一次 `t=0`（**经偏置后的射线起点**，不是原始接收点）。所以 SMRT 是**从射线远端（靠光一侧）向射线起点回扫**，不是从接收点向外步进。局部光实现也有 “Traces from END to START” 的明确注释（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush:165-177`），方向光共用同一个模板。

### 2.7 输出与传播

- `TraceDirectional` 返回 `FVirtualShadowMapSampleResult`：`bValid`、`ShadowFactor`、`OccluderDistance`、调试字段（`ProjectionCommon.ush:335-347`）。
- `ShadowFactor = RayMissCount / RayCount`，`OccluderDistance` 是命中射线的平均遮挡距离（`Directional.ush:306-317`）。
- 若 `GetSMRTRayCount() == 0`，改用 `SampleVirtualShadowMapDirectional()`：单点采样、使用 `ComputeVirtualShadowMapOptimalSlopeBias`，不做圆盘多射线（`usf:282-289`）。
- 方向光 per-light 输出 `OutShadowFactor[PixelPos] = Result.ShadowFactor.xx`（`usf:885`）。`FilterVirtualShadowMapSampleResult` 不在这条路径上调（对比 `usf:847`）。
- `FIRST_PERSON_SHADOW` 时会把另一张 VSM 的 SMRT 结果合并：`ShadowFactor=min`，`OccluderDistance=min`（`usf:290-334`）。这是可选分支，不是基础 SMRT 必需。
- subsurface 时可选地扩大 `Light.SourceRadius`（见 3.4）并用 `GetShadowFactorSubsurface` 进一步处理（`usf:363-374`、`usf:863-872`）。

---

## 3. 逐函数核心数学与算法蒸馏

### 3.1 `ComputeDepthSlopeDirectionalUV()`：斜率、坐标空间与钳制

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:16-29`。

```glsl
float2 ComputeDepthSlopeDirectionalUV(
    FVirtualShadowMapProjectionShaderData ProjectionData,
    float3 EstimatedGeoWorldNormal,
    bool bClamp = true)
{
    float4 NormalPlaneUV = mul(float4(EstimatedGeoWorldNormal, 0.0f),
                               ProjectionData.TranslatedWorldToShadowUVNormalMatrix);
    float2 DepthSlopeUV = -NormalPlaneUV.xy / NormalPlaneUV.z;

    // Clamp to avoid excessive degenerate slope biases causing flickering lit pixels
    float2 Clamp = 0.05f;
    DepthSlopeUV = bClamp ? clamp(DepthSlopeUV, -Clamp, Clamp) : DepthSlopeUV;
    return DepthSlopeUV;
}
```

#### 推导

设接收者表面的世界空间平面为 \(n \cdot x + d = 0\)。投影到 shadow 的 `(u,v,z)` 空间后，平面法线向量（齐次变换下）经过法线矩阵变成 \(n' = (n_u', n_v', n_z')\)。平面方程 \(n_u'u + n_v'v + n_z'z + c' = 0\)，解得：

\[
z(u,v) = -\frac{n_u'u + n_v'v + c'}{n_z'}
\]

因此

\[
\nabla_{uv} z = \left(\frac{\partial z}{\partial u}, \frac{\partial z}{\partial v}\right)
= \left(-\frac{n_u'}{n_z'}, -\frac{n_v'}{n_z'}\right)
\]

正是代码的 `-NormalPlaneUV.xy / NormalPlaneUV.z`。

- **坐标空间**：输入法线是 **PrimaryView 的 Translated World** 空间；`TranslatedWorldToShadowUVNormalMatrix` 是 `TranslatedWorldToShadowUVMatrix` 的逆转置（`VirtualShadowMapArray.cpp:544-559`、`VirtualShadowMapProjectionStructs.ush:13-14`）。斜率坐标是 **shadow 的 UV + 正交投影深度**，不是世界空间切线基。
- **UV 的 V 翻转**：UV 变换矩阵含 `ScaleMatrix(0.5,-0.5,1) * Translation(0.5,0.5,0)`（`VirtualShadowMapArray.cpp:544-551`），所以 `v` 与常见屏幕坐标相反；斜率符号跟着矩阵走，不要自行改符号。
- **`±0.05` 的含义与单位**：它钳制的是 **clip 深度 / UV** 的斜率，不是世界空间的 `dz/du`。`0.05` 是否可直接复用取决于 Maho 的深度表示（见 5.3）。对 UE 的 reversed-Z ortho `[1..0]`，该钳制在给定 clipmap 级下等价于世界深度斜率 `0.05 / |M33|`。
- **法线来源**：调用处是 `ComputeDepthSlopeDirectionalUV(ProjectionData, WorldNormal)`（`Directional.ush:222`），`WorldNormal` 来自 `GetProjectionShadingInfo()` 的 G-Buffer/Substrate WorldNormal（`usf:56-100`）。函数形参名 `EstimatedGeoWorldNormal` 是历史命名，**实际并非几何法线**。
- `GetEstimatedGeoWorldNormal()` 用 `ddx_fine`/`ddy_fine` 叉积估计几何法线，再与 shading normal 做 `dot < 0.25` 的回退保护（`usf:114-137`），但没有被 VSM 路径调用。若移植时换用它，需要重新评估斜率钳制、背光判定和微三角形噪点，不要直接替换。

### 3.2 `ComputeOptimalSlopeBiasDirectional()` 与射线起点的“不重复偏置”

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:31-36`、`:84-122`。

```glsl
float ComputeOptimalSlopeBiasDirectional(float2 DepthSlopeUV, float2 OffsetUV)
{
    return 2.0f * max(0.0f, dot(DepthSlopeUV, OffsetUV));
}
```

- 这里的 `2.0` 是经验系数（源码注释在 common 版本里写 “2x factor due to lack of precision (probably)”，`ProjectionCommon.ush:285`）。
- `OffsetUV` 是 texel 偏移后的 UV；只取与深度斜率同向的分量，避免在平面倾斜的反方向产生负偏置。
- 该值加到 **射线起点的投影深度** `RayStartUVZ.z` 上，不是加到射线终点或方向。

实际“InitialBias”完整流程（`SMRTClipmapRayInitialize`）：

```glsl
RayStart = RayOriginShadowTranslatedWorld + RayDir * RayStartOffset;          // :94
RayVector = RayDir * RayLength;                                               // :95
RayStartUVZ = mul(float4(RayStart,1), ProjectionData.TranslatedWorldToShadowUVMatrix).xyz;
RayStepUVZ  = mul(float4(RayVector,0), ProjectionData.TranslatedWorldToShadowUVMatrix).xyz;

OptimalBias = ComputeOptimalSlopeBiasDirectional(DepthSlopeUV, TexelOffset);
OptimalBias = max(0.0f, OptimalBias - abs(RayStartOffset * ProjectionData.ShadowViewToClipMatrix._33));

RayStartUVZ.xy += TexelOffset;
RayStartUVZ.z  += OptimalBias;
```

推导“扣除已覆盖部分”：

- `RayStartOffset` 沿光源方向移动起点，投影深度的变化为 `RayStartOffset * _33`（`_33` 在 reversed-Z ortho 中是负数，实际变化取绝对值）。
- 因此 `RayStartUVZ.z` 已经包含了这次屏幕射线偏移带来的深度抬升；如果再把完整的 `OptimalBias` 加上，就会对同一段偏移重复补偿。
- 代码只从 slope bias 中扣除 `abs(RayStartOffset * _33)`，并 `max(0, ...)`。**没有**从 `OptimalBias` 中扣除 NormalBias；NormalBias 是以世界空间位置偏移方式进入的。不要把“防重复”误读为“NormalBias 也参与扣除”。
- 该扣除的目的是避免 `ScreenRay`（RayStartOffset）与 `SlopeBias` 对同一个“接收面倾斜”重复偏置；`NormalBias` 负责接收者沿法线的偏移，是另一条独立保护。

`NormalBias`、`RayStartOffset`、`SlopeBias` 的职责：

| 保护 | 作用位置 | 是否影响 clipmap 选择 | 防止的问题 |
|---|---|---|---|
| NormalBias | `TranslatedWorldPosition`（世界位置） | 是（在 `GetMappedClipmapId` 之前） | 表面掠射/精度导致的接收者自遮挡、未映射页 |
| ScreenRay RayStartOffset | `RayStart = origin + L * offset` | 否（选择级时仍用 NormalBias 后的位置） | 接收者表面附近与深度缓冲不一致、自遮挡 |
| SlopeBias | `RayStartUVZ.z`（起点投影深度） | 否 | 接收者所在平面跨越 texel 时，射线起点深度与采样 texel 的偏差 |
| Texel dither | `RayStartUVZ.xy` 与 z bias | 否 | 隐藏离散 texel 采样造成的 aliasing |

#### 3.2.1 非 SMRT 单点路径的 `ComputeVirtualShadowMapOptimalSlopeBias()`

该方法只在 `SMRTRayCountDirectional == 0` 时由 `SampleVirtualShadowMapDirectional()` 调用，**SMRT 主循环不调用**。读它是为了理解 UE 的“单点最优斜率偏置”基线，以及它与 SMRT 自己那套 dither/slope 的差异。

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:266-297`、`:378-442`。

```glsl
ProjectionData = GetVirtualShadowMapProjectionData(SmSample.VirtualShadowMapId);

// 几何平面变换到 shadow UVZ 空间
float4 NormalPlaneTranslatedWorld =
    float4(EstimatedGeoWorldNormal, -dot(EstimatedGeoWorldNormal, TranslatedWorldPosition));
float4 NormalPlaneUV = mul(NormalPlaneTranslatedWorld,
                           ProjectionData.TranslatedWorldToShadowUVNormalMatrix);
float2 DepthSlopeUV = -NormalPlaneUV.xy / NormalPlaneUV.z;

// 采样 texel 中心相对于采样点 UV 的偏移
float MipLevelDim = float(CalcLevelDimsTexels(SmSample.MipLevel));
float2 TexelCenter = float2(SmSample.VirtualTexelAddress) + 0.5f;
float2 TexelCenterOffset = TexelCenter - SmSample.VirtualTexelAddressFloat;
float2 TexelCenterOffsetUV = TexelCenterOffset / MipLevelDim;

float OptimalSlopeBias = 2.0f * max(0.0f, dot(DepthSlopeUV, TexelCenterOffsetUV));
OptimalSlopeBias = bClamp ? min(OptimalSlopeBias, abs(100.0f * ProjectionData.ShadowViewToClipMatrix._33))
                          : OptimalSlopeBias;

// 若采样到了更粗 clipmap，深度空间也相应变化
OptimalSlopeBias *= float(1u << (SmSample.VirtualShadowMapId - RequestedVirtualShadowMapId));
return OptimalSlopeBias;
```

- 同样是“平面斜率 × texel 中心偏移”的支持函数，但这里的 2 倍系数和 clamp 上限是 `100 * |_33|`，不是 SMRT 的 `±0.05` 斜率钳制（`:285-294`）。
- `SmSample` 可能来自更粗跳级，因此最后要按 `2^(采样级 - 请求级)` 缩放（`:291-294`）。
- 单点路径的深度比较：

```glsl
RayStartBias = -RayStartDistance * ProjectionData.ShadowViewToClipMatrix._33;   // :427
BiasedDepth = SmSample.Depth - OptimalSlopeBias - RayStartBias;                 // :428
if (BiasedDepth > ShadowUVz.z) {                                                // :430
    Result.ShadowFactor = 0.0f;
    Result.OccluderDistance = ComputeOccluderDistanceOrtho(...);                // :433-436
}
```

这与 3.2 中 SMRT 起点的 `OptimalBias - abs(RayStartOffset * _33)` 是同一个“RayStart 深度偏置扣除”的思想；区别是 SMRT 用 `ComputeOptimalSlopeBiasDirectional(DepthSlopeUV, TexelOffset)` 并自己在 `SMRTClipmapRayInitialize` 中扣除，不需要 `SampleVirtualShadowMapDirectional` 里的 texel 中心偏移。

### 3.3 clipmap 映射、回退与深度范围

#### 3.3.1 clipmap 级半径与 Z 范围

证据：`VirtualShadowMapClipmap.cpp:157-165`、`:342-447`。

```text
R(L) = 2^(L+1)                         // GetLevelRadius；L 是绝对级，可为负
HalfLevelDim = 2 * R(L)                // 构造 FReversedZOrthoMatrix 的 Width/Height 实参
ViewRadiusZ = R(L) * ZRangeScale       // ZRangeScale 默认 1000
```

`FReversedZOrthoMatrix` 的矩阵元素（`Engine/Source/Runtime/Core/Public/Math/OrthoMatrix.h:65-71`）：

\[
M_{33} = -ZScale,\quad M_{43} = 1 - ZOffset \cdot ZScale
\]

非 `ForceInvalidate && CullDynamicTightly` 路径：

```text
ZScale  = 0.5 / ViewRadiusZ
ZOffset = ViewRadiusZ + ViewCenterDeltaZ
ViewToClip = FReversedZOrthoMatrix(HalfLevelDim, HalfLevelDim, ZScale, ZOffset)
```

`ForceInvalidate && CullDynamicTightly` 路径：

```text
CullingEndDistance = GetLevelRadius(AbsoluteLevel - ResolutionLodBias)
ViewRangeZ = CullingEndDistance + ViewRadiusZ
ZScale = 1 / ViewRangeZ
ZOffset = ViewRadiusZ
```

因此 clipping 后：

\[
d_{\text{clip}} = M_{33} \cdot z_{\text{view}} + M_{43}
\]

- 在 reversed-Z ortho 下，\(M_{33}\) 为负，`d_clip` 与 `z_view` 方向相反；`d_clip` 越大表示越靠近光源（这也是 SMRT 的 `SampleDepth > ReferenceDepth` 命中语义，见 3.5）。
- `ViewRadiusZ` 是**半范围**；全范围约 `2 * ViewRadiusZ`。代码把 Z 范围扩大到 `R * 1000`，注释明确说既是为了避免缓存失效，也是“better accomodates SMRT where we want to avoid stepping outside of the Z bounds of a given clipmap”（`Clipmap.cpp:334-338`）。如果 Maho 的 Z 范围太窄，SMRT 的长射线会走出 Z 范围，从而出现本可避免的采样缺失。
- `ZRangeScale` 的 CVar 描述要求一般至少 10，太小会导致过多缓存失效；太大导致深度精度和闪烁（`Clipmap.cpp:71-75`）。
- 正交投影的 `M33` 和 `M43` 被用于 SMRT 的 `_33` 缩放与 `ComputeOccluderDistanceOrtho`，移植时必须保留同一套深度范围定义。

#### 3.3.2 clipmap 页回退

证据：`VirtualShadowMapProjectionCommon.ush:191-264`、`:147-189`。

`SampleVirtualShadowMapClipmap(VirtualShadowMapId, ShadowMapUV)`：

1. 先按请求级在页表中查基础页：`ShadowGetPhysicalPage(CalcPageOffset(VirtualShadowMapId, 0, BasePage))`（`:199-201`）。
2. 如果该项 `bAnyLODValid`，可能带一个 `LODOffset`（更粗的级偏移）：`ClipmapLevelId = VirtualShadowMapId + ClipmapLevelOffset`（`:203-205`）。
3. 当 `ClipmapLevelOffset > 0` 时，用整数页变换 `CalcClipmapOffsetLevelPage()`（`:180-189`）把请求级页映射到粗级页，并用 `CalcClipmapRelativeTransform()` 的 `Scale`/`Bias` 把粗级 UV 映射到请求级 UV（`:157-175`）。
4. 粗级读取的物理深度要转换回请求级深度：

```glsl
Result.Depth = (SampleVirtualShadowMapPhysicalDepth(PhysicalTexelAddress) - DepthLevelBias)
               / DepthLevelScale;                    // :240
```

其中 `DepthLevelScale = Transform.Scale`，`DepthLevelBias = Transform.Bias.z`，来自粗级到请求级的相对变换（`:220-223`、`:239-240`）。

这个深度换算很重要：**SMRT 在基础级记录 `ReferenceDepth`，但采样可能来自更粗级；回退级的深度必须先换算回基础级，否则 `CompareTolerance` 和深度比较全部失真。**

`GetMappedClipmapId` 选择级时也会先用这个函数探测实际映射页，然后才把起始级退到更粗级（`Directional.ush:59-68`）。

### 3.4 太阳圆盘 / 半影射线生成

#### 3.4.1 光源角 → `SourceRadius` → `SinAlpha`

证据：`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:415-446`、`:1045-1056`。

```cpp
LightParameters.SourceRadius =
    FMath::Sin(0.5f * FMath::DegreesToRadians(LightSourceAngle));
LightParameters.SoftSourceRadius =
    FMath::Sin(0.5f * FMath::DegreesToRadians(LightSourceSoftAngle));
```

- `LightSourceAngle` 是**全角（度）**（渲染侧也注释说明 `GetLightSourceAngle()` 返回 full angle，`Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1762-1763`）；`SourceRadius = sin(半角)`。
- `UDirectionalLightComponent` 构造函数默认 `LightSourceAngle = 0.5357f`、`LightSourceSoftAngle = 0.0f`（`DirectionalLightComponent.cpp:1054-1055`）。太阳默认约 0.5357°。
- `LightSourceSoftAngle` / `SoftSourceRadius` 在 SMRT 方向光路径里**没有被使用**。
- `IsBackfaceToDirectionalLight()` 再定义局部 `SinAlpha`：

```glsl
float MinSinAlpha = 0.1;                              // ~5.7°
float SinAlpha = max(abs(LightSourceRadius), MinSinAlpha);
return dot(Normal, LightDirection) < -SinAlpha;       // Directional.ush:166-173
```

- **两个 `SourceRadius` 容易混淆**：
  1. `FLightShaderParameters.SourceRadius`（`LightShaderParameters.ush:30`）：来自 `GetLightShaderParameters()`，方向光是 `sin(0.5*LightSourceAngle)`（`DirectionalLightComponent.cpp:429`）。SMRT 圆盘射线与 `IsBackfaceToDirectionalLight` 用这个。
  2. `FVirtualShadowMapProjectionShaderData.LightSourceRadius`（`ProjectionStructs.ush:31`）：Clipmap 侧由 `GetSourceRadius()` 填入（`Clipmap.cpp:544`）。`FLightSceneProxy::GetSourceRadius()` 的基类实现返回 `0.0f`（`Engine/Source/Runtime/Engine/Public/LightSceneProxy.h:65`），而 `FDirectionalLightSceneProxy` 覆盖了 `GetLightSourceAngle()`（`DirectionalLightComponent.cpp:443-446`）却没有覆盖 `GetSourceRadius()`。因此方向光这份 `ProjectionData.LightSourceRadius` 实际走基类 0；页标记中的 `IsBackfaceToDirectionalLight` 会用 `max(0, 0.1)=0.1`（`VirtualShadowMapPageMarking.usf:636-640`），而投影 SMRT 用的是实际 `Light.SourceRadius`。
  3. 这是本源码树的实证事实，不是推测。移植时 Maho 应明确统一或有意区分“顶点/页标记用源角”和“逐像素圆盘采样用源角”，否则可能出现页标记与投影的背光裁剪阈值不一致。
- **C++ 到 Shader 的传递链**：per-light 方向光投影在 `RenderVirtualShadowMapProjectionCommon()` 里执行 `LightProxy->GetLightShaderParameters(LightParameters)`，再 `LightParameters.MakeShaderParameters(View.ViewMatrices, Exposure, PassParameters->Light)`（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapProjection.cpp:266-275`）；`MakeShaderParameters()` 把 `SourceRadius` 直接复制进 `FLightShaderParameters`（`Engine/Source/Runtime/Engine/Private/Components/LightComponent.cpp:409-419`）。所以 `ProjectLight()` 的 `Light.SourceRadius` 正是 `FMath::Sin(0.5 * LightSourceAngle)`，而不是上面第 2 条的 Clipmap `ProjectionData.LightSourceRadius`。
- **对“Projection.cpp 的 SinAlpha”作精确校正**：本源码树的 `VirtualShadowMapProjection.cpp` 中并不定义名为 `SinAlpha` 的变量；`SinAlpha` 只存在于 `IsBackfaceToDirectionalLight()` 内部（`VirtualShadowMapProjectionDirectional.ush:166-173`）。`Projection.cpp` 中与光源角相关的只有 `CVarSubsurfaceShadowMinSourceAngle` → `SubsurfaceMinSourceRadius`（`Projection.cpp:48-55, 238`），以及把代理的 `Light.SourceRadius` 通过 `FLightShaderParameters` 传入（`:266-275`）。方向光的常规半影圆盘完全使用后者，不读 `LightSourceAngle` 本身。

#### 3.4.2 圆盘采样与切线基

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:153-164`、`Engine/Shaders/Private/MonteCarlo.ush:113-135`。

```glsl
float3 RayDir = Light.Direction;
{
    float2 DiskUV = UniformSampleDiskConcentric(E) * Light.SourceRadius;
    float3 N = RayDir;
    float3 dPdu = cross(N, (abs(N.x) > 1e-6f) ? float3(1,0,0) : float3(0,1,0));
    float3 dPdv = cross(dPdu, N);
    RayDir += dPdu * DiskUV.x + dPdv * DiskUV.y;
}
return normalize(RayDir);
```

- `E` 是 2D 均匀蓝噪声采样，`UniformSampleDiskConcentric(E)` 返回单位圆盘内**按面积均匀**的点；再乘以 `Light.SourceRadius`。注意代码做的是“切平面均匀圆盘 + 归一化”，不是对球冠按立体角均匀采样；对太阳这种小角度二者差异可忽略，但如果 Maho 要支持很大的 `LightSourceAngle`，需要明确选择哪一种分布。
- 切线基是**方向光内联构造**的，不是 `GetTangentBasis()`。局部光使用 `GetTangentBasis(ConeAxis)`（`VirtualShadowMapProjectionSpot.ush:338`）；方向光用上述分支避免 `N` 与所选轴平行。
- `UniformSampleDiskConcentric` 精确实现（`MonteCarlo.ush:113-135`）：

```glsl
// p = 2E - 0.99999994  （比 1 略小，保证输出半径在 [0,1)）
// a = abs(p); Lo = min(a.x,a.y); Hi = max(a.x,a.y)
// Phi = (PI/4) * (Lo/(Hi + 2^-64) + 2 * (a.y >= a.x))
// Radius = Hi
// Disk = sign-preserving(cos(Phi), sin(Phi))  // 从 p 复制符号位
// return Disk * Radius
```

- `E` 若为 `(0,0)` 等退化输入，`Hi + Epsilon` 防止 0/0（`MonteCarlo.ush:121-122`）。
- 射线方向只由 `E` 和光源角决定，与 texel 抖动无关。
- `GenerateRayDirectional()`（`Directional.ush:321-348`）也调用同样的 `GetRandomDirectionalLightRayDir()`，但它**不是方向光 VSM SMRT 主路径**，而是 hair voxel 路径的射线生成：在 `Projection.usf:399-408` 中，`VirtualShadowMap.SMRTRayLengthScale * 100` 与 `GenerateRayDirectional()` 被用于 hair voxel traversal。不要误把该函数当作 SMRT 主循环入口。

#### 3.4.3 texel 抖动比例

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:204-220`、`:243-245`。

```glsl
PerLightTexelDitherScale =
    Settings.TexelDitherScale * ProjectionData.TexelDitherScale;

DitherScale = 0;
if (PerLightTexelDitherScale > 0) {
    DitherScale =
        ((0.5f / float(CalcLevelDimsTexels(0))) * PerLightTexelDitherScale
         * DistanceFromViewOrigin)
        / (exp2(ProjectionData.ClipmapLevel - ProjectionData.ResolutionLodBias));
}

TexelOffset = (RandSample.zw - 0.5f) * DitherScale;
```

- `CalcLevelDimsTexels(0) = VSM_VIRTUAL_MAX_RESOLUTION_XY = 128 * 128 = 16384`（`VirtualShadowMapPageAccessCommon.ush:79-82`、`VirtualShadowMapDefinitions.h:11-18`）。
- `Settings.TexelDitherScale` 来自 `r.Shadow.Virtual.SMRT.TexelDitherScaleDirectional`，默认 2.0（`VirtualShadowMapArray.cpp:491-497`、`VirtualShadowMapSMRTCommon.ush:86`）。
- `ProjectionData.TexelDitherScale` 是每个光源自己的 dither scale，默认 1.0（`LightSceneProxy.cpp:149-150`、`LightSceneProxy.h:120-124`），由 `Clipmap.cpp:566` 填入。
- 因此默认 `PerLightTexelDitherScale = 2.0 * 1.0 = 2.0`。
- 注释说该 dither 在 clipmap 级的 texel 空间直接缩放，clipmap 边界可能有视觉不连续；`0.5` 是为了与旧 CVar 保持一致（`Directional.ush:100-103, 204-212`）。
- `ResolutionLodBias` 在分母的 `exp2(L - bias)` 中：更粗的有效分辨率（bias 更大）会让 dither 的 UV 幅度更大。结合 `DistanceFromViewOrigin`，意图是让 dither 量级随阴影 texel 密度变化，且不因 ZRangeScale 变化而改变（`Directional.ush:204-220`）。
- **方向**：`TexelOffset` 只进入 `RayStartUVZ.xy`，不进入 `RayStepUVZ`。`RayStepUVZ` 是在 dither 之前由 `RayDir * RayLength` 算出的（`:95-98`、`:109-110`）。这是“texel 抖动加到起点还是方向”的确切答案：**只加起点。**

#### 3.4.4 射线长度

证据：`Directional.ush:186-187`、`:224-229`。

```glsl
ViewPosition = mul(float4(TranslatedWorldPosition,1), View.TranslatedWorldToView).xyz;
DistanceFromViewOrigin = length(ViewPosition);
RayLength = VirtualShadowMap.SMRTRayLengthScale * DistanceFromViewOrigin;
```

- `SMRTRayLengthScale` 来自 `r.Shadow.Virtual.SMRT.RayLengthScaleDirectional`，默认 1.5（`VirtualShadowMapArray.cpp:499-506`、`:655`）。
- 射线总终点是 `RayStart + RayDir * RayLength`，即 `origin + RayDir * (RayStartOffset + RayLength)`。`RayStartOffset` 不缩短 `RayLength`，所以连同屏幕偏移，实际覆盖距离可略大于 `1.5 * DistanceFromViewOrigin`。
- 源码注释说明：太长的 ray 会导致阴影脱离接触点（除非增加采样数），太短会限制屏幕空间半影的最大尺寸（`Directional.ush:224-228`）。
- 对正交投影，`DistanceFromViewOrigin` 用的是普通 `length(ViewPosition)`，没有 `GetDistanceToCameraFromViewVector` 的正交修正；移植正交相机时需单独处理。

#### 3.4.5 subsurface 对源角的影响

方向光 per-light 分支中，如果 `SubsurfaceOpacityMFP.bDataIsOpacity && Data < 1`，则：

```glsl
Light.SourceRadius = max(Light.SourceRadius,
    (1.0f - SubsurfaceOpacity) * SubsurfaceMinSourceRadius);        // usf:867-871
```

`SubsurfaceMinSourceRadius` 由 C++ 传入：

```cpp
PassParameters->SubsurfaceMinSourceRadius =
    FMath::Sin(0.5f * FMath::DegreesToRadians(CVarSubsurfaceShadowMinSourceAngle.GetValueOnRenderThread()));
```

（`VirtualShadowMapProjection.cpp:238`；CVar 默认 5°，定义在 `Projection.cpp:48-55`。）这会让半透明材质的 SMRT 圆盘变大，模拟光的扩散。Maho 若不需要 subsurface 可裁掉。

### 3.5 `SMRTRayCast()`：步进模板、容差、厚遮挡与斜率外推

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTTemplate.ush:21-137`。

#### 3.5.1 初始化状态与 `SampleTime`

```glsl
const float DepthHistoryNotSet = -10000.0f;
float DepthHistory = DepthHistoryNotSet;
float DepthHistoryTime = -1.0f;
float DepthSlope = 0;
const float TimeScale = -1.0f / NumSteps;
const float TimeBias = 1.0f + (1.0f - StepOffset) * TimeScale;
float PrevReferenceDepth = -1;
bool bValidHit = false;

for (int i = 0; i <= NumSteps; i++) {
    const float SampleTime =
        (i == NumSteps) ? 0 : Pow2(TimeScale * i + TimeBias);
    FSMRTSample Sample = SMRTFindSample(RayState, SampleTime);
    const float ReferenceDepth = Sample.ReferenceDepth;
    ...
}
```

代入 `Pow2(x)=x*x`（`Common.ush:1130-1133`）：

\[
t_i = \left(1 - \frac{i + 1 - \text{StepOffset}}{N}\right)^2
\quad (i=0,...,N-1), \qquad t_N = 0
\]

其中 \(N=\text{NumSteps}=\text{SamplesPerRay}\)，`StepOffset` 是 `Noise`（方向光时为 `BlueNoiseScalar`，`usf:807`）。

例如 `N=8`、`StepOffset=0.5` 时：

`t_0..t_7 = [0.879, 0.660, 0.473, 0.316, 0.191, 0.098, 0.035, 0.004]`，最后 `t_8=0`。

- 采样从远端（接近 1）回到近端（接近 0），间隔在近端变密（二次曲线）；最后再采一次起点 0。
- `StepOffset` 是每个像素每帧一个标量噪声，**不是每条射线独立**；7 条射线共享同一个 `StepOffset`（`TraceDirectional` 把同一个 `Noise` 传给每次 `SMRTRayCast`）。
- `Pow2` 是平方而不是 `exp2`；如果 Maho 用 `exp2` 会得到完全不同的分布。
- `SMRTFindSample` 每次必须设置 `ReferenceDepth`，即使样本无效（模板文件头要求：`Template.ush:9-10`）。`SampleDepth`、`ExtrapolateSlope` 只在有效时更新。

#### 3.5.2 第一有效样本

```glsl
if (Sample.bValid) {
    const float SampleDepth = Sample.SampleDepth;
    if (DepthHistory == DepthHistoryNotSet) {
        DepthHistory = SampleDepth;
        DepthHistoryTime = SampleTime;
        if (SampleDepth > ReferenceDepth) {
            Result.bValidHit = true;
            Result.HitDepth = SampleDepth;
            return Result;
        }
    } else { ... }
    PrevReferenceDepth = ReferenceDepth;
}
```

- 第一个有效样本做**无容差**深度比较：`SampleDepth > ReferenceDepth` 即命中。
- 如果第一样本无效，不会初始化 `DepthHistory`；一直等到第一个有效样本。
- 第一有效样本若未命中，`DepthHistory` 记录该样本深度，`PrevReferenceDepth` 记录该参考深度，供后续容差比较。

#### 3.5.3 后续样本的容差与“厚遮挡”分支

```glsl
const float DeltaReferenceDepth = ReferenceDepth - PrevReferenceDepth;
const float EpsScale = 1.05f;
const float CompareTolerance = abs(DeltaReferenceDepth) * EpsScale;
const bool bBehind = (SampleDepth - ReferenceDepth) > CompareTolerance;
float DepthForComparison = SampleDepth;
float DeltaHistoryTime = SampleTime - DepthHistoryTime;

if (bBehind) {
#if SMRT_EXTRAPOLATE_SLOPE
    DepthForComparison = DepthSlope * DeltaHistoryTime + DepthHistory;
#else
    DepthForComparison = DepthHistory;
#endif
} else {
    if (SampleDepth != DepthHistory) {
        const float SlopeClamp = Sample.ExtrapolateSlope;
        DepthSlope = (SampleDepth - DepthHistory) / DeltaHistoryTime;
        DepthSlope = clamp(DepthSlope, -SlopeClamp, SlopeClamp);
        DepthHistory = SampleDepth;
        DepthHistoryTime = SampleTime;
    }
}

float DepthDiff = ReferenceDepth - DepthForComparison;
float HalfCompareTolerance = 0.5f * CompareTolerance;
bool bHit = abs(DepthDiff + HalfCompareTolerance) < HalfCompareTolerance;
if (bHit) {
    Result.bValidHit = true;
    Result.HitDepth = DepthForComparison;
    return Result;
}
```

关键公式：

1. **相对容差**：
   \[
   T_i = 1.05 \cdot |R_i - R_{i-1}|
   \]
   `R_{i-1}` 是**上一个有效样本**的 `ReferenceDepth`。无效样本不会更新 `PrevReferenceDepth`，所以容差会跨越无效样本的间隔。
   源码注释：加一点相对误差避免数值精度导致漏掉表面；没有它会在完全阴影区域出现闪烁 firefly（`Template.ush:85-88`）。
   因为容差是相对量，`Ref` 差为 0 时容差也是 0；它不是一个固定的深度 epsilon。

2. **`bBehind` 的判定**：
   \[
   \text{SampleDepth} - \text{ReferenceDepth} > T_i
   \]
   在 UE reversed-Z 深度下，`SampleDepth` 更大 = 采样表面更靠光。满足该条件说明当前射线点已经比采样表面更“靠接收者侧”，即进入了“采样表面在光侧、射线在阴影侧”的区域。源码把它叫 `bBehind`。

3. **进入 `bBehind` 时用什么比较**：
   不直接拿当前 `SampleDepth` 当命中深度，而是用 **上一个有效样本的深度历史 `DepthHistory`** 外推到当前 `SampleTime`：
   \[
   C_i = H + S \cdot (t_i - t_H)
   \]
   其中 \(H=\) `DepthHistory`，\(S=\) `DepthSlope`，\(t_H=\) `DepthHistoryTime`。未启用斜率外推时 \(C_i=H\)。
   这是“厚遮挡 / 跨表面”分支的核心：当前样本的深度已经明显落在射线另一侧，直接用当前样本深度会把“射线是否真正穿过上一段表面”误判；用上一段跟踪到的表面外推到当前时间，能检出在离散步进之间被跨过的表面。

4. **非 `bBehind` 时更新表面斜率**：
   \[
   S = \frac{\text{SampleDepth} - H}{t_i - t_H}, \quad \text{clamp}(S, -S_{\max}, +S_{\max})
   \]
   然后 `DepthHistory=SampleDepth`、`DepthHistoryTime=t_i`。`S_max` 是 `Sample.ExtrapolateSlope`。

5. **命中区间**：
   \[
   \left| (R_i - C_i) + \frac{T_i}{2} \right| < \frac{T_i}{2}
   \quad\Longleftrightarrow\quad
   0 < C_i - R_i < T_i
   \]
   即候选遮挡面 \(C_i\) 比参考深度更靠光（正方向），且差距小于一个相对容差。`HitDepth` 返回的是 \(C_i\)，不是当前 `SampleDepth`。
   - 在非 `bBehind` 分支，\(C_i=\text{SampleDepth}\)，所以这是“采样表面刚刚在射线前面一点”的容差命中。
   - 在 `bBehind` 分支，\(C_i\) 是外推的上一表面，所以这是“射线在步进间穿过了上一表面”的命中。

6. **`PrevReferenceDepth` 更新**：只在有效样本块末尾执行（`Template.ush:129`），确保容差基于连续有效采样。

#### 3.5.4 为什么能填补步进空隙、以及漏光权衡

- **填补空隙**：当 `SampleTime` 离散步长跨过表面、当前样本已经足够“靠前/靠后”时，`DepthForComparison` 会使用上一表面的斜率和时间差，在样本之间外推表面位置；因此可以在不增加采样数的情况下发现“射线已穿过表面”，减少薄/斜表面之间的漏光。对应代码：`Template.ush:95-101`。
- **`ExtrapolateMaxSlope` 的作用**：限制外推斜率，防止掠射角/数值错误把表面深度投得过远。`SMRTClipmapRayInitialize` 中先把 CVar 换算到投影深度：

```glsl
Result.ExtrapolateSlope = abs(ExtrapolateSlope * ProjectionData.ShadowViewToClipMatrix._33);
```

（`Directional.ush:117-118`）。注释说这样让最大斜率不随 `ZRangeScale` 改变。CVar 默认 5.0（方向光）；`ExtrapolateMaxSlopeDirectional=0` 时 C++ 关闭 `SMRT_EXTRAPOLATE_SLOPE` 排列（`Projection.cpp:294-305`），此时 `bBehind` 分支退化为 \(C_i=H\)。CVar 描述：更高值允许更软的半影边缘，但会在第二个遮挡体后面引入漏光；设为 0 会稍微提升性能但降低半影质量（`VirtualShadowMapArray.cpp:482-489`）。
- **容差 1.05 的权衡**：太低会在完全阴影区出现 firefly/漏采样；太高会让表面判定变松，可能把本应分离的表面视为同一层，改变半影/自阴影边界。
- **`StepOffset` 抖动**：让采样位置对像素做随机偏移，避免固定步进带来的层次条纹；但每个像素共享同一个 StepOffset，所有射线都沿同一时间偏移，只是 7 条射线的圆盘/起点不同。
- **`DepthHistoryNotSet=-10000`**：注释说明 `DepthHistory` 跨 clipmap 边界时可能为负（“down to -2”），所以不能用 0 作哨兵（`Template.ush:31-35`）；移植到线性深度或非负深度时，最好改成显式 `bHasHistory` 布尔，避免与合法深度冲突。

#### 3.5.5 `bValidSample` / `bResetExtrapolation`

- 无效样本：`SMRTFindSample` 仍然会设置 `ReferenceDepth=SampleUVZ.z`，但 `SampleDepth` 不更新；`SMRTTemplate` 直接跳过整个 `if (Sample.bValid)` 块，所以无效样本不参与命中、历史、斜率和 `PrevReferenceDepth` 更新（`Template.ush:65-130`）。所有样本无效时最终返回 `bValidHit=false`。
- `SMRTFindSample` 会设置 `Sample.ExtrapolateSlope = RayState.ExtrapolateSlope`（`Directional.ush:131`），因此即使采样来自更粗 clipmap，斜率上限仍来自初始级。
- `bResetExtrapolation` 在方向光 `SMRTFindSample` 中**从未设置**（`InitSMRTSample` 默认 false，`Directional.ush:124-145`）。它主要用于局部光跨 cubemap 面的状态切换（`VirtualShadowMapProjectionSpot.ush:165-177` 在切换 face 时设为 true）。所以方向光下 `Template.ush:60-63` 的重置分支实际是死分支；如果 Maho 跨 shadow map 分块/级联切换，可复用这个接口，但必须在自己的 `SMRTFindSample` 里显式设置。

### 3.6 `AdaptiveRayCount`：提前退出的精确条件

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:279-305`、`VirtualShadowMapArray.cpp:414-419`。

```glsl
#if COMPUTESHADER
if (Settings.AdaptiveRayCount > 0) {
    if (i == 0) {
        bool bHit = SMRTResult.bValidHit;
        bool bAllLanesMiss = WaveActiveAllTrue(!bHit);
        if (bAllLanesMiss) break;
    }
    else if (i >= Settings.AdaptiveRayCount) {
        bool bAllLanesHit = WaveActiveAllTrue(RayMissCount == 0);
        if (bAllLanesHit) break;
    }
}
#endif
```

- **首个射线（i=0）**：只有当 **整个 wave 的所有 lane 都未命中**（`WaveActiveAllTrue(!bHit)`）时才提前退出。此时 `RayMissCount` 为 1（或每个 miss 都计数，但所有 lane 都 miss），`RayCount = min(0+1, MaxRayCount)=1`，`ShadowFactor=1/RayCount=1`。
- **后续射线**：当 `i >= Settings.AdaptiveRayCount` 且 **整个 wave 的所有 lane 都满足 `RayMissCount == 0`**（即从第 0 条到当前条全部命中）时退出。默认 `AdaptiveRayCount=1`，因此默认在 **i=1**（第二条射线之后，即已打 2 条）做“全命中”检查。注释写“After 2 iterations and all have hit, assume umbra”（`Directional.ush:296`），与默认值一致。
- **阈值与射线数公式**：

  \[
  \text{RayCount} = \min(i_{\text{exit}} + 1, \text{MaxRayCount})
  \]
  其中 \(i_{\text{exit}}\) 是 `break` 时的 `i`；自然结束则 \(i_{\text{exit}}=\text{MaxRayCount}\)，`RayCount=MaxRayCount`。
  - 全 miss 提前退出：`RayCount=1`。
  - 全 hit 提前退出：至少 `AdaptiveRayCount+1` 条（因为 `else if` 在 `i=0` 不走，且需要到 \(i \ge A\)）。默认 `A=1` 时为 2 条。
  - 若 `AdaptiveRayCount=0`，自适应关闭，始终打满 `RayCountDirectional` 条。
  - 若 `AdaptiveRayCount` 很大（超过 `MaxRayCount-1`），全 hit 检查可能永远不触发，仍然打满。
- **Wave 语义**：`WaveActiveAllTrue` 是 wave 级归约，不是逐像素独立判断。只要一个 lane 不满足，整个 wave 就不会提前退出；这在边界/半影区域会趋于保守，但也意味着复杂度由 wave 内最坏像素决定。移植到 GLSL 要使用对应波前/子组全称操作（或放弃 wave 级优化，改用逐像素条件），并明确误差。
- **编译条件**：代码包在 `#if COMPUTESHADER` 内。方向光投影是 Compute Shader（`Projection.cpp:210` 使用 `SF_Compute`），所以该代码会编译。CVar 描述写“Currently only supported with OnePassProjection”（`Array.cpp:417`），但方向光被 `ShouldCompilePermutation` 排除在一遍式投影之外（`Projection.cpp:185-188`）；也就是说**CVar 描述与 Shader 实际作用范围有文本层面的不一致**。移植时应以实际 Shader 条件为准，并决定是否希望方向光也启用 wave 自适应。
- 头部 hair voxel 的 adaptive 代码是另一段独立实现，使用相同的 `WaveActiveAllTrue` 思路（`usf:470-498`），不属于主 VSM SMRT。

### 3.7 `ShadowFactor` 与 `OccluderDistance` 输出

证据：`Directional.ush:235-317`、`ProjectionCommon.ush:299-309`。

```glsl
uint RayMissCount = 0;
float OccluderDistanceSum = 0;
float MaxOccluderDistance = -1;
for i:
    if (SMRTResult.bValidHit) {
        float OccluderDistance = ComputeOccluderDistanceOrtho(
            RayState.ClipmapId 对应的 ShadowViewToClipMatrix,
            SMRTResult.HitDepth,
            RayState.RayStartUVZ.z);
        OccluderDistanceSum += OccluderDistance;
        MaxOccluderDistance = max(MaxOccluderDistance, OccluderDistance);
    } else {
        ++RayMissCount;
    }
RayCount = min(i + 1U, MaxRayCount);
float OccluderDistance =
    OccluderDistanceSum / float(max(1U, RayCount - RayMissCount));
Result.ShadowFactor = float(RayMissCount) / float(RayCount);
Result.OccluderDistance = OccluderDistance;
Result.RayCount = RayCount;
```

- `ShadowFactor` 就是**未命中射线比例**：全 miss → 1（全亮），全 hit → 0（全暗），部分 → 二项式蒙特卡洛估计。这个估计的 variance 由 `RayCount` 和光源圆盘大小决定。
- 注意没有做阴影因子除 `RayCount` 之外的平均归一化；miss 计数和提前退出关系必须按 3.6 使用。
- `OccluderDistance` 只对命中射线求平均，分母 `max(1, RayCount - RayMissCount)`。如果全 miss，分母为 1，结果为 0。`MaxOccluderDistance` 被计算但**没有用于最终输出**；源码保留了一段注释掉的实验代码，说明可以在 max 与 avg 之间切换（`Directional.ush:308-312`）。当前行为是 **avg**。
- `OccluderDistance` 不是从原始接收点到遮挡物的直接距离，而是：
  1. 用 `RayStartUVZ.z`（已含 RayStartOffset、dither、slope bias 的起点深度）作为 `ReceiverDepth`；
  2. 从 `SMRTResult.HitDepth` 和投影矩阵反算 view Z；
  3. 用 `ComputeOccluderDistanceOrtho()`：

```glsl
OccluderViewZ = (OccluderDepth - ShadowViewToClip._43) / ShadowViewToClip._33;
ReceiverViewZ = (ReceiverDepth - ShadowViewToClip._43) / ShadowViewToClip._33;
Result = ReceiverViewZ - OccluderViewZ;
return max(VIRTUAL_SHADOW_MAP_MIN_OCCLUDER_DISTANCE, Result);
```

（`ProjectionCommon.ush:299-309`；`VIRTUAL_SHADOW_MAP_MIN_OCCLUDER_DISTANCE = 1e-6`，`:13`。）`_43` 是 `M43`，`_33` 是 `M33`。这里的 view Z 单位是 UE 世界单位，所以 `OccluderDistance` 也是世界单位。
- `FVirtualShadowMapSampleResult` 字段语义：`ShadowFactor`: 0=fully occluded, 1=no occlusion（`ProjectionCommon.ush:338`）；`OccluderDistance` 在初始化时为 `-1`，SMRT 结束时覆盖；`bValid` 见下。
- **`bValid` 的边界行为**：`TraceDirectional` 一开始就把 `Result.bValid = true`，并带 TODO “false if all samples of all rays miss pages?”（`Directional.ush:189-190`）。如果所有页都无效，每条射线都 miss，`ShadowFactor=1` 但 `bValid` 仍为 true。无映射 clipmap 时同样返回 `bValid=true, ShadowFactor=1`（`:195-200`）。单点回退 `SampleVirtualShadowMapDirectional` 则在页无效时返回 `bValid=false`（`ProjectionCommon.ush:408-439`）。移植时要补上更明确的“全页缺失”语义，避免把“没有数据”误当“全亮且有效”。
- `Result.ClipmapOrMipLevel` 在每条射线后用 `RayState.SampledClipmapId` 覆盖，是调试字段；如果该射线从未采到有效样本，`SampledClipmapId` 仍为结构体零初始化值，调试显示可能误导（`Directional.ush:258-262`、`:139-141`）。

---

## 4. 蓝噪声、圆盘采样与单帧/时域行为

### 4.1 UE 实际使用的采样源

**不是**每次在 GPU 上现成生成 4D 蓝噪声，而是查两张 128×128×64 的时空蓝噪声纹理（`Engine/Shaders/Private/BlueNoise.ush:5-27`）：

- `BlueNoiseScalar(ScreenCoord, FrameIndex)`：从 `BlueNoise.ScalarTexture` 取标量，返回 `[0,1]`。注释明确：纹理为 128×128×64，沿 xy 空间和 frame 时间都是 blue（无低频），用于 temporal accumulation（`BlueNoise.ush:5-16`）。
- `BlueNoiseVec2(ScreenCoord, FrameIndex)`：从 `BlueNoise.Vec2Texture` 取 2D 向量（`BlueNoise.ush:18-27`）。
- 坐标包装：

```glsl
WrappedCoordinate = uint3(ScreenCoord, FrameIndex) & BlueNoise.ModuloMasks;
TextureCoordinate = uint3(WrappedCoordinate.x,
                          WrappedCoordinate.z * BlueNoise.Dimensions.y + WrappedCoordinate.y,
                          0);
return BlueNoise.ScalarTexture.Load(TextureCoordinate, 0).x;
```

即二维纹理把 `x` 当屏幕 x，把 `y = frame * DimY + screenY` 展平；`z` 是 time。`Dimensions`/`ModuloMasks` 由 C++ 根据纹理尺寸计算（`BlueNoise.cpp:26-43`）：

```cpp
Out.Dimensions = (Size.X, Size.X, Size.Y / max(1, Size.X));
Out.ModuloMasks = ((1 << FloorLog2(Dim.X)) - 1, ...);
```

对 128×128×64：`Dimensions=(128,128,64)`，`ModuloMasks=(127,127,63)`。

> **实现注意**：若引擎在特定配置或回退分支中将 `FBlueNoise` 绑定为 1×1 dummy 纹理，方向光 SMRT 的蓝噪声会退化为常量；`BlueNoise.ush` 的设计目标仍是 128×128×64 时空蓝噪声纹理。Maho 移植时应保证真实蓝噪声资源，或按 4.4 使用无纹理替代。

### 4.2 每条射线如何取随机样本

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTCommon.ush:38-67`。

```glsl
float2 R2Sequence(int n) {
    return frac(float(n) * float2(0.754877669f, 0.569840296f));
}

float4 VirtualShadowMapGetRandomSample(
    uint2 PixelPos, uint TimeIndex, uint SampleIndex, uint MaxSampleCount)
{
    int2 Offset1 = int2(R2Sequence(SampleIndex) * BlueNoise.Dimensions.xy);
    int2 Offset2 = int2(R2Sequence(SampleIndex + MaxSampleCount) * BlueNoise.Dimensions.xy);
    float4 RandomSample;
    RandomSample.xy = BlueNoiseVec2(PixelPos + Offset1, TimeIndex);
    RandomSample.zw = BlueNoiseVec2(PixelPos + Offset2, TimeIndex);
    return RandomSample;
}
```

- `R2Sequence` 是二维 R2 低差异序列，常数来自 `extremelearning.com.au` 文章（`SMRTCommon.ush:38-42`）。它在这里**不是直接生成圆盘样本**，而是给每个 `SampleIndex` 选择不同的 **屏幕空间偏移**，然后仍然从蓝噪声纹理取值。
- 每条射线 i（`SampleIndex=i`，`MaxSampleCount=RayCount`）：
  - `RandomSample.xy`：圆盘采样输入 E；取得自屏幕 `PixelPos + R2(i)` 的蓝噪声，再传给 `UniformSampleDiskConcentric`。
  - `RandomSample.zw`：texel dither；取得自屏幕 `PixelPos + R2(i+RayCount)` 的蓝噪声。
  - `StepOffset`：不用这套 2D 样本，而是用 `Noise = BlueNoiseScalar(SvPosition.xy, View.StateFrameIndex)`（`usf:807`），所有射线共享。
  - 屏幕空间射线 dither 也用同一个 `Noise`（`usf:261-265`）。
- 因为 `R2(i)` 和 `R2(i+RayCount)` 是不同偏移，圆盘样本与 dither 样本在蓝噪声纹理里取的是不同坐标；它们仍然处于同一帧的同一张蓝噪声，但在空间上相关。
- `MaxRayCount` 默认 7，所以 `Offset2` 用 `R2(i+7)`，确保相邻射线的 dither 样本不会与圆盘样本取同一个蓝噪声块。
- `int2(float)` 做截断取整；`R2Sequence` 返回值在 `[0,1)`，所以偏移落在纹理尺寸范围内。
- `BlueNoise.Dimensions.xy` 在 128×128 纹理下为 `(128,128)`。

### 4.3 无 TAA/TSR 时的视觉特征

前提：SMRT 的多射线估计是每个像素一条来源固定的蓝噪声/低差异样本序列。TAA/TSR 会把多帧不同的噪声样本累积，降低方差；没有 temporal accumulation 时，单帧必须直接呈现当前样本。

- **帧号恒定、静态单帧**：所有 `BlueNoiseVec2`、`BlueNoiseScalar` 的 `FrameIndex` 恒定，像素的 7 条射线方向、7 个 texel 偏移、屏幕射线 dither、SMRT `StepOffset` 全部固定。图像静止，不随时间变化。此时：
  - 全亮/全暗区域自适应提前退出，基本只剩 1 条或 2 条射线，`ShadowFactor` 在 0 或 1 附近，视觉上干净。
  - 半影区域每条像素的 `RayCount` 可能不同；7 条射线得到 `ShadowFactor` 是 0、1/7、2/7、...、1 的离散值。空间上叠加蓝噪声/低差异采样，呈**细颗粒的丝网/抖动纹理**，不是平滑半影。
  - 因为蓝噪声的空间频谱没有低频，噪声表现为细密颗粒而不是大块的“盐和胡椒”团块；但**仍然是有限样本噪声**，边缘会有可见的 stipple。`FilterVirtualShadowMapSampleResult` 在方向光路径上没有启用，不能指望它去平滑。
  - 如果 Maho 使用无纹理 fallback 的纯白噪声 hash，会出现更差的、局部成簇的椒盐噪点；这是 4.4 要避免的。
- **帧号递增、但没有 TAA/TSR**：每一帧蓝噪声查表时间维变化，SMRT/Normal/StepOffset 都变。由于没有历史累积，画面不会“收敛”，而是**每帧图案不同的闪烁/沸腾**。在静态相机下这种 temporal flicker 往往比冻结的静态噪声更刺眼；在动态相机下还会和屏幕空间偏移/几何重投影混叠。
- **有 TAA/TSR**：每帧的 blue-noise 样本在时间维低相关（纹理本身是时空 blue noise），历史累积会快速降低方差；这是 UE 设计中使用 `View.StateFrameIndex` 作为时间维、并把 step jitter 设为逐帧标量的原因。注意 `Noise` 的 StepOffset 在 7 条射线间共享，因此时间累积同时也平滑了步进采样位置。
- **方向光 SMRT 没有 `Filter`**：`FilterVirtualShadowMapSampleResult` 只在 one-pass 投影的多光源循环里调用（`usf:847`），方向光是 per-light 分支（`usf:858-892`）。如果 Maho 把方向光也放进 one-pass，需自己决定是否调用该 filter；它的 `1/15` 抖动会在静态单帧里增加另一层噪声（`ProjectionFilter.ush:21-26`）。

### 4.4 无 128×128 蓝噪声纹理时，Maho 的等价高质量替代

以下内容是**无纹理适配建议**（非 UE 源码事实，明确标注）。原则：

1. 不要用“每像素纯 hash”直接生成圆盘/步进噪声。白噪声会在低采样下产生高方差、成团的椒盐感，且在多个 ray 之间缺乏空间排布。
2. 优先方案：准备一张 64×64 或 128×128 的 2D 蓝噪声/低差异 tile（可离线生成 void-and-cluster / 旋转低差异序列），用 UE 的 `R2Sequence` 偏移 + 每帧时间旋转做样本分配。这样最接近 UE 的观感。
3. 无任何纹理时：用 **IGN 作为逐像素低差异基 + R2 作为逐射线偏移 + 同心圆盘/Vogel 圆盘**，并把帧号恒定（无 TAA 时）或缓慢/逐帧变化（有 TAA 时）。

#### 4.4.1 IGN 基础

UE 已有 `InterleavedGradientNoise(uv, FrameId)`（`Engine/Shaders/Private/RandomInterleavedGradientNoise.ush:11-18`）：

```glsl
float InterleavedGradientNoise(float2 uv, float FrameId) {
    uv += FrameId * (float2(47, 17) * 0.695f);
    const float3 magic = float3(0.06711056f, 0.00583715f, 52.9829189f);
    return frac(magic.z * frac(dot(uv, magic.xy)));
}
```

- 每个像素一个近似随机的 `[0,1)` 标量，适合做 `StepOffset` 和屏幕射线 dither。
- IGN 不是真正的蓝噪声，但比白噪声有更好的局部分布、不会出现明显团块；高倍放大可见其规则梯度结构。
- 如果使用 IGN，`FrameId` 的更新策略决定静态/动态：无 TAA 时建议传 0（或固定），有 TAA 时传帧号。

#### 4.4.2 用无纹理方式生成逐射线圆盘 E

可选方案 A：**R2 直接作为圆盘二维输入**（而不是蓝噪声查表偏移）：

```glsl
// 每像素旋转，避免所有 pixel 使用同一朝向
float2 rotation = float2(InterleavedGradientNoise(pixel + 0.5, 0),
                         InterleavedGradientNoise(pixel + 17.5, 0));
float2 E = frac(R2Sequence(rayIndex) + rotation); // 低差异 2D 点
float2 disk = UniformSampleDiskConcentric(E) * LightSourceRadius;
```

- `R2Sequence` 常数和公式直接取自 UE（`SMRTCommon.ush:38-42`），属于可复用数学。
- `rotation` 来自 IGN；`frac` 相当于 Cranley-Patterson 旋转。`E` 仍在 `[0,1)^2`，可以直接喂给 UE 的同心圆盘映射。
- 每条射线取 `R2Sequence(rayIndex)`；如果还需要 texel dither，可用 `frac(R2Sequence(rayIndex + RayCount) + rotation2)` 生成第二个二维样本。
- 注意：这里 R2 同时承担“逐射线旋转”和“逐像素去相关”，与 UE 的“R2 选择蓝噪声查表坐标”在统计目的上等价，但缺少蓝噪声纹理的 2D 蓝频谱；观感会比真蓝噪声略差，但避免了白噪声椒盐。

可选方案 B：**Vogel / Fibonacci 圆盘**（固定 N 条射线的低差异排布）：

```glsl
const float GoldenAngle = 2.399963229728653f; // pi*(3-sqrt(5))
float theta = rayIndex * GoldenAngle + pixelRotation;
float r = sqrt((rayIndex + 0.5) / RayCount);  // 半径平方均匀
float2 disk = r * float2(cos(theta), sin(theta));
disk *= LightSourceRadius;
```

- 这是无纹理时常用的“Vogel disk”；对固定 7 条射线，圆盘覆盖比随机采样稳定，能在相同采样数下降低方差。
- 每像素用 IGN 生成 `pixelRotation`，避免所有像素方向一致造成可见的规则阴影条纹。
- 与 UE 的 `UniformSampleDiskConcentric` 相比：Vogel 是**确定性的分层排布**，不依赖 E 的二维随机；它不会产生 UE 那种逐像素蓝噪声抖动，但在无 TAA/无蓝噪声纹理的场景中更可控。
- 如果采用 `AdaptiveRayCount` 提前退出，Vogel 的前几条射线顺序会影响半影收敛；建议按最大射线数生成顺序，自适应只从中取前 k 条，或对方向做随机排列。

可选方案 C：**离线生成 2D 蓝噪声，再用 UE 的 R2 偏移**：

- 生成 64×64/128×128 的 blue-noise 标量或 Vec2 tile，包装成 Texture2D；按 UE 方式：
  ```glsl
  Offset1 = int2(R2Sequence(i) * NoiseDims.xy);
  E = blueNoiseVec2(pixel + Offset1, frame);
  ```
- 这最接近 UE 的 `VirtualShadowMapGetRandomSample()`，且能保留`StepOffset` 使用另一维标量蓝噪声；如果只有单张标量 tile，可把 `E.x` 用它、另一个噪声用 `IGN(pixel+offset)` 或 R2 旋转。若只有 2D Vec2 tile，则圆盘和 dither 可共用不同偏移的同一张表。
- 没有 3D 时空纹理时，用 `FrameIndex` 做 golden-ratio 旋转（不要用白噪声帧偏移），可起到时间去相关作用。

#### 4.4.3 无 TAA 时的落地建议

- **无 TAA/TSR、目标静态单帧**：把 `FrameIndex` 固定，采用 R2/IGN 或 Vogel，提高有效 ray count（例如 12~16）或添加空间 denoise；不要每帧变化噪声，否则观感是闪烁而不是“收敛”。
- **无 TAA 但相机/光源运动**：可在帧间用极小的低差异时间旋转，但要接受 temporal flicker；更好的做法是空间噪声 + 运动向量/历史或提高采样数。UE 自己不提供无 TAA 的“稳定静态图案”模式；这是 Maho 的设计选择。
- **有 TAA/TSR**：保留 UE 的逐帧 `StateFrameIndex`、R2 偏移和蓝噪声时间维；7 条射线 + 时间累积即可。
- **零高频椒盐目标**：高优先使用蓝噪声 tile（真 blue noise）；次选 IGN+R2/Vogel+逐像素旋转；禁止纯白 hash 作为唯一源。若必须用 hash，至少使用 IGN 的低差异基，并避免在多个 ray/step 间无旋转地重复。

### 4.5 `FilterVirtualShadowMapSampleResult()`（仅作参考）

证据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionFilter.ush:12-27`。

```glsl
const float NoiseScale = (1.0f / 15.0f);
if (In.ShadowFactor > (NoiseScale/4.0f) && In.ShadowFactor < 1.0f) {
    In.ShadowFactor +=
        (BlueNoiseScalar(PixelPos, View.StateFrameIndex) - 0.5f) * NoiseScale;
    In.ShadowFactor = saturate(In.ShadowFactor);
}
```

- 目的：用简单 dither 打散低采样/打包阴影遮罩造成的 banding；注释承认对运动的 subsurface 等平滑梯度并不完美，但在当时对齐 one-pass packing 且通常可接受（`:14-20`）。
- 范围是 `ShadowFactor ∈ (1/60, 1)`；对全遮挡（0）和全亮（1）不抖动；抖动后 `saturate`。
- 方向光 per-light 路径没有调用它；Maho 如果采用单遍多光源，需要自行决定是否启用，并权衡静态单帧下额外噪声。

---

## 5. Renderer C++：CVar 默认值、Uniform 换算与边界避坑

### 5.1 方向光 SMRT 相关 CVar 完整表

以下均为实际读取到的默认值与定义行号。表中 `CVar` 的作用域按源码描述；方向光 SMRT 真正使用的那几列在“作用”里标注。

| CVar | 默认值 | 定义 | 作用/备注 |
|---|---:|---|---|
| `r.Shadow.Virtual.PageDilationBorderSizeDirectional` | `0.05` | `VirtualShadowMapArray.cpp:118-124` | 方向光页标记膨胀：若像素落在页边界 5% 内，也标记相邻页。不是 SMRT 参数；单位是页/页表比例。 |
| `r.Shadow.Virtual.PageDilationBorderSizeLocal` | `0.05` | `Array.cpp:151-157` | 局部光页膨胀。 |
| `r.Shadow.Virtual.ScreenRayLength` | `0.015` | `Array.cpp:399-404` | “长度 of screen space shadow trace away from receiver surface (smart shadow bias) before VSM/SMRT lookup”；Shaders 里乘 SceneDepth 与 tan half FOV；无量纲比例。 |
| `r.Shadow.Virtual.NormalBias` | `0.5` | `Array.cpp:406-412` | 接收者沿法线偏移，随距离缩放；C++ 除以 1000 送 Shader。 |
| `r.Shadow.Virtual.SMRT.AdaptiveRayCount` | `1` | `Array.cpp:414-419` | 全亮/全暗提前退出。CVar 说明称当前仅支持 OnePassProjection；Shader 实际由 `COMPUTESHADER` 控制。 |
| `r.Shadow.Virtual.SMRT.RayCountLocal` | `7` | `Array.cpp:421-426` | 局部光射线数；0 关闭 SMRT。 |
| `r.Shadow.Virtual.SMRT.SamplesPerRayLocal` | `8` | `Array.cpp:428-433` | 局部光每条射线采样数。 |
| `r.Shadow.Virtual.SMRT.MaxRayAngleFromLight` | `0.03` (rad) | `Array.cpp:435-442` | **局部光**射线相对光轴的最大角度；C++ 换算 `1/tan`（`:649`）。方向光不使用。 |
| `r.Shadow.Virtual.SMRT.ExtrapolateMaxSlopeLocal` | `0.05` | `Array.cpp:444-451` | 局部光最大外推斜率。 |
| `r.Shadow.Virtual.SMRT.TexelDitherScaleLocal` | `2.0` | `Array.cpp:453-459` | 局部光 texel dither 比例；太大会在遮挡体附近漏光。 |
| `r.Shadow.Virtual.SMRT.MaxSlopeBiasLocal` | `50.0` | `Array.cpp:461-466` | 局部光最大 depth slope；方向光不使用。 |
| `r.Shadow.Virtual.SMRT.RayCountDirectional` | `7` | `Array.cpp:468-473` | **方向光射线数**；0=禁用 SMRT，走单点回退。 |
| `r.Shadow.Virtual.SMRT.SamplesPerRayDirectional` | `8` | `Array.cpp:475-480` | **方向光每条射线步进数**；循环实际有 N+1 个采样（含起点 0）。 |
| `r.Shadow.Virtual.SMRT.ExtrapolateMaxSlopeDirectional` | `5.0` | `Array.cpp:482-489` | **方向光最大外推斜率**；0 关闭外推并优化性能；越高越软但可能漏光。 |
| `r.Shadow.Virtual.SMRT.TexelDitherScaleDirectional` | `2.0` | `Array.cpp:491-497` | **方向光 texel dither 比例**；太高会在遮挡体附近漏光。 |
| `r.Shadow.Virtual.SMRT.RayLengthScaleDirectional` | `1.5` | `Array.cpp:499-506` | **方向光射线长度**，乘相机距离；越长半影越大但需更多采样/可能脱离接触。 |
| `r.Shadow.Virtual.SMRT.SamplesPerRayHair` | `1` | `Array.cpp:508-513` | 实际用于 `VirtualShadowMap.SMRTHairRayCount`，代码把它当 **hair 射线数**（`Projection.usf:386`）；不是方向光 SMRT 核心。 |
| `r.Shadow.Virtual.ResolutionLodBiasDirectional` | `-0.5` | `VirtualShadowMapClipmap.cpp:29-34` | 方向光分辨率 LOD 偏置；-1 双倍分辨率，+1 减半。 |
| `r.Shadow.Virtual.ResolutionLodBiasDirectionalMoving` | `0.5` | `Clipmap.cpp:36-42` | 移动光源的偏置；随 `r.Shadow.Scene.LightActiveFrameCount`（默认 10，`ShadowScene.cpp:20-26`）过渡回非移动值。 |
| `r.Shadow.Virtual.Clipmap.FirstLevel` | `6` | `Clipmap.cpp:44-49` | 首个 clipmap 级；更低分辨率更高、页数更多。 |
| `r.Shadow.Virtual.Clipmap.LastLevel` | `22` | `Clipmap.cpp:50-55` | 末级；每加一级覆盖范围加倍。 |
| `r.Shadow.Virtual.Clipmap.FirstCoarseLevel` | `15` | `Clipmap.cpp:57-62` | 粗页起始级。 |
| `r.Shadow.Virtual.Clipmap.LastCoarseLevel` | `18` | `Clipmap.cpp:64-69` | 粗页结束级。 |
| `r.Shadow.Virtual.Clipmap.ZRangeScale` | `1000.0` | `Clipmap.cpp:71-76` | clipmap 每级深度范围相对半径的比例；影响 Z near/far；太小缓存失效，太大深度精度下降/闪烁。 |
| `r.Shadow.Virtual.SubsurfaceShadowMinSourceAngle` | `5` (degrees) | `VirtualShadowMapProjection.cpp:48-55` | 仅方向光 subsurface 阴影/透射的最小源角；C++ 取 `sin(0.5*rad)` 传 `SubsurfaceMinSourceRadius`（`:238`）。 |
| `r.Shadow.Scene.LightActiveFrameCount` | `10` | `Engine/Source/Runtime/Renderer/Private/Shadows/ShadowScene.cpp:20-26` | 光源更新后的移动性因子衰减帧数（影响移动分辨率偏置）。 |

### 5.2 Uniform 参数与 C++ 换算

声明：`FVirtualShadowMapUniformParameters`（`VirtualShadowMapArray.h:145-213`）；SMRT 相关成员：

| 字段 | 类型 | Shader 对应 |
|---|---|---|
| `ScreenRayLength` | float | `VirtualShadowMap.ScreenRayLength` |
| `NormalBias` | float | `VirtualShadowMap.NormalBias` |
| `SMRTAdaptiveRayCount` | uint32 | `VirtualShadowMap.SMRTAdaptiveRayCount` |
| `SMRTRayCountLocal` / `SamplesPerRayLocal` / `ExtrapolateMaxSlopeLocal` / `TexelDitherScaleLocal` / `MaxSlopeBiasLocal` / `SMRTCotMaxRayAngleFromLight` | 多种 | 局部光设置 |
| `SMRTRayCountDirectional` | int32 | `VirtualShadowMap.SMRTRayCountDirectional` |
| `SMRTSamplesPerRayDirectional` | int32 | 方向光每射线步数 |
| `SMRTExtrapolateMaxSlopeDirectional` | float | 方向光最大斜率 |
| `SMRTTexelDitherScaleDirectional` | float | 方向光 texel dither |
| `SMRTRayLengthScale` | float | 方向光射线长度比例（CVar 名带 Directional，Uniform 名不带） |
| `SMRTHairRayCount` | uint32 | hair 射线数 |

填报（`VirtualShadowMapArray.cpp:638-657`）：

```cpp
UniformParameters.ScreenRayLength = CVarScreenRayLength.GetValueOnRenderThread();
UniformParameters.NormalBias = GetNormalBiasForShader();          // CVar / 1000
UniformParameters.SMRTAdaptiveRayCount = CVarSMRTAdaptiveRayCount.GetValueOnRenderThread();

UniformParameters.SMRTRayCountLocal = CVarSMRTRayCountLocal.GetValueOnRenderThread();
UniformParameters.SMRTSamplesPerRayLocal = CVarSMRTSamplesPerRayLocal.GetValueOnRenderThread();
UniformParameters.SMRTExtrapolateMaxSlopeLocal = CVarSMRTExtrapolateMaxSlopeLocal.GetValueOnRenderThread();
UniformParameters.SMRTTexelDitherScaleLocal = CVarSMRTTexelDitherScaleLocal.GetValueOnRenderThread();
UniformParameters.SMRTMaxSlopeBiasLocal = CVarSMRTMaxSlopeBiasLocal.GetValueOnRenderThread();
UniformParameters.SMRTCotMaxRayAngleFromLight =
    1.0f / FMath::Tan(CVarSMRTMaxRayAngleFromLight.GetValueOnRenderThread());

UniformParameters.SMRTRayCountDirectional = CVarSMRTRayCountDirectional.GetValueOnRenderThread();
UniformParameters.SMRTSamplesPerRayDirectional = CVarSMRTSamplesPerRayDirectional.GetValueOnRenderThread();
UniformParameters.SMRTExtrapolateMaxSlopeDirectional = CVarSMRTExtrapolateMaxSlopeDirectional.GetValueOnRenderThread();
UniformParameters.SMRTTexelDitherScaleDirectional = CVarSMRTTexelDitherScaleDirectional.GetValueOnRenderThread();
UniformParameters.SMRTRayLengthScale = CVarSMRTRayLengthScaleDirectional.GetValueOnRenderThread();
UniformParameters.SMRTHairRayCount = CVarSMRTRayCountHair.GetValueOnRenderThread();
```

换算要点：

- `GetNormalBiasForShader()`：`CVarNormalBias / 1000.0f`（`:561-564`）。这是 Shader 里 `VirtualShadowMap.NormalBias` 的来源。
- `SMRTCotMaxRayAngleFromLight = 1/tan(angle)` 只用于局部光（方向光不使用该 field）。
- `SMRTRayLengthScale` 直接取方向光 CVar；没有额外单位换算。
- `SMRTExtrapolateMaxSlopeDirectional`/`TexelDitherScaleDirectional`/`SamplesPerRayDirectional`/`RayCountDirectional` 直接取 CVar；`_33` 换算全部在 Shader 里做。
- `ProjectionData.TexelDitherScale` 不在这个全局 Uniform 里，而是每条光投影数据里（`Clipmap.cpp:566`、`ProjectionStructs.ush:32`）。
- `PageDilationBorderSizeDirectional/Local` **不在** `FVirtualShadowMapUniformParameters`；它们在 `FBaseGeneratePageFlagsParameters` 里作为 loose shader parameters 传入（`Array.cpp:914-932`、`:2173-2174`），用于页标记 pass。`PageDilationDither` 是页标记内按 `GroupIndex` 生成的 ±1 对角方向（`VirtualShadowMapPageMarking.usf:606-612`），偏移量为 `border * dither`（`:628`），随后用页坐标加/减该偏移再标记相邻页（`:124-140`）。

### 5.3 Shader 宏与参数排列

证据：`VirtualShadowMapProjection.cpp:95-210`、`:294-307`；`VirtualShadowMapSMRTTemplate.ush:21-24, 49-53`。

| 宏/排列 | 方向光 SMRT 的行为 |
|---|---|
| `DIRECTIONAL_LIGHT` | 选择 `GetSMRTRayCount`、`ProjectLight` 方向光分支、`TraceDirectional` 与 `GenerateRayDirectional` 路径。 |
| `ONE_PASS_PROJECTION` | 方向光和 one-pass 的组合被 `ShouldCompilePermutation` 禁止；方向光走 per-light，写 `OutShadowFactor`。 |
| `SMRT_EXTRAPOLATE_SLOPE` | C++ 根据 `ExtrapolateMaxSlope > 0.0f` 设置（`Projection.cpp:305`）。为 0 时，模板的 `bBehind` 分支使用 `DepthHistory` 而非斜率外推；寄存器 `DepthSlope` 会被 DCE（模板注释 `:31-33`、`:100-108`）。默认方向光 5.0，因此默认开启。 |
| `SMRT_TEMPLATE_STATIC_SAMPLES_PER_RAY` | C++ 置为 `SamplesPerRay == 0 ? 0 : -1`（`Projection.cpp:296-298`、`:307`）；默认 8 对应 `-1`（动态循环）。若为 0，模板会把 `NumSteps` 强制 0 并 `[unroll]`，即只采 `t=0` 的一个样本；此路径下 `TimeScale=-1/0` 的除零表达式只影响非最后迭代，循环只执行 `i==NumSteps` 的 `SampleTime=0` 分支。`SHADER_PERMUTATION_RANGE_INT(..., -1, 2)` 允许范围见 `Projection.cpp:108`，但 C++ 实际只赋 0 或 -1。 |
| `SMRT_TEMPLATE_STATIC_SAMPLES_PER_RAY` 默认值 | 模板头 `#ifndef ... #define -1`（`Template.ush:21-24`）。 |
| `COMPUTESHADER` | 自适应射线计数的 `#if` 条件；方向光投影是 `SF_Compute`（`Projection.cpp:210`）。 |
| `FIRST_PERSON_SHADOW` | 可选的第一人称额外 VSM 合并；只在方向光 per-light 路径保证有效（`Projection.cpp:190-194`、`:309-313`）。 |

### 5.4 单位与深度空间换算：UE ↔ MahoEngine2

UE 约定：世界单位 **cm**、左手系、shadow 投影用 **reversed-Z ortho**（近→1，远→0，`FReversedZOrthoMatrix` 的 `M33=-ZScale`）。MahoEngine2 约定：**米**、线性光轴深度、空纹素=0。下面逐条区分“无量纲可直接复用”与“依赖 `_33`/ZRange 必须换算”。

#### 5.4.1 深度映射与符号

UE 的 clip 深度（SMRT 里的 `ReferenceDepth`/`SampleDepth`/`DepthHistory` 都在这个空间）：

\[
d_{\text{clip}} = M_{33} \cdot z_{\text{view}} + M_{43}
,\quad M_{33}=-ZScale
\]

若 Maho 用线性光轴深度 \(z_{\text{lin}}\)，有两种常见定义：

- 若 \(z_{\text{lin}}\) 与 UE 的 `z_view` 同向（即越靠近光源值越大，保持和 UE clip 深度相同的比较方向），则
  \[
  z_{\text{lin}} = \frac{d_{\text{clip}} - M_{43}}{M_{33}}
  \]
  可以把所有 UE 的 `SampleDepth > ReferenceDepth` 比较原样保留。
- 若 Maho 存的是“从光源向外递增的距离” \(r_{\text{lin}}\)（典型的线性光轴距离，越靠近光源越小），则 \(r_{\text{lin}} = -z_{\text{lin}}\)；所有深度大小比较必须翻转（或先在读取时转换成“越靠光越大”的度量）。
- **空纹素=0**：UE 的合法性来自页表/`bValid`，不是深度 0。Maho 必须在 `SMRTFindSample()` 里显式检查页/层级有效性；不要把深度 0 当作“无数据”后仍参与比较，也不要用深度 0 代替 `bValid`。如果 Maho 的线性距离可能合法地为 0（紧贴光源），必须用独立 valid mask、`NaN` 或保留值，不能只靠 0 哨兵。

推荐实现：在 Maho 内部把 SMRT 深度统一为**同一方向的线性度量** `z_smrt = a * z_world + b`，其中 `a>0` 表示“越靠光越大”或明确选择相反方向；`a` 吸收米/厘米与 ZRange 的缩放。这样模板里的比较/容差公式可以 1:1 复用。

#### 5.4.2 逐条常数换算表

| UE 量/常量 | UE 值/单位 | 是否可直接复用 | Maho 处理 |
|---|---|---|---|
| `EpsScale` | `1.05` | **是，无量纲** | 直接复用；它乘的是参考深度差。 |
| `SourceRadius` | `sin(0.5 * LightSourceAngle)`，无量纲 | **是** | 直接用 sin(半角)；Maho 光源全角单位若为度，先转弧度。 |
| `MinSinAlpha` | `0.1`，无量纲 | **是** | 直接复用；注意约 5.7° 的背光余量。 |
| `UniformSampleDiskConcentric` | 无量纲单位圆盘 | **是** | 直接复用；输出单位圆盘再乘 `SourceRadius`。 |
| `R2Sequence` 常数 | `0.754877669, 0.569840296` | **是，无量纲** | 直接复用；注意 `frac` 输入 n 是样本索引。 |
| `DepthSlopeUV` 钳制 `±0.05` | clip depth / UV | **否**（取决于深度空间） | 若 Maho 深度用归一化 `[0,1]` 且 Z 范围同比例，可直接用 0.05；若用线性米深度，必须换算斜率尺度：`clamp_linear = 0.05 / abs(M33_ue)`（即乘以 Z 范围梯度），或先算出线性斜率再按等价世界深度设计钳制。 |
| `ComputeOptimalSlopeBiasDirectional` 的 `2.0` | 无量纲 | **是**（公式系数） | 但它的输出是深度单位；务必与 Maho 深度空间一致。 |
| `RayStartOffset * _33` 扣除 | clip depth | **否** | UE 用 `_33` 把世界距离换成 clip 深度；Maho 线性深度时替换成 `depthScale * RayStartOffset`（沿光轴的换算系数），并保持符号一致。 |
| `ExtrapolateMaxSlope` CVar | 5.0（方向光），`_33` 缩放后进入模板 | **否**（需按 `_33` 等价） | UE 代码 `ExtrapolateSlope = abs(CVar * _33)`。Maho 若线性深度与光轴同向，斜率钳制使用线性深度的等效值（通常不再乘 `_33`）；若 Maho 归一化深度，乘以对应深度归一化梯度。 |
| `DepthHistoryNotSet` | `-10000`，depth units | **不建议** | 改为显式 `bHasHistory`，避免与合法深度/线性负数冲突。 |
| `CompareTolerance` | 相对差值比例，无量纲 | **是** | 直接复用 `abs(ΔR)*1.05`；两个深度必须在同一空间/单位。 |
| `RayLengthScaleDirectional` | `1.5`，无量纲 | **是** | 直接复用；`RayLength = 1.5 * Distance`，Distance 用米。 |
| `ScreenRayLength` | `0.015`，无量纲比 | **是** | 透视下 `0.015 * SceneDepth * tanHalfFOV.y`；SceneDepth 用米的线性视图深度。正交投影 UE 走独立 `ScreenRayLengthMultiplier` 路径（`SceneView.cpp:2643-2652`），不要直接照用透视公式。 |
| `TexelDitherScaleDirectional` | `2.0`，无量纲 | **是** | 直接复用；默认 `PerLight=2*1`。 |
| `DitherScale` 公式中的 `0.5 / CalcLevelDimsTexels(0)` | `0.5/16384`，无量纲 | **是** | 直接复用页面虚拟分辨率 16384（`VSM` 常量），不要因米/厘米改变。 |
| `DitherScale` 的 `DistanceFromViewOrigin` | UE cm | **视级别定义而定** | 若 Maho 的 clipmap 级半径也按 `2^(L+1)` 用米定义，公式中的 D 用米即可（因为 D 与 2^L 同单位；量纲抵消）；但 FirstLevel 必须重新锚定，见下。 |
| `DitherScale` 的 `exp2(L - ResolutionLodBias)` | 无量纲级差 | **是** | 直接复用；它是 R2 dither 的级别/分辨率偏置项。 |
| `NormalBias` CVar | `0.5`；Shader 值 `0.0005` | 比例无量纲，**floor 有单位** | CVar/1000 可照用为 0.0005；但 `max(0.02, ...)` 的 0.02 是 UE cm，Maho 米制换成 `0.0002 m`。 |
| `NormalBiasLength` 的 `DistanceToCamera / CotanHalfFOV` | 世界单位 | **是**（只要 Distance 用米） | 直接用米；但正交相机要用 UE `GetDistanceToCameraFromViewVector` 的视图平面距离修正（`Common.ush:1502-1513`）。 |
| `FirstLevel` / `LastLevel` | 级号，6 / 22 | **否（需重新锚定）** | 级号本身无量纲，但 UE 半径公式 `2^(L+1)` 是按 UE 世界单位（cm）解释的：L6 半径 128 cm。若 Maho 以米实现同一公式，L6 变成 128 m。要覆盖相同物理范围，必须按目标近半径重新选 FirstLevel（例如让 `2^(FirstLevel+1)` 米≈目标近半径），或把半径公式显式乘 0.01。这是移植最容易出的量级错误。 |
| `ZRangeScale` | `1000`，无量纲比例 | **是** | `ViewRadiusZ = R * 1000` 直接复用；R 换成米后 Z 范围自然为米。 |
| `HalfLevelDim` | `2R`，世界单位 | 由 R 决定 | 直接按 Maho 的米制 R 计算。 |
| `_33` / `_43` | `-ZScale` / `1 - ZOffset*ZScale` | **否** | 仅当 Maho 使用相同的 reversed-Z ortho 归一化时直接复用；否则把 `_33` 替换成 Maho 深度度量对世界坐标的导数 `a`，`_43` 替换成偏移 `b`。 |
| `ResolutionLodBias` | 无量纲 | **是** | 级选择/dither 的指数项；但最终 `max(0, ...)` 与视口尺度绑定（`Clipmap.cpp:230-239`），Maho 需保留自己的视口/投影尺度逻辑。 |
| `OccluderDistance` 的 `ComputeOccluderDistanceOrtho` | `(ReceiverDepth-OccluderDepth)/_33`，世界单位 | **否（投影矩阵依赖）** | 若 Maho 深度线性米，直接用线性深度差（或按 Maho 矩阵反算 world/view z）；`min` 钳制 `1e-6` 是 UE 世界单位，米制应换成 `1e-8` m 或按 Maho epsilon 规则。 |
| `VIRTUAL_SHADOW_MAP_MIN_OCCLUDER_DISTANCE` | `1e-6`（UE 世界单位） | **否** | UE cm 下 1e-6 cm；Maho 米下需明确换算为 1e-8 m，或使用自己的最小距离。 |
| 页面大小/虚拟分辨率 | 128 / 16384 | **是** | 计数/比例常数；与米制无关。 |
| `PageDilationBorderSizeDirectional` | 0.05，页比例 | **是，无量纲** | 页标记用，不是 SMRT 深度公式；直接复用（仍要保留页坐标的整数/比例语义）。 |

#### 5.4.3 推荐的最小等价换算

设 Maho 的深度度量 `d_m = a * z_world + b`，`a` 的符号决定深度的“越靠光越大/越小”。若选择 `a>0` 且“越靠光越大”（便于复用 UE 的所有 `>` 比较），且 `z_world` 沿光源方向的距离单位为米，则可取：

```text
d_m = z_world                // a=1, b=0（若 z_world 本身越靠光越大）
d_clip_ue = M33 * z_view + M43   // 仅用于对齐 UE 公式
斜率/偏置: 用 d_m 直接算；不要继续套 UE 的 _33
```

如果你的 Maho 现有阴影深度是“从光源向外递增”的 `r`，则有两种落地方式：

1. 在 SMRT 读样本时转换：`d_m = -r`（可能为负；把合法性用单独 mask 处理，不要用 0 当空）；
2. 或保留 `r`，把模板中所有 `SampleDepth > ReferenceDepth`、\(C_i-R_i\) 的方向、`bBehind` 符号、斜率符号同步翻转。**不要只翻其中一个**。

若 Maho 暂时只能提供归一化 `[0,1]` 深度，则最佳方式是用当前 ZRange 做统一映射 `a = 1/ZRange`、`b = -ZNear/ZRange`，然后复用 UE 所有公式和默认 `ExtrapolateMaxSlope`/`0.05` 钳制（但要保证 ZRange 与 UE 的 `ViewRadiusZ` 语义一致）。

#### 5.4.4 左右手系

SMRT 的数学只用到：向量点积、叉积构造切线基、矩阵变换、`length`。左手/右手系不改变 `dot`、`length` 或 `UniformSampleDiskConcentric` 的统计性质；它改变的是切线基叉积的朝向、UV 的 V 方向以及阴影矩阵的行列式。移植时：

- 保持 Maho 自己的左手/右手系与矩阵组合；
- 保持 `TranslatedWorldToShadowUVMatrix` 与 `TranslatedWorldToShadowUVNormalMatrix` 一致（正常矩阵用逆转置）；
- 注意 UE 的 `ScaleMatrix(0.5,-0.5,1)` V 翻转；Maho 如果纹理 V 向下，必须等价处理；
- 不要为了“对齐 UE”手工给光方向加负号；应以 `Light.Direction` 的语义（在 UE 中是“指向光源”的 `L`）为准。证据：`DirectionalLightComponent.cpp:423` 的 `Direction = -GetDirection()`；`LightShaderParameters.ush:25`/`DeferredLightPixelShaders.usf:286-287` 把它当作 `L/ToLight`。
- `GetRandomDirectionalLightRayDir()` 的切线基叉积朝向只会把圆盘旋转/镜像；圆盘分布对称，统计结果不变。若 Maho 的光照/可见性判定对叉积朝向敏感，请保持自身系一致，而不是照搬 UE 的轴选择分支。

### 5.5 边界避坑清单

1. **微三角形几何法线噪点 vs 着色法线**  
   UE 方向光 SMRT 使用 G-Buffer 的 `WorldNormal`，不是 `GetEstimatedGeoWorldNormal` 的 ddx/ddy 几何法线；后者在 VSM 里是死代码。若 Maho 改用几何法线，斜率会随三角形面片高频跳变，尤其在微三角形/高密度几何上产生自阴影闪烁；而着色法线虽然更稳定，却可能在法线贴图与实际几何不一致时产生漏光/偏置误差。UE 选择的工业折中是“用 shading normal + 斜率钳制 + NormalBias + ScreenRay + 相对容差”，而不是估计几何法线。

2. **掠射角斜率爆炸**  
   `slope = -(n_u,n_v)/n_z`，当表面几乎与光线平行（`n_z→0`）时斜率发散；UE 用 `±0.05` 钳制防止闪烁。若把 `0.05` 直接照搬到线性米制深度，可能过松或过紧；必须按 5.4 换算。钳制过小会欠偏置、自阴影残留；过大则过偏置、接触阴影脱离/漏光。

3. **粗级回退跨页**  
   `SampleVirtualShadowMapClipmap` 会在请求级页缺失时回退到更粗级，并把深度除以 `Scale`、减 `Bias.z` 归一到请求级（`ProjectionCommon.ush:239-240`）。如果移植时直接拿粗级深度与请求级的 `ReferenceDepth` 比较，深度范围/尺度不一致，会导致系统性漏光或过黑。`GetMappedClipmapId` 在起点先选“实际映射得最好的级”，但射线内部仍可能回退；每次 `SMRTFindSample` 都要做同样的归一化与 `bValid` 处理。

4. **`ResolutionLodBiasDirectional` 与页密度**  
   最终 `ResolutionLodBias` 是 CVar + 视口尺度 + 光源偏置，且最后 `max(0)`（`Clipmap.cpp:230-239`）。更负的 CVar 偏移会选更细的级、更多页、更高分辨率；更正的偏移会选更粗的级、更少页但更模糊。`FirstLevel` 改变的是最低级的半径和页数预算；不要只调 `ResolutionLodBias` 而不检查 FirstLevel、LastLevel 和 MaxPhysicalPages。迁移到米制时，`FirstLevel` 必须重新锚定，否则会改变覆盖范围和对数级选择（见 5.4）。

5. **薄遮挡体漏光 vs 自阴影**  
   - `RayLength` 太短：半影被截断，远处遮挡体来不及影响，薄遮挡体更容易漏光；太长：阴影脱离接触点，需要更多射线/采样。
   - `SamplesPerRay` 太少：步进稀疏，需要斜率外推填补空隙；太多：成本高。  
   - `CompareTolerance` 1.05 相对容差：太低会有 firefly，too high 会改变表面归属。  
   - `TexelDitherScaleDirectional` 2.0：太大会在遮挡体附近产生明显漏光（CVar 描述，`Array.cpp:491-497`）。  
   - `ExtrapolateMaxSlopeDirectional` 5.0：越高半影越软，但第二个遮挡体后面越容易漏光（`Array.cpp:482-489`）。  
   - `NormalBias` / `ScreenRayLength`：太大会让接触阴影脱离/漏光，太小会自阴影；UE 的 CVar 描述明确“增大能避免近掠射问题，但会偏移可见阴影并提高命中未映射页的概率”（`Array.cpp:406-412`）。
   - 这些参数是相互作用的，不应只调整一个来“看起来正确”；请以 5.1 的默认值为起点，按物理尺寸和采样预算联合调整。

6. **`bValid` 与空页**  
   `TraceDirectional` 默认 `bValid=true`，即使所有页无效/无映射级也返回全亮（`Directional.ush:189-200`）。如果 Maho 用 `bValid` 区分“无数据”和“全亮”，必须补充此语义；否则会把缺失阴影误当有效全亮。Maho 的空纹素=0 更要求独立 valid 掩码。

7. **`bResetExtrapolation` 的方向光缺席**  
   方向光 `SMRTFindSample` 没有设置 `bResetExtrapolation`；它只在局部光跨 cubemap 面时设置。若 Maho 有跨级/clipmap 边界的深度不连续，直接照搬方向光实现会让斜率历史跨边界延续；需要在自己的 `SMRTFindSample` 中按跨边界条件设置 `bResetExtrapolation`，或重设 `DepthSlope`/`DepthHistory`。这是功能缺口，不是 UE 的 bug。

8. **Wave 自适应的边界**  
   `WaveActiveAllTrue` 不是每像素独立；在波前内只要有一个像素不符合就继续。它节省的是“整个 wave 都进入全亮/全暗”的情况，对半影边界通常无效。若 Maho 在 fragment shader 里没有 wave 操作，不能用同样的提前退出；在 compute shader 中可移植，但需确保所有 lane 的 `RayMissCount` 语义一致。另一个问题是：提前退出后 `RayCount` 小于 `MaxRayCount`，`ShadowFactor` 的分母是实际射线数；如果你在后续空间/时间滤波里假设固定 7 条射线，会引入偏差。

9. **方向光 `ONE_PASS_PROJECTION` 限制**  
   不要直接把方向光放进 one-pass 的 `ProjectLight` 循环再调用 `FilterVirtualShadowMapSampleResult` 就认为等价；UE 不允许这个排列（`Projection.cpp:179-188`），方向光走 per-light。Maho 如果要合批，需自行验证 mask 打包、Filter 是否启用、以及每光 multiray 结果是否会被后续组合逻辑平均。

10. **`SMRT` 的平均遮挡距离不是原接收点距离**  
    `OccluderDistance` 用 `RayStartUVZ.z` 而不是原始 `ShadowUVz.z`；它包含 NormalBias/ScreenRay/dither 后的起点深度，并且默认光源的 `RayStartOffset` 可能较大。若 Maho 用 `OccluderDistance` 做透射/次表面，需明确这个偏移对距离的影响。

---

## 6. 对 MahoEngine2 的可复用清单与落地裁剪建议

### 6.1 可复用性分级

> 分级定义：**direct-port** = 数学/算法核心近乎可直接等价移植，只需替换类型/宏；**adapt-interface** = 算法正确但依赖 UE 的页表/clipmap/矩阵/资源接口，需要适配 Maho 的 VSM/阴影模块与深度约定；**reference-only** = 作为架构参考，不建议原样进入 Maho。

| 项 | UE 出处 | 分级 | 说明 |
|---|---|---|---|
| `SMRT` 步进模板状态机 | `VirtualShadowMapSMRTTemplate.ush:26-137` | **adapt-interface** | 核心状态机/容差/外推公式可 1:1 移植；需替换 `SMRTFindSample`、深度方向、哨兵、`bResetExtrapolation` 策略。 |
| 采样时间表 `Pow2` 二次分布 | `SMRTTemplate.ush:41-55` + `Common.ush:1130-1133` | **direct-port** | 强烈建议严格照搬；尤其注意 `Pow2` 不是 `exp2`。 |
| `CompareTolerance=1.05*abs(ΔR)` 与命中区间 | `SMRTTemplate.ush:83-126` | **direct-port** | 无量纲比例；在统一深度空间下可直接复用。 |
| `bBehind` + 斜率外推公式 | `SMRTTemplate.ush:90-115` | **direct-port**（深度单位适配） | 公式可复用；外推斜率上限必须按 Maho 深度空间换算。 |
| 第一有效样本直接比较 | `SMRTTemplate.ush:68-79` | **direct-port** | 无容差、严格 `>`；若翻转深度方向，`>` 也要翻转。 |
| `UniformSampleDiskConcentric` | `MonteCarlo.ush:113-135` | **direct-port** | 精确同心圆盘、epsilon、符号位复制可照搬。 |
| `GetRandomDirectionalLightRayDir` 内联切线基 | `VirtualShadowMapProjectionDirectional.ush:153-164` | **direct-port** | 可直接复用；注意使用的是 `Light.Direction`（指向光）和 `SourceRadius`。 |
| `R2Sequence` | `VirtualShadowMapSMRTCommon.ush:38-42` | **direct-port** | 两个常数直接复用；用于逐射线偏移或降级圆盘采样。 |
| `VirtualShadowMapGetRandomSample` 的 R2+蓝噪声查表 | `SMRTCommon.ush:44-67` + `BlueNoise.ush` | **adapt-interface**（无文件时为替代方案） | 有 128×128 蓝噪声纹理时照搬；否则用 4.4 的 IGN/R2/Vogel。 |
| `ComputeDepthSlopeDirectionalUV` | `VirtualShadowMapProjectionDirectional.ush:16-29` | **adapt-interface**（矩阵/单位） | 推导与公式复用；clamp 和法线矩阵按 Maho 深度空间适配。 |
| `ComputeOptimalSlopeBiasDirectional` | `VirtualShadowMapProjectionDirectional.ush:31-36` | **direct-port**（深度单位） | 2×max(0, dot) 逻辑直接；输出单位必须与射线起点深度一致。 |
| `SMRTClipmapRayInitialize` 的 RayStart/步长/texel dither | `Directional.ush:84-122` | **adapt-interface** | 需接入 Maho 的射线原点、投影矩阵、深度缩放；`RayStartOffset*_33` 项按 5.4 改写。 |
| `TraceDirectional` 多射线循环/圆盘/结果统计 | `Directional.ush:175-319` | **adapt-interface** | 主流程可复用；去掉 UE clipmap/page 结构，接入 Maho 阴影查询。 |
| `AdaptiveRayCount` wave 提前退出 | `Directional.ush:279-305` | **adapt-interface**（GLSL 需 subgroup） | 条件/射线数公式照搬；Computeshader 才可用，fragment 路径需改逐像素或关闭。 |
| `VirtualShadowMapScreenRayCast` 4 步屏幕射线 | `ScreenRayTrace.ush:12-61` | **adapt-interface** | 需要 Maho 的场景深度/屏幕纹理和深度约定；4 步/1.5 步回退逻辑可复用。 |
| `VirtualShadowMapGetNormalBiasLength` | `ProjectionCommon.ush:139-145` | **adapt-interface** | 公式可复用；换成米制、fov 定义、正交投影处理。 |
| `SampleVirtualShadowMapClipmap` 的页回退/深度归一化 | `ProjectionCommon.ush:191-264` | **adapt-interface** 或 **reference-only** | 若 Maho 没有虚拟页/多级 clipmap，不需要照搬页表；但其“回退深度必须归一到参考级”的原则要保留。 |
| `GetMappedClipmapId` | `Directional.ush:38-71` | **adapt-interface** 或 **reference-only** | 依赖 UE clipmap 多级与页映射；单张 shadow map/CSM 可简化或删除。 |
| 非 SMRT 单点回退 `SampleVirtualShadowMapDirectional` | `ProjectionCommon.ush:365-442` | **reference-only**（可裁剪） | 如果 Maho 始终使用 SMRT，可不实现；其 `OptimalSlopeBias` 路径可作为 SMRT 的参考。 |
| `ComputeVirtualShadowMapOptimalSlopeBias` | `ProjectionCommon.ush:266-297` | **reference-only / adapt** | 用于单点采样；其中 100×abs(_33) clamp 与 SMRT 的 0.05 clamp 不同。若需要 fallback，可移植其“按采样级缩放 bias”的思想。 |
| `FilterVirtualShadowMapSampleResult` | `ProjectionFilter.ush:12-27` | **reference-only**（可选） | 方向光不调用；作为 one-pass 打包参考。 |
| UE CVar / `FVirtualShadowMapUniformParameters` 管道 | `Array.cpp`、`Array.h` | **reference-only** | 不要复制 UE 全局 CVar 体系；提取默认值与单位语义即可。 |
| `FVirtualShadowMapClipmap` 的构建、缓存、ZRange、LWC、页表 | `Clipmap.cpp`、`CacheManager.*`、`VirtualShadowMapArray.*` | **reference-only** | 如果 Maho 没有 VSM，仅保留“多级对齐、射线覆盖范围、深度归一化”的设计原则；如果已有 Maho VSM，则适配其 clipmap 接口。 |
| `GetEstimatedGeoWorldNormal` | `Projection.usf:114-137` | **reference-only（当前为死代码）** | 当前 VSM 没调用；若 Maho 想尝试几何法线，应作为实验分支，并重调偏置。 |
| Hair voxel `GenerateRayDirectional` / hair adaptive | `Directional.ush:321-348`、`usf:380-509` | **reference-only** | 不属于基础方向光 SMRT；Maho 没有 hair 可完全裁掉。 |
| `FIRST_PERSON_SHADOW` 合并 | `usf:290-334` | **reference-only** | 可选的额外 VSM 合并；若 Maho 没有第一人称独立阴影可不做。 |
| Subsurface 光源角放大 | `Projection.cpp:48-55,238`、`usf:863-872` | **reference-only** | 仅当 Maho 支持透射/次表面阴影时需要。 |
| 蓝噪声/圆盘/IGN 采样数学 | `BlueNoise.ush`、`MonteCarlo.ush`、`RandomInterleavedGradientNoise.ush` | **direct-port**（纹理资源 adapt） | 采样数学可复用；纹理资源需要 Maho 自己提供。 |

### 6.2 建议的最小落地架构（只保留方向光 SMRT 核心）

1. **抽象 `SMRTFindSample`**  
   Maho 先实现自己的 `FSMRTSample` 和 `SMRTFindSample(inout RayState, float SampleTime)`，仅需返回 `bValid`、`SampleDepth`、`ReferenceDepth`、`ExtrapolateSlope`、`bResetExtrapolation`。这样 `SMRTTemplate` 的状态机不依赖 UE 页表/clipmap。证据支持：模板头明确把 `SMRTFindSample` 作为必需接口（`Template.ush:6-14`）。

2. **深度空间先统一，再接算法**  
   如果 Maho 原生只提供“线性光轴深度（米）”，建议在 `RayState`/`Sample` 层定义 `d_smrt`，确保“越靠光源越大”（或统一选择相反方向并全量翻转）。然后把 5.4 的换算表作为接口约定写进 shader include，避免在算法内部混用 `_33`。

3. **先实现严格核心，再开优化**  
   第一版：`RayCount`=7、`SamplesPerRay`=8、`Noise`=R2/IGN、`ExtrapolateMaxSlope`=5.0、`CompareTolerance`=1.05、`AdaptiveRayCount`=0（关闭 wave 提前退出）以确保可调试。第二步再加入 Adaptive、蓝噪声纹理、ScreenRay、NormalBias。  
   这样可以先用单帧静态图验证数学，而不被 adaptive/wave 导致的偶发差异干扰。

4. **纹理策略**  
   - 有 128×128（或 64×64 包装）蓝噪声：照搬 `VirtualShadowMapGetRandomSample` 的 R2 偏移，`StepOffset` 用蓝噪声标量，圆盘用 Vec2。  
   - 无蓝噪声且无 TAA：固定帧号 + IGN/R2 或 Vogel，提高射线数/加载 spatial filter；不要把 IGN 的帧号每帧推进。  
   - 有 TAA/TSR：可以用逐帧的 IGN/R2 时间旋转；若后续补齐蓝噪声纹理，优先使用时空蓝噪声。

5. **裁剪清单**  
   建议裁掉：UE 的 LWC/PreViewTranslation 双精度搬运（改用 Maho 自己的坐标系）、Substrate/G-Buffer 多套路径、hair、FirstPerson、局部光 SMRT、页表缓存/页膨胀（除非 Maho 有自己的 VSM）、`SMRTRayCountHair`、`SMRTMaxSlopeBiasLocal`、`MaxRayAngleFromLight`（方向光不用）。  
   保留：SMRT 状态机、斜率/容差/外推、圆盘采样、蓝噪声/R2、Adaptive 条件、`NormalBias`/ScreenRay 的顺序和防重复扣除、`ShadowFactor`/`OccluderDistance` 语义。

### 6.3 建议的最小 GLSL 结构示意（非 UE 源码，仅落地骨架）

```glsl
struct SMRTSample {
    bool  bValid;
    float SampleDepth;
    float ReferenceDepth;
    float ExtrapolateSlope;
    bool  bResetExtrapolation;
};

struct SMRTResult { bool bValidHit; float HitDepth; };

// Maho 实现：d_smrt 越大 = 越靠近光源（若实际相反，在这里统一翻转）
SMRTSample Maho_SMRTFindSample(inout RayState rs, float sampleTime);

SMRTResult Maho_SMRTRayCast(inout RayState rs, int numSteps, float stepOffset) {
    const float NotSet = -10000.0;
    float history = NotSet, historyTime = -1.0, slope = 0.0, prevRef = -1.0;
    float timeScale = -1.0 / float(numSteps);
    float timeBias = 1.0 + (1.0 - stepOffset) * timeScale;
    for (int i = 0; i <= numSteps; ++i) {
        // 注意：UE 的 Pow2 是平方，不是 exp2
        float t = (i == numSteps) ? 0.0 : pow2_square(timeScale * i + timeBias);
        SMRTSample s = Maho_SMRTFindSample(rs, t);
        // ... 按 3.5 的公式移植 ...
    }
}
```

（`pow2_square` 只是提醒函数语义，实际直接写 `x*x`。）

### 6.4 验收建议

1. **数学单测**：把 `SampleTime` 分布、`CompareTolerance`、`bBehind`、命中区间、斜率 clamp、Adaptive 的 `RayCount` 公式抽成纯函数，覆盖 `StepOffset=0/0.5/1`、`SamplesPerRay=0/1/8`、`RayCount=1/7`。
2. **静态单帧对比**：同一场景/同一点位，分别用（a）UE 7 rays + 蓝噪声（在 UE 侧只关闭 TAA/TSR/时间累积）与（b）Maho 等价实现，比较半影宽度、接触阴影、薄遮挡体、掠射面；确认无 TAA 的噪声特征符合 4.3，而不是白噪声椒盐。
3. **单位回归**：在同一物理场景分别用米和厘米跑 Maho，确认 `NormalBias` 最小值、`ScreenRayLength`、`RayLength`、`OccluderDistance`、`ZRange` 的视觉结果一致；特别检查 `FirstLevel` 的覆盖半径。
4. **深度方向回归**：如果 Maho 的线性深度从光源向外递增，验证所有 `>` 比较已翻转（或统一转换），并测试 `bBehind`/斜率外推是否仍填隙。
5. **页缺失/空纹素**：注入全空页/部分页，确认 `bValid` 与全亮语义明确，不出现“无数据被当全亮有效”或误用 0 深度。
6. **性能**：分别测 `RayCount`、`SamplesPerRay`、Adaptive 开/关、ScreenRay 开/关、蓝噪声/IGN fallback 的成本；不要把 wave adaptive 当成逐像素提前退出。
7. **红线**：所有 UE 引用使用相对路径；报告不写入任何本机绝对路径；CSS 不涉及（本次仅文档）。

---

## 附录 A：方向光 SMRT 关键行号速查

| 主题 | 文件:行 |
|---|---|
| Projection 入口/Scene 数据 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:770-809` |
| 方向光 ProjectLight | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:179-319` |
| 单点回退调用 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:282-289` |
| 方向光 out shadow factor | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:885` |
| 斜率函数 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:16-29` |
| 最优斜率偏置 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:31-36` |
| clipmap 选择 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:38-71` |
| RayState | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:73-82` |
| Ray 初始化 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:84-122` |
| 单步采样 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:124-145` |
| 圆盘方向 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:153-164` |
| 背光判定 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:166-173` |
| SMRT 主循环 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:175-319` |
| 通用步进 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTTemplate.ush:26-137` |
| R2/蓝噪声随机样本 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTCommon.ush:38-67` |
| 方向光参数结构 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTCommon.ush:69-88` |
| 屏幕空间射线 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapScreenRayTrace.ush:12-61` |
| clipmap 页回退 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:191-264` |
| 最优偏置（单点） | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:266-297` |
| Ortho 遮挡距离 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:299-309` |
| SampleResult | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:335-362` |
| 单点方向光回退 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:365-442` |
| NormalBias 长度 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:139-145` |
| 蓝噪声 | `Engine/Shaders/Private/BlueNoise.ush:11-27` |
| 同心圆盘 | `Engine/Shaders/Private/MonteCarlo.ush:113-135` |
| 切线基 | `Engine/Shaders/Private/MonteCarlo.ush:11-23` |
| Pow2 | `Engine/Shaders/Private/Common.ush:1130-1133` |
| ScreenRayLength 输入 | `Engine/Source/Runtime/Engine/Private/SceneView.cpp:2643-2652` |
| ScreenRayLength 查询 | `Engine/Shaders/Private/Common.ush:1565-1570` |
| IGN | `Engine/Shaders/Private/RandomInterleavedGradientNoise.ush:11-18` |
| CVar SMRT | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:399-513` |
| CVar PageDilation | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:118-157` |
| Uniform 填报 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:638-657` |
| NormalBias 换算 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:561-564` |
| Uniform 结构 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:145-213` |
| Clipmap CVar | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:29-76` |
| Clipmap 分辨率偏置 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:230-239` |
| Clipmap 级选择 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:283-306` |
| Clipmap Z 范围 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:334-447` |
| Clipmap 投影数据 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:516-567` |
| 方向光 SourceRadius | `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:415-446` |
| 方向光默认角度 | `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:1045-1056` |
| 投影 Shader 排列 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapProjection.cpp:95-210, 294-307` |
| Reversed-Z Ortho | `Engine/Source/Runtime/Core/Public/Math/OrthoMatrix.h:65-71` |

---

## 附录 B：术语对照

- **SMRT**：Shadow Map Ray Tracing。本报告指 UE VSM 的方向光/局部光多射线 shadow-map 步进软阴影。
- **ReferenceDepth**：射线当前采样点在 shadow UVZ 空间中的深度（不是 shadow map 里存的表面深度）。
- **SampleDepth**：shadow map 在采样 UV 处记录的表面深度（方向光下越靠光越大，reversed-Z ortho）。
- **DepthHistory**：最近一个有效且非 `bBehind` 的采样表面深度。
- **DepthSlope**：由相邻有效表面样本估计并 clamp 的深度斜率。
- **bBehind**：`SampleDepth - ReferenceDepth > CompareTolerance`；当前射线点已经进入采样表面的另一侧。
- **bResetExtrapolation**：模板里允许重置斜率历史的开关；方向光不使用，局部光跨 cubemap 面时使用。
- **`_33` / `_43`**：Shader 中 shadow view-to-clip 矩阵的 M33/M43 元素；方向光正交投影下 `_33=-ZScale`、`_43=1-ZOffset*ZScale`。
