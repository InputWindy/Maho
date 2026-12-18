# UE 5.6 SkyAtmosphere（Hillaire 2020）与 VolumetricFog（3D Froxel Grid）工业实现源码蒸馏

> 来源：本机 UE 5.6 源码只读蒸馏（`Engine/Source`、`Engine/Shaders`、`Engine/Plugins`）。
> 文中所有路径统一为 `Engine/...` 相对路径，不包含任何本机绝对路径。
> 所有公式、常量、边界保护与流程均来自下面列出的、实际读取过的文件与行号；未在源码中出现的内容会显式标注「源码中不存在 / 需要自证」。
> 坐标系与单位：大气系统用 km（`Engine/Shaders/Private/SkyAtmosphereCommon.ush:23-26` 的 `CM_TO_SKY_UNIT = 0.00001`，即 1 km = 100000 cm），场景与雾用 cm；深度一律 Reverse-Z；天空以「行星中心为原点的平移世界空间（translated world）」计算，相机位置由 `View.SkyCameraTranslatedWorldOrigin` 给出并把相机强制抬到虚拟行星表面之上（`Engine/Shaders/Private/SkyAtmosphere.usf:169-181`）。

---

## 1. 工业实践总览与 UE 5.6 模块入口索引

### 1.1 两个系统的职责边界

**SkyAtmosphere（Hillaire 2020 思路）** 解决的是「一个 physically-based 的 Rayleigh + Mie + Ozone 大气，如何在实时帧里以 O(1) 成本评估天空与空气透视」：

- 每场景（per-scene）生成两张预计算 LUT：**Transmittance LUT** 与 **MultiScattering LUT**（`Engine/Source/Runtime/Renderer/Private/SkyAtmosphereRendering.cpp:1166-1208` 分配，`1358-1401` 调度）。
- 每视图（per-view）生成两张 LUT：**SkyView LUT** 与 **CameraAerialPerspectiveVolume（3D）**（`...SkyAtmosphereRendering.cpp:1210-1264` 分配，`1608-1734` 调度）。
- 一次全屏 pass 统一负责「天空背景 / 不透明物体的空气透视 / 两者都不做而退回全光线步进」（`Engine/Shaders/Private/SkyAtmosphere.usf:861-1080`；CPU 侧入口 `...SkyAtmosphereRendering.cpp:1793-1987`）。
- 消费端：透明/半透明 BasePass 与多个材质/毛发/云 shader 直接采样 3D AP 体积（`Engine/Shaders/Private/BasePassPixelShader.usf:1636-1651`、`Engine/Shaders/Private/BasePassVertexShader.usf:91-97`、`Engine/Shaders/Private/MaterialTemplate.ush:2399-2413`、`Engine/Shaders/Private/HairStrands/HairStrandsComposition.usf:49-56`、`Engine/Shaders/Private/VolumetricCloud.usf:446` 等）。

**VolumetricFog（3D Froxel Grid）** 解决的是「相机视锥内、与分辨率解耦的体积介质」：在 view frustum 上切一个 `(ceil(W/GridPixelSize), ceil(H/GridPixelSize), GridSizeZ)` 的 3D 网格，先写入介质属性（albedo×extinction、emissive、extinction），再对每个 froxel 计算方向光/天光/局部光散射并做时间重投影，最后沿 Z 切片前向做能量守恒 Beer-Lambert 积分，输出 `(IntegratedLightScattering.rgb = in-scattering, .a = transmittance)`（`Engine/Source/Runtime/Renderer/Private/VolumetricFog.cpp:1478-1917`，`Engine/Shaders/Private/VolumetricFog.usf:1087-1129`），由雾 pass 以 `dst = src + dst * (1 - src.a)` 的方式合成到场景颜色（`Engine/Source/Runtime/Renderer/Private/FogRendering.cpp:403-425`，`Engine/Shaders/Private/HeightFogPixelShader.usf:82-135`）。

### 1.2 核心源码索引（全部为真实读取过的相对路径）

| 模块 | 文件 | 角色 |
|---|---|---|
| Sky 渲染器 CPU | `Engine/Source/Runtime/Renderer/Private/SkyAtmosphereRendering.h` | 大气 uniform 结构、view 共享参数、rendering context、LUT 资源 |
| Sky 渲染器 CPU | `Engine/Source/Runtime/Renderer/Private/SkyAtmosphereRendering.cpp` | CVar、LUT 尺寸/格式/分配、4 个 LUT compute 调度、全屏 sky pass、AP 深度测试 |
| Sky 组件默认值 | `Engine/Source/Runtime/Engine/Classes/Components/SkyAtmosphereComponent.h` | 组件参数语义与范围 |
| Sky 组件默认值 | `Engine/Source/Runtime/Engine/Private/Components/SkyAtmosphereComponent.cpp` | 地球默认（6360/6420 km 等） |
| Sky GPU | `Engine/Shaders/Private/SkyAtmosphere.usf` | 大气积分、4 个 LUT CS、天空 PS |
| Sky 共享数学 | `Engine/Shaders/Private/SkyAtmosphereCommon.ush` | LUT 映射、AP 采样与权重、大气介质采样、太阳盘 |
| 相函数/球交 | `Engine/Shaders/Private/ParticipatingMediaCommon.ush`、`Engine/Shaders/Private/Common.ush` | HG / Rayleigh phase、RayIntersectSphere |
| 雾 CPU | `Engine/Source/Runtime/Renderer/Private/VolumetricFog.h`、`VolumetricFog.cpp` | CVar、froxel 网格、材质注入、光照散射、前向积分、历史资源 |
| 雾 CPU 共享 | `Engine/Source/Runtime/Renderer/Private/VolumetricFogShared.h` | 积分参数结构、`ComputeZSliceFromDepth` |
| 雾 GPU | `Engine/Shaders/Private/VolumetricFog.usf` | MaterialSetupCS、LightScatteringCS、FinalIntegrationCS |
| 雾/高度雾共享 GPU | `Engine/Shaders/Private/HeightFogCommon.ush` | 3D LUT 采样、历史 UV、与解析高度雾的合成 |
| 雾像素合成 | `Engine/Shaders/Private/HeightFogPixelShader.usf` | 像素级 ZSlice/UV 计算与输出 |
| 雾合成 blend | `Engine/Source/Runtime/Renderer/Private/FogRendering.cpp` | fog uniform、blend state、解析雾 exclusion |
| Froxel Z 参数 | `Engine/Source/Runtime/RenderCore/Public/RenderUtils.h` | `CalculateGridZParams` |
| 雾全局 uniform 布局 | `Engine/Source/Runtime/Renderer/Private/SceneRendering.h:745-757` | `FVolumetricFogGlobalData` |
| 雾组件默认值 | `Engine/Source/Runtime/Engine/Classes/Components/ExponentialHeightFogComponent.h:140-197`、`Engine/Source/Runtime/Engine/Private/Components/ExponentialHeightFogComponent.cpp:95-120` | VolumetricFog 参数默认值与语义 |

> 注：任务提示的 `Engine/Shaders/Private/VolumetricFogShared.ush` 在 UE 5.6 中**不存在**；UE 5.6 的对应物是 CPU 侧 `Engine/Source/Runtime/Renderer/Private/VolumetricFogShared.h`，GPU 侧共享函数在 `Engine/Shaders/Private/Common.ush:2440-2447`（Z 映射）与 `Engine/Shaders/Private/HeightFogCommon.ush:420-533`（合成与历史 UV）。

### 1.3 关键 CVar（默认值均来自源码字面量）

**SkyAtmosphere**（`Engine/Source/Runtime/Renderer/Private/SkyAtmosphereRendering.cpp`）：

| CVar | 默认 | 行号 |
|---|---|---|
| `r.SkyAtmosphere` | 1 | 31-34 |
| `r.SupportSkyAtmosphere` | 1 | 37-41 |
| `r.SkyAtmosphere.SampleCountMin/Max` | 2 / 32 | 52-62 |
| `r.SkyAtmosphere.DistanceToSampleCountMax` | 150 km | 64-67 |
| `r.SkyAtmosphere.FastSkyLUT` | 1 | 76-81 |
| `r.SkyAtmosphere.FastSkyLUT.SampleCountMin/Max` | 4 / 32 | 83-94 |
| `r.SkyAtmosphere.FastSkyLUT.Width/Height` | 192 / 104 | 101-109 |
| `r.SkyAtmosphere.AerialPerspective.DepthTest` | 1 | 113-116 |
| `r.SkyAtmosphere.AerialPerspectiveLUT.DepthResolution` | 16 | 120-123 |
| `r.SkyAtmosphere.AerialPerspectiveLUT.Depth` | 96 km | 125-128 |
| `r.SkyAtmosphere.AerialPerspectiveLUT.SampleCountMaxPerSlice` | 2 | 130-134 |
| `r.SkyAtmosphere.AerialPerspectiveLUT.Width` | 32 | 136-139 |
| `r.SkyAtmosphere.AerialPerspectiveLUT.FastApplyOnOpaque` | 1 | 141-147 |
| `r.SkyAtmosphere.TransmittanceLUT` | 1 | 151-154 |
| `r.SkyAtmosphere.TransmittanceLUT.SampleCount` | 10 | 156-159 |
| `r.SkyAtmosphere.TransmittanceLUT.UseSmallFormat` | 0 | 161-164 |
| `r.SkyAtmosphere.TransmittanceLUT.Width/Height` | 256 / 64 | 166-174 |
| `r.SkyAtmosphere.MultiScatteringLUT.SampleCount` | 15 | 178-181 |
| `r.SkyAtmosphere.MultiScatteringLUT.HighQuality` | 0 | 183-186 |
| `r.SkyAtmosphere.MultiScatteringLUT.Width/Height` | 32 / 32 | 188-196 |
| `r.SkyAtmosphere.DistantSkyLightLUT` / `...Altitude` | 1 / 6 km | 200-208 |
| `r.SkyAtmosphere.LUT32` | 0 | 212-215 |
| `r.SkyAtmosphereAsyncCompute` | 0 | 222-225 |

**VolumetricFog**（`Engine/Source/Runtime/Renderer/Private/VolumetricFog.cpp`）：

| CVar | 默认 | 行号 |
|---|---|---|
| `r.VolumetricFog` | 1 | 40-46 |
| `r.VolumetricFog.InjectShadowedLightsSeparately` | 1 | 48-54 |
| `r.VolumetricFog.DepthDistributionScale` | 32 | 56-62 |
| `r.VolumetricFog.GridPixelSize` | 16 px | 64-70 |
| `r.VolumetricFog.GridSizeZ` | 64 | 72-78 |
| `r.VolumetricFog.TemporalReprojection` | 1 | 80-86 |
| `r.VolumetricFog.Jitter` | 1 | 88-94 |
| `r.VolumetricFog.HistoryWeight` | 0.9 | 96-102 |
| `r.VolumetricFog.HistoryMissSupersampleCount` | 4（合法 1..16） | 104-111 |
| `r.VolumetricFog.InverseSquaredLightDistanceBiasScale` | 1 | 113-119 |
| `r.VolumetricFog.Emissive` | 1 | 121-127 |
| `r.VolumetricFog.RectLightTexture` | 0 | 129-135 |
| `r.VolumetricFog.ConservativeDepth` | 1 | 137-143 |
| `r.VolumetricFog.InjectRaytracedLights` | 0 | 145-151 |
| `r.VolumetricFog.LightScatteringSampleJitterMultiplier` | 0 | 153-159 |
| `r.VolumetricFog.LightSoftFading` | 0 | 161-165 |
| `r.VolumetricFog.UpsampleJitterMultiplier`（在 `FogRendering.cpp`） | 0 | `FogRendering.cpp:34-38` |

**组件侧默认值**：

- SkyAtmosphere：EarthBottomRadius 6360 km、EarthTopRadius 6420 km、Rayleigh scale height 8 km、Mie scale height 1.2 km、GroundAlbedo `(170,170,170)`（≈0.4 linear）、Rayleigh 原始系数 `(0.005802, 0.013558, 0.033100) /km`（乘 1/max 后以 scale 存储）、MieScatteringScale 0.003996、MieAbsorptionScale 0.000444、MieAnisotropy 0.8、Ozone `(0.000650, 0.001881, 0.000085)`、Ozone tent Tip 25 km / Width 15 km、MultiScatteringFactor 1、AerialPespectiveViewDistanceScale 1、HeightFogContribution 1、TransmittanceMinLightElevationAngle -90、AerialPerspectiveStartDepth 0.1 km、TraceSampleCountScale 1（`Engine/Source/Runtime/Engine/Private/Components/SkyAtmosphereComponent.cpp:94-134`）。
- ExponentialHeightFog：VolumetricFogScatteringDistribution 0.2、Albedo 白、ExtinctionScale 1、VolumetricFogDistance 6000 cm、StaticLightingScatteringIntensity 1（`Engine/Source/Runtime/Engine/Private/Components/ExponentialHeightFogComponent.cpp:115-119`）；`VolumetricFogStartDistance`、`VolumetricFogNearFadeInDistance` 在构造函数中没有赋值。组件头文件还明确写了「volumetric fog 目前不支持 StartDistance / FogMaxOpacity / FogCutoffDistance」（`Engine/Source/Runtime/Engine/Classes/Components/ExponentialHeightFogComponent.h:140-141`），但引擎后续通过 `VolumetricFogStartDistance` 与 `VolumetricFogNearFadeInDistance` 实现了起点门控与近淡入（grid 的 Near 取 `max(NearClip, StartDistance)`，见 `Engine/Source/Runtime/Renderer/Private/VolumetricFog.cpp:1207-1213`；采样端的起点门控见 `Engine/Shaders/Private/HeightFogCommon.ush:453-455`；近淡入见 `Engine/Shaders/Private/VolumetricFog.usf:1113-1125`），头文件注释与实现存在历史漂移。

---

## 2. 核心架构、Pass 链路与数据流图

### 2.1 SkyAtmosphere：每场景 + 每视图的四张 LUT

```
[Renderer 帧] InitSkyAtmosphereForScene  (per-scene)
   ├─ TransmittanceLut (256x64, float3/float4, 可降级 R8G8B8A8)
   └─ MultiScatteredLuminanceLut (32x32, float3/float4)  + DistantSkyLightLut buffer (1x1x4)
        │
[Renderer 帧] InitSkyAtmosphereForView  (per-view)
   ├─ SkyViewLut (192x104, float3/float4)                       ← 每视图、每帧
   └─ CameraAerialPerspectiveVolume (32x32x16, float4, 96km)    ← 每视图、每帧，持久双缓冲
        │
RenderSkyAtmosphereLookUpTables (RDG compute)
   1) TransmittanceLut      (SkyAtmosphere.usf:RenderTransmittanceLutCS)
   2) MultiScatteringLut    (SkyAtmosphere.usf:RenderMultiScatteredLuminanceLutCS)
   3) DistantSkyLightLut    (SkyAtmosphere.usf:RenderDistantSkyLightLutCS)
   4) SkyViewLut            (SkyAtmosphere.usf:RenderSkyViewLutCS)
   5) CameraVolumeLut       (SkyAtmosphere.usf:RenderCameraAerialPerspectiveVolumeCS)
        │
RenderSkyAtmosphere (raster, before BasePass / before PrePass)  ← SkyAtmosphereRendering.cpp:1793-1987
   └─ RenderSkyAtmosphereRayMarchingPS (SkyAtmosphere.usf:861-1080)
        ├─ DeviceZ == FarDepthValue → 远空：SkyViewLut 采样（或太阳盘 + AP 或全 ray-march）
        └─ DeviceZ != FarDepthValue → 不透明表面：AP 3D LUT 采样（fast path）或全 ray-march
```

调度事实：

- 分配与格式：`...SkyAtmosphereRendering.cpp:1148-1208`（per-scene）、`1210-1264`（per-view）。
- Transmittance pass：`1364-1379`；MultiScattering pass：`1381-1400`；DistantSkyLight：`1402-1455`；SkyView：`1642-1683`；Camera AP volume：`1685-1730`。全部走同一个 `ERDGPassFlags`（可 async compute）：`1362`。
- Pass 摆放位置：`...SkyAtmosphereRendering.cpp:288-296`（async 时 `BeforePrePass`，否则 `BeforeBasePass`）。
- Sky pass 参数中 `AerialPerspectiveStartDepthKm = startDepthCm * CM_TO_KM`（`1727-1729`、`1877`）。
- 相机在虚拟大气顶之外时强制全 ray-march：`ForceRayMarching = bForceRayMarching || distance(ViewOrigin, PlanetCenter) >= TopOfAtmosphere * 1.00000155763`（`...SkyAtmosphereRendering.cpp:1813`，常量与 shader `PLANET_RADIUS_RATIO_SAFE_EDGE` 对应 `SkyAtmosphereCommon.ush:28-30`），并把 FastSky/FastAP permutation 关掉（`1837-1838`）。反射实时捕获、体积云渲染会显式设 `bForceRayMarching = true`，因为此时没有有效的 view LUT（`Engine/Source/Runtime/Renderer/Private/ReflectionEnvironmentRealTimeCapture.cpp:484`、`Engine/Source/Runtime/Renderer/Private/VolumetricCloudRendering.cpp:2930`）。

### 2.2 天空全屏 pass 的四条分支（源码 `#if` 链）

`RenderSkyAtmosphereRayMarchingPS` 按预编译宏顺序执行（`Engine/Shaders/Private/SkyAtmosphere.usf:919-1079`）：

1. **远空 + RENDERSKY_ENABLED==0**：只输出太阳盘（若开）+ 空气透视/0，然后 `clip(-1)` 丢弃远空像素（`933-943`）。
2. **远空 + `FASTSKY_ENABLED`**：采样 SkyView LUT（`954-988`）。门槛是「相机高度 < 顶半径×SAFE_EDGE、DeviceZ 为远深度、且（实时反射捕获或主视图渲染大气）」。
3. **`FASTAERIALPERSPECTIVE_ENABLED` 且 FastSky 未命中**：用**深度缓冲重建出的世界位置**转 NDC，再采样 Camera AP 体积，输出 `(AP.rgb, AP.a 作为灰度 transmittance)`（`991-1019`）。
4. **否则全 ray-march**：`MoveToTopAtmosphere`、从 `AerialPerspectiveStartDepthKm` 起算、用 `SampleCountMin/Max` 的自适应步进积分（`1021-1079`）。

而 CPU 侧把 2/3 的选择压成两个 permutation：`FFastSky = bFastSky && !ForceRayMarching`、`FFastAerialPespective = bFastAerialPerspective && !ForceRayMarching`（`Engine/Source/Runtime/Renderer/Private/SkyAtmosphereRendering.cpp:1835-1845`、`2011-2020`）。`RemapPermutation` 只在「不渲染天空」或「在云上采样大气」时关闭这两个 permutation（`717-733`）。

> 移植注意：该 `#if` 链中第 3 分支本身没有 `DeviceZ != FarDepthValue` 的显式门槛；远深度 pixel 在「FastSky 关闭但 FastApplyOnOpaque 仍开」的 permutation 组合下会落入 AP 采样分支。UE 默认两项都是 1，因此默认行为是远空走 SkyView LUT。我们的引擎如果拆成独立开关，需要自己把这两个 permutation 的耦合关系写清楚，不要只翻其中一个。

### 2.3 不透明像素上的 AP 合成（关键，和深度/Reverse-Z 的关系）

`RenderSkyAtmosphereInternal` 用一张全屏三角形在 `StartDepthZ` 处做深度测试（`Engine/Source/Runtime/Renderer/Private/SkyAtmosphereRendering.cpp:1895-1913`、`1952-1959`）：

- `StartDepthZ` 由投影矩阵算出：透视时 `StartDepthViewCm = cos(max(HalfHorizontalFOV, HalfVerticalFOV)) * AerialPerspectiveStartDepthInCm`，再 `max(..., View.NearClippingDistance)`，最后把该视空间 z 送进投影矩阵取 `Projected.Z / Projected.W`（`1895-1913`）。这一步是「不让深度测试把相机近处本来就要处理的像素裁掉」的保护。
- PSO 深度状态：FastAP 时 `TStaticDepthStencilState<false, CF_DepthNearOrEqual>`（Reverse-Z 下即「fragment 不比已有深度更远」），否则 `CF_Always`；不写深度（`1952-1959`）。
- 不做天空像素时，若平台支持 depth bounds，用 `CalculateNearFarDepthExcludingSky()` 把远空像素整块跳过（`1967-1974`）。
- 混合：RGB 用 `BO_Add, BF_One, BF_SourceAlpha`（即 `dst = src + dst * src.a`），有 alpha 输出的平台则 `BF_One, BF_InverseSourceAlpha` 并保留/写 alpha（`1933-1950`）。shader 的输出是 `(PreExposedLuminance, GreyScaleTransmittance)`（`SkyAtmosphere.usf:820-841`），所以最终等价于 `SceneColor * T + L`。

shader 内再读一次深度缓冲（`SkyAtmosphere.usf:913-944`，MSAA 用 `MSAADepthTexture`，普通用 `LookupDeviceZ`），并：

- Reverse-Z 下 `GetScreenTranslatedWorldPos(SVPos, DeviceZ)` 把 DeviceZ 钳到 `>= 1e-12`，避免 far=0 时反投影出坏位置（`SkyAtmosphere.usf:161-167`，注释明说是 inverted-Z 的 far==0 情况）。
- `DeviceZ == FarDepthValue` 才走天空；否则在 `IntegrateSingleScatteredLuminance` 中把 `tMax` 钳到「相机到深度缓冲表面」的距离（`490-515`），并在 `dot(WorldDir, TraceStartToSurface) < 0` 时直接返回（`508-512`，说明表面在大气边界后面）。

### 2.4 AP 体积的生成与读取（Hillaire 2020 的 camera froxel）

生成（`SkyAtmosphere.usf:1465-1640`）：

```
ThreadId.z ∈ [0, DepthResolution)
SliceLinear = (ThreadId.z + 0.5) / DepthResolution
Slice       = SliceLinear * SliceLinear * DepthResolution            // 平方分布，切片中心
tMax        = Slice * CameraAerialPerspectiveVolumeDepthSliceLengthKm
RayStart    = CamPos + AerialPerspectiveStartDepthKm * WorldDir
integrate(RayStart, WorldDir, tMax)                                  // Ground=false, MieRayPhase=true
write       = (ss.L, dot(ss.Transmittance, 1/3))
```

读取（`SkyAtmosphereCommon.ush:42-121`）：

```
tDepth    = max(0, length(WorldPosRelCam) - AerialPerspectiveStartDepth)   // 长度在 view-space km
LinearW   = tDepth / (DepthSliceLengthKm * DepthResolution)                // 归一化线性 W
NonLinW   = sqrt(LinearW)                                                  // = sqrt(depth/depthKm)
NonLinSlice = NonLinW * DepthResolution
Weight    = 1
if (NonLinSlice < sqrt(0.5)) Weight = saturate(NonLinSlice^2 * 2)          // 前约 2 个切片淡入
Weight   *= saturate(tDepth * 100000)                                      // 1 cm 近距淡出（1/0.00001 km）
AP = Texture3D((screenUv, NonLinW))
AP.rgb *= Weight;  AP.a = 1 - Weight * (1 - AP.a)                          // 同时对亮度与 transmittance 做淡出
AP.rgb *= OneOverExposure
```

数值含义：写入端的 `Slice` 是线性切片中心，`NonLinW = sqrt(LinearW)` 后实际存的是「平方分布的归一化深度」；读取端用 `sqrt` 反推，所以体积的 z 轴映射是 `w(z) = sqrt(depth / totalDepthKm)`，反函数 `depth(w) = w² * totalDepthKm`。超过 `totalDepthKm` 的深度采样会被 clamp 到最后一层（`...FogRendering.cpp:120` 用的是 clamp-clamp-clamp 的 sampler；AP 的采样器在 `...SkyAtmosphereRendering.cpp:1859-1862` 同样用 `SamplerLinearClamp`）。task 中提到的 `SliceToDepth` / `DepthToSlice` 在 UE 5.6 中**没有以函数形式存在**，而是上面两段内联代码；`SkyAtmosphereCommon.ush:34-35` 的 `AP_KM_PER_SLICE = 4.0` 是未被引用的历史常量（全仓仅此两行定义）。

AP 体积的健壮性处理（`SkyAtmosphere.usf:1517-1570`）：

- 若 voxel 在地表下（`UnderGround = VoxelHeight < BottomRadiusKm`）或在行星地平线之后（由相机到 voxel 方向的 ray 与地表球求交判断，`1520-1525`），把 voxel 投影回地表：地平线后时用「相机关于地表点的镜像点」作为采样位置（`1538-1546`，注释说明偏移 1.001f 是为了不让光线再次打到地面，当前代码中该偏移被注释掉）；地表下时用 `normalize(VoxelWorldPos) * BottomRadiusKm`（`1554-1558`）。
- 相机先 `+= normalize(CamPos) * 0.02` km 以绕过地面附近的浮点抖动（`1529`，代码注释明确是 workaround）。
- 相机在顶半径之外时先用 `MoveToTopAtmosphere` 移到大气顶，再按减少的距离重建 `tMaxMax`；若该 voxel 的终点还停在大气之外，输出 `(0,0,0,1)`（`1574-1602`）。
- 预算采样数 `max(1, (z+1) * SampleCountPerSlice)`（`1605-1609`），越往远处每切片给越多步，近处省算力。

### 2.5 VolumetricFog 的 Pass 链路

```
ShouldRenderVolumetricFog: r.VolumetricFog && showflag.VolumetricFog && 至少一个 ExponentialFog
 && ExponentialFogs[0].bEnableVolumetricFog && VolumetricFogDistance > 0
 (VolumetricFog.cpp:1196-1205)

SetupVolumetricFog (per view, VolumetricFog.cpp:1478-1917)
  1) 计算 ViewGridSize / ResourceGridSize / GridZParams            (1487-1500, 1207-1254)
  2) 计算 FrameJitterOffsets[0..N-1]（Halton 偏移，按历史帧回退）   (1493-1500)
  3) 生成 Current ConservativeDepth (R16F, view-grid 尺寸)          (1526-1536)
  4) 生成 DirectionalLightFunction（可选）                          (1570-1581)
  5) 分配 VBufferA / VBufferB（PF_FloatRGBA Texture3D；LightScattering 另带 MultiFrame 标记） (1591-1599, 1656)
  6) 渲染 Shadowed Local Lights（PS/RGS，单独通道）                 (1602-1603)
  7) MaterialSetupCS → VBufferA/B                                  (1610-1653)
     - VoxelizeFogVolumePrimitives（可选局部雾体几何）              (1646-1653)
  8) LightScatteringCS → LightScattering（预曝光）                 (1659-1853)
  9) FinalIntegrationCS → IntegratedLightScattering                (1855-1881)
 10) QueueTextureExtraction(LightScattering) 作为下帧 History          (1885-1897)
     QueueTextureExtraction(ConservativeDepth) 作为下帧 PrevConservativeDepth (1909-1912)
```

- `VBufferA = (Scattering.rgb, Extinction)`、`VBufferB = (Emissive.rgb, 0)`（`Engine/Shaders/Private/VolumetricFog.usf:242-248`）。这里的散射/消光来自指数高度雾的两种密度之和：`Density = FogStruct.ExponentialFogParameters3.x * exp2(-FogStruct.ExponentialFogParameters.y * (z - ...)) + FogStruct.ExponentialFogParameters2.z * exp2(-...)`，再乘 `.5` 以匹配解析高度雾语义（`133-146`）。`GlobalAlbedo`、`GlobalEmissive`、`GlobalExtinctionScale` 由组件参数传入（`...VolumetricFog.cpp:1611-1615`）。
- LightScatteringCS 的 group 是 `4x4x4`（`...VolumetricFog.cpp:1050-1053`）；FinalIntegration 是每列一个线程组（`...VolumetricFog.cpp:1866-1880`、shader `1087-1129`）。
- 资源分辨率：`ResourceGridSize` 用 **scene texture 的 extent**（不是 view rect），并在 XY 超过 `GMaxVolumeTextureDimensions` 时增大 pixel size 保证不越界（`...VolumetricFog.cpp:1215-1230`、`179-187`）；`ViewGridSize` 用 view rect。这样动态分辨率变化不会每帧重建 3D 纹理（`...VolumetricFog.cpp:1484-1486` 的注释）。
- 纹理格式：`PF_FloatRGBA`，`Create3D(..., TexCreate_ShaderResource | RenderTargetable | UAV | ReduceMemoryWithTilingMode | 3DTiling)`（`...VolumetricFog.cpp:1269-1276`）。`LightScattering` 额外加了 `ERDGTextureFlags::MultiFrame`（`1656`）。
- Fog 最终合成：雾 pass 用全屏三角形、`CF_Always` 深度状态，按有无 alpha 选择 blend；RGB 恒为 `BO_Add, BF_One, BF_InverseSourceAlpha`（即 `dst = src + dst * (1 - src.a)`），非 alpha 平台是 `BF_One, BF_SourceAlpha`（`Engine/Source/Runtime/Renderer/Private/FogRendering.cpp:403-425`）。所以 shader 输出 `(Inscattering, Transmittance)` 时，最终就是 `FinalColor = SceneColor * Transmittance + InScattering`。
- 解析高度雾与体积雾的互相排斥：体雾范围内不再叠加解析雾。CPU 侧在 view UB 写 `VolumetricFogMaxDistance`（`...VolumetricFog.cpp:1329`）；GPU 侧 `CalculateHeightFog` 把解析雾的 `ExcludeDistance = VolumetricFogMaxDistance / cosAngle`（`HeightFogCommon.ush:402-408`），并把 `ApplyVolumetricFog` 置 1 时采样 3D LUT（`429-451`），合成式为 `Vol.rgb + GlobalFog.rgb * Vol.a`、`a = Vol.a * GlobalFog.a`（`469`）。

### 2.6 历史/复用的资源生命周期

- AP 体积对普通视图是**每视图持久双缓冲**：`View.ViewState->PersistentSkyAtmosphereData.InitialiseOrNextFrame(...)`（`...SkyAtmosphereRendering.cpp:1242-1252`）；反射视图用每帧临时资源（`1253-1262`）。
- Transmittance / MultiScattering LUT 是 per-scene 的 `TRefCountPtr<IPooledRenderTarget>`（`SkyAtmosphereRendering.h:172-173`）。
- VolumetricFog 每帧不重建 LUT；`View.VolumetricFogResources.IntegratedLightScatteringTexture` 指向本帧产出的 3D 纹理（`...VolumetricFog.cpp:1883`），`LightScattering` 通过 `QueueTextureExtraction` 变为下帧 `View.ViewState->LightScatteringHistory`（`1885-1897`）。关闭时间重投影时显式把 history 与 prev-UV 参数清零（`1898-1907`），避免残帧。

---

## 3. 关键数据结构、LUT 格式/分辨率与 Uniform/Shader 参数布局

### 3.1 LUT 一览（尺寸、格式、内容、映射）

| LUT | 尺寸（默认） | 格式（默认） | 内容 | 映射/代码 |
|---|---|---|---|---|
| Transmittance | 256 × 64 | PF_FloatRGB（支持 alpha 输出或 ES3.1 → PF_FloatRGBA；`UseSmallFormat` → R8G8B8A8） | `T(viewHeight, viewZenithCos)` 到大气顶的透射 | `SkyAtmosphereRendering.cpp:1148-1164, 1182-1195`；公式 `SkyAtmosphereCommon.ush:156-192` |
| MultiScatteredLuminance | 32 × 32 | 同上的 float3/4 | 预曝光的多次散射亮度（`L`） | `...SkyAtmosphereRendering.cpp:1197-1201`；UV `SkyAtmosphere.usf:337-343`；参数 `1161-1166` |
| SkyView | 192 × 104 | float3/4（`GetSkyLutTextureFormat`） | 相机高度处的天空亮度 + 灰度 transmittance | `...SkyAtmosphereRendering.cpp:1229-1231, 1239`；映射 `SkyAtmosphereCommon.ush:194-225` / `SkyAtmosphere.usf:228-266` |
| CameraAerialPerspectiveVolume | 32 × 32 × 16（XY = `AerialPerspectiveLUT.Width`，Z = `DepthResolution`） | PF_FloatRGBA；`r.SkyAtmosphere.LUT32=1` → PF_A32B32G32R32F | `(in-scattered luminance, grey transmittance)`，`96 km` 范围 | `...SkyAtmosphereRendering.cpp:1223-1235`；shader `SkyAtmosphere.usf:1465-1640` |
| DistantSkyLight | 1 × 1（RGB float4 buffer） | PF_A32B32G32R32F | 64 个方向均匀球采样的天空 irradiance × 1/4π 的近似 ambient | `SkyAtmosphere.usf:1348-1450`；`SkyAtmosphereRendering.cpp:1402-1455` |

- `GetSkyLutTextureFormat`：`PF_FloatRGB`；`FeatureLevel <= ES3_1 || IsPostProcessingWithAlphaChannelSupported()` 时改 `PF_FloatRGBA`（`...SkyAtmosphereRendering.cpp:1148-1160`）。
- Transmittance LUT 在手机路径在 shader 里声明为 `RWTexture2D<float4>`，其它平台 `RWTexture2D<float3>`（`SkyAtmosphere.usf:1092-1097`）。
- SkyView LUT 的 UAV 总是 `RWTexture2D<float4>`，即便格式是 3 通道，因为 alpha 传播时要写灰度 transmittance（`SkyAtmosphere.usf:1277-1279`）。
- 所有 LUT 分辨率在 CPU 入口先做 `ValidateLUTResolution = max(4, value)`（`...SkyAtmosphereRendering.cpp:268-283`）；AP 的总深度再做 `max(1 km, value)`（`281-283`）。
- Transmittance LUT 用固定采样数 `TransmittanceSampleCount`（默认 10，`SkyAtmosphere.usf:1114-1118`）；MultiScattering 用 `MultiScatteringSampleCount`（默认 15，`1171-1175`）；SkyView 用 `[FastSkySampleCountMin, Max]` 自适应（`1318-1324`）；AP 每切片 `max(1,(z+1)*SampleCountPerSlice)`（`1605-1609`）。

### 3.2 参数化公式（可直接移植）

**Transmittance LUT（Bruneton 2017）**（`Engine/Shaders/Private/SkyAtmosphereCommon.ush:156-192`）：

```
H   = sqrt(Top^2 - Bottom^2)
Rho = sqrt(max(0, r^2 - Bottom^2))
Dmin = Top - r, Dmax = Rho + H
// UV -> (r, mu)
Rho = H * UV.y;  r = sqrt(Rho^2 + Bottom^2)
D = Dmin + UV.x*(Dmax-Dmin)
mu = D == 0 ? 1 : (H^2 - Rho^2 - D^2)/(2*r*D); clamp(mu, -1, 1)
// (r, mu) -> UV
D = max(0, -r*mu + sqrt(r^2*(mu^2-1) + Top^2))
UV = ((D - Dmin)/(Dmax - Dmin), Rho/H)
```

要点：`sqrt` 全部带 `max(0, ...)`（179-180）；`mu` 出口 clamp 到 [-1,1]（171）；`D == 0` 特判（170）；`Dmax-Dmin` 假设大气顶 > 底（Top > Bottom）。shader 侧不做 sub-texel 平移，注释明确「没有实质影响所以关掉」（191）。

**SkyView LUT（地平线加密的经纬映射）**（`SkyAtmosphereCommon.ush:194-225`，逆向在 `SkyAtmosphere.usf:228-266`）：

```
Vhorizon = sqrt(ViewHeight^2 - Bottom^2)
CosBeta  = Vhorizon / ViewHeight
Beta     = acosFast4(CosBeta)
ZenithHorizonAngle = PI - Beta
if !IntersectGround:
    Coord = 1 - ViewZenithAngle/ZenithHorizonAngle
    Coord = sqrt(Coord);  Coord = 1 - Coord
    UV.y = Coord * 0.5
else:
    Coord = (ViewZenithAngle - ZenithHorizonAngle)/Beta
    UV.y = sqrt(Coord)*0.5 + 0.5
UV.x = (atan2Fast(-ViewDir.y, -ViewDir.x) + PI) / (2PI)
UV = FromUnitToSubUvs(UV, SkyViewLutSizeAndInvSize)
```

- `IntersectGround` 由「局部参考系中相机在 (0,0,ViewHeight)、方向与地表球相交」判断（`SkyAtmosphere.usf:960-972`）；上半球（天空方向）占 UV.y ∈ [0,0.5)，下半球（打到地面）占 [0.5,1]，地平线被挤在 0.5 附近——这就是「地平线分辨率加密」。
- `UvToSkyViewLutParams` 用 `cos/sin` 从 UV 重建方向而不是反三角函数，避免 `sqrt(1-c²)` 的 NaN；`sin` 用象限号修正，不用 `sqrt(1-cos²)` 直接写（`SkyAtmosphere.usf:253-265`）。三角函数的输入来自映射参数化，因此地平线附近的导数可控。
- 两边都做 `FromUnitToSubUvs` / `FromSubUvsToUnit`（`SkyAtmosphereCommon.ush:38-39`、`SkyAtmosphere.usf:230-231`），把 UV 限制在合法子纹素范围内，注释明说这是为了避免 zenith 处导数问题造成 LUT 接缝（`SkyAtmosphere.usf:230`、`SkyAtmosphereCommon.ush:223`）。这两个函数同时处理「分辨率/视口不是整数倍」的 sub-range 偏移。

**AP 体积**：见 2.4。

**MultiScattering LUT 坐标**：`CosLightZenith = UV.x*2-1`，`ViewHeight = Bottom + UV.y*(Top-Bottom)`（`SkyAtmosphere.usf:1161-1166`）；读取端 `UV = saturate((cosZenith*0.5+0.5, (|Pos|-Bottom)/(Top-Bottom)))`（`337-343`）。该 LUT 不经过 sub-UV 变换（注释说明影响很小，`339-340`）。

### 3.3 SkyAtmosphere uniform / 参数布局

`FAtmosphereUniformShaderParameters`（`Engine/Source/Runtime/Renderer/Private/SkyAtmosphereRendering.h:36-56`，shader 侧名字 `Atmosphere`，见 `SkyAtmosphereRendering.cpp:264`）：

```
MultiScatteringFactor, BottomRadiusKm, TopRadiusKm,
RayleighDensityExpScale, RayleighScattering,
MieScattering, MieDensityExpScale, MieExtinction, MiePhaseG, MieAbsorption,
AbsorptionDensity0LayerWidth, AbsorptionDensity0ConstantTerm, AbsorptionDensity0LinearTerm,
AbsorptionDensity1ConstantTerm, AbsorptionDensity1LinearTerm, AbsorptionExtinction,
GroundAlbedo
```

其中吸收臭氧层用 tent 分布：`Height < LayerWidth ? saturate(Density0Linear*H + Density0Const) : saturate(Density1Linear*H + Density1Const)`（`SkyAtmosphereCommon.ush:316-318`）；`MieExtinction` 直接来自组件（包含吸收），Rayleigh 只散射不吸收，Ozone 只吸收（`320-337`）。

`FSkyAtmosphereInternalCommonParameters`（`Engine/Source/Runtime/Renderer/Private/SkyAtmosphereRendering.cpp:234-262`，shader 侧 `SkyAtmosphere`）：

```
SampleCountMin, SampleCountMax, DistanceToSampleCountMaxInv,
FastSkySampleCountMin, FastSkySampleCountMax, FastSkyDistanceToSampleCountMaxInv,
CameraAerialPerspectiveVolumeSizeAndInvSize,
CameraAerialPerspectiveVolumeDepthResolution, ...DepthResolutionInv,
CameraAerialPerspectiveVolumeDepthSliceLengthKm, ...SliceLengthKmInv,
CameraAerialPerspectiveSampleCountPerSlice,
TransmittanceLutSizeAndInvSize, MultiScatteredLuminanceLutSizeAndInvSize, SkyViewLutSizeAndInvSize,
TransmittanceSampleCount, MultiScatteringSampleCount,
AerialPespectiveViewDistanceScale, FogShowFlagFactor,
SkyLuminanceFactor, SkyAndAerialPerspectiveLuminanceFactor
```

校验逻辑（`...SkyAtmosphereRendering.cpp:1304-1329`）：所有 SampleCount `max(1, value)`，Max 不小于 Min，DistanceToSampleCountMax 用 `KINDA_SMALL_NUMBER` 兜底后取倒数；`FogShowFlagFactor = showflag.Fog ? 1 : 0`（`1302`）。注意 `AerialPespectiveViewDistanceScale` 在 C++ 中的拼写是 `Pespective`（`...SkyAtmosphereRendering.cpp:1301`），shader 中 `SkyAtmosphere.AerialPespectiveViewDistanceScale` 使用同一拼写；对外组件参数是 `AerialPespectiveViewDistanceScale`（组件头文件 `SkyAtmosphereComponent.h:152-154`）。

`FSkyAtmosphereViewSharedUniformShaderParameters`（写在 view UB，供材料/透明 pass 使用，`SkyAtmosphereRendering.h:58-68`）：`CameraAerialPerspectiveVolumeSizeAndInvSize`、`AerialPerspectiveStartDepthKm`、`CameraAerialPerspectiveVolumeDepthResolution(+Inv)`、`...SliceLengthKm(+Inv)`、`ApplyCameraAerialPerspectiveVolume`。填充在 `...SkyAtmosphereRendering.cpp:397-417`；`ApplyCameraAerialPerspectiveVolume` 在「视图没有 AP 纹理」或「平台不支持（移动端非 PixelFogQuality=1）」时置 0（`391-408`），并在置 0 之后才用 `SetBlackAlpha13DIfNull` 填黑 dummy（`416`，注释强调顺序）。`AerialPerspectiveStartDepthKm = max(0, startDepthKm)*KM_TO_CM` 再与 `View.NearClippingDistance` 取 max（`298-305`、`414`）。

`FSkyAtmosphereRenderContext`（`SkyAtmosphereRendering.h:71-133`）汇总了每帧的：`bFastSky / bFastAerialPerspective / bFastAerialPerspectiveDepthTest / bSecondAtmosphereLightEnabled / bShouldSampleOpaqueShadow / bShouldSampleCloudShadow / bShouldSampleCloudSkyAO / bAPOnCloudMode`，LUT 引用，view/scene UB，MSAA，VSM id 等。

### 3.4 大气介质采样（Rayleigh/Mie/Ozone）

`MediumSampleRGB` 结构：Scattering/Absorption/Extinction 以及各自的 Mie/Ray/Ozo 分量（`SkyAtmosphereCommon.ush:286-305`）。采样函数（`308-340`）：

```
SampleHeight  = max(0, |WorldPos| - BottomRadiusKm)
DensityMie    = exp(MieDensityExpScale * h)
DensityRay    = exp(RayleighDensityExpScale * h)
DensityOzo    = tent(h)
ScatteringMie = DensityMie * MieScattering.rgb;  ExtinctionMie = DensityMie * MieExtinction.rgb
ScatteringRay = DensityRay * RayleighScattering.rgb; ExtinctionRay = ScatteringRay
AbsorptionOzo = DensityOzo * AbsorptionExtinction.rgb
Scattering = sum; Absorption = sum; Extinction = sum
Albedo = Scattering / max(0.001, Extinction)
```

> 该函数注释明确「如果改动，请同步更新 `USkyAtmosphereComponent::GetTransmittance`」（`SkyAtmosphereCommon.ush:307`）——说明 CPU 与 GPU 的同一份介质定义存在双实现，是移植时必须同步的契约。

### 3.5 VolumetricFog 的数据结构与内存布局

`FVolumetricFogGlobalData`（`Engine/Source/Runtime/Renderer/Private/SceneRendering.h:745-757`，shader 侧名字 `VolumetricFog`）：

```
ViewGridSizeInt, ViewGridSize, ResourceGridSizeInt, ResourceGridSize,
GridZParams, SVPosToVolumeUV, MaxDistance, LightSoftFading,
HeightFogInscatteringColor, HeightFogDirectionalLightInscatteringColor,
FogGridToPixelXY
```

`SetupVolumetricFogGlobalData`（`...VolumetricFog.cpp:1278-1308`）的赋值来源：`ViewGridSize/ResourceGridSize` 来自网格计算；`GridZParams` 用 `GetVolumetricFogGridZParams(FogInfo.VolumetricFogStartDistance, View.NearClippingDistance, FogInfo.VolumetricFogDistance, ResourceGridSize.Z)`；`SVPosToVolumeUV = (1,1) / (ResourceGridSize.xy * GridPixelSize)`；`FogGridToPixelXY = (GridPixelSize, GridPixelSize)`；`MaxDistance = VolumetricFogDistance`。

`FVolumetricFogIntegrationParameters`（`Engine/Source/Runtime/Renderer/Private/VolumetricFogShared.h:42-49`）：

```
VolumetricFog (ref to FVolumetricFogGlobalData),
UnjitteredClipToTranslatedWorld  (当前帧无 TAA 抖动投影的逆),
UnjitteredPrevTranslatedWorldToClip (上一帧无抖动 VP),
FrameJitterOffsets[16],
HistoryWeight,
HistoryMissSuperSampleCount
```

填充在 `...VolumetricFog.cpp:214-239`：当前帧矩阵用 `ComputeInvProjectionNoAAMatrix() * TranslatedViewMatrix^T`；上一帧矩阵用 `Translation(-PreViewTranslation) * PrevViewMatrix * ComputeProjectionNoAAMatrix()`；`HistoryWeight = bTemporalHistoryIsValid ? GVolumetricFogHistoryWeight : 0`；super sample 数 clamp 到 [1,16]。

**VBufferA/B 与输出格式**：

| 资源 | 内容 | 代码 |
|---|---|---|
| VBufferA | `(Scattering.rgb, Extinction)`，单位 1/cm | `VolumetricFog.usf:242` |
| VBufferB | `(Emissive.rgb, 0)`，可选（`r.VolumetricFog.Emissive`） | `VolumetricFog.usf:243-249`、`...VolumetricFog.cpp:1541,1595-1599` |
| LightScattering | 预曝光的 `(in-scattering, extinction)` = `View.PreExposure * (LightScattering*Sigma_s + Emissive), Sigma_t` | `VolumetricFog.usf:1053,1077` |
| IntegratedLightScattering | `rgb = 前向积分 in-scattering`，`a = 前向 transmittance` | `VolumetricFog.usf:1127` |
| ConservativeDepth | `PF_R16F`，view-grid 尺寸，记录每列最近不透明深度 | `...VolumetricFog.cpp:1526-1531`、`VolumetricFog.usf:781-798` |
| LightScatteringHistory | 上一帧的 LightScattering（同格式、同网格），用于时间重投影 | `...VolumetricFog.cpp:1656, 1708-1718, 1889` |

**Froxel 网格尺寸与 UV 约定**（`...VolumetricFog.cpp:1215-1267`）：

- `GridPixelSize = max(1, GVolumetricFogGridPixelSize)`（`169-172`），默认 16；`GridSizeZ = max(1, GVolumetricFogGridSizeZ)`（`174-177`），默认 64。
- `ViewGridSize = ceil(ViewRect.Size()/GridPixelSize)`（`1237-1240`）；`ResourceGridSize = ceil(SceneTextureExtent/GridPixelSize)`（`1232-1236`），若任一维超 `GMaxVolumeTextureDimensions` 则增大 pixel size 重算（`1221-1227`）。
- `SVPosToVolumeUV = 1/(ResourceGridSize.xy * GridPixelSize)`，像素 SVPos 乘它得到 froxel UV（`1295`、shader `HeightFogPixelShader.usf:92`）。
- 采样 UV 上界 `UVMax`：`GetVolumetricFogUVMaxForSampling` 用「向上取整到整 froxel 再减去半个 froxel+1」再除资源尺寸（`1242-1247`），避免采样到未写入的边界；时间重投影上界 `PrevUVMaxForTemporalBlend` 用同一个向上取整但不减半（`1249-1254`）。

### 3.6 Froxel Z 分布（UE 的 log2 参数化）

`CalculateGridZParams`（`Engine/Source/Runtime/RenderCore/Public/RenderUtils.h:650-669`）：

```
Slice = log2(z * B + O) * S        // S = DepthDistributionScale
NearOffset = 0.095 * 100 = 9.5 cm  // 不让近平面吃掉所有精度
N = NearPlane + NearOffset;  F = FarPlane
O = (F - N * 2^(GridSizeZ / S)) / (F - N)
B = (1 - O) / N
```

调用在 `GetVolumetricFogGridZParams`（`...VolumetricFog.cpp:1207-1213`）：`NearPlane = max(NearPlane, VolumetricFogStartDistance)`，`FarPlane = VolumetricFogDistance`，`S = r.VolumetricFog.DepthDistributionScale`（默认 32），`GridSizeZ` 为实际分配深度。

- GPU 反解：`ComputeDepthFromZSlice(z) = (exp2(z / GridZParams.z) - GridZParams.y) / GridZParams.x`（`VolumetricFog.usf:57-61`）。
- GPU 正算（CPU 对齐）：`ComputeZSliceFromDepth(d) = trunc(log2(d*B + O) * S)`（`Engine/Shaders/Private/Common.ush:2440-2443`；CPU 版 `...VolumetricFogShared.h:56-59`）。
- 像素合成时直接用 `log2(SceneDepth*View.VolumetricFogGridZParams.x + ...y)*...z * VolumetricFogInvGridSize.z` 得归一化 Z（`HeightFogPixelShader.usf:86`、`HeightFogCommon.ush:477-480`）。

这套参数化在 `[0, S*log2(...)]` 范围里把切片密度集中在近处，同时对近平面做了 9.5cm 的偏移，避免「所有切片都挤在相机前 1cm」。反面：它依赖 `z*B+O > 0`，因此任何 `z <= 0` 都会导致 `log2` NaN；UE 在 Cell 重建时显式 `max(GridCoordinate.z + CellOffset.z, 0)`（`VolumetricFog.usf:71`），以及 `SceneDepth` 来自 Reverse-Z 反算总是正值。

### 3.7 VolumetricFog 光照散射 pass 的算法结构（LightScatteringCS，`VolumetricFog.usf:765-1080`）

每个 froxel：

1. **历史 UV**：`ComputeHistoryVolumeUVFromTranslatedPos(ComputeCellTranslatedWorldPosition(GridCoordinate, .5), UnjitteredPrevTranslatedWorldToClip)`（`776-779`）；UV 由上一帧 VP 投影到上一帧体积，最后 clamp 到 `PrevUVMaxForTemporalBlend`（`HeightFogCommon.ush:523-533`）。
2. **保守深度剔除**：用 conservative depth 判断该 froxel 的 far 面是否在场景深度之后；若是（`SceneDepth > CellNDCPosition.z`，Reverse-Z 下即 froxel 比表面更远），整格写 0 并返回（`781-798`）。`FarDepthOffset = (0.5, 0.5, -0.5)` 用来把单元格边界向相机方向扩半格以利于三线性过滤（`785`）。
3. **历史有效性**：`HistoryAlpha = HistoryWeight`；若 UV 越界/超过 `PrevUVMaxForTemporalBlend`/`!bHasValidHistory` 则 `HistoryAlpha = 0`（`810-818`）；`FixupHistoryUV` 在 prev conservative depth 的 2x2 gather 里找「上一帧该位置表面比当前 cell 更远」的样本，全无效则标 `bHasValidHistory=false`（`699-763`、`800-807`）。
4. **历史失效超采样**：`NumSuperSamples = HistoryAlpha < .001 && 在 view grid 内 ? HISTORY_MISS_SUPER_SAMPLE_COUNT : 1`；循环里用 `FrameJitterOffsets[SampleIndex]`（历史帧的 Halton 偏移）与 `Rand4DPCG32(int4(grid, frame + 8*SampleIndex))` 做额外抖动；最后 `LightScattering /= NumSuperSamples`（`820-830, 1032`）。
5. **方向光**：`ForwardLightStruct.DirectionalLightColor * DirectionalLightVolumetricScatteringIntensity`（`844-847`）；shadow 来源依次是静态阴影、动态 CSM、VSM（permutation）、ray-traced shadow volume（permutation）、云阴影（`852-876`）；可选 light function（`878`）；可选高度雾颜色覆盖（`882-886`）；HG 相函数用 `dot(DirectionalLightDirection, -CameraVector)`，即「视线反方向与光线方向夹角」（`888`）。
6. **天光/环境**：`RotatedHGZonalHarmonic` 把 HG 的一阶 SH 与相机方向做旋转（`891-892`）；Lumen GI 时 `GetTranslucencyGIVolumeLighting` 并 `DotSH` 后 clamp（`903-909`）；否则 skylight：可选高度雾颜色、或 `View.SkyLightColor * GetSkySHDiffuseSimple(CameraVector * -PhaseG)`（`912-931`）；乘 `ComputeSkyVisibility`（`933-934`）。静态光照/体积光照图路径见 `938-946`。
7. **局部光**：按 light grid 取 culled lights（`948-963`），`VolumetricScatteringIntensity > 0` 的逐个求 attenuation，rect light 用 `IntegrateLight(Rect)`、capsule light 用 `IntegrateLight(Capsule, bInverseSquared)`（`965-1024`）；逆平方衰减的偏置由 `DistanceBiasSqr = max(CellRadius * InverseSquaredLightDistanceBiasScale, 1)^2` 得到，避免光源附近尖峰（`951-956`）。
8. **合成**：`LightScattering += View.OneOverPreExposure * LocalShadowedLightScattering[grid].xyz`（阴影局部光单独通道，已预曝光，`1034-1036`）；`LightScattering += MegaLightsVolume[grid] * OneOverPreExposure`（`1038-1042`）；最终 `PreExposed = PreExposure * (LightScattering * MaterialScatteringAndExtinction.xyz + Emissive), Extinction`（`1045-1053`）。
9. **时间混合**：`PreExposedHistory = sample(LightScatteringHistory, min(HistoryUV, PrevUVMax))`；历史 RGB 乘以 `LightScatteringHistoryPreExposureAndInv.y * View.PreExposure` 归一化到当前帧预曝光；整个 float4 与当前做 `lerp(current, history, HistoryAlpha)`（`1055-1063`）。最后 `MakePositiveFinite` 再写回（`1074-1078`）。

### 3.8 FinalIntegrationCS（`VolumetricFog.usf:1087-1129`）

```
PreviousSlicePos = cell(0).center;  AccumulatedDepth = 0
for each Z slice:
    ScatteringAndExtinction = LightScattering[grid.xy, Z]
    StepLength = length(CurrentSliceCenter - PreviousSliceCenter)   // 第 0 片 Previous = cell(0) 自身（1098），故首步长为 0
    PreviousSliceCenter = CurrentSliceCenter
    T = exp(-Extinction * StepLength)
    AccumulatedDepth += StepLength
    Fade = saturate(AccumulatedDepth * VolumetricFogNearFadeInDistanceInv)
    InSlice = Fade * (S - S*T) / max(Extinction, 0.00001)
    AccumulatedLighting += InSlice * AccumulatedTransmittance
    AccumulatedTransmittance *= lerp(1, T, Fade)
    store (AccumulatedLighting, AccumulatedTransmittance)
```

- **能量守恒解析积分**直接对应 Frostbite 2015 的做法（`1116-1123`，注释给出出处）；`max(Extinction, 0.00001)` 是除以零保护；当 Extinction→0 时 `(S - S*T)/sigma = S*StepLength`，与注释里非能量守恒分支 `S*StepLength` 一致（`1121-1123`）。
- 第 0 片 `PreviousSliceCenter = cell(0)` 自身，因此第 0 片的 StepLength = 0，其贡献为 0、transmittance 不变（`1098` + 循环体）。这是刻意的「从第一片中心之后才开始积分」。
- FadeIn 用「从 0 开始累计的真实深度」，由 view 的 `VolumetricFogNearFadeInDistanceInv` 控制；若 NearFadeInDistance<=0，该值为 100000000（`FogRendering.cpp:311-313`），即基本不淡入。

### 3.9 屏幕像素合成（`HeightFogPixelShader.usf:82-135`）

```
DeviceZ  = SceneDepthTexture; SceneDepth = ConvertFromDeviceZ(DeviceZ)
ZSlice   = log2(SceneDepth * View.VolumetricFogGridZParams.x + ...y) * ...z * InvGridSize.z
Jitter   = UpsampleJitterMultiplier * Rand3DPCG16(SVPos, StateFrameIndexMod8)
UV       = (((SVPos - ViewRectMin) + Jitter.xy) * VolumetricFogSVPosToVolumeUV, ZSlice)
UV.xy    = min(UV.xy, VolumetricFogUVMax)
GlobalFog = CalculateHeightFog(...)
Fog       = CombineVolumetricFog(GlobalFog, UV, 0, SceneDepth)
Fog.rgb  *= LightShaftMask
Fog.rgb  *= View.PreExposure
if (bOnlyOnRenderedOpaque && !bIsRendered) { Fog.rgb=0; Fog.a=1; }
```

`CombineVolumetricFog`（`HeightFogCommon.ush:420-470`）：采样 `IntegratedLightScattering` 后先 `* OneOverPreExposure`（`449-450`），再 `lerp((0,0,0,1), lookup, saturate((SceneDepth - VolFogStartDistance) * 1e8))` 做起点门控（`453-455`），最后与解析雾合成 `Vol.rgb + GlobalFog.rgb * Vol.a`、`Vol.a * GlobalFog.a`（`469`）。像素不透明判断 `bIsRendered = (DeviceZ != 0.0)`（`82`）——Reverse-Z 的 far=0 即天空。`bOnlyOnRenderedOpaque` 会在未渲染像素上把 fog 清零，避免对背景（如天空/透明物之后的区域）重复加雾。

---

## 4. 可复用数学工具与算法清单（精确 `Engine/...:line`、公式、GLSL 移植注意）

| # | 名称 / 符号 | 出处 | 公式 / 关键点 | 复用级别 | GLSL 移植注意 |
|---|---|---|---|---|---|
| 1 | `RayIntersectSphere` | `Engine/Shaders/Private/Common.ush:2013-2036` | 二次方程 x = dot(d,d), y = 2 dot(d, o-c), z = dot(o-c,o-c) - r²；x/y 两根，无交返回 (-1,-1) | direct-port | GLSL 用 `vec2`/`mat2`；方向不必归一（公式已带 dot(d,d)） |
| 2 | `RaySphereIntersectNearest` | `Engine/Shaders/Private/SkyAtmosphere.usf:140-158` | 取正根中最近者，`max(0,...)`，两根皆负返回 -1 | direct-port | 与 #1 配套，注意返回 0（起点在球内）的语义 |
| 3 | `MoveToTopAtmosphere` | `Engine/Shaders/Private/SkyAtmosphere.usf:183-202` | 起点在顶球外时求与顶球交点，再沿法线内移 `PLANET_RADIUS_OFFSET = 0.001 km`；无交返回 false | direct-port | 用 km 单位；`PLANET_RADIUS_OFFSET` 与 CPU 的 `FAtmosphereSetup::ComputeViewData` 对齐（`SkyAtmosphereCommon.ush:25-26` 注释） |
| 4 | 大气 Transmittance UV 映射 | `Engine/Shaders/Private/SkyAtmosphereCommon.ush:156-192` | 见 3.2 | direct-port | 所有 sqrt 加 `max(0,·)`；出口 `cos` clamp；`D==0` 特判 |
| 5 | SkyView LUT 参数化（双向） | `SkyAtmosphereCommon.ush:194-225`、`SkyAtmosphere.usf:228-266` | 见 3.2；地平线加密、经度 `atan2Fast`、法线侧 `acosFast4` | direct-port | UV 的 x 是经度、y 分上下半球；重构成 `cos/sin` 时保持象限符号；别用 `sqrt(1-cos²)` 直接当 `sin` |
| 6 | Sub-texel UV 变换 | `SkyAtmosphereCommon.ush:38-39` | `FromUnitToSubUvs(uv,SizeAndInv)` = `(uv + 0.5*inv)*(size/(size+1))`；逆向 `(uv - 0.5*inv)*(size/(size-1))` | direct-port | 必须与 LUT 分辨率配对；分辨率 < 4 时 CPU 已禁止（`SkyAtmosphereRendering.cpp:268-283`） |
| 7 | AP 体积映射 + 近距淡出 | `SkyAtmosphereCommon.ush:42-121`、`SkyAtmosphere.usf:1504-1513` | `w = sqrt(depth/totalKm)`；`Weight = saturate(NonLinSlice²*2)`（前 2 片）`* saturate(tDepth * 1e5)`（1cm 淡出）；`AP.rgb*=W, AP.a=1-W*(1-a)` | direct-port | 用 `length` 而不是 view z，天然与投影/深度约定解耦；别用深度重构近似 |
| 8 | 近距淡出 + fog-over 合成 | `SkyAtmosphereCommon.ush:123-154` | `Final.rgb = FogOver.rgb + AP.rgb*FogOver.a; Final.a = FogOver.a*AP.a` | direct-port | 语义：AP 更薄，叠在其它雾之上；先乘后叠顺序不能反 |
| 9 | 太阳盘软边 | `SkyAtmosphereCommon.ush:256-274` | `SoftEdge = saturate(2*(viewDotLight - cosHalfApex)/(1 - cosHalfApex))`；仅在 `viewDotLight > cosHalfApex` 且 ray 不碰地面时非零 | adapt-interface | UE 的 `GetAtmosphereTransmittance` 先解析地算地球阴影（`241-245`），避免低分辨率 LUT 贴图伪影 |
| 10 | 地球阴影解析判断 | `SkyAtmosphereCommon.ush:237-245` | `RayIntersectSphere(planetCenter, dir, BottomRadius)`，任一根 > 0 则透射为 0 | direct-port | 与 Transmittance LUT 的「不含地球阴影」设计成对使用 |
| 11 | HG / Rayleigh 相函数 | `Engine/Shaders/Private/ParticipatingMediaCommon.ush:85-104` | HG: `(1-g²)/(4π(1+g²+2g·cosθ)^(3/2))`；Rayleigh: `3/(16π)(1+cos²θ)` | direct-port | **符号坑**：UE 的 HG 是 PBRT 约定，分母 `+2g·cos`，调用方要通过 `-cosTheta` 或 `dot(L,-V)` 给出「光与入射视线」夹角；正 g=前向 | 
| 12 | 单次散射积分（含解析段积分） | `SkyAtmosphere.usf:399-797` | 见 3.2/3.4；`Sint = (S - S*T)/max(Extinction, 1e-9)`（`753-760`） | adapt-interface | 需保留 `Throughput`、每步 `dt`、自适应步长（`570-595`）与光透射采样；不是简单黎曼近似 |
| 13 | 多次散射序列 | `SkyAtmosphere.usf:732-745, 1247-1260` | `MultiScatAs1 += Throughput * Scattering * dt`（`740`）；`L = InScattered * (1 + r + r² + r³ + r⁴)`（5 项，最高到 `r⁴`；`1252-1254`）；解析式 `1/(1-R)` 在 `#else`（`1255-1259`），**默认被 `MULTI_SCATTERING_POWER_SERIE 0`（`736`）编译掉** | adapt-interface | 任务描述中的 `F_ms = 1/(1-f_ms)` 在 UE 5.6 默认路径**不生效**；若要用解析式必须对 `r` 做上界保护（源码注释 `732-735` 明确说 `MultiScatAs1` 可能 >1 导致级数不收敛/画面坏掉） |
| 14 | 均匀球采样积分（多条方向） | `SkyAtmosphere.usf:1181-1243` | 高质路径 64 个 `UniformSphereSamplesBuffer` 方向：`IntegratedIlluminance = Σ L * 4π / N`，`InScattered = IntegratedIlluminance / (4π)`；默认便宜路径用 ±Z 两条方向（`1202-1212`） | adapt-interface | 64 方向缓冲在 `SkyAtmosphereRendering.cpp:1097` 初始化；GLSL 可换成 Fibonacci 球点（Maho 已有） |
| 15 | 介质采样（Rayleigh/Mie/Ozone tent） | `SkyAtmosphereCommon.ush:281-340` | 见 3.4；`GetAlbedo = Scattering / max(0.001, Extinction)` | direct-port | 必须与 CPU 参考 `GetTransmittance` 同步（源码注释 `307`） |
| 16 | 逐段解析积分（雾） | `VolumetricFog.usf:1109-1125` | `T = exp(-σ·Δ)`；`InSlice = Fade * (S - S·T)/max(σ, 1e-5)`；`T_acc *= lerp(1,T,Fade)` | direct-port | 与 Maho 现在用 `(1-exp(-σ·slab))/max(σ,1e-6)` 在数学上同构（差一个 Fade 与 `S` 的定义域） |
| 17 | Froxel GridZParams | `Engine/Source/Runtime/RenderCore/Public/RenderUtils.h:650-669` | 见 3.6 | direct-port | 双精度算 B/O（`double`），返回 float3；`NearOffset=9.5cm`、`S=32` 是经验值，原样保留可保证与 UE 观感一致 |
| 18 | `ComputeZSliceFromDepth` / `ComputeDepthFromZSlice` | `VolumetricFogShared.h:56-59`、`VolumetricFog.usf:57-61` | 见 3.6 | direct-port | CPU 用 `TruncToInt`，GPU 侧 `uint` 截断；depth 必须 > 0 |
| 19 | 保守深度历史修复 | `VolumetricFog.usf:699-763` + `781-818` | gather 2x2 prev depth，按 wz/xy/wx/wy/x/y/w/z 优先级选有效样本；全无效则 `bHasValidHistory=false` → `HistoryAlpha=0` | adapt-interface | 只对「froxel 在当前帧表面之前」的列保留历史；Reverse-Z 下比较方向是 `prevDepth < prevCellNDC`（`711`） |
| 20 | 时间重投影 UV | `HeightFogCommon.ush:523-533`、`VolumetricFogShared.h:42-49` | 用上一帧「无抖动」VP 投影到上一帧资源 UV，再 clamp 到 `PrevUVMaxForTemporalBlend` | adapt-interface | 必须用 `ComputeProjectionNoAAMatrix`/`ComputeInvProjectionNoAAMatrix`，不能用带 TAA jitter 的矩阵 |
| 21 | Halton 帧抖动 | `VolumetricFog.cpp:196-207` | `Halton(frame & 1023, 2/3/5)` 三维，作为 froxel 中心的偏移（单位：froxel）；`jitter` 与 `temporal` 必须同时开才生效 | direct-port | 只需 3 个 radical inverse；注意 UI 里不要把 `&1023` 当成周期 1024 的「固定 8 帧」 |
| 22 | 逐像素采样抖动 | `HeightFogPixelShader.usf:86-93` | `Rand3DPCG16(int3(SVPos.xy, StateFrameIndexMod8))` 生成 [-1,1] 三维，`UpsampleJitterMultiplier` 默认 0（关闭） | reference-only | 与 froxel 的 Z 抖动是两套独立机制（一个是采样前偏移，一个是生成时偏移） |
| 23 | 方向光阴影链 + 相函数 | `VolumetricFog.usf:849-889` | `ShadowFactor` 静态/动态/VSM/raytrace/cloud 连乘；`LightScattering += color * lightFunc * shadow * phase(g, dot(L,-V))` | adapt-interface | 阴影源必须与表面接收端保持同一坐标系（translated world） |
| 24 | 局部光逆平方偏置 | `VolumetricFog.usf:951-956` | `DistanceBiasSqr = max(CellRadius * Scale, 1)^2` | direct-port | 用于「froxel 尺寸感知」的抗 aliasing 分母偏置，不是固定 eps |

---

## 5. 工业避坑与边界条件（NaN/Inf、高空/地平线、近/远平面、历史帧失效、开关隔离）

### 5.1 NaN / Inf / 精度

1. **浮点格式上限**：天空输出统一在 `PrepareOutput` 中 `min(PreExposedLuminance, Max10BitsFloat.xxx * 0.5)`（`SkyAtmosphere.usf:820-825`），注释说明这是为了防止 sun disk 这类高亮度在 fp10 上溢出产生 NaN，并给 bloom/云/粒子留出余量。太阳盘本身还另有 `64000` 上限（`SkyAtmosphere.usf:325-328`，注释：「已经荒唐地高，且能去掉 +inf、帮助 TAA」）。
2. **发射/散射输出有限值**：体积雾 LightScattering 写回前 `MakePositiveFinite(PreExposedScatteringAndExtinction)`（`VolumetricFog.usf:1074-1077`）。
3. **除以零**：
   - 单次散射段 `SafeMediumExtinction = max(Medium.Extinction, 1.e-9)`（`SkyAtmosphere.usf:737`）；`Sint = (S - S*T) / SafeMediumExtinction`（`754-756`）。
   - 体积雾积分 `max(Extinction, 0.00001)`（`VolumetricFog.usf:1119`）；插件/移植中用 1e-5~1e-9 都可以，关键是**逐分量且每个分母都要设下界**，不能只对 `S` 做保护。
   - 相函数：`HenyeyGreensteinPhase` 没有对 `g→±1` 的显式保护（`ParticipatingMediaCommon.ush:91-98`），但 UE 在 CPU 侧把 `VolumetricFogScatteringDistribution` clamp 到 `[-0.99, 0.99]`（`Engine/Source/Runtime/Renderer/Private/SceneCore.cpp:463`），组件 UI 也限制为 `[-0.9, 0.9]`（`ExponentialHeightFogComponent.h:151`）；大气 Mie 的各向异性 UI 限制 `[0, 0.999]`（`SkyAtmosphereComponent.h:121-122`）。**移植时必须在参数入口 clamp**，否则 `1-g²` 在 g=1 时变 0、g=-1 时 `1+g²+2g·cos` 在 cos=-1 处为 0。注意 UE 的 HG 是 `(1-g²)/(4π(1+g²+2g cos)^{3/2})`；若写成常见的 `(1-g²)/(4π(1+g²-2g cos)^{3/2})` 要同步调整符号调用的约定。
4. **sqrt/acos 定义域**：
   - Transmittance 映射所有 sqrt 都套 `max(0,·)`；出口 `mu` clamp（`SkyAtmosphereCommon.ush:170-192`）。
   - SkyView 映射的 `Vhorizon = sqrt(ViewHeight² - Bottom²)` 要求 `ViewHeight >= Bottom`。相机在地表下时，`GetCameraTranslatedWorldPos` 返回被抬到行星表面的位置（`SkyAtmosphere.usf:169-174`），且 `IntegrateSingleScatteredLuminance` 在相机位于地表内时提前返回（`SkyAtmosphere.usf:416-419`）。移植时必须保持「相机永远不在底球内部」这个不变量。
   - `ViewZenithCosAngle` 在 `fromTransmittanceLutUVs` 出口 clamp（`SkyAtmosphereCommon.ush:171`）。
5. **LWC / 单位精度**：所有大气计算在 `CM_TO_SKY_UNIT` 后的 km 空间；`WorldPos` 相对行星中心；场景深度重建用 `CM_TO_SKY_UNIT` 换算后再加 `SkyPlanetTranslatedWorldCenterAndViewHeight`（`SkyAtmosphere.usf:490-494`）。移植时不要混用 cm 与 km，也不要混用「相机相对」和「行星中心相对」两套位置。显式存在 `LWC_TODO` 注释（如 `SkyAtmosphereRendering.cpp:1810,1912`、`VolumetricFog.usf:834`），说明 UE 自己也承认这些坐标系转换有潜在精度问题。

### 5.2 高空 / 地平线 / 相机在行星内外的边界

1. **相机在大气层外**：`ForceRayMarching`（`SkyAtmosphereRendering.cpp:1813`），关闭 FastSky/FastAP；shader 内 `MoveToTopAtmosphere` 把起点沿光线移到顶球并内移 0.001km；无交（光线完全不碰大气）则直接返回（`SkyAtmosphere.usf:1023-1030`、`183-202`）。**AP 生成端**也在 `ViewHeight >= TopRadius` 时做同样处理，并若该 voxel 落在大气层之外则写 `(0,0,0,1)`（`SkyAtmosphere.usf:1574-1602`）。
2. **SkyView LUT 只在相机位于大气内时有效**：shader 的 fast-sky 门槛包含 `ViewHeight < TopRadius*PLANET_RADIUS_RATIO_SAFE_EDGE`（`SkyAtmosphere.usf:954-957`）；反射捕获/云上大气还会显式 force ray-march（`ReflectionEnvironmentRealTimeCapture.cpp:484`、`VolumetricCloudRendering.cpp:2930`）。**移植要点**：把「LUT 有效域」作为显式 precondition，而不是只看「是否开了 FastSky」。
3. **地平线穿透 / 贴地**：
   - 天空方向与地表球的相交决定 UV.y 的上/下半球（`SkyAtmosphere.usf:960-972`），因此地平线处的像素不会错误地采到地面路径。
   - AP 体积在 voxel 落到地表或地平线后时，会被投影到地表/相机镜像点，避免采到「地下」的散射（`SkyAtmosphere.usf:1517-1571`），且相机先被抬 0.02km 规避浮点抖动（`1529`）。
   - 天空 LUT 在 `MoveToTopAtmosphere` 失败时写 0（`SkyAtmosphere.usf:1310-1315`）。
   - SkyView UV 的 sub-texel 处理避免顶天处导数发散导致的接缝（`SkyAtmosphere.usf:230`、`SkyAtmosphereCommon.ush:223`）。
   - 高度雾/体积雾也有近地/水平线问题：解析雾在 `cosAngle<=FLT_EPSILON` 时 `InvCosAngle=0`（避免除零，`HeightFogCommon.ush:405-407`）。
4. **地面反射**：`Ground=true` 时在命中地表处加 `Light * Transmittance * Throughput * saturate(NdotL) * GroundAlbedo / PI`（`SkyAtmosphere.usf:766-786`）；多个大气光源分别加（`778-785`）。MultiScattering LUT 的 bake 用 `Ground=true`（`1176`），而 SkyView/AP/Transmittance 用 `Ground=false`（`1310-1326`、`1610-1611`、`1119`）。移植时不要统一成同一个参数。
5. **空中/地球阴影**：LUT 式 transmittance 不含地球阴影，故意保持这样以规避低分辨率 LUT 的插值伪影，需要地球阴影的地方用解析射线求交（`SkyAtmosphereCommon.ush:237-245`）。AP 与 SkyView 的采样路径会各自处理。

### 5.3 近/远平面与截断

1. **AP 起始深度**：`AerialPerspectiveStartDepth` 组件的默认 0.1km；CPU 用 `max(1.0f*... , View.NearClippingDistance)` 保证不会低于近裁剪面（`SkyAtmosphereRendering.cpp:298-305`）；shader 的深度测试还会把 `StartDepthViewCm` 再和近裁剪面取 max（`1895-1913`）。采样端 `tDepth = max(0, dist - start)`（`SkyAtmosphereCommon.ush:67`）。
2. **AP 最大深度**：96km，最后一片之后采样 clamp 到最后一层（`SkyAtmosphereRendering.cpp:125-128`、`FogRendering.cpp:120`、`SkyAtmosphereRendering.cpp:1859-1862` 的 clamp sampler）。深度测试会在相机前 `StartDepth` 内直接跳过像素（默认优化，`113-116, 1896-1913, 1952-1959`），但这是**纯性能优化**，不能拿它当「AP 起始距离的语义实现」。
3. **体积雾远距离**：`VolumetricFogDistance`（默认 6000cm）决定 GridZ 的 F 与 `VolumetricFog.MaxDistance`；采样超出范围时 Z 被 clamp 到最后一层（`FogRendering.cpp:120` 的 clamp sampler），不会出现 UVW>1 的未定义采样。解析雾在体雾范围内被排除（`HeightFogCommon.ush:402-408`）。
4. **体积雾起始距离与近淡入**：GridZ 的 Near 用 `max(NearClip, StartDistance)`（`VolumetricFog.cpp:1207-1213`）；采样端对 `SceneDepth < VolFogStartDistance` 用 `saturate((SceneDepth-Start)*1e8)` 硬门控（`HeightFogCommon.ush:453-455`），而近淡入由 FinalIntegration 的 `FadeIn` 在「从 0 开始的累计深度」上完成（`VolumetricFog.usf:1113-1125`）。两者是不同的机制，移植时不要用其中一个替代另一个（否则会出现近处一条硬边或远处雾突然消失）。
5. **深度界定优化**：天空 pass 用 `StartDepthZ` 深度测试 + depth bounds 排除远空；雾 pass 用 `bDepthBounds` 与 `FDepthBounds::CalculateNearFarDepthExcludingSky()` 等（`FogRendering.cpp:446-465`）。这些优化都建立在「Reverse-Z + 明确的 depth 约定」上，移植到不同深度范围（如 0..1 非 Reverse-Z）时必须整体重算，不能只改一个比较方向。

### 5.4 历史帧失效 / 重投影

1. **何时判定历史无效**（CPU）：`bTemporalHistoryIsValid = bUseTemporalReprojection && !View.bCameraCut && !View.bPrevTransformsReset && ViewFamily.bRealtimeUpdate && View.ViewState->LightScatteringHistory`（`VolumetricFog.cpp:1507-1517`）。任一条不满足 → `HistoryWeight = 0`（`214-239`）。
2. **GPU 端二次校验**：UV 越界（<0 或 ≥ `PrevUVMaxForTemporalBlend`）或 `!bHasValidHistory` → `HistoryAlpha=0`（`VolumetricFog.usf:810-818`）；`FixupHistoryUV` 通过上一帧 conservative depth 的 2x2 gather 找有效历史，找不到返回 false（`699-763`）。另有一层「首帧/相机瞬移/切场景」的保守机制：视口外或历史为 0 时，`NumSuperSamples = 4`（默认）而不是 1，用 **4 个历史帧的 Halton 偏移** 一次性计算，明显降低 panning/cut 时的噪声（`820-830`，CVar 说明 `VolumetricFog.cpp:104-111`）。
3. **历史预曝光归一化**：历史 RGB 乘 `LightScatteringHistoryPreExposureAndInv.y * View.PreExposure` 后再 lerp（`VolumetricFog.usf:1059-1061`）；CPU 侧保存 `View.ViewState->LightScatteringHistoryPreExposure = View.CachedViewUniformShaderParameters->PreExposure`（`VolumetricFog.cpp:1890`）。**忘记这一步会在曝光变化时出现亮度跳变**。
4. **关闭时间重投影时必须清 history 与历史 UV 上限**（`VolumetricFog.cpp:1898-1907`），否则下次打开时读到过期数据。`PrevLightScatteringConservativeDepthTexture` 也在关闭时置 NULL（`1913-1915`）。
5. **保守深度纹理**的可选性：`PrevConservativeDepthTexture` 无效时传 `BlackDummy` 并把 size 设为 (1,1)（`VolumetricFog.cpp:1673-1683`），使 `FixupHistoryUV` 的 gather 永远失效——此时历史仍可用 UV 校验，但会被 supersample。移植时必须让「没有 conservative depth」有定义好的退化行为。
6. **AP 体积的重投影**：AP 体积本身**不做时间重投影**（每帧重算，`SkyAtmosphereRendering.cpp:1685-1730`），因此不需要历史失效逻辑；但它是每视图持久资源，切视图/切场景时要保证纹理被覆盖或失效（`InitialiseOrNextFrame` 在 1245）。

### 5.5 开关隔离与降级

1. **Sky 的 show flag**：`FogShowFlagFactor = showflag.Fog ? 1 : 0`（`SkyAtmosphereRendering.cpp:1302`）；shader 在 AP 体积生成、SkyView 生成（仅当 `FogShowFlagFactor<=0` 写零）都读取（`SkyAtmosphere.usf:1468-1476`）。`ShowFlags.Fog` 关闭时 AP 也是黑 + 全透。
2. **VolumetricFog 的开关叠层**：`ShouldRenderVolumetricFog` 需同时满足 `r.VolumetricFog`、`ViewFamily.EngineShowFlags.VolumetricFog`、至少一个 ExponentialFog、`bEnableVolumetricFog`、`VolumetricFogDistance>0`（`VolumetricFog.cpp:1196-1205`）；否则 `FogStruct.ApplyVolumetricFog=0`、`IntegratedLightScattering` 指到系统 `VolumetricBlackAlphaOne`（`FogRendering.cpp:114-119`）；view UB 的 Froxel 参数被清零（`VolumetricFog.cpp:1331-1338`）。
3. **不支持的特性要显式禁用**：移动平台禁时间重投影、DFAO、LightFunctionAtlas、MegaLights（`VolumetricFog.cpp:1075-1081`）；RayTracing/MegaLights 在 shader permutation 层裁剪（`1088-1103`，注意该处含为特定平台保留的权限判断）。
4. **半透明/透明物体**：AP 只在启用 `ApplyCameraAerialPerspectiveVolume` 时被 BasePass 采样（`SkyAtmosphereRendering.cpp:391-416`，移动端仅 `r.Mobile.PixelFogQuality=1` 才启用）；体积雾的 `bOnlyOnRenderedOpaque` 与 `bPropagateAlpha` 处理 alpha 通道/透明物（`HeightFogPixelShader.usf:120-135`）。
5. **`r.SkyAtmosphere.FastSkyLUT` 与 `FastApplyOnOpaque` 的耦合**：见 2.2 的注释。切其中一个时，必须理解另一个 permutation 仍在生效。

### 5.6 体积雾数值与语义坑

1. **Froxel 中心 vs 边界**：`ComputeCellTranslatedWorldPosition` 用 `(GridCoordinate + CellOffset) / ViewGridSize` 取像素中心（`VolumetricFog.usf:66-76`）；`CellOffset` 默认 `.5`，由 jitter 偏移（`825-830`）。`FinalIntegration` 的步长是「相邻两层中心间的距离」（`1105-1107`），不是边界差；第 0 层步长为 0（`1098`）。移植时若把「第 0 层」当成有厚度，会在最前部多加一段散射。
2. **MaterialSetup 的高度雾密度**：`GlobalDensity *= 0.5`（`VolumetricFog.usf:141-144`），注释明说是为了匹配解析高度雾的 behavior。这是 UE 的既有语义，移植时不要按物理直觉删掉。
3. **方向光阴影与云阴影**：`ShadowFactor` 是多个来源的连续乘法（`VolumetricFog.usf:852-876`），且 `UseDirectionalLightShadowing` 为 0 时全部跳过（`854`）。移植时阴影索引/坐标系必须与主渲染一致。
4. **局部光衰减**：`DistanceBiasSqr` 必须基于 froxel 实际世界尺寸（`CellRadius`，`951-956`），固定常量会在近处产生闪烁尖峰。
5. **历史的 extinction**：`lerp` 是对整个 float4 做，只有 RGB 做了预曝光归一化（`VolumetricFog.usf:1059-1061`），所以 extinction 也被时间混合。若移植时希望 extinction 只由当前帧决定，需要显式拆开处理（UE 没有拆，行为就是 lerp float4）。
6. **g 与相函数的方向约定**：体积雾用 `dot(DirectionalLightDirection, -CameraVector)`（`888`），相机方向是从相机指向 froxel 的方向，所以 `-CameraVector` 是「froxel → 相机」。HG 分母 `+2g·cos`；如果移植时把 `-CameraVector` 换成 `CameraVector`，整个前向/后向散射就会反过来。
7. **Energy conservation 与单调性**：`Transmittance` 始终 `<= 1`、非负；`AccumulatedLighting` 单调增加且被前序 transmittance 加权；`S` 必须非负（`Scattering*Extinction` 来自 albedo×extinction，`MaterialSetup` 里 `Extinction = max(density*scale, 0)`，`144`）。移植时要保证 `S >= 0`，否则「能量守恒」的解析积分会失去非负性。

---

## 6. 对 MahoEngine2 `Plugins/WorldFX/Atmosphere/` 的落地裁剪与升级建议

> 以下只做设计建议，不修改任何业务代码。现状判断基于读取下列文件：`Plugins/WorldFX/Atmosphere/Public/Atmosphere/IAtmosphere.h`、`Public/Atmosphere/Shaders/KAtmosphereGlsl.glsl`、`Public/Atmosphere/Shaders/KAtmosphereLutGlsl.glsl`、`Private/Shaders/KApplyFogFragmentBody.glsl`、`KFroxelScatterBody.glsl`、`KFroxelIntegrateBody.glsl`、`KFroxelTemporalBody.glsl`、`KMultiScatteringBody.glsl`、`KSkyViewBody.glsl`、`AtmosphereMath.h`。

### 6.1 现状（对照 UE 的事实）

| 能力 | Maho 现状 | UE 5.6 对照 | 差距判断 |
|---|---|---|---|
| Transmittance LUT 256×64、Bruneton/Hillaire 参数化 | 已实现（`IAtmosphere.h:14`；`KAtmosphereLutGlsl.glsl` 有 `AtmosphereTransmittanceUv`） | `SkyAtmosphereCommon.ush:156-192` | 基本对齐，需逐项核对 sqrt/clamp/SubUV 保护 |
| MultiScattering LUT 32×32 | 已实现 64 方向 Fibonacci + 5 项几何级数（`KMultiScatteringBody.glsl:134-151`），含 isotropic phase 与 ground bounce | `SkyAtmosphere.usf:1181-1260`、`766-786` | 方向数高于 UE 默认（2 向），公式与 UE 默认的「5 项（到 r⁴）多项式」同源；**当前没有 `1/(1-r)` 的解析形式**，与 UE 默认一致。要补的是「r 的上界保护」，不需要改成常用解析式 |
| SkyView LUT 192×108 | 已实现（`IAtmosphere.h:674-677`） | UE 192×104 | 高度 108 vs 104，属可接受差异；需核对 `IntersectGround` 的上下半球 UV 分配与 sub-texel 约束 |
| Camera AP 3D LUT | **没有**。`AtmosphereCompositeFog` 现在只有解析高度雾 + Froxel，`KApplyFogFragmentBody` 对天空像素直接跳过前景雾（`KApplyFogFragmentBody.glsl:13-19`） | `SkyAtmosphereCommon.ush:42-154`、`SkyAtmosphere.usf:1465-1640`、每视图 3D 体积 | **这是当前最大的能力缺口**：不透明/半透明/天空之间的「大气空气透视」只能靠解析高度雾近似，离相机远距离的 Rayleigh/Mie 散射颜色和透射衰减缺失 |
| SkyView vs Raymarch 回退 | 未见与 UE 等价的「高空/大气层外强制 ray-march」门槛；Maho 的 sky pass 只从 LUT 采样 | `SkyAtmosphereRendering.cpp:1813,1837-1838`；`SkyAtmosphere.usf:954-957,1023-1035` | 需要在 sky pass 前显式判断相机高度，超出顶半径（含安全边距）时改走 raymarch 路径 |
| AP 体积的近距淡出、平方切片、sub-texel | 不存在 | 见 2.4 | 随 AP 体积一起引入；不要用 depth 的线性 slice 近似 `w=sqrt(depth/totalKm)` |
| Froxel 网格 | 80×45×64，`Near*(Far/Near)^(s/Slices)` 几何分布（`AtmosphereMath.h:191-218`、`IAtmosphere.h:1041-1061`） | `CalculateGridZParams` 的 log2+NearOffset 分布（`RenderUtils.h:650-669`），默认 16px XY、64 Z、32 scale | 网格尺寸对齐；**Z 分布不同**：UE 的 9.5cm near offset 能减少近平面处的无意义精度消耗，且是 UE 所有 froxel 系统（光照网格等）的统一约定。建议在保持对外配置不变的前提下，增加「UE 兼容模式」并提供 CPU/GPU 同构单测 |
| 介质注入 | VBuffer 逻辑等价（scatter、extinction、emissive），并有本地雾体（LFV）移植 | `VolumetricFog.usf:123-251` | 对齐；注意 UE 的 `GlobalDensity *= 0.5` 语义（`141-144`）是否已等价实现 |
| 光照散射 | 方向光 + CSM 阴影 + HG，sky 用高度雾颜色近似（`KFroxelScatterBody.glsl:60-82`），本地光 SSBO 64 个 | 方向光 + CSM/VSM/阴影 + 相函数旋转 SH 天光 + Lumen GI/静态光照 + 局部光 light grid + 阴影局部光通道（`VolumetricFog.usf:849-1043`） | 结构合理；可补「天光按 HG 旋转的一阶 SH」与阴影局部光通道，但不必引入 Lumen/MegaLights |
| 时间重投影 | 自研：`PrevViewProj` 重投影 + 3×3 min/max 邻域 clamp + `TemporalBlendWeight`（`IAtmosphere.h:32-47`、`KFroxelTemporalBody.glsl`） | UE：保守深度 + `FixupHistoryUV` + `PrevUVMaxForTemporalBlend` + 历史失效超采样 + 预曝光归一化 | 自研 clamp 方案对鬼影有效（有反例场景），但缺少「froxel 在几何背后的剔除」；建议补 conservative depth 路径（见 6.4） |
| 空间滤波 | 有 3×3×1 空间滤波（`KFroxelSpatialBody.glsl`，`IAtmosphere.h:43-46`） | **UE 5.6 的 VolumetricFog 没有空间滤波 pass**（在 `VolumetricFog.cpp` 与 `VolumetricFog.usf` 中检索不到 spatial/blur） | Maho 这是额外增强，可保留；不要把它误认为「UE 的做法」写进契约。UE 依赖的是 temporal + 3D 纹理三线性上采样 |
| 历史/首帧失效 | 有 `bEnableTemporalReprojection`、`WasFroxelHistoryReset`、`TemporalBlendWeight` | `VolumetricFog.cpp:1507-1517`、`VolumetricFog.usf:810-830` | 建议核对「camera cut / prev transforms reset / 非实时更新 / 历史资源为空」四条与 UE 等价的失效条件 |

### 6.2 P0：补齐 Camera Aerial Perspective 3D LUT（最高优先）

**理由**：这是 UE 5.6 天空体系与 Maho 现状最大的结构性差距。没有 AP 体积，`Atmosphere.SkyPass` 只能给「天空」上色，透明/半透明物、粒子、云、毛发以及远距离不透明物都拿不到 Rayleigh/Mie/Ozone 的空气透视；解析高度雾只在「高度雾」这一层，与「大气介质」不是同一物理量。

**建议改动（纯机制层，均可直接对应 UE 代码）**：

1. 新增每视图 3D LUT：默认 `32 × 32 × 16`，格式 `RGBA16F`；XY 可配置但限制 `[4, 64+]`，Z 深度分辨率 `[4, 64]`，总深度默认 96km；参数名沿用 UE：`DepthResolution`、`DepthSliceLengthKm`、`StartDepth`、`SizeAndInvSize`。分配/尺寸校验参考 `SkyAtmosphereRendering.cpp:120-139, 268-283, 1223-1235`。
2. 生成 pass：对每个 voxel（z 为 slice）先算 `slice = ((z+0.5)/res); slice *= slice; slice *= res; tMax = slice * sliceLengthKm`，再以 `startDepth` 的偏移起点做单次散射积分（`SkyAtmosphere.usf:1504-1513, 1605-1621`），输出 `(L, dot(T,1/3))`。注意 `Ground=false`、`MieRayPhase=true`（`1610-1612`）。
3. 采样函数：**逐字移植** `GetAerialPerspectiveLuminanceTransmittance` 的距离映射、近距权重与 transmittance 淡出、`FromUnitToSubUvs`（`SkyAtmosphereCommon.ush:42-121`）；保留 `NearFadeOutRangeInvDepthKm = 1/0.00001` 的 1cm 淡出，以及 `tDepth = max(0, dist - start)`。
4. 应用：
   - **不透明**：把现有的 `Atmosphere.ApplyFog` 拆出/新增一个「AP 叠加」路径，或在同一个全屏 pass 里按深度决定采样 AP 还是直接输出。UE 的语义是 `SceneColor * AP.a + AP.rgb`（`SkyAtmosphereRendering.cpp:1933-1950` 的 blend 等价于该式），不透明与远空分别走 AP / SkyView。
   - **半透明/粒子/云**：提供公开的 GLSL 片段函数（等价于 `GetAerialPerspectiveLuminanceTransmittanceWithFogOver`，`SkyAtmosphereCommon.ush:123-154`），让材质/透明 pass 能「先叠 AP 再叠高度雾/Froxel」；顺序必须是 `Fog.rgb = AP.rgb + OtherFog.rgb * AP.a` 或 UE 的 `FogToApplyOver.rgb + AP.rgb * FogToApplyOver.a`（注意 UE 的语义是 AP 更薄、放到其他雾之上，`147-153`）。
   - **与雾的互斥**：AP 与高度雾是两种介质，UE 用「AP 先、雾后」的叠加以避免重复；Maho 现状是「体雾→解析高度雾二选一」，加入 AP 后要建立明确的介质叠加顺序（建议 `Froxel/HeightFog → AP` 或按 UE 的 AP→fog 顺序，选定一个并用单测锁死），不要出现第三套叠加。
5. **正交与 Reflection Capture**：UE 的 AP 采样对 `IsOrthoProjection()` 有单独的相机位置修正（`SkyAtmosphereCommon.ush:59-63`）。Maho 如果短期不支持正交，至少要在接口层明确拒绝或回退，并在文档注明。

**验收**：单测覆盖 `depth=0`（tDepth==0 → AP 全透、权重 0）、`depth=start`、`depth=total-slice`、`depth>total`（clamp）、`WorldPos` 与相机重合、负距离；GPU 侧比对 CPU 参考的 `w=sqrt(depth/total)` 与返回 transmittance。

### 6.3 P1：Froxel Z 分布对齐与近淡入

- `AtmosphereMath.h:191-218` 的几何分布与 UE 的 log2 分布不同。建议保留现有对外配置，新增 `r.Atmosphere.FroxelUseGridZParams` 之类的编译期/启动期开关，并实现 `CalculateGridZParams`（`RenderUtils.h:650-669`）及 `ComputeDepthFromZSlice` / `ComputeZSliceFromDepth`（`VolumetricFogShared.h:56-59`、`VolumetricFog.usf:57-61`）。需要双精度算 B/O（UE 就是 double），CPU 与 GPU 用同一式子并在单测里给出 1e-5 量级的相对误差门槛。
- 补「近淡入」：UE 用累计真实深度 × `VolumetricFogNearFadeInDistanceInv` 对每片散射与 transmittance 做 `lerp(1, T, Fade)`（`VolumetricFog.usf:1113-1125`）。Maho 目前用硬启动门控（`KFroxelScatterBody.glsl:54-57`），建议把硬门控换成/叠加连续 fade，避免靠近相机时出现一条可见平面。`VolumetricFogStartDistance` 的语义要与 UE 一致：grid 的 Near 用 `max(NearClip, StartDistance)`，采样端再用「100000000 的快速阶跃」门控前段（`HeightFogCommon.ush:453-455`）——或者更稳妥地，只保留连续的 FadeIn，去掉 1e8 的硬阶跃，但需要在测试里记录这一点与 UE 的差异。
- UE 在积分里用「相邻切片中心距」作为 StepLength（`VolumetricFog.usf:1105-1107`），Maho 用边界差（`KFroxelIntegrateBody.glsl:29-31`）。两者对均匀介质等价，对指数切片略有差异；建议在 CPU 参考单测中明确所选语义，不要混用。

### 6.4 P1：时间重投影补 Conservative Depth 路径

当前 `KFroxelTemporalBody.glsl` 采用 3×3 min/max 邻域 clamp（`IAtmosphere.h:32-38`），对鬼影有抑制，但缺少 UE 的「froxel 落在几何背后」剔除与「prev conservative depth 修复」：

1. 生成当前帧与上一帧的 conservative depth（每列取最近表面，可用 `min`/`max` 依深度约定；UE 用 R16F，`VolumetricFog.cpp:1526-1531`）。
2. 光照散射前：对每个 froxel 用其 far 面 NDC 与当前 conservative depth 比较，若 froxel 比表面更远（Reverse-Z 下 `sceneDepth > cellNDC.z`）则直接写 0（`VolumetricFog.usf:781-798`）。
3. 重投影 UV 校验：`HistoryUV` 越界或超过 `PrevUVMaxForTemporalBlend` 时把 blend weight 强制 0（`VolumetricFog.usf:810-818`）。
4. 历史修复：2×2 gather 上一帧 conservative depth，按 `wz/xy/wx/wy/x/y/w/z` 优先级换成有效样本（`VolumetricFog.usf:699-763`）；无法修复时仍可用「history miss supersample」降噪（`820-830` + `VolumetricFog.cpp:104-111, 1493-1500`）。
5. 现有的 3×3 min/max clamp 可以保留作为额外抑制，但**不要**让它与 UE 的 depth 校验互相抵消：建议顺序是「depth 校验 → 邻域 clamp → blend」。

### 6.5 P2：其余对齐项

1. **天光按 HG 旋转的一阶 SH**：UE 用 `RotatedHGZonalHarmonic.V = float4(1, CameraVector.y, CameraVector.z, CameraVector.x) * float4(1, PhaseG, PhaseG, PhaseG)` 与 `DotSH`（`VolumetricFog.usf:891-892, 905-935`），Maho 目前天光只是恒定高度雾颜色（`KFroxelScatterBody.glsl:72-82`）。若要做成「可看到光的方向性」，补这个 SH（注意 UE 注释承认这里与 sky/environment 的 g 符号可能不一致，`892`）；不做也不必强求，属于效果增强。
2. **3D Halton 抖动**：UE 的 `VolumetricFogTemporalRandom` 是 `Halton(frame&1023, 2/3/5)` 三维偏移（`VolumetricFog.cpp:196-207`），Maho 只用 Halton(2) 做 Z 抖动（`IAtmosphere.h:48-49, 1845-1855`、`KFroxelScatterBody.glsl:44-48`）。若当前 Z 抖动的 stratified sample 已经够用，可以先不动；但若要减少 XY 方向的 froxel banding，可以加 XY 两维的 Halton(3)/(5)。
3. **逐像素 upsample 抖动**：UE 的 `r.VolumetricFog.UpsampleJitterMultiplier` 默认 0（`FogRendering.cpp:34-38`），即默认关闭；不要为了「看起来更细」而默认打开，UE 的 pixelization 是 3D 采样 + 三线性过滤的固有权衡。
4. **`GlobalDensity *= 0.5`、`GlobalEmissive` 与 `GlobalExtinctionScale`**：确认 Maho 的高度雾/Froxel 密度语义与 UE 组件参数（`ExponentialHeightFogComponent.cpp:115-119`）一致，避免出现「Froxel 与解析雾差 2 倍」这类历史缺陷（Maho 自己的 `KFroxelScatterBody.glsl:72-80` 已经记录过一次这类问题）。
5. **SkyLight/环境光**：UE 的 skylight 贡献含 `GetSkySHDiffuseSimple(CameraVector * -PhaseG)` 与 `ComputeSkyVisibility`（`VolumetricFog.usf:929-934`）；Maho 若目前没有 sky occlusion，至少应保留「体雾内无 sky occlusion」这一已知限制并在文档中写明，不要用高度雾颜色假装 sky lighting。

### 6.6 明确不建议照搬的 UE 重量级耦合

- `UObject` 组件/面板/序列化（`USkyAtmosphereComponent`、`UExponentialHeightFogComponent`）：只保留参数语义与默认值，不搬到 Maho。
- RDG 与 `FRDGTexture` 生命周期、PSO 预缓存（`VolumetricFog.cpp:1920-1975`）：Maho 用自己的 shader 装配与纹理状态管理；UE 的 MultiFrame 纹理与 `QueueTextureExtraction` 只是实现「上一帧结果」的手段。
- Lumen GI / MegaLights / RayTraced Shadows Volume / VSM / Distance Field Sky Occlusion：UE 为生态完整的渲染器准备的 permutation 组合，Maho 不需要。保留「CSM 方向光阴影 + 本地光」即可。
- Cloud shadow / LightFunction Atlas / 移动端分化：属于 UE 的平台与生态分支，Maho 可暂不实现。
- 空间滤波不要当成「UE 的做法」写进契约：UE 5.6 没有这个 pass（见 6.1），保留 Maho 自己的实现需要在文档里注明它是增强而非对齐项。

### 6.7 建议的落地顺序与验收清单

1. **先契约后实现**：先以单测得出的「与 UE 同式」的 CPU 参考锁死：`TransmittanceUV`、`SkyViewUV`、`AP` 的距离映射与权重、`GridZParams`、`ComputeZSliceFromDepth/DepthFromZSlice`、`HG` 的符号约定。Maho 的 `AtmosphereMath.h` 已经有 `FroxelSliceDistance`、`SkyViewUv` 等 CPU 镜像，建议把新增的 AP 映射也放进同一处，并与 GLSL 共用同一组常量（`KAtmosphere...`）。
2. **P0 AP 体积**：先做「每视图 32×32×16 RGBA16F + 生成 CS + 采样函数」，接到「不透明」和「半透明」两条消费路径；用 CPU 参考验证 `depth > total`、`depth < start`、`alpha` 唯一性。
3. **P1 Froxel Z / 近淡入**：在保留现有配置的前提下提供 UE 兼容模式，用 CPU/GPU 对照单测覆盖 `SliceToDepth` 的单调性、切片边界处 ZSlice 的整数截断（UE 用 `TruncToInt` / `uint`）。
4. **P1 历史**：加入 conservative depth 与 prev conservative depth 的剔除路径，并把「camera cut / prev transforms reset / 非实时 / 历史为空」四条失效条件写进单测。
5. **每步都跑 CTest 与三套运行时构建**，新增机制必须有单测（R15）；Shader 只放 `Shaders/<VarName>.glsl`（R22）；不引入跨插件 `.lib`（R3）；`Engine/Core`、`Engine/Runtime` 零改动（R1）；报告与代码注释里不出现本机绝对路径（R11）、报告为 UTF-8 no BOM（R10）。

---

## 附：直接抄录的关键代码段（供执行器对照，不引入任何本机路径）

**A. AP 采样（`Engine/Shaders/Private/SkyAtmosphereCommon.ush:65-108`，节选）**

```hlsl
float2 ScreenUv = (NDC.xy / NDC.ww) * float2(0.5f, -0.5f) + 0.5f;
float tDepth = max(0.0f, length(WorldPositionRelativeToCamera) - AerialPerspectiveVolumeStartDepth);
float LinearSlice = tDepth * AerialPerspectiveVolumeDepthSliceLengthKmInv;
float LinearW = LinearSlice * AerialPerspectiveVolumeDepthResolutionInv;
float NonLinW = sqrt(LinearW);
float NonLinSlice = NonLinW * AerialPerspectiveVolumeDepthResolution;
float Weight = 1.0f;
if (NonLinSlice < 0.7071067811865475f) Weight = saturate(NonLinSlice * NonLinSlice * 2.0f);
Weight *= saturate(tDepth * NearFadeOutRangeInvDepthKm);
float4 AP = Texture3DSampleLevel(AerialPerspectiveVolumeTexture, AerialPerspectiveVolumeTextureSampler, float3(ScreenUv, NonLinW), 0.0f);
AP.rgb *= Weight;
AP.a = 1.0 - (Weight * (1.0f - AP.a));
AP.rgb *= OneOverExposure;
```

**B. 能量守恒段积分（`Engine/Shaders/Private/SkyAtmosphere.usf:753-760`、`Engine/Shaders/Private/VolumetricFog.usf:1119-1125`）**

```hlsl
float3 Sint = (S - S * SampleTransmittance) / max(Medium.Extinction, 1.e-9);
Throughput *= SampleTransmittance;

// Volume fog final integration (Fades in near the camera, see VolumetricFog.usf:1113-1125)
float Fade = saturate(AccumulatedDepth * VolumetricFogNearFadeInDistanceInv);
float3 InSlice = Fade * (ScatteringAndExtinction.rgb - ScatteringAndExtinction.rgb * Transmittance)
                 / max(ScatteringAndExtinction.w, 0.00001f);
AccumulatedLighting += InSlice * AccumulatedTransmittance;
AccumulatedTransmittance *= lerp(1.0f, Transmittance, Fade);
```

**C. Froxel Z 映射（`Engine/Shaders/Private/VolumetricFog.usf:57-61`、`Engine/Shaders/Private/Common.ush:2440-2447`）**

```hlsl
float ComputeDepthFromZSlice(float ZSlice)
{
    return (exp2(ZSlice / VolumetricFog.GridZParams.z) - VolumetricFog.GridZParams.y) / VolumetricFog.GridZParams.x;
}
float ComputeZSliceFromDepth(float SceneDepth)
{
    return log2(SceneDepth * GridZParams.x + GridZParams.y) * GridZParams.z;
}
```

**D. 多条散射序列（`Engine/Shaders/Private/SkyAtmosphere.usf:1252-1260`）**

```hlsl
float3 MultiScatAs1SQR = MultiScatAs1 * MultiScatAs1;
float3 L = InScatteredLuminance * (1.0f + MultiScatAs1 + MultiScatAs1SQR
                                  + MultiScatAs1 * MultiScatAs1SQR
                                  + MultiScatAs1SQR * MultiScatAs1SQR);
// 解析形式在 #else 分支，默认被 MULTI_SCATTERING_POWER_SERIE 0 关掉：
// const float3 R = MultiScatAs1;
// float3 L = InScatteredLuminance / (1.0f - R);
```

> 最后再次强调：本报告中的所有 UE 事实均取自上述带行号的真实文件；标注「源码中不存在」的条目是逐文件检索确认的（例如 `VolumetricFogShared.ush`、`SliceToDepth`/`DepthToSlice` 函数、VolumetricFog 空间滤波 pass、AP_KM_PER_SLICE 的使用处）。后续施工若引用本报告，请优先引用具体行号并回读原始文件，不要把结论当作脱离源码的「常识」。
