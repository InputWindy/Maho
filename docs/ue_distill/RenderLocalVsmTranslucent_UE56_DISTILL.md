# UE 5.6 局部光 VSM（Point / Spot）与前向半透明 / Single Layer Water 工业蒸馏

> 主题：局部光虚拟阴影（6 面 Point、单透视 Spot）的投影、Mip / 页映射、双切片缓存与采样；以及排序前向半透明与 Single Layer Water 的折射、Beer-Lambert 吸收、大气 / 体积雾耦合。
>
> 证据约定：本报告所有源码结论均来自只读 UE 5.6 语料库，路径一律写成 `Engine/Source/...` 或 `Engine/Shaders/...`，行号以本次实际读取为准。为控制行宽，后文对首次已给出完整路径的同一文件使用 `文件名:行号` 简写，完整路径见文末参考文件清单；凡未在简写前出现过的文件，均在首次出现处给出以 `Engine/` 开头的完整路径。语料库部分文件带本地分支改动（源码中带工程改造宏的块），涉及半透明默认深度状态与 GLSL ES 兼容分支时本文会单独标出；移植前请对照目标引擎约定复核。未修改 UE 语料库任何文件。
>
> 关联失真报告：方向光 VSM 已在 `docs/ue_distill/RenderVsm{Clipmap,Pages,Raster,Cache,Projection}.md`、`RenderVsmSmrt_UE56_DISTILL.md`、`RenderVsmStaticCache_UE56_DISTILL.md` 与 `docs/RENDER_VIRTUAL_SHADOW_MAP.md` 中蒸馏；天空 / 高度雾 / 体积雾的完整积分另有 `docs/ue_distill/RenderSkyAtmosphereVolumetricFog_UE56_DISTILL.md`。本报告只补充局部光差异与前向半透明 / 水体侧，不重复其完整推导。

---

## ① 工业实践总览与模块入口索引

### 1.1 局部光 VSM 主链路入口

| 环节 | 源码入口 | 关键行 | 作用 |
| --- | --- | --- | --- |
| 局部光阴影初始化器（Point） | `Engine/Source/Runtime/Engine/Private/Components/PointLightComponent.cpp` | 72-92 | 写 `PreShadowTranslation = -LightPos`、旋转-only `WorldToLight`、`MinLightW = 0.1`、`MaxDistanceToCastInLightW = Radius`、`bOnePassPointLightShadow = true` |
| 局部光阴影初始化器（Spot） | `Engine/Source/Runtime/Engine/Private/Components/SpotLightComponent.cpp` | 119-137 | `Scales = (InvTanOuterCone, InvTanOuterCone)`、`MinLightW = 0.1`、`MaxDistanceToCastInLightW = Radius`；外锥包围球在 142-145 |
| 通用局部光代理 | `Engine/Source/Runtime/Engine/Private/LocalLightSceneProxy.cpp` | 140-147、151-156 | `PreShadowTranslation`、`WorldToLight`、`MinLightW=0.1`；半径极小值保护 `1 / max(0.00001, Radius)` |
| 局部光 VSM 分配与投影数据 | `Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp` | 292-308、332-347、349-509 | `NumMaps = 6 or 1`；保守最小 Mip；6 面 / 单面连续 ID；逐面 `FVirtualShadowMapProjectionShaderData` 赋值 |
| 连续 ID 分配 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp` | 777-796 | `Allocate(bSinglePage, Count)` 返回连续起始 ID，局部光按 `NumMaps` 递增 |
| 局部光 VSM 渲染视图 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp` | 4015-4074 | local VSM 默认打开 distance cull 与 near clip；逐面 `TargetLayerIndex = VSM ID + Index` |
| 点光 6 面视矩阵 / 投影 | `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp` | 1101-1148 | 6 个方向、6 个 Up、`FReversedZPerspectiveMatrix(PI/4, 1, 1, 1, Radius)`、`ScaleMatrix(1,-1,1)` |
| 逐面渲染视图矩阵 | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp` | 2979-3005 | `GetShadowDepthRenderingViewMatrices(Face, bUseForVSMCubeFaceWorkaround)`；VSM 分支额外乘 `FScaleMatrix(1,1,-1)` |
| Spot / 通用透视阴影投影 | `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp` | 1027-1029、1081-1093 | `MinSubjectZ / MaxSubjectZ` 由受影包围盒与 `MinLightW` / `MaxDistanceToCastInLightW` 夹取；`ViewToClipOuter = OuterScale * FShadowProjectionMatrix(...)` |
| 反 Z 阴影投影矩阵 | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.h` | 1695-1724 | `FShadowProjectionMatrix` 与改 near/far 的构造函数 |
| 标准反 Z 透视矩阵 | `Engine/Source/Runtime/Core/Public/Math/PerspectiveMatrix.h` | 123-142 | `TReversedZPerspectiveMatrix` 的 m22 / m32 形式 |
| VSM 常量与页大小 | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h` | 10-25、27-29、44-55 | 页 128×128、页表 128×128（+64 行 mip 尾）、虚拟分辨率 16384、8 个 Mip、8192 个单页 VSM 上限 |
| C++ 侧 VSM 常量 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h` | 63-85 | `PageSize=128`、`Level0DimPagesXY=128`、`MaxMipLevels=8`、`VirtualMaxResolutionXY=16384`、`NumHZBLevels=7` |
| 投影数据 C++ 结构 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h` | 94-135 | `FVirtualShadowMapProjectionShaderData`；`static_assert(sizeof == 16*18)` |
| 投影数据 Shader 解码 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionStructs.ush` | 10-44、46-111 | 与 C++ 对应的字段顺序、打包解码、`Stride = 16 * 18` |
| 局部光采样入口 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush` | 452-525 | `SampleVirtualShadowMapLocal`：选面、透视除法、Mip、最优化斜率偏置、深度比较、遮挡距离 |
| 通用页访问 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush` | 12-51、84-97、124-144、221-265、304-328 | 页标志、Mip 尾偏移、页表项编码、虚拟到物理转换与 LOD 回退 |
| 页标记 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf` | 55-68、70-142、673-744 | 像素足迹→Mip；中心页与膨胀页标记；局部光半径 / 锥角 / 背向剔除 |
| 物理页管理 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf` | 260-415、417-477、781-821、868-892、897-930 | 缓存命中 / 复用、LRU、页池溢出、静态与动态切片初始化、合并 |
| 失效 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheInvalidation.ush` | 41-155；`VirtualShadowMapCacheGPUInvalidation.usf` | 距离剔除、阴影视图可见性、静态 / 动态失效写入请求标志 |
| SMRT 局部光 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush` | 149-247、249-320、289-488 | 单面 / 跨面两状态射线、光锥采样、自适应射线、局部光斜率偏置 |
| SMRT 公共参数 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:414-466、515-525`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:185-198` | 414-466、515-525；185-198 | 射线数 / 每射线采样数 / 斜率偏置 / 最大射线角 / 接收者掩码开关 |

### 1.2 前向半透明与 Single Layer Water 入口

| 环节 | 源码入口 | 关键行 | 作用 |
| --- | --- | --- | --- |
| 帧内顺序 | `Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp` | 3129-3354 | 摄像机水下时先画水下半透明 → SingleLayerWater → 深度替换 → 天空 / 雾 / 云 → 标准半透明 |
| SLW 预通道位置 | `Engine/Source/Runtime/Renderer/Private/SingleLayerWaterRendering.cpp` | 260-275、991-1130 | 预通道可位于 BasePass 前或后；拷贝深度、画水面深度、生成折射掩码 |
| SLW 主入口 | 同上 | 1679-1734、1746-1851 | 拷贝无水体颜色 / 深度 → 给水下场景加雾 / 云 → 画水体 G-Buffer 或简单前向水 → 反射合成 |
| 无水体颜色 / 深度拷贝 | 同上 | 1231-1322 | 从 `SceneTextures.Color.Resolve / Depth.Resolve` 拷贝到 `SLW.SceneColorWithout / SLW.SceneDepthWithout`（可降采样） |
| SLW 合成 | 同上 | 1324-1677 | 合成 `SingleLayerWaterCompositePS`，对 SceneColor 做“反射 + 场景颜色 × 透射率”混合 |
| 标准半透明视图 / Pass | `Engine/Source/Runtime/Renderer/Private/TranslucentRendering.cpp` | 1299-1476、1478-1600、1845-2023 | 颜色 / 深度绑定、深度只读、独立半透明与否、按水下 / 水上视图分流 |
| 半透明混合与深度状态 | `Engine/Source/Runtime/Renderer/Private/BasePassRendering.cpp` | 352-371、413-620、2248-2261 | `CF_DepthNearOrEqual` 且不写深度；各 BlendMode 的 premultiplied alpha 映射 |
| 半透明排序键 | `Engine/Source/Runtime/Renderer/Private/BasePassRendering.cpp` | 626-671；`MeshDrawCommands.cpp` 199-259；`MeshPassProcessor.h` 1632-1637 | Priority 16 bit + Distance 32 bit + MeshId 16 bit；距离按 float 位翻转实现远到近 |
| 折射 UV | `Engine/Shaders/Private/DistortionCommon.ush` | 9-74、77-92 | IOR / 2D offset 模式、屏幕空间缩放、夹深软阈值 |
| 水体折射与光学 | `Engine/Shaders/Private/SingleLayerWaterShading.ush` | 32-257 | Snell 折射、深度检查、Beer-Lambert、内散射、Fresnel 能量耦合 |
| 水体公共函数 | `Engine/Shaders/Private/SingleLayerWaterCommon.ush` | 36-51、53-91 | `WaterRefract`、无水深度采样、折射掩码 R8 打包 |
| 水体合成 | `Engine/Shaders/Private/SingleLayerWaterComposite.usf` | 61-286、638-700 | 反射、岸线淡出、合成透射率、反 Z 深度降采样取最远 |
| 水体折射掩码 | `Engine/Shaders/Private/SingleLayerWaterRefractionCulling.usf` | 20-63 | 距离 / Fresnel / 深度三档剔除写入 R8 掩码 |
| 高度雾 | `Engine/Shaders/Private/HeightFogCommon.ush` | 64-85、190-199、213-386、420-492 | 雾参数、解析线积分、体积雾采样、雾的 over 组合 |
| 大气透视 | `Engine/Shaders/Private/SkyAtmosphereCommon.ush` | 42-121、123-154 | AP 体积采样与“雾叠加在 AP 上”的 over 组合 |
| 半透明上的雾 | `Engine/Shaders/Private/BasePassPixelShader.usf` | 1584-1651、2456-2468 | 高度雾 → 体积雾 → AP；premultiplied alpha 下的雾合成 |
| 水下雾 | `Engine/Source/Runtime/Renderer/Private/FogRendering.cpp` | 591-646 | 对“无水颜色”先做高度雾 / 体积雾，再让水体折射与透射它 |
| 深度换算 | `Engine/Shaders/Private/Common.ush` | 1406-1443 | `ConvertFromDeviceZ`（支持正交 / 透视） |

### 1.3 关键默认参数（局部光 VSM）

| CVar / 常量 | 默认值 | 出处 |
| --- | --- | --- |
| `r.Shadow.Virtual.PageDilationBorderSizeLocal` | 0.05 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:151-157` |
| `r.Shadow.Virtual.NormalBias` | 0.5（厘米） | 同上 406-412 |
| `r.Shadow.Virtual.ScreenRayLength` | 0.015 | 同上 399-404 |
| `r.Shadow.Virtual.SMRT.RayCountLocal` | 7 | 同上 421-426 |
| `r.Shadow.Virtual.SMRT.SamplesPerRayLocal` | 8 | 同上 428-433 |
| `r.Shadow.Virtual.SMRT.MaxRayAngleFromLight` | 0.03 rad | 同上 435-442 |
| `r.Shadow.Virtual.SMRT.ExtrapolateMaxSlopeLocal` | 0.05 | 同上 444-451 |
| `r.Shadow.Virtual.SMRT.TexelDitherScaleLocal` | 2.0 | 同上 453-459 |
| `r.Shadow.Virtual.SMRT.MaxSlopeBiasLocal` | 50.0 | 同上 461-466 |
| `r.Shadow.Virtual.MarkPixelPagesMipModeLocal` | 0（用全部 8 个 Mip） | 同上 166-174 |
| `r.Shadow.Virtual.ResolutionLodBiasLocal` | 0.0 | `Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp:77-82` |
| `r.Shadow.Virtual.ResolutionLodBiasLocalMoving` | 1.0（移动灯降分辨率） | 同上 84-90 |
| `r.Shadow.Virtual.DistantLightMode` | 1（开启远距灯模式） | 同上 38-44 |
| `r.Shadow.Virtual.UseReceiverMaskLocal` | 0 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:515-525` |
| `MinLightW`（局部光近裁剪下限） | 0.1 | `PointLightComponent.cpp:83` / `SpotLightComponent.cpp:134` |

---

## ② 核心架构 / 管线阶段与数据流图

### 2.1 局部光 VSM 数据流

```text
CPU 每帧
  ┌─ FPoint/SpotLightSceneProxy::GetWholeSceneProjectedShadowInitializer
  │    PreShadowTranslation = -LightPos
  │    WorldToLight           = Rotation(LightToWorld^-1)（无平移）
  │    SubjectBounds          = 球形包围（Point：原点 + Radius；Spot：锥包围球）
  │    MinLightW = 0.1 ; MaxDistanceToCastInLightW = Radius
  │    Spot: Scales = InvTanOuterCone ; Point: bOnePassPointLightShadow = true
  ↓
FShadowSceneRenderer::AddLocalLightShadow
  ├─ 每视图计算 conservative MinMipLevel（GetConservativeMipLevelLocal）
  ├─ 判断 DistantLight（可强制单页 / 时间片缓存）
  ├─ PerLightCacheEntry.UpdateLocal(...)   // 移动、接收者掩码切换、cached/uncached 切换失效
  ├─ NumMaps = 6 (Point) or 1 (Spot)
  ├─ VirtualShadowMapId = VirtualShadowMapArray.Allocate(bDistant, NumMaps)  // 连续 ID
  └─ for Face in [0, NumMaps)：
        ProjectionData = GetShadowDepthRenderingViewMatrices(Face, true)
        LightType / Radius / SourceRadius / TexelDitherScale /
        ResolutionLodBias / Flags / MinMipLevel / PackedCullingViewId
  ↓ 上传 ByteAddressBuffer ProjectionData（stride 288B）
GPU 页标记
  ├─ 逐像素：LightGridHeader 取局部灯；半径剔除；Spot：SpotAngles.x 锥测试
  ├─ 背向剔除 IsBackfaceToLocalLight
  ├─ Point：Face = VirtualShadowMapGetCubeFace(-ToLight)
  ├─ Mip = GetMipLevelLocal(Footprint, ...)         // 屏幕像素足迹 → log2
  └─ MarkPage：中心页 + 页边界膨胀双页标记
  ↓
页分配 / 缓存
  ├─ RequestFlags（本帧请求）与物理页元数据匹配
  ├─ 命中：复用（静态 / 动态分别失效）；未命中：从 AVAILABLE 池分配
  ├─ 溢出：不写映射（该页暂时无物理背书）
  └─ PropagateMappedMips：子页缺失时指向已映射的粗 Mip（LODOffset）
  ↓
光栅 → 清动态 / 静态切片 → 合并静态页到动态页 → 重建脏页 HZB
  ↓ 采样
ProjectLight（point / spot）
  ├─ 接收者：NormalBias 沿法线偏移；屏幕射线 RayStartOffset
  ├─ Point：Face = GetCubeFace(ShadowTranslatedWorldPosition)；
  │        Spot：不做面偏移
  ├─ Mip = max(receiver mask mip, MinMipLevel)
  ├─ SampleVirtualShadowMap → ShadowVirtualToPhysicalUV → 深度
  ├─ BiasedDepth = SampleDepth - OptimalSlopeBias - RayStartBias
  └─ BiasedDepth > ReceiverDepth 即遮挡；计算 OccluderDistance
      （RayCount > 0 时走 TraceLocalLight / SMRT 射线）
```

关键点：

- **Point Light 的 6 面就是 6 个连续 VSM ID**：`NumMaps = bOnePassPointLightShadow ? 6 : 1`（`ShadowSceneRenderer.cpp:431`），`FaceVirtualShadowMapId = VirtualShadowMapId + Index`（466-470）。`Allocate` 返回连续区间（`VirtualShadowMapArray.cpp:777-796`）。
- **每面虚拟分辨率 16384**：`VSM_VIRTUAL_MAX_RESOLUTION_XY = VSM_LEVEL0_DIM_PAGES_XY * VSM_PAGE_SIZE = 128 × 128 = 16384`（`VirtualShadowMapDefinitions.h:10-18`）；C++ 同值在 `VirtualShadowMapArray.h:66-76`。
- **页表不是简单每面 128×128**：Mip 0 页表为 128×128，8 级 Mip 的尾部固定在页表下方，整体是 128×192 的 2D 纹理区域；具体由 `CalcLevelOffsets` 生成偏移（`VirtualShadowMapDefinitions.h:27-29`、`VirtualShadowMapPageAccessCommon.ush:84-97`、`VirtualShadowMapPageAccessCommon.ush:124-144`）。
- **Spot 为单张透视 VSM**：`NumMaps = 1`，采样时仅当 `LightType != LIGHT_TYPE_SPOT` 才加面偏移（`VirtualShadowMapProjectionCommon.ush:466-470`）。
- **Point 面投影固定 90° FOV、Near = 1、Far = Radius**：`FReversedZPerspectiveMatrix(PI/4, 1, 1, 1, LightProxy.GetRadius())`（`ShadowSetup.cpp:1125`）；六面方向与 Up 见 `ShadowSetup.cpp:1103-1121`，世界到面矩阵再乘 `ScaleMatrix(1,-1,1)`（1133-1143）。
- **Spot 的 near/far 不是固定 0.1/Radius**：`MaxSubjectZ = viewZ(SubjectBounds.Origin) + SphereRadius`，再夹到 `MaxDistanceToCastInLightW`；`MinSubjectZ = max(MaxSubjectZ - 2*SphereRadius, MinLightW)`（`ShadowSetup.cpp:1027-1029`）；`ViewToClipOuter` 由它们构造（1081-1082）。因此 Spot 的实际近面由受影包围盒决定，0.1 只是下限。
- **VSM 用带 workaround 的面视图**：`GetShadowDepthRenderingViewMatrices(Index, true)` 会额外乘 `FScaleMatrix(FVector(1,1,-1))`（`ShadowRendering.cpp:2988-2996`）；头文件注释明确说明该翻转在创建 `OnePassShadowViewMatrices` 时引入、采样也会对应处理（`ShadowRendering.h:520-521`）。

### 2.2 投影矩阵公式

标准反 Z 透视（`PerspectiveMatrix.h:123-131`）：

```text
M = [ sx,  0,  0, 0 ]
    [ 0,  sy,  0, 0 ]
    [ 0,  0,  MinZ/(MinZ-MaxZ), 1 ]
    [ 0,  0, -MaxZ*MinZ/(MinZ-MaxZ), 0 ]
```

`FShadowProjectionMatrix` 用 `WAxis` 支持任意轴（`ShadowRendering.h:1695-1705`）：

```text
row0 = (1, 0, 0, WAxis.X)
row1 = (0, 1, 0, WAxis.Y)
row2 = (0, 0, -(WAxis.Z*MinZ + WAxis.W)/(MaxZ-MinZ), WAxis.Z)
row3 = (0, 0,  MaxZ*(WAxis.Z*MinZ + WAxis.W)/(MaxZ-MinZ), WAxis.W)
```

局部光通常 `WAxis = (0,0,1,0)`（`PointLightComponent.cpp:82`、`SpotLightComponent.cpp:133`），因此退化为标准反 Z 透视。

### 2.3 页标记与 Mip 选择

屏幕像素足迹（`VirtualShadowMapProjectionCommon.ush:33-55`，与 `VirtualShadowMapPageMarking.usf:55-63` 共用）：

```text
RadiusXY   = 1 / (ViewSizeAndInvSize.xy * View.ViewToClip._m00_m11)
RadiusScreen = min(RadiusXY.x, RadiusXY.y)
DepthScale = SceneDepth * View.ViewToClip[2][3] + View.ViewToClip[3][3]
RadiusWorld = DepthScale * RadiusScreen
ShadowUVz = mul(float4(ShadowTranslatedWorldPosition, 1), TranslatedWorldToShadowUVMatrix)
RadiusClipH = mul(float4(RadiusWorld, 0, ShadowUVz.w, 1), ShadowViewToClipMatrix)
RadiusClip = abs(RadiusClipH.x / RadiusClipH.w)
Footprint = RadiusClip * 2 * VSM_VIRTUAL_MAX_RESOLUTION_XY
```

Mip 选择（`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:137-155`，带偏差与奇偶 Mip 选项）：

```text
MipLevelFloat = log2(Footprint) + ShadowMapResolutionLodBias
                + GlobalResolutionLodBias + ExtraBias
MipLevel = clamp(floor(MipLevelFloat), 0, VSM_MAX_MIP_LEVELS - 1)   // 0..7
MipMode == 1 -> 清最低位（偶数 Mip）
MipMode == 2 -> 置最低位（奇数 Mip）
```

局部光采样还有一个接收者掩码专用入口（`VirtualShadowMapProjectionCommon.ush:57-72`）：当 `bUseReceiverMask` 时用 `GetMipLevelLocal`；否则直接返回 0。它注释说明：接收者掩码命中要求使用与“被标记页”相同或更粗的 Mip，不能贪心选最细 Mip（476-479）。

标记流程（`VirtualShadowMapPageMarking.usf:673-744`）：

1. `bUsePageDilation = PageDilationBorderSizeLocal > 0`；偏移 = `PageDilationBorderSizeLocal * PageDilationDither`（677-678）。
2. 从光栅化光表中取局部光（681-686）；单页 VSM（远距灯）直接 `break`（688-692）。
3. `LengthSquared > (1/InvRadius)^2` 剔除（696-701）。
4. `dot(ToLight, LightDirection) < SpotAngles.x` 剔除（706-710）。
5. RectLight 背面剔除（715-723）；背向像素剔除（727-733）。
6. Point 选面：`VirtualShadowMapId += VirtualShadowMapGetCubeFace(-ToLight)`（734-739）。
7. `MipLevel = GetMipLevelLocal(VSMId, Primary.TranslatedWorldPosition, Primary.SceneDepth, LocalExtraBias)`，再 `MarkPage`（741-742）。

`MarkPage` 的裁剪判断（`VirtualShadowMapPageMarking.usf:99-107`）：

```text
bInClip = ShadowUVz.w > 0 && all(ShadowUVz.xyz <= ShadowUVz.w &&
                                 ShadowUVz.xyz >= (-ShadowUVz.ww, 0))
```

即包含 `w > 0`、Clip 空间的 x/y 以及 `z >= 0` 的反 Z 近裁剪。越界则直接不标记。

### 2.4 页表寻址、LOD 回退与物理页

页表项 32 位布局（`VirtualShadowMapPageAccessCommon.ush:221-265`）：

```text
[0:9]   PhysicalAddress.x
[10:19] PhysicalAddress.y
[20:25] LODOffset            // 0=本级映射；1=下一级更粗；[0,64)
[26:29] 未用
[30]    bThisLODValidForRendering
[31]    bAnyLODValid
```

编码 / 解码：`ShadowEncodePageTable`（242-254）、`ShadowDecodePageTable`（256-265）。

- 采样转换 `ShadowVirtualToPhysicalUV`（313-328）：以 `MinMipLevel` 查页表；`bAnyLODValid` 判定有效；`LODOffset = (单页 ? 7 : 页项.LODOffset + MinMipLevel)`；虚拟 texel 按实际 LOD 维度缩放；物理 texel = `PhysicalAddress * 128 + (VirtualTexel & 127)`。
- `SampleVirtualShadowMap`（`VirtualShadowMapProjectionCommon.ush:121-137`）：调用上面的转换，命中则读物理深度；返回 `MipLevel = LODOffset`。
- `SampleVirtualShadowMapLevel`（102-119）：直接按指定 Mip 查页表；如果该 Mip 未映射则无效。
- **LOD 回退的写入端**在 `VirtualShadowMapPageManagement.usf:337-383`：对局部光从最粗 Mip 往 `MinLevel` 扫描；某个粗 Mip 有映射、细 Mip 未映射时，用 `ShadowEncodePageTable(MappedPhysicalAddress, MipOffset)` 把粗页指针写到细 Mip 页表项（`MipOffset = MappedPageLevel - Level`）。这实现了“缺页回退到更粗 Mip”。允许有竞态，因为写的是单个 DWORD，且被覆盖项 `bThisLODValid` 为假，后续读会被忽略（370-373）。
- 单页 VSM 的页表项直接由 `LODOffset = 7` 处理（`ShadowVirtualToPhysicalUV:321`），即回退到最粗的 128×128 单页。

物理页池：

- `PhysicalPagePool` 是 `Texture2DArray<uint>`，切片 0 为动态 / 最终合并深度，切片 1 为静态缓存深度（`VirtualShadowMapArray.h:150-153`；`VirtualShadowMapPageAccessCommon.ush:352-360`）。
- 每页 128×128 uint（深度以 `asfloat` 存，`VirtualShadowMapProjectionCommon.ush:97-100`）。
- 物理页元数据（`VirtualShadowMapPageAccessCommon.ush:59-67`）记录 `Flags / LastRequestedSceneFrameNumber / VirtualShadowMapId / MipLevel / PageAddress`，用于跨帧复用与 LRU。
- 页池容量 `MaxPhysicalPages`，页坐标到线性索引通过 `PhysicalPageRowShift / Mask`（`VirtualShadowMapPageAccessCommon.ush:206-218`）。

### 2.5 静态 / 动态双切片缓存

双切片语义（`VirtualShadowMapPageAccessCommon.ush:26-43`）：

- `VSM_FLAG_DYNAMIC_UNCACHED` / `VSM_FLAG_STATIC_UNCACHED`：静态 / 动态切片需要重绘。
- `VSM_EXTENDED_FLAG_INVALIDATE_DYNAMIC / STATIC`：持久元数据上的失效请求，下一次被请求时消费。
- `VSM_EXTENDED_FLAG_VIEW_UNCACHED`：本视图不缓存，只画动态切片。
- `VSM_EXTENDED_FLAG_UNREFERENCED`：本帧未请求，保留但跳过清 / 合并。
- `VSM_EXTENDED_FLAG_FORCE_CACHED`：WPO 距离关闭等场景，强制视为缓存但仍参与实例剔除。

每帧物理页更新（`VirtualShadowMapPhysicalPageManagement.usf:260-415`）：

1. 从上一帧元数据取 `PrevMetaData`；查本帧 `RequestFlags`（271-274）。
2. 命中或未引用或仍年轻：保留映射并更新元数据（282-305）。未引用页置 `UNREFERENCED`，只写 `VSM_FLAG_ALLOCATED`（304）。
3. 被请求页：
   - 若上帧只有动态失效 → 只置 `DYNAMIC_UNCACHED`；若静态也失效 → 置 `ANY_UNCACHED`（311-325）。
   - 接收者掩码开启时始终 `DYNAMIC_UNCACHED`（327-331），因为页面可能不完整。
   - `DetailGeometry` 标志变化 → 静 / 动均失效（343-351）。
   - 视图 uncached → 加 `VIEW_UNCACHED`（373-374）。
4. 未分配新页时从 `AVAILABLE` 池 `Pop`（429-466）；若池空，**不写页表映射**（467-474），并在 C++ 侧上报 `VSM_STAT_OVERFLOW_FLAG_PAGE_POOL`（`VirtualShadowMapCacheManager.cpp:947` 的本地化消息为 "Page Pool overflow detected ... missing shadow"）。
5. 清页阶段（`SelectPagesToInitializeCS` 781-821）：全缓存 / 未引用 / `FORCE_CACHED` 的页不动；否则至少清动态页；若静态 uncached 且非 `VIEW_UNCACHED`，再清静态页（+ MaxPhysicalPages）。
6. 初始化（868-892）：若静态仍缓存且非 `VIEW_UNCACHED`，动态页从静态页复制 2×2 采样块；否则置 0。
7. 合并（`SelectPagesToMergeCS` 897-916、`MergeStaticPhysicalPagesIndirectCS` 920-930、`MergePhysicalPixel` 741-747）：对 dirty 且非 view-uncached 的页执行 `max(dynamic, static)` 写入动态页。因为深度是反 Z，`max` 即“取更近的遮挡者”。
8. HZB 重建（`VirtualShadowMapPhysicalPageManagement.usf:934-1178`）：脏页 / 静态 uncached / 需要动态 HZB 的页重建；`NumHZBLevels = 7`（`VirtualShadowMapArray.h:82`）。

失效路径（`VirtualShadowMapCacheInvalidation.ush:41-155`）：

- 局部光按半径 + 实例半径做距离剔除（50-59）；
- 用 `BoxCullFrustum` 对实例包围盒在阴影视锥内可见性测试（61-78）；
- `ShouldCacheInstanceAsStatic` 决定写 `INVALIDATE_STATIC` 还是 `INVALIDATE_DYNAMIC`（83-88；`VirtualShadowMapPageCacheCommon.ush:79-100`）；
- 逐 Mip 覆盖的分配页写 `OutPageRequestFlags[..] |= InvalidationFlags`（94-141）；不查页表，因为未请求页仍可能缓存着；
- WPO 实例永远作为动态缓存（`VirtualShadowMapPageCacheCommon.ush:79-84` 的 `bAllowWPO -> return false`）。

### 2.6 局部光采样（单点回退）与 SMRT

`SampleVirtualShadowMapLocal`（`VirtualShadowMapProjectionCommon.ush:452-525`）：

```text
RayStartDistance = max(RayStartDistance, 0)
ViewToShadowTranslation = shadowPreView - primaryPreView
ShadowTranslatedWorldPosition = TranslatedWorldPosition + ViewToShadowTranslation

if (LightType != SPOT)
    VSMId += VirtualShadowMapGetCubeFace(ShadowTranslatedWorldPosition)
    ProjectionData = GetProjectionData(VSMId)

ShadowUVz = mul(float4(ShadowTranslatedWorldPosition, 1), TranslatedWorldToShadowUVMatrix)
ShadowUVz.xyz /= ShadowUVz.w

if (SceneDepth >= 0)
    Mip = VirtualShadowMapGetMipLevelLocalFromReceiver(...)   // 否则 0

Sm = SampleVirtualShadowMap(VSMId, ShadowUVz.xy, max(Mip, MinMipLevel))

OptimalSlopeBias = ComputeVirtualShadowMapOptimalSlopeBias(...)
RayStartBias = -RayStartDistance * ShadowViewToClipMatrix._33 / ShadowUVz.w
BiasedDepth = Sm.Depth - OptimalSlopeBias - RayStartBias

if (BiasedDepth > ShadowUVz.z) { ShadowFactor = 0; OccluderDistance = ... }
```

- 面偏移在 `ProjectionCommon.ush:466-470`；面选择函数在 324-333。
- 斜率偏置（266-297）：

  ```text
  NormalPlaneUV = mul(float4(WorldNormal, -dot(WorldNormal, Position)), TranslatedWorldToShadowUVNormalMatrix)
  DepthSlopeUV = -NormalPlaneUV.xy / NormalPlaneUV.z
  OptimalSlopeBias = 2 * max(0, dot(DepthSlopeUV, TexelCenterOffsetUV))
  clamp 到 100 * abs(ShadowViewToClipMatrix._33)
  跨 Clipmap 时再乘 2^(实际采样 ID - 请求 ID)
  ```

- 透视遮挡距离（311-322）：

  ```text
  OccluderViewZ = ShadowViewToClip._43 / (OccluderDepth - ShadowViewToClip._33)
  ReceiverViewZ = ShadowViewToClip._43 / (ReceiverDepth - ShadowViewToClip._33)
  OccluderDistance = (ReceiverDistance / ReceiverViewZ) * OccluderViewZ
  Result = max(VIRTUAL_SHADOW_MAP_MIN_OCCLUDER_DISTANCE, ReceiverDistance - OccluderDistance)
  ```

SMRT 局部光（`VirtualShadowMapProjectionSpot.ush`）：

- 每条射线初始化（65-107）：把起终点投影到 Shadow UVz；`RayStepUVz = end - start`；`RayStartUVz.z += DepthBias`；`ExtrapolateSlope *= RayStepUVz.z`；Spot 时 clamp `xy`（89-94），Point 跨面时不 clamp（`bClampUVs = false` 在 159-160）。
- `SMRTFindSample`（109-134）：`UVz = start + step * SampleTime`；要求 `all(UVz.xy == saturate(UVz.xy))`；再 `SampleVirtualShadowMap(VSMId, UVz.xy, MinMipLevel)`。
- 点光跨面双状态（142-184）：从射线终点向起点走（注释 167），先在 Face1 找，找不到切 Face0 并重置斜率外推；`bSampleInFace1` 是状态位。
- 点光射线入口（208-247）：`RayStartFaceId = VSMId + GetCubeFace(RayStart)`、`RayEndFaceId = VSMId + GetCubeFace(RayEnd)`；只有 `WaveActiveAnyTrue(FaceStart != FaceEnd)` 才走双面慢路径；否则按单面快速路径（242）。
- 主循环（289-488）：
  - `ConeSin = SourceRadius / DistToLight`；
  - 以 `UniformSampleDiskConcentricApprox` 在光锥内采样方向，`Dir = mul(float3(LightUV, CosTheta), ConeTangentToWorldMatrix)`（363-372）；
  - `ClampedEnd = DistToLight * VirtualShadowMapGetClampedRayDistanceScaleLocal(CosTheta)`（384），其中（278-287）：
    `0.75 * saturate(1.5 / (CosTheta + SMRTCotMaxRayAngleFromLight * SinTheta))`，把射线限制在离光不近的范围内，避免过强透视；
  - 射线起点按接收者平面做 dither 偏移（374-382）；
  - `DepthBias = min(MaxDepthBias, ComputeOptimalSlopeBiasLocal(...))`（390-395）；
  - 每条射线命中则累加 `OccluderDistance`，最后 `ShadowFactor = RayMissCount / RayCount`（480-484）。
  - 自适应射线数：第一轮全 miss 则提前退出；达到 `AdaptiveRayCount` 后若全部命中则停止（450-473）。
  - `SamplesPerRay` 在 `ConeSin == 0` 时强制 0（342-347），即理想点光源不需要同一条射线多次采样。

阴影结果滤波（`VirtualShadowMapProjectionFilter.ush:12-26`）：`ShadowFactor` 在 `(NoiseScale/4, 1)` 内加蓝噪 ±`NoiseScale/2`（`NoiseScale = 1/15`）并 saturate，用于消除 1/15 量化带来的条带。

### 2.7 前向半透明与 SLW 帧顺序

```text
BasePass（Opaque / Masked）
  ├─ 若配置：SLW 深度预通道（BeforeBasePass）
  ├─ 若配置：SLW 深度预通道（AfterBasePass）    [SingleLayerWaterRendering.cpp:260-275]
  ↓
RenderLightShaftSkyFogAndCloud() 之前：
  ├─ 摄像机水下：先 RenderTranslucency(UnderWater)              [DeferredShadingRenderer.cpp:3209-3220]
  ├─ RenderSingleLayerWater:
  │     ① CopySceneWithoutWater (Color.Resolve + Depth.Resolve)  [1694]
  │     ② 若相机不在水下：对无水颜色加雾 / 合成体积云          [1701-1713]
  │     ③ RenderSingleLayerWaterInner（G-Buffer 或简单前向水）   [1716]
  │     ④ 反射合成 + SLW Composite 到 SceneColor                [1719-1733]
  │     ⑤ 用 SLW 预通道深度替换主深度                           [3224-3230]
  ↓
RenderLightShaftSkyFogAndCloud()  （无水下时）                  [3256]
  ├─ 体积云
  ├─ 高度雾 + 局部雾体积
  └─ 体积渲染目标（相机水上时与 SLW 合成）
  ↓
标准半透明                                                     [3305-3354]
  ├─ 可选 OIT 排序三角形
  ├─ 可选 Separate Translucency（颜色单独目标，之后合成）
  └─ 混合进 SceneColor（深度只读）
  ↓
Distortion / 后处理
```

关键顺序结论：

1. **Single Layer Water 在标准半透明之前**（`DeferredShadingRenderer.cpp:3207-3231` vs `3305-3354`）。因此标准半透明物体会覆盖 / 叠加在水面之上；水体透射的是“不包含标准半透明”的不透明场景。
2. **SLW 拷贝发生在 `RenderSingleLayerWater` 开头**，来源是 `SceneTextures.Color.Resolve` 与 `SceneTextures.Depth.Resolve`（`SingleLayerWaterRendering.cpp:1693-1694`、1231-1322）。`AddCopySceneWithoutWaterPass` 在无降采样时按全分辨率拷贝；开启降采样时按 `RefractionDownsampleFactor` 降到 `RefractionResolution`。
3. **相机水下时**，先渲染 `ETranslucencyView::UnderWater` 半透明到水体缓冲，再渲染水体；离开水下后，剩余“AboveWater”半透明正常渲染（`DeferredShadingRenderer.cpp:3209-3220`、`TranslucentRendering.cpp:1528-1531`）。
4. **SLW 有独立深度预通道**：`RenderSingleLayerWaterDepthPrepass` 产出 `SceneDepthWithoutWater`、深度预通道纹理、折射掩码（`SingleLayerWaterRendering.cpp:991-1130`）；主 SLW Pass 只需读该预通道的深度，不再写主深度（1777-1784）。
5. **标准半透明深度只读**：`FDepthStencilBinding(..., DepthRead_StencilWrite)`（`TranslucentRendering.cpp:1337-1339`），PSO 也以 `DepthRead_StencilWrite` 预编译（`BasePassRendering.cpp:2256-2260`）。
6. **半透明颜色混合状态**由 `SetTranslucentRenderState` 依据 BlendMode 设置（`BasePassRendering.cpp:413-620`），默认用 premultiplied alpha（525-585）。

### 2.8 Single Layer Water 主算法（FULL 质量路径）

入口 `EvaluateWaterVolumeLighting`（`SingleLayerWaterShading.ush:32-257`）：

```text
ViewportUV = clamp(MaterialParameters.ViewBufferUV, SceneWithoutSingleLayerWaterMinUV, MaxUV)

// 1) 水体表面深度（线性）
WaterDepth = GetPixelDepth(MaterialParameters)            // ScreenPosition.w
// 2) 水面后场景深度
PixelSceneDeviceZ = WaterSampleSceneDepthWithoutWater(SceneDepthWithoutWaterTexture, ViewportUV)
PixelSceneDepth = ConvertFromDeviceZ(PixelSceneDeviceZ)
// 3) 折射
IorWater = DielectricF0ToIor(DielectricSpecularToF0(Specular))
BufferUVDistortion = ComputeBufferUVDistortion(..., IorWater, ...)
PostProcessUVDistortion(..., PixelSceneDepth, BufferUVDistortion, RefractionData)
BufferUVDistortion *= saturate((PixelSceneDepth - WaterDepth) / 30)
DistortedUV = clamp(ViewportUV + BufferUVDistortion, MinUV, MaxUV)
// 4) 折射掩码：若 2x2 内有非水像素，回退到未偏移 UV
// 5) 前景深度保护（见 2.9）
SceneDepth = ...
SceneDeviceZ = ...
BehindWaterDeltaDepth = CameraIsUnderWater ? WaterDepth : max(0, SceneDepth - WaterDepth)
// 6) 介质
ExtinctionCoeff = ScatteringCoeff + AbsorptionCoeff
ExtinctionCoeffSafe = max(ExtinctionCoeff, 1e-5)
OpticalDepth = ExtinctionCoeff * BehindWaterDeltaDepth
Transmittance = exp(-OpticalDepth)
SafeScatteringAmount = saturate(ScatteringCoeff * (1 - Transmittance) / ExtinctionCoeffSafe)
ScatteredLuminance = (Ambient + Sun*shadow*phase) * SafeScatteringAmount
// 7) Fresnel 能量耦合
ScatteredLuminance *= (CameraIsUnderWater ? 1 : (1 - EnvBrdf))
Transmittance *= (CameraIsUnderWater ? (1 - EnvBrdf) : 1)
// 8) 输出
Luminance = WaterVisibility * (ScatteredLuminance +
                               Transmittance * (BehindWaterSceneLuminance * ColorScaleBehindWater))
```

- 介质参数从材质输出取 `ScatteringCoeff`、`AbsorptionCoeff`，再 `ExtinctionCoeff = ScatteringCoeff + AbsorptionCoeff`、`Albedo = ScatteringCoeff / max(Extinction, 1e-7)`（`SingleLayerWaterShading.ush:184-190`）。Substrate 路径同式 (173-182)。
- **Beer-Lambert** 在 234-235：`OpticalDepth = Extinction * Depth`，`Transmittance = exp(-OpticalDepth)`。
- **内散射** 在 238：`ScatteringCoeff * (1 - Transmittance) / ExtinctionCoeffSafe`，即 `(1 - exp(-σ_t d)) / σ_t` 的解析积分，外层乘入射亮度。
- **Schlick Fresnel**：水面 `EnvBrdf` 由 `EnvBRDF(GBuffer.SpecularColor, GBuffer.Roughness, max(0, dot(N,V)))` 得到（`BasePassPixelShader.usf:1839-1842`），然后以 `(1 - EnvBrdf)` 控制反射 / 透射能量分配（`SingleLayerWaterShading.ush:246-248`）。
- **水下到水面的透射**：`MeanTransmittanceToLightSources = exp(-DistanceFromScenePixelToWaterTop * ExtinctionCoeff)`（212-217）；它只用于“水面下场景到光源”的近似，不改变水体解析积分（注释 212-214）。
- **法线 / 波纹**：水体本身不生成波浪；`MaterialParameters.WorldNormal` 由材质法线 / 法线贴图提供，被反射向量（`SingleLayerWaterComposite.usf:218-223`）与折射偏移共同使用。

合成（`SingleLayerWaterComposite.usf:61-286`）：

```text
OpaqueDepth = ConvertFromDeviceZ(WaterSampleSceneDepthWithoutWater(...))
WaterDepth = GBuffer.Depth
DeltaDepth = CameraIsUnderWater ? WaterDepth : OpaqueDepth - WaterDepth
if (DeltaDepth <= 0) -> Clip
Reflection = ReflectionCaptures/Skylight + SSR*(1-SSR.a)
EnvBrdfValue = EnvBRDF(Specular, Roughness, NoV)
Reflection *= EnvBrdfValue
ShoreOpacity = saturate(DeltaDepth * 0.02); Reflection *= ShoreOpacity
Out = float4(Reflection + SeparatedMainDirLight, dot(1/3, TransmittanceToScene))
```

合成 Pass 的混合状态是 premultiplied alpha，alpha 作为透射率：`TStaticBlendState<CW_RGB, BO_Add, BF_One, BF_SourceAlpha>`（`SingleLayerWaterRendering.cpp:1667-1668`、1639-1641）。

### 2.9 折射与前景遮挡保护

标准半透明（非水）折射（`DistortionCommon.ush`）：

- IOR 模式（21-29）：`ViewportUVDistortion = ViewNormal.xy * (MaterialIOR - 1)`；`ViewNormal` 为世界法线转到视图空间（14）。
- 像素法线 / 2D offset 模式见 16-39。
- 屏幕空间缩放：`BufferUVDistortion *= ViewSizeAndInvSize.xy * BufferSizeAndInvSize.zw`（41）。
- 极小扭曲裁剪：若小于全分辨率一个像素则 `clip(-1)`（43-51）。
- FOV / 宽高比校正：`FovFix = (InvTanHalfFov, Ratio*InvTanHalfFov)`，再乘 `DistortionParameters.zw * (0.00023, -0.00023)`（53-71）。
- 软深度阈值：`Bias = -RefractionDepthBias; Range = clamp(abs(Bias*0.5), 0, 50); BufferUVDistortion *= saturate((Z-ZCompare)/max(1,Range) + Bias)`（77-92）。

水体折射（`SingleLayerWaterShading.ush:96-162`）：

1. 先取材质折射数据（`GetMaterialRefraction`），`IorWater = DielectricF0ToIor(DielectricSpecularToF0(Specular))`（83）。
2. `BufferUVDistortion = ComputeBufferUVDistortion(..., IorWater, DistortionParams, ViewportUV, ...)`（96-100）。
3. `PostProcessUVDistortion(..., PixelSceneDepth, BufferUVDistortion, ...)`，以场景深度做软阈值（101）。
4. 厚度衰减：`BufferUVDistortion *= saturate((PixelSceneDepth - WaterDepth) / 30)`（103）。
5. **折射掩码**：用 `RefractionMaskTexture.Gather` 取 2×2；若混入非水像素，回退到 `ViewportUV`；若 `IsWater <= 0.99` 则再取本像素掩码并强制回退（107-141）。掩码是 R8：第 8 位标记“是否水”，低 7 位为折射强度（`SingleLayerWaterCommon.ush:66-88`）。
6. **前景防穿帮**：对 `DistortedUV` 做 4 点 `SceneDepthWithoutSingleLayerWaterTexture.Gather`（146-147）；只要 **任意一点** `SceneDepth4 < WaterDepth`（即比水面更近的前景），就放弃偏移，回退到 `PixelSceneDepth / PixelSceneDeviceZ` 与未偏移 UV（149-162）。否则才允许做双线性深度插值并采用 `DistortedUV`。
7. 回退后仍走 `BehindWaterDeltaDepth = max(0, SceneDepth - WaterDepth)`，保证负值被钳到 0（171）。

注意 `AddCopySceneWithoutWaterPass` 为避免 Gathre4 取到保护带外像素，把 `MinMaxUV` 向内缩了 `0.55` 像素（`SingleLayerWaterRendering.cpp:1305-1311`）。

### 2.10 大气透视与体积雾在半透明 / 水体上的应用

半透明像素的雾链路（`BasePassPixelShader.usf:1584-1651`）：

```text
HeightFogging = 顶点雾插值 或 CalculateHeightFog(WorldPosition_CamRelative)
Fogging = HeightFogging
// 局部雾体积：用 over 组合
Fogging = (LFV.rgb + Fogging.rgb * LFV.a, LFV.a * Fogging.a)

if (ApplyVolumetricFog > 0) {
    VolumeUV = ComputeVolumeUV(AbsoluteWorldPosition, WorldToClip)
    Fogging = CombineVolumetricFog(Fogging, VolumeUV, EyeIndex, GBuffer.Depth)
}

if (SkyAtmosphereApplyCameraAerialPerspectiveVolume > 0) {
    Fogging = GetAerialPerspectiveLuminanceTransmittanceWithFogOver(..., Fogging)
}
```

- 高度雾完整积分在 `HeightFogCommon.ush:213-386`：
  - 线积分 `CalculateLineIntegralShared` 用 `(1 - exp2(-Falloff)) / Falloff`，接近 0 时用 Taylor 展开（192-199），并对 Falloff 作了 `max(-127)` 钳位以防 exp2 溢出（194）。
  - 透射率 `ExpFogFactor = max(saturate(exp2(-ExponentialHeightLineIntegral)), MinFogOpacity)`（361-362）。
  - `FogColor = Inscattering * (1 - ExpFogFactor) + DirectionalInscattering`（371-375）。
  - `CalculateHeightFog` 为了不和体积雾重复，按 `View.VolumetricFogMaxDistance / cosAngle` 把体积雾覆盖范围从解析雾中排除（395-412）。
- 体积雾采样（`HeightFogCommon.ush:420-470`）：`Texture3DSampleLevel(IntegratedLightScattering, VolumeUV)`，先乘 `OneOverPreExposure`（449-451），再按 `SceneDepth - VolFogStartDistance` 淡入（453-455）。
- **over 组合律**：`CombineVolumetricFog` 返回 `(VolFog.rgb + GlobalFog.rgb * VolFog.a, VolFog.a * GlobalFog.a)`（469）。
- **大气透视 over**（`SkyAtmosphereCommon.ush:123-154`）：`FinalFog.rgb = FogToApplyOver.rgb + AP.rgb * FogToApplyOver.a`、`FinalFog.a = FogToApplyOver.a * AP.a`（147-153）。这与 premultiplied alpha 的合成公式一致：AP 通常是光学更薄的层，被放在“其他雾”的下面。
- 水体顺序：
  - 相机水上：先对 `SceneWithoutWaterTextures.ColorTexture` 做 `RenderUnderWaterFog`（`SingleLayerWaterRendering.cpp:1701-1705`；`FogRendering.cpp:591-646`），再让水体折射 / 透射它。这样“水面后场景”的雾是在水体透射之前施加的，颜色与透射率符合物理顺序。
  - 水下视图：`RenderLightShaftSkyFogAndCloud()` 在 SLW 之前运行（`DeferredShadingRenderer.cpp:3209-3211`），且水下时不重复。
  - 水面上的雾由后续 `RenderFog` 对最终颜色施加；体积云 / AP 也沿各自合成链处理（`DeferredShadingRenderer.cpp:3140-3205`、`BasePassPixelShader.usf:1636-1651`）。
- 半透明 / 水体上的雾与透明度耦合（`BasePassPixelShader.usf:2456-2468`）：
  - Alpha holdout / Alpha composite：`Color * Fog.a + Fog.rgb * Opacity`（2458、2461）。
  - Translucent：`Color * Fog.a + Fog.rgb`（2464）。
  - Additive：`Color * Fog.a * Opacity`，alpha 写 0（2467）。
  - Modulate：`lerp(1, Color, Fog.a * Fog.a)`（2471）。
  - 这正是 premultiplied alpha 下“雾透射 + 雾内散射 × 当前覆盖率”的正确耦合；Additive 不写 alpha，所以雾只能乘到颜色上。

---

## ③ 关键数据结构与 GPU Buffer 布局

### 3.1 `FVirtualShadowMapProjectionShaderData`（每 VSM ID 一项，288 字节）

C++ 定义：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:94-135`；Shader 解码：`VirtualShadowMapProjectionStructs.ush:46-111`；步长 `Stride = 16 * 18 = 288`。

| 偏移 (字节) | 字段（C++ / Shader） | 布局 |
| --- | --- | --- |
| 0 | `ShadowViewToClipMatrix` | 4×4 float（64） |
| 64 | `TranslatedWorldToShadowUVMatrix` | 4×4 float（64） |
| 128 | `TranslatedWorldToShadowUVNormalMatrix` | 4×4 float（64） |
| 192 | `LightDirection` + `LightType` | float3 + uint（16） |
| 208 | `PreViewTranslationHigh` + `LightRadius` | float3 + float（16） |
| 224 | `PreViewTranslationLow` + `ResolutionLodBias` | float3 + float（16） |
| 240 | `NegativeClipmapWorldOriginLWCOffset` + `LightSourceRadius` | float3 + float（16） |
| 256 | `ClipmapCornerRelativeOffset` + `ClipmapLevel_ClipmapLevelCountRemaining` + `PackedCullingViewId` | int2 + int32 + int32（16） |
| 272 | `Flags` + `ClipmapLevelWPODistanceDisableThresholdSquared` + `TexelDitherScale` + `MinMipLevel` | uint + float + float + uint（16） |

编码细节：

- `ClipmapLevel_ClipmapLevelCountRemaining`：高 16 位为 `ClipmapLevel + VSM_PACKED_CLIP_LEVEL_BIAS`，低 16 位为剩余级数；`-1` 表示非 Clipmap 的局部光（`VirtualShadowMapProjectionStructs.ush:77-88`）。
- `PackedCullingViewId`：高 16 位为 `SceneRendererPrimaryViewId + 1`，低 16 位为 `PersistentViewId + 1`（89-93；`VirtualShadowMapArray.cpp:566-573` 的 `PackCullingViewId`）。
- `Flags`：`VSM_PROJ_FLAG_UNCACHED / UNREFERENCED / IS_COARSE_CLIP_LEVEL / IS_FIRST_PERSON_SHADOW / USE_RECEIVER_MASK`（`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:47-52`）。
- 局部光 `MinMipLevel` 由保守最小 Mip 写入（`ShadowSceneRenderer.cpp:486`）；`LightType` 直接取 `Proxy->GetLightType()`（480），Point / Spot 分支由它决定；`LightSourceRadius` = `Proxy->GetSourceRadius()`（481）。

### 3.2 `FVirtualShadowMapUniformParameters`

`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:145-213`：

| 分区 | 字段 |
| --- | --- |
| 计数 / 池 | `NumFullShadowMaps`、`NumSinglePageShadowMaps`、`MaxPhysicalPages`、`NumShadowMapSlots`、`StaticCachedArrayIndex`、`StaticHZBArrayIndex`、`PhysicalPageRowMask / Shift`、`RecPhysicalPoolSize`、`PhysicalPoolSize`、`PhysicalPoolSizePages`、`PageTableRowShift / Mask`、`PageTableTextureSizeInvSize` |
| 分辨率 / Mip | `GlobalResolutionLodBias`、`bEnableReceiverMasks`、`MipModeLocal`、`bExcludeNonNaniteFromCoarsePages`、`CoarsePagePixelThreshold*` |
| 局部光 SMRT | `SMRTRayCountLocal`、`SMRTSamplesPerRayLocal`、`SMRTExtrapolateMaxSlopeLocal`、`SMRTTexelDitherScaleLocal`、`SMRTMaxSlopeBiasLocal`、`SMRTCotMaxRayAngleFromLight`、`SMRTAdaptiveRayCount`、`ScreenRayLength`、`NormalBias` |
| 方向光 SMRT | `SMRTRayCountDirectional`、`SMRTSamplesPerRayDirectional`、`SMRTExtrapolateMaxSlopeDirectional`、`SMRTTexelDitherScaleDirectional`、`SMRTRayLengthScale`、`SMRTHairRayCount` |
| 资源 | `ProjectionData`（ByteAddressBuffer）、`PageTable`（Texture2D<uint>）、`PageFlags`、`PageReceiverMasks`、`AllocatedPageRectBounds`、`UncachedPageRectBounds`、`PhysicalPagePool`（Texture2DArray<uint>）、`CachePrimitiveAsDynamic`、`PerViewData` |

### 3.3 物理页元数据（24 字节）

`VirtualShadowMapPageAccessCommon.ush:59-67`：

```text
struct FPhysicalPageMetaData {
    uint Flags;                         // 4
    uint LastRequestedSceneFrameNumber; // 4
    uint VirtualShadowMapId;            // 4
    uint MipLevel;                      // 4
    uint2 PageAddress;                  // 8
};                                      // 24
```

对应 C++ 的持久缓存结构在 `VirtualShadowMapCacheManager.h`（每物理页状态 / 上一帧 HZB 元数据）。

### 3.4 页表项与页标志

页表项见 2.4。层级页标志（`VirtualShadowMapPageAccessCommon.ush:45-51`）每 HMip 4 bit：

```text
#define VSM_PAGE_FLAGS_BITS_PER_HMIP 4
#define VSM_PAGE_FLAGS_BITS_MASK     0xF
```

因为 1×1 级页表项的第一个 4 bit 表示最粗 Mip，下一个 4 bit 表示次粗，依此类推；因此层级页标志与 mip tail 共用同一 uint。当前 `MaxMipLevels <= 8` 有 `static_assert` 保护（`VirtualShadowMapArray.h:84-85`）。

### 3.5 采样 / SMRT 临时结构

- `FVirtualShadowMapSample`（`VirtualShadowMapProjectionCommon.ush:74-83`）：`Depth`、`MipLevel`、`VirtualShadowMapId`、`bValid`、`VirtualTexelAddress`、`VirtualTexelAddressFloat`、`PhysicalTexelAddress`。
- `FVirtualShadowMapSampleResult`（335-347）：`bValid`、`ShadowFactor`、`OccluderDistance`、`ClipmapOrMipLevel`、`RayCount`、`VirtualTexelAddress`、`PhysicalTexelAddress`、`GeneralDebug`。默认 `ShadowFactor = 1`、`OccluderDistance = -1`（`InitVirtualShadowMapSampleResult` 350-362）。
- `FSMRTSingleRayState`（`VirtualShadowMapProjectionSpot.ush:52-63`）：`VirtualShadowMapId`、`RayStartUVz`、`RayStepUVz`、`ExtrapolateSlope`、`MinMipLevel`、调试用 Mip / 页地址。
- `FSMRTTwoCubeFaceRayState`（142-147）：两个单面状态 + `bSampleInFace1`。

### 3.6 半透明排序键

`Engine/Source/Runtime/Renderer/Public/MeshPassProcessor.h:1632-1637`：

```text
Translucent {
    uint64 MeshIdInPrimitive : 16;  // 同一 primitive 内稳定次序
    uint64 Distance          : 32;  // 距离（float 位）
    uint64 Priority          : 16;  // 最高 16 位，高优先级后画
}
```

距离写入时做 `~BitInvertIfNegativeFloat(bits(Distance))`（`MeshDrawCommands.cpp:255-259`），使 64 位整数升序比较等价于“远到近”；`Priority` 在最高位，因此高优先级覆盖低优先级。`MeshIdInPrimitive` 作为同距离稳定 tie-break。

排序策略（`MeshDrawCommands.cpp:225-241`）：

- `SortByDistance`：`(BoundsOrigin - ViewOrigin).Size()`；
- `SortAlongAxis`：`dot(BoundsOrigin - ViewOrigin, TranslucentSortAxis)`；
- `SortByProjectedZ`：`ViewMatrix.TransformPosition(BoundsOrigin).Z`；
- 每个 primitive 的 `TranslucencySortDistanceOffset` 加到距离上（243-246）；
- `bInverseSorting`（OIT 排序像素）时 `Distance = 1e6 - Distance`，变为前到后（248-253）。

### 3.7 水体参数与中间资源

`FSingleLayerWaterPassUniformParameters`（`SingleLayerWaterRendering.cpp:350-367`）：

```text
SceneColorWithoutSingleLayerWaterTexture + Sampler
SceneDepthWithoutSingleLayerWaterTexture + Sampler
CustomDepthTexture / CustomStencilTexture / CustomDepthSampler
RefractionMaskTexture
SceneWithoutSingleLayerWaterMinMaxUV   // 保护带后的 UV 范围
DistortionParams                       // (InvTanHalfFov, aspect, strengthX, strengthY 等)
SceneWithoutSingleLayerWaterTextureSize / InvSize
bMainDirectionalLightVSMFiltering
bSeparateMainDirLightLuminance
FLightCloudTransmittanceParameters
FBlueNoiseParameters
```

中间资源：

- `SLW.SceneDepthWithout`（R32_FLOAT）、`SLW.SceneColorWithout`（SceneColor 格式）、`SLW.SeparatedMainDirLight`（R11G11B10）（`SingleLayerWaterRendering.cpp:1259-1269`）。
- 折射掩码：R8，`PackWaterRefractionMask` 把“是否水”编码在第 8 位、折射强度编码在低 7 位（`SingleLayerWaterCommon.ush:66-88`）。这样单通道同时支持“是否水 + 折射强度”并做 gather 插值。

### 3.8 雾数据

`FogStructData`（`HeightFogCommon.ush:64-85`）把视图级雾参数分组：`ExponentialFogParameters / 2 / 3`、雾颜色参数、天空大气环境贡献、方向光散射方向 / 颜色、雾内散射贴图参数、`EndDistance`、体积雾开关 / 起点 / 淡入 / 反照率 / 相位等。`CombineVolumetricFog` 与 `CalculateHeightFog` 都通过 `GetFogStructData(EyeIndex)` 读取（87-138）。

### 3.9 缓冲生命周期

| 数据 | 生命周期 | 说明 |
| --- | --- | --- |
| ProjectionData | 每帧上传，但缓存项可能复用上一帧数据 | 缓存项在 `VirtualShadowMapCacheManager.h:84-86` 保存；只有失效时才重写矩阵（`ShadowSceneRenderer.cpp:462-477`） |
| PageTable | 每帧重建（局部 / 方向光共用结构） | 物理页元数据跨帧；页表项通过 PrevMetaData 重新映射 |
| PhysicalPagePool | 跨帧持久（可分配 / 释放页） | 双切片（动态 / 静态），静态切片可长期缓存 |
| PageMeta | 跨帧持久 | 存 Flags / 上次请求帧 / owner VSM / owner Mip / owner 页地址 |
| HZB | 每帧按脏页重建 | 默认 7 级（每页 128×128）；可选静态独立 HZB（`StaticHZBArrayIndex`） |
| 半透明 SceneColor | 当帧 | 直接混合到 `SceneTextures.Color`；separate 时先写单独目标再合成 |
| SLW SceneColorWithout / DepthWithout | 当帧 | 从 `SceneTextures.Color.Resolve / Depth.Resolve` 拷贝，可降采样 |
| 折射掩码 | 当帧 | 由预通道生成，R8 打包 |

---

## ④ 可复用复杂数学工具与算法清单

> 复用级别：`direct-port` = 纯数学 / 纯位操作，可直接移植；`adapt-interface` = 公式与步骤可复用，但需替换 UE 的 RDG / View / Nanite 接口；`reference-only` = 参考其策略，不直接移植。

| ID | 算法 / 工具 | 精确源码位置 | 关键公式 / 做法 | 复用级别 |
| --- | --- | --- | --- | --- |
| R1 | 反 Z 透视矩阵 | `Engine/Source/Runtime/Core/Public/Math/PerspectiveMatrix.h:123-142` | `m22 = MinZ/(MinZ-MaxZ)`、`m32 = -MaxZ*MinZ/(MinZ-MaxZ)` | direct-port |
| R2 | 反 Z 阴影投影 / 改 near-far | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1695-1724` | 带 `WAxis` 的投影；`M[2][2]`、`M[3][2]` 重算 | direct-port |
| R3 | 点光六面基与 90° 面投影 | `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1103-1146` | 方向数组 / Up 数组；`FLookFromMatrix`；`ScaleMatrix(1,-1,1)`；`FReversedZPerspectiveMatrix(PI/4,1,1,1,Radius)` | adapt-interface |
| R4 | Cube 面选择 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:324-333` | 绝对最大轴 + 符号；`+X→0, +Y→2, +Z→4` | direct-port |
| R5 | VSM 面视图 workaround | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:2979-3005`、`ShadowRendering.h:520-521` | VSM 面矩阵额外乘 `Scale(1,1,-1)`；注释称采样同步处理 | adapt-interface |
| R6 | 局部光屏幕像素足迹 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:33-55` | `RadiusScreen = min(1/(ViewSize*ViewToClip._m00_m11))`；投影到阴影 Clip 空间 | adapt-interface |
| R7 | 局部光 Mip 选择 | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:137-155`、`VirtualShadowMapProjectionCommon.ush:57-72` | `floor(log2(Footprint) + biases)`，钳 0..7，奇偶 Mip 模式 | direct-port |
| R8 | 保守最小 Mip（CPU） | `Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp:332-346`、380-405 | 用灯半径到视点的最小视空间深度估算像素足迹，再按所有视图取 min | adapt-interface |
| R9 | 页表 Mip 尾偏移 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:84-97`、124-144 | `y += 128`；`x += mask << (8 - level)`；每 VSM 在 2D 页表纹理内偏移 | direct-port |
| R10 | 页表项编码 / 解码 | 同上 221-265 | 10 bit x + 10 bit y + 6 bit LODOffset + bit30/31 有效位 | direct-port |
| R11 | 虚拟到物理 UV + LOD 回退 | 同上 304-328 | 查 `MinMipLevel` 页表；`LODOffset = 页项 + MinMipLevel`；按实际 LOD 维度算虚拟 / 物理地址 | direct-port |
| R12 | 局部光粗 Mip 传播 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageManagement.usf:337-383` | 从最粗向 `MinLevel` 扫描；缺页写粗页指针 + `MipOffset` | adapt-interface |
| R13 | 页标记与膨胀 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:70-142` | 中心页 + ±`PageDilationBorderSize` 两个对角偏移页；标记 `ALLOCATED` 与 `DETAIL_GEOMETRY` | direct-port |
| R14 | 最优斜率偏置（局部） | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:266-297`、`VirtualShadowMapProjectionSpot.ush:29-49` | 法线平面转到阴影 UV 空间求斜率；`2*max(0,dot(slope, texelCenterOffsetUV))`；上限 `100*abs(_33)` | direct-port |
| R15 | 透视遮挡距离 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:311-322` | 由投影深度反解视空间 Z，再用相似三角形还原欧氏距离 | direct-port |
| R16 | Normal Bias 长度 | 同上 139-145 | `max(0.02, NormalBias * d / cotHalfFovX)`，随距离缩放 | direct-port |
| R17 | SMRT 局部光射线状态 / 模板 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush:52-247`、`VirtualShadowMapSMRTTemplate.ush` | UVz 起终点、SampleTime 回扫、多射线容差、外推斜率 | adapt-interface |
| R18 | 光源半径圆盘采样 | 同上 300-395 | `ConeSin = SourceRadius / Dist`；同心圆盘采样得到 `(LightUV, CosTheta)` 变换到光锥切线空间 | direct-port |
| R19 | 局部射线距离限制 | 同上 278-287 | `0.75 * saturate(1.5 / (CosTheta + cotMaxAngle * SinTheta))` | direct-port |
| R20 | 局部光背向测试 | 同上 249-262 | `dot(Normal, L) < -sin(lightSourceAngle)` | direct-port |
| R21 | SMRT 结果蓝噪抖动 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionFilter.ush:12-26` | `ShadowFactor += (blueNoise - 0.5) / 15`，saturate | direct-port |
| R22 | Snell 折射 + 全反射 | `Engine/Shaders/Private/SingleLayerWaterCommon.ush:36-51` | `CosThetaT2 = 1 - Eta^2 (1 - CosThetaI^2)`；<0 回退 reflect；否则 `R = (Eta*CosThetaI + CosThetaT)*N - Eta*V` | direct-port |
| R23 | 屏幕空间折射偏移 | `Engine/Shaders/Private/DistortionCommon.ush:9-74` | `ViewNormal.xy * (IOR - 1)`（或 2D offset）→ 屏幕尺寸缩放 → FOV / 宽高比修正 | adapt-interface |
| R24 | 折射软深度阈值 | 同上 77-92 | `saturate((Z - ZCompare) / max(1, Range) + Bias)`；`DistortionScaleBias = 4` | direct-port |
| R25 | Beer-Lambert 吸收 / 内散射 | `Engine/Shaders/Private/SingleLayerWaterShading.ush:234-239` | `T = exp(-σ_t d)`；内散射 `σ_s (1 - T) / σ_t` | direct-port |
| R26 | 场景到光源透射近似 | 同上 212-217 | `exp(-Δz * σ_t)`，用垂直高度差近似水下路径 | adapt-interface |
| R27 | Fresnel 能量耦合 | `Engine/Shaders/Private/BasePassPixelShader.usf:1839-1842`、`SingleLayerWaterShading.ush:246-248` | `EnvBRDF`；散射乘 `(1-F)`，水下透射乘 `(1-F)` | direct-port |
| R28 | 折射前景深度保护 | `Engine/Shaders/Private/SingleLayerWaterShading.ush:144-162` | 4 点 gather；任意一点 `depth < waterDepth` 则回退未偏移 UV；否则允许双线性 | direct-port |
| R29 | 折射掩码 R8 打包 | `Engine/Shaders/Private/SingleLayerWaterCommon.ush:66-88` | 第 8 位 = isWater；低 7 位 = refractionMask | direct-port |
| R30 | 水体折射剔除掩码 | `Engine/Shaders/Private/SingleLayerWaterRefractionCulling.usf:20-63` | 距离 / Fresnel / 深度三档 `1 - smoothstep` 相乘 | adapt-interface |
| R31 | 高度雾线积分 | `Engine/Shaders/Private/HeightFogCommon.ush:190-199` | `(1 - exp2(-Falloff)) / Falloff`；接近 0 用 Taylor | direct-port |
| R32 | 高度雾完整积分 | 同上 213-386 | 指数高度密度解析积分、StartDistance、二次密度、方向散射、最低光学透射 | adapt-interface |
| R33 | 雾 / AP 的 over 组合 | `Engine/Shaders/Private/HeightFogCommon.ush:469`、`SkyAtmosphereCommon.ush:147-153` | `(A.rgb + B.rgb*A.a, A.a*B.a)` | direct-port |
| R34 | 由深度求 Froxel 体积 UV | `Engine/Shaders/Private/HeightFogCommon.ush:477-492` | `log2(Depth * zParams.x + zParams.y) * zParams.z * invGridZ`；乘视图 UV 变换并钳制 | direct-port |
| R35 | Premultiplied alpha 雾合成 | `Engine/Shaders/Private/BasePassPixelShader.usf:2456-2468` | translucent: `Color*Fog.a + Fog.rgb`；additive: `Color*Fog.a*Opacity` | direct-port |
| R36 | 半透明距离排序 | `Engine/Source/Runtime/Renderer/Private/MeshDrawCommands.cpp:219-259` | 三种排序策略；float 位翻转实现远到近；`Priority` 最高 16 位 | direct-port |
| R37 | DeviceZ → 线性深度 | `Engine/Shaders/Private/Common.ush:1406-1443` | `DeviceZ*inv[0] + inv[1] + 1/(DeviceZ*inv[2] - inv[3])`；正交分支 | adapt-interface |
| R38 | 接收者页掩码 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:76-85`、119-122；`VirtualShadowMapPageManagement.usf:239-263` | 8×8 掩码、4×4 子掩码、2×2 象限原子 OR | reference-only |
| R39 | 远距灯时间片 / 强制缓存 | `Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp:38-62`、`VirtualShadowMapCacheManager.cpp:362-417` | 小足迹灯强制单页 + 时间片更新，多帧摊销 | reference-only |
| R40 | Clipmap 相对变换与页重投影 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:157-189` | 整数页偏移 + 深度仿射 `Zb = s*Za + b`；仅用于方向光 Clipmap | reference-only |

> 合计 40 条：`direct-port` 26 条、`adapt-interface` 11 条、`reference-only` 3 条；可复用（direct-port + adapt-interface）共 37 条。

---

## ⑤ 工业避坑与边界条件

### 5.1 点光 6 面

1. **面选择与 CPU 面矩阵必须作为整体约定**：Shader 选择 `+X→0, +Y→2, +Z→4`（`VirtualShadowMapProjectionCommon.ush:324-333`），而 C++ `CubeDirections` 数组写作 `(-X, +X, -Y, +Y, -Z, +Z)`（`ShadowSetup.cpp:1103-1111`），VSM 的逐面视图又额外乘 `(1,1,-1)` workaround（`ShadowRendering.cpp:2988-2996`）。移植时不要单独改其中任一处；用 6 个轴向 + 8 个对角方向的单元测试锁死“面索引 → 视图矩阵 → 深度 → 采样面”的一致性。
2. **跨面射线**：点光 SMRT 射线若起终点面不同，必须走 `FSMRTTwoCubeFaceRayState` 的双面慢路径（`VirtualShadowMapProjectionSpot.ush:208-247`），否则会取错面；双面路径不 clamp UV（159-160），单面路径才 `saturate`（91-94）。
3. **六面共享同一深度尺度**：注释明确指出 cube 面共享相同 PreViewTranslation 和投影深度尺度（`VirtualShadowMapProjectionSpot.ush:317-321`）；不要每面各算一套深度基准。
4. **点光面投影的 Near = 1（厘米），Far = Radius**（`ShadowSetup.cpp:1125`），不同于 Spot 的动态 near/far。若光在网格内部 / 近处有物体，可能自遮挡或切穿；`NANITE_VIEW_FLAG_NEAR_CLIP` 在所有 local VSM 视图上默认开启（`VirtualShadowMapArray.cpp:4031-4032`），失效包围盒测试也带 `bNearClip`（`VirtualShadowMapCacheInvalidation.ush:68-76`）。移植时要保留近平面裁剪，不要用零近平面。
5. **Mark 的裁剪必须包含 `w > 0`**（`VirtualShadowMapPageMarking.usf:101-103`）；点光面外 / 近面后的点不能标记页。

### 5.2 Spot 外锥与矩阵退化

1. 标记时的锥剔除用 `dot(ToLight, LightDirection) < GetLightSpotAngles(LightData).x`（`VirtualShadowMapPageMarking.usf:706-710`）；`SpotAngles.x` 即 `CosOuterCone`。
2. Spot 的投影尺度是 `1 / tan(OuterCone)`（`SpotLightComponent.cpp:124`）；不要直接拿 `Radius` 当屏幕半径估算分辨率。`GetEffectiveScreenRadius` 使用锥内切球近似：`InscribedSpherePosition = Origin + Direction*Radius*CosOuterCone`、`InscribedSphereRadius = Radius*SinOuterCone`，并注释说明“不用除 Sin/Cos 是为了避免除法与除零风险”（`SpotLightComponent.cpp:147-164`）。
3. `ShadowSetup.cpp:1075` 有 `checkf(MaxSubjectZ > MinSubjectZ, ...)`：当受影包围盒贴光 / 零厚度时会退化。移植时用安全钳位或提前剔除，不能直接照搬断言到可热更输入。
4. `FLocalLightSceneProxy::UpdateRadius` 用 `1 / max(0.00001, Radius)`（`LocalLightSceneProxy.cpp:151-156`），防止零半径导致 `InvRadius` 为 Inf；`MaxSubjectZ` 计算也依赖半径（`ShadowSetup.cpp:1028-1029`）。半径为零 / 负 / NaN 应在 CPU 入口拒绝。
5. 局部光 VSM 采样时 `Spot` 不选面；如果 `SpotAngles.x <= -2` 会被判定为非 Spot（`VirtualShadowMapPageMarking.usf:735-736`、`VirtualShadowMapProjectionSpot.ush:300`）。这是 Point/Spot 分流的语义开关，要用显式灯类型而不是伪造角度。

### 5.3 页池、Mip 回退与优雅降级

1. **页池耗尽不会崩溃**：`PopPhysicalPageList` 返回负值时，分配函数不写页表项（`VirtualShadowMapPhysicalPageManagement.usf:467-474`），采样端最终得到“未映射”。报告会置 `VSM_STAT_OVERFLOW_FLAG_PAGE_POOL`（`VirtualShadowMapDefinitions.h:91-95`），并由 `VirtualShadowMapCacheManager.cpp:947` 发出提示。  
   **但注意**：`InitVirtualShadowMapSampleResult` 默认 `ShadowFactor = 1.0`（`VirtualShadowMapProjectionCommon.ush:350-362`），因此无映射通常表现为“该处无阴影”（漏光），而不是“全黑”。移植时必须把该降级策略写进契约，别在采样失败时返回 0。
2. **缺页回退是分层的**：`PropagateMappedMips` 会把粗 Mip 的物理页指针写到细 Mip 的页表项并记录 `MipOffset`（`VirtualShadowMapPageManagement.usf:337-383`）；只要有一层粗页可读，采样就会回退到它，而不是立刻丢阴影。该回退发生在页表重建阶段，不是采样阶段临时搜索。
3. 页面有年龄：`PhysicalPageRequestedAge <= MaxPageAgeSinceLastRequest` 的页会被保留（`VirtualShadowMapPhysicalPageManagement.usf:276-283`）；未引用（本帧未请求）但有效的页保留在池中，只标记 `UNREFERENCED`（288-305）。这让相机转动 / 灯移动后仍能命中缓存；但这也是显存占用来源，需要在预算上限制 `MaxPhysicalPages`。
4. `VSM_MAX_SINGLE_PAGE_SHADOW_MAPS = 8192`（`VirtualShadowMapDefinitions.h:54-55`）：远距 / 小足迹局部灯会走单页路径，`IsSinglePageVirtualShadowMap` 用 `< VSM_MAX_SINGLE_PAGE_SHADOW_MAPS` 判定（`VirtualShadowMapArray.h:54-57`、`VirtualShadowMapProjectionCommon.ush:54-57`）。单页路径的 `LODOffset` 固定为 7（`ShadowVirtualToPhysicalUV` 321），并在局部光标记里直接 `break`（`VirtualShadowMapPageMarking.usf:688-692`）。  
   移植初期可**不实现**远距灯，但必须保留“页池耗尽后逐级回退到粗 Mip / 无阴影”的契约。
5. 远距灯会强制时间片缓存（`ShadowSceneRenderer.cpp:38-53`、414-425），`IsFullyCached` 只在远距且上一帧渲染过时为真（`VirtualShadowMapCacheManager.h:108-113`）。不要对普通（非远距）局部灯误用“完全缓存”跳过渲染（`ShadowSceneRenderer.cpp:454` 的 `bShouldRenderVSM`）。
6. 单页 / 全页切换会失效缓存（`VirtualShadowMapCacheManager.cpp:272-281`）：动态变化的分辨率预算不能留下半初始化的静态页。

### 5.4 静态 / 动态缓存

1. **WPO 永远动态**（`VirtualShadowMapPageCacheCommon.ush:79-84`），因为 WPO 每帧可变；若把 WPO 实例丢进静态切片，就会产生幽灵阴影。
2. **接收者掩码会强制每帧动态失效**（`VirtualShadowMapPhysicalPageManagement.usf:327-331`），因为页可能只包含上次请求掩码对应的几何；开启前要评估每帧开销。
3. **`DetailGeometry` 位变化会把静态与动态一起失效**（343-351）；同一物理页被不同细节等级的请求轮流命中时会抖动，多层视图（VR）尤其要注意。
4. **视图 uncached 只画动态切片，不参与合并**（373-374、907-911）；不要把它和“静态缓存关闭”混为一谈。
5. **合并是 `max`**（反 Z，741-747）；如果深度约定不是反 Z，必须改为 `min` 或对应的“较近”比较，否则会取到更远的遮挡者。
6. `VirtualShadowMapCacheInvalidation.ush:137-141` 注释指出：未请求页也可能保留在缓存中，因此失效只写 `PageRequestFlags` 的位，不直接清页表；下一页在 PageUpdate 时消费。不要在失效阶段直接清页表，否则会丢失后续请求的缓存命中。

### 5.5 偏置与 SMRT 参数

1. **NormalBias 是距离相关量**：`max(0.02, NormalBias * d / cotHalfFovX)`（`VirtualShadowMapProjectionCommon.ush:140-145`）。FOV 变大会改变 `cotHalfFovX`，从而改变偏置；不能当常数调参。注释也提醒偏置过大会导致阴影偏移与更易命中未映射页（`VirtualShadowMapArray.cpp:406-412`）。
2. **ScreenRayLength** 是沿屏幕空间射线先离开接收面再查 VSM（`VirtualShadowMapProjection.usf:252-267`）；默认 `ScreenRayLength = 0.015`（`VirtualShadowMapArray.cpp:399-404`），并乘以 `SceneDepth`（`VirtualShadowMapProjection.usf:806`）。它不是阴影深度 bias，不能拿它替代斜率偏置。
3. **斜率偏置局部版本有上限**：标记 / SMRT 发射处用 `SMRTMaxSlopeBiasLocal * ShadowResolutionScale * ShadowDepthFunctionScale`（`VirtualShadowMapProjectionSpot.ush:331-332`），采样单点路径用 `100 * |ShadowViewToClip._33|`（`VirtualShadowMapProjectionCommon.ush:289`）。上限用于防止掠射平面产生巨大 bias 导致闪亮像素。
4. **`SourceRadius == 0` 时每射线采样数强制为 0**（`VirtualShadowMapProjectionSpot.ush:342-347`）；不能对硬阴影做无意义的同射线多采样。
5. SMRT 射线在跨面时慢路径会重置斜率外推（`VirtualShadowMapProjectionSpot.ush:167-177`），避免把上一面的斜率带到下一面。
6. `VirtualShadowMapGetClampedRayDistanceScaleLocal` 的 0.75 / 1.5 / cotMaxAngle 是实践调参，注释称其“随机但平滑，实践中最坏伪影较少”（`VirtualShadowMapProjectionSpot.ush:278-287`）；移植时保留参数化，别硬编码语义不同的值。
7. `RayStartDistance` 在采样入口被钳到 `max(...,0)`（`VirtualShadowMapProjectionCommon.ush:460`）；射线起点不能越过接收点。

### 5.6 半透明混合、排序与深度

1. **深度状态**：半透明使用 `TStaticDepthStencilState<false, CF_DepthNearOrEqual>`（不写深度、测试通过条件 `CF_DepthNearOrEqual`；`BasePassRendering.cpp:352-371`）。反 Z 下 `CF_DepthNearOrEqual` 就是 `CF_GreaterEqual`（`Engine/Source/Runtime/RHI/Public/RHIDefinitions.h:400`）；非反 Z 平台请使用宏而不是写死比较符。  
   语料库在 `BasePassRendering.cpp:614-619` 有本地分支，把默认状态改为显式不写 stencil 的状态（带工程改造宏）；移植到自定义引擎时以“深度只读、stencil 行为按需”为准，不要照抄该分支的特判。
2. **混合模式**（`BasePassRendering.cpp:524-585`）：`BLEND_Translucent` 用 `(SrcAlpha, InvSrcAlpha)`、`BLEND_Additive` 用 `(One, One)`、`BLEND_AlphaComposite` 用 `(One, InvSrcAlpha)`、`BLEND_Modulate` 用 `DestColor`。Alpha 通道在 Separate Translucency 中表示“背景应加回多少”；不要当成普通颜色 alpha 复用。
3. **排序**：按 primitive 包围盒中心，不是按三角形（`MeshDrawCommands.cpp:217-218`）；`TranslucencySortPriority` 与 `TranslucencySortDistanceOffset` 都以 16 bit / float 键打包（`BasePassRendering.cpp:638-653`）。同距离时用 `MeshIdInPrimitive` 稳定排序。
4. **OIT / 排序像素**：`bInverseSorting` 把距离反转（`MeshDrawCommands.cpp:248-253`），且 OIT 使用 holdout 专用混合 `BF_One, BF_SourceAlpha` 等（`BasePassRendering.cpp:466-476`）。没有 OIT 时不要启用反序，否则透明排序结果相反。
5. **Separate Translucency**：标准半透明可以选择渲染到单独目标再合成（`TranslucentRendering.cpp:1504-1506`、1531-1586）；水下视图则强制直接画到水体缓冲（注释 1528-1531）。两条路径的深度 / 合成时序不同，必须分别验收。

### 5.7 折射与水体

1. **前景深度检查用 4 点 gather，不是单点**（`SingleLayerWaterShading.ush:146-162`）：单点会漏掉双线性插值会把前景颜色拉进水体的情形；只要 4 点中任意一点比水近，就整体回退未偏移 UV。
2. **保护带**：拷贝时 `MinMaxUV` 向内缩 0.55 像素（`SingleLayerWaterRendering.cpp:1305-1311`），因为 Gather4 可能返回 2×2 外一像素；用 0.5 不够。这个值别随意改小。
3. **降采样深度取最远**：`WaterRefractionCopyPS` 在反 Z 下对 4 点取 `min`（`SingleLayerWaterComposite.usf:678-686`）；反过来会取到更近的遮挡物，导致穿透。
4. **折射偏移随水深衰减**：`saturate((PixelSceneDepth - WaterDepth) / 30)`（`SingleLayerWaterShading.ush:103`）；浅水处的折射应逐渐消失，否则岸线会出现跳跃。
5. **TIR（全反射）**：`WaterRefract` 返回 false 时 `DirLightPhaseValue` 保持 0（`SingleLayerWaterShading.ush:197-209`），同时 `R` 被设为反射方向；不要在没有 TIR 处理的情况下继续归一化出 NaN。
6. **水体深度与相机水下**：`BehindWaterDeltaDepth` 在相机水下用 `WaterDepth`，否则为 `max(0, SceneDepth - WaterDepth)`（171）；`DeltaDepth <= 0` 时合成 `Clip`（`SingleLayerWaterComposite.usf:275-283`）。要显式区分相机水上 / 水下，否则水下视图会整片裁掉。
7. **水面没有波浪物理**：`WorldNormal` 完全由材质（法线贴图 / 顶点位移）提供；`Wave` 只是材质输出。`ComputeBufferUVDistortion` 的 IOR 模式用 `ViewNormal.xy`，因此法线贴图的强度直接影响折射强度。移植时不要另外叠加一套“自动波纹”，否则会和材质法线重复。
8. **折射 Mask 中的 `bIsWater` 第 8 位**：当 `IsWater <= 0.99` 时强制取本像素掩码并回退（`SingleLayerWaterShading.ush:132-141`）；这个阈值是为了避免 2×2 中只有极少水像素时产生伪折射。
9. **`SceneColorWithoutSingleLayerWater` 不包含标准半透明**：因为 SLW 在标准半透明之前（`DeferredShadingRenderer.cpp:3207-3231` vs 3305-3354）；水体不会折射随后才画的标准半透明，这是 UE 的既定语义。

### 5.8 雾与大气透视

1. **水下雾先于水体**：`RenderUnderWaterFog` 把雾写到 `SceneWithoutWaterTextures.ColorTexture`（`SingleLayerWaterRendering.cpp:1701-1705`），随后水体再折射 / 透射；不要在水体合成后再对“无水颜色”补雾，否则雾会被水体错误衰减两次。
2. **雾与体积雾 over 组合**：`CombineVolumetricFog` 返回的 alpha 是两者透射率乘积（`HeightFogCommon.ush:469`）；不能把 `Fogging.a` 单独当解析雾透射率用。
3. **AP 在雾之上**：`GetAerialPerspectiveLuminanceTransmittanceWithFogOver` 把 AP 放在传入 `FogToApplyOver` 的下方（`SkyAtmosphereCommon.ush:147-153`）；如果顺序反了，高空薄雾会吞掉近处雾。
4. **体积雾起始距离**：`CalculateHeightFog` 用 `VolumetricFogMaxDistance / max(cos, eps)` 排除解析雾（`HeightFogCommon.ush:402-408`）；解析雾与体积雾不能重复叠加。
5. **体积雾 UV 的深度映射**：`ComputeVolumeUV` 对深度做 `log2(Depth*zParams.x + zParams.y)` 归一化（`HeightFogCommon.ush:477-492`）；如果 Maho 的深度是线性米，而 UE 的 Froxel 轴按截断分布，需要保持 `zParams` 与深度单位一致。
6. **Additive / Modulate 的雾**：`BasePassPixelShader.usf:372-376` 明确 additive / modulate 下 FogColor 不参与普通颜色组合；最终输出分支（2466-2472）也有不同处理。不要用一个统一的 `lerp` 覆盖所有 BlendMode。
7. **半透明中雾的 alpha 耦合**：`Color * Fog.a + Fog.rgb * Opacity`（Alpha composite，2461）与 `Color * Fog.a + Fog.rgb`（Translucent，2464）的差别来自“颜色是否已经预乘 alpha”；选错会得到整体偏亮或偏暗。

### 5.9 语料库本地改造提示

- `Engine/Shaders/Private/Common.ush:1429-1442` 的 `ConvertFromDeviceZ` 含 GLSL ES 3.1 兼容分支和除数零保护（本地分支）；标准路径是 1439-1441 的单行公式。移植到桌面 Vulkan 时使用标准分支即可，但若目标含 ANGLE / ES 需保留保护。
- `Engine/Source/Runtime/Renderer/Private/BasePassRendering.cpp:614-619` 的半透明默认深度状态有本地分支；`BasePassRendering.cpp:373-411`、`622-671` 等也存在本地扩展（outline 材质）。本报告引用的 `SetTranslucentPassDepthStencilState<false, CF_DepthNearOrEqual>`（352-371）是所有分支共用的基线。
- `Engine/Source/Runtime/Renderer/Private/MeshDrawCommands.cpp:220-224` 的排序策略含本地特殊分支（草地实例的固定轴投影）。不要把它当作 UE 标准行为；本报告 5.6 节只引用 225-259 的标准策略。

---

## ⑥ 对 MahoEngine2 的落地裁剪建议

> 现状（只读检查）：Maho 的 VSM 目前是**仅方向光**实现：`Plugins/Rendering/GpuScene/Private/Shaders/KVsmCommonGlsl.glsl:2-4` 注释 "Only directional mip 0"；`Plugins/Rendering/GpuScene/Public/GpuScene/IVirtualShadowMap.h` 定义 `KVsmLevels = 32`、`KVsmPageSize = 128`、`KVsmPagesPerAxis = 128`、`KVsmPoolSlices = 2`，`FVsmBudget::StaticCache` 注释为 "directional only"。仓库内未检出半透明 / Single Layer Water 实现。
>
> 因此本报告对 Maho 的价值分为三块：**(A) 把局部光 VSM 作为独立生产者接入现有物理池 / 页表 / 静态动态缓存；(B) 新增前向半透明与水体 Pass；(C) 明确哪些 UE 重耦合不要照搬。**

### 6.1 局部光 VSM：推荐扩展点

1. **不要复用 32 级 Clipmap 语义当局部光 Mip**。UE 的局部光 VSM 是 8 级 Mip（`VSM_MAX_MIP_LEVELS = 8`，`VirtualShadowMapDefinitions.h:15-17`），每级页数按 `128 >> level` 递减（`CalcLevelDimsPages`，`VirtualShadowMapPageAccessCommon.ush:69-82`）；32 级是 Maho 方向光 Clipmap 的级数。建议在 `IVirtualShadowMap.h` 中引入明确的 `EVsmShadowType { Clipmap, LocalCube, LocalSpot }`，局部光的层号语义固定为 0..7，并单独描述页表布局。  
   若必须复用现有 `KVsmLevels = 32` 的缓冲区，最低成本方案是：局部光只使用 `level 0..7`，`VS_LEVELS` 仍为 32，但局部光的 `vsParent` 必须按 Mip 树语义（`page>>1`）走，而不是按方向光 Clipmap 的 `vsParent` 逻辑（含 `vMeta` 中按级的对称偏移）。**两种父级映射必须分开写**，否则会串页。
2. **6 个连续 VSM ID**：在 `FVsmBudget` 中新增 `LocalCubeFaces = 6`、`LocalSpotFaces = 1`；每个点光分配 6 个连续 slot（`base + face`），面索引保持 UE 或自定义的统一约定。现有 `KVsmTaskWords = 5` 的任务结构可按 VSM ID 索引到任务，无需改池。
3. **保留现有页表项布局**：`KVsmCommonGlsl.glsl` 已把 `LODOffset` 放在 bit20-25、`VS_DIRTY_DYNAMIC/STATIC` 在 bit26/27、`VS_REQUEST/ANCESTOR` 在 bit28/29、`VS_VALID/WRITE` 在 bit30/31；`vsResolveTap`（`KVsmProjectGlsl.glsl:49-73`）已实现 UE 的粗页回退重投影。**局部光采样可直接复用 `vsResolveTap`，不要新写一套回退。**
4. **页表规模建议**：按 UE，局部光每 VSM 的页表是 `128×128` 的 level0 + mip 尾，整体 `128×192`；若 Maho 维持每级独立页表数组，则每 VSM 页数 = Σ(128>>l)^2 = 21845，是方向光 32 级 Clipmap 表（32×16384）的约 1/24。建议在 `FVsmLocalLight` 记录 `PageTableBase` / `PageCountPerVSM`，与方向光分区域或分 buffer，避免把方向光的 32×128×128 表硬扩成 6 倍。
5. **CPU 投影数据**：建议新增 `FVsmLocalProjection`，至少包含：`LightType`、`LightRadius`、`LightSourceRadius`、`ResolutionLodBias`、`MinMipLevel`、`WorldToLight`、`PreShadowTranslation`、每面视图 / 投影（或等价的 Maho 灯轴基）、`PackedCullingViewId`。现有方向光的投影数据在一个 `vMeta` 中按级存 grid/scale/origin；局部光应按“灯 × 面”存，不要挤占方向光的 per-level 记录。
6. **单位换算（关键）**：Maho VSM 深度目前是“灯轴米制坐标”（`docs/RENDER_VIRTUAL_SHADOW_MAP.md` 与 `KVsmProjectGlsl.glsl` 顶部注释），不是 UE 的反 Z Clip 深度。移植时：
   - 不要照搬 `FReversedZPerspectiveMatrix` / `FShadowProjectionMatrix` 作为 Maho VSM 的深度编码；Maho 需要的是从点 / 方向投影到灯轴 UV + 米制深度的等价变换。  
   - UE 常量换米：`MinLightW = 0.1 cm = 0.001 m`；点光面 near = 1 cm = 0.01 m；far = `AttenuationRadius`（米）；PageDilation 0.05 是无量纲；NormalBias 公式里的 0.5 cm 换算后与 Maho 现有 `NormalBias/1000` 约定一致（见 `docs/RENDER_VIRTUAL_SHADOW_MAP.md` 的说明）。  
   - 若 Maho 仍使用设备 Z / 反 Z 深度，则保留 UE 的 `GreaterEqual` 比较方向与 `FShadowProjectionMatrix`；两种深度约定不能混用。
7. **标记**：复用 Maho 现有 light grid（`docs/RENDER_LIGHT_GRID.md`）；局部光标记需要半径剔除、Spot 锥角 `CosOuterCone` 剔除、背向剔除、`MinMipLevel` 保守值、0.05 页膨胀。`KVsmMarkGlsl.glsl` 已有方向光的请求 / 邻页标记框架，建议抽成 `vsMarkLocal`，不要在方向光函数里加分支到无法收敛的状态。
8. **采样**：先实现单点 `SampleLocal` 等价逻辑（面选择 → 投影 → `SampleVirtualShadowMap` → 深度比较 → 斜率 / normal bias）；再决定是否上 SMRT。UE 的局部光 SMRT 默认参数（7 射线 × 8 采样 / 斜率外推 0.05 / dither 2.0 / 最大斜率 50）可直接作为参数默认值，但 Maho 要按自己的性能预算决定是否默认开启。首次可只做 Point 模式作为正确性基线，单测锁定面选择、LOD 回退、深度比较与 bias。
9. **缓存**：复用现有 `KVsmPoolSlices = 2` 的静态 / 动态双切片与 LRU 逻辑；局部光缓存键至少要包含 `PreShadowTranslation`、`WorldToLight`、`LightRadius`、`bUseReceiverMask`。建议初期不做 UE 的远距灯时间片（`IsFullyCached` / `ScheduledFrameNumber`）与接收者掩码（R38 / R39 为 reference-only），只保留“移动灯 → 失效”“静态 / 动态分离”“页池溢出 → 粗 Mip”。
10. **降级**：`PropagateMappedMips` 的粗页回退语义（R12）与“采样无效返回未遮蔽”必须写进 Maho 的契约；`KVsmProjectGlsl.glsl` 已把无效页当 tap 失败处理。请明确：无映射 = 无阴影（不是全黑），并统计 overflow，避免上线后成为不可见缺陷。
11. **避免照搬**：Nanite 局部光 VSM 光栅、OnePass 投影的 packed shadow mask、`r.Shadow.Virtual.OnePassProjection.MaxLightsPerPixel`（`VirtualShadowMapArray.cpp:238-244`）的 4/8/16 灯打包、HairStrands、RectLight、Lumen / MegaLights、接收者掩码的 8×8 压缩（R38）。这些是 UE 的集成优化，Maho 初期没有对应底座。

### 6.2 前向半透明与 Single Layer Water 落地顺序

1. **在 Opaque 之后、后处理之前插入一个明确的 `ForwardTranslucentPass`**。UE 的顺序是：SLW → 深度替换 → 天空 / 雾 / 云 → 标准半透明（`DeferredShadingRenderer.cpp:3207-3231`、`3256`、`3305-3354`）。Maho 如果暂不实现 SLW，也建议先实现“标准半透明 — 深度只读 — premultiplied alpha”，并把雾作为半透明着色的一部分，而不是后处理统一加雾。
2. **深度状态**：`DepthRead`，测试条件在反 Z 下为 `GreaterEqual`（`RHIDefinitions.h:400`），不写深度；本报告中 UE 的 `TStaticDepthStencilState<false, CF_DepthNearOrEqual>`（`BasePassRendering.cpp:352-371`）是等价写法。Maho 若主深度是反 Z，必须用自己的枚举别名（`DepthNearOrEqual`），不要在多个 Shader 各写 `Greater`。
3. **混合**：实现 `PremultipliedAlpha = (One, InvSrcAlpha)`（`BasePassRendering.cpp:567`）、`Additive = (One, One)`（550）、`Modulate = (DestColor, Zero)`（556）；alpha 通道留作 separate translucency 的背景因子（`BasePassRendering.cpp:537-539` 注释）。如果 Maho 没有 separate translucency，可先只做 `PremultipliedAlpha`，但要保留 BlendMode 接口。
4. **排序**：`SortKey = (Priority << 48) | (bitInvertedFloatDistance << 16) | MeshId`；`Priority` 用 16 bit，距离用 `(BoundsOrigin - ViewOrigin).Size()`（或沿轴 / 投影 Z，按项目需要选择，`MeshDrawCommands.cpp:225-241`）；距离加 `TranslucencySortDistanceOffset`。稳定排序是必须的，不要把距离相同 / 优先级相同的物体交给不稳定排序（`MeshDrawCommands.cpp:255-259` 的位翻转与 `MeshId` 的组合意义）。没有 OIT 时不要启用 front-to-back。
5. **SLW 落地建议做成两阶段**：
   - 阶段 P1（预通道）：Opaque 后拷贝 `SceneColor` 与 `SceneDepth` 到 `SceneWithoutWater`，并在需要时运行水面深度预通道与折射掩码；拷贝深度降采样取最远（`SingleLayerWaterComposite.usf:678-686`）。
   - 阶段 P2（前向着色）：水体表面 Shader 读取 `SceneColorWithoutWater` / `SceneDepthWithoutWater` / `RefractionMask`，做折射、Beer-Lambert、Fresnel、内散射，最后以 premultiplied alpha 混入 SceneColor（`SingleLayerWaterRendering.cpp:1667-1668`）。
   - 如果 Maho 暂时没有 G-Buffer，可以像 UE 的 simple-shading 路径一样直接用 premultiplied alpha 混合（`SingleLayerWaterRendering.cpp:1887-1893`），但这样**不折射**；要实现折射，必须至少有一份可采样的 SceneColor 拷贝，因此 P1 的拷贝不能省。
6. **折射**：直接移植 `WaterRefract`（R22）与 `ComputeBufferUVDistortion`（R23）；需要保留：
   - 厚度衰减 `saturate((PixelSceneDepth - WaterDepth)/30)`（`SingleLayerWaterShading.ush:103`）；
   - 4 点深度保护与回退（R28，`SingleLayerWaterShading.ush:144-162`）；
   - 折射掩码 R8（R29）；
   - 保护带 0.55（`SingleLayerWaterRendering.cpp:1305-1311`）。
7. **光学**：`Extinction = Scattering + Absorption`、`T = exp(-Extinction * Depth)`、内散射 `Scattering*(1-T)/Extinction`（R25，`SingleLayerWaterShading.ush:234-239`）；Fresnel 用 `EnvBRDF` 并以 `(1 - EnvBrdf)` 分配给反射 / 透射（R27）。`ExtinctionCoeffSafe = max(Extinction, 1e-5)` 的除零保护必须保留（195）。
8. **雾 / AP**：
   - 对半透明直接复用现有的高度雾 / 体积雾实现；若 Maho 尚未有 Froxel 雾，至少先实现 `CalculateLineIntegralShared` + `GetExponentialHeightFog` 的解析高度雾（R31 / R32）。
   - 对水下场景先雾化 `SceneWithoutWater` 再让水体折射（`SingleLayerWaterRendering.cpp:1701-1705`、`FogRendering.cpp:591-646`）；这条顺序比雾公式本身更容易做错。
   - AP / 体积雾与半透明的耦合使用 over 组合 `(A.rgb + B.rgb*A.a, A.a*B.a)`（R33）；不要用线性插值代替。
   - 已有的 `docs/ue_distill/RenderSkyAtmosphereVolumetricFog_UE56_DISTILL.md` 应作为 AP / 体积雾的施工依据，本报告只锁定“半透明 / 水体上的应用顺序”。
9. **预通道位置**：`GetSingleLayerWaterDepthPrepassLocation` 允许 BasePass 前或后（`SingleLayerWaterRendering.cpp:260-275`）；Maho 默认放在 BasePass 后更简单，但要在文档里明确规定，并保证不写主深度或在替换时同步更新 SceneTextures 视图。
10. **验收**：
    - 半透明：用已知相机到两个半透明面（不同 SortPriority、不同距离）验证远到近与优先级覆盖；用 alpha=0.5 验证 premultiplied 混合；用深度测试验证半透明不写入深度、且被不透明物体遮挡；用 Separate Translucency 开关做等价对比。
    - 水体：用固定深度差 / 固定 extinction 的解析值验证 `T = exp(-σd)` 与内散射；用前景物体位于折射偏移目标处验证 4 点深度回退；用 `IOR=1` 验证无折射；用法线贴图强度变化验证折射强度单调性。
    - 雾：固定相机 / 表面深度验证解析雾线积分与 `over` 组合；打开体积雾验证 `VolumetricFogMaxDistance` 排除区不重复叠雾；水下视图验证“先雾后水”。
11. **不照搬**：Substrate 双瓣 / 多 BSDF、Nanite 水体、Lumen 反射、TSR / DLSS、OIT 排序像素、移动端 ES3.1 分支、HairStrands、体积云在 SLW 上的所有特例。Maho 不需要这些就能建立正确的单层水体物理与半透明合成；先做对单层、再做多光源 / 反射 / 后处理集成。

### 6.3 建议的测试与报告字段

- **局部光 VSM 测试**：
  - 6 个轴向 + 8 个对角点的 `GetCubeFace` 与采样面一致；
  - 点在近平面内 / 外、点在锥外、点在半径外：无阴影 / 被剔除；
  - 页表：给定 `MinMipLevel` 与物理页映射，`ShadowVirtualToPhysicalUV` 的 `LODOffset`、虚拟 / 物理 texel 与 UE 公式逐字对照；
  - 缺页：只映射粗 Mip，验证采样回退到粗 Mip 且 `MipLevel = LODOffset + MinMipLevel`；
  - 页池耗尽：不写映射，采样返回未遮蔽，overflow 计数增加；
  - 静态 / 动态：动态物体移动只让动态切片失效，静态切片保留；WPO 物件永远走动态；
  - NormalBias / 斜率偏置在 FOV、距离、法线变化下的数值与 UE 公式一致；
  - Point 射线跨面：起终点不同面时命中正确，单面时走快速路径。
- **半透明 / 水体测试**：
  - 深度比较方向（反 Z / 非反 Z）；
  - SortKey 位布局与远到近；Priority 覆盖；DistanceOffset；
  - Beer-Lambert / 内散射 / Fresnel 已知数值；
  - 折射前景 4 点回退与保护带；RefractionMask 打包；
  - 水下 / 水上切换；雾 over 组合的结合律；体积雾起始距离；
  - Separate Translucency 与直接渲染的像素对照。
- **报告字段建议**（延续 Maho 现有 VSM 报告风格）：在每帧 VSM 报告中新增 `LocalFaces`、`LocalSpotLights`、`LocalPageTablePages`、`LocalMinMip`、`LocalOverflowPages`；在 SLW 报告中新增 `WaterDepth`、`RefractionFallbackCount`、`ReflectionOpaque`、`WaterT`（平均透射率）、`FogOverCount`。这些字段能直接定位“面错 / 页池溢出 / 折射回退 / 雾顺序”四类常见缺陷。

### 6.4 与 Maho 现有约定的对齐

- Shader 仍按现有约定放在 `Plugins/**/Private/Shaders/*.glsl`，纯 GLSL、由构建生成头（R22）；本报告未修改任何业务文件。
- 现有 VSM 的页表 / 任务 / 报告词布局与 `KVsm` 常量已写在 `IVirtualShadowMap.h`；局部光扩展应新增常量而不是修改旧方向光字段，避免破坏已有报告与测试。
- 现有 VSM 深度为灯轴米制（`KVsmProjectGlsl.glsl` 顶部注释、`docs/RENDER_VIRTUAL_SHADOW_MAP.md`）；UE 的 VSM 深度为反 Z Clip 深度。这是**两套深度约定**：局部光 VSM 的移植应以 Maho 的灯轴米制为主，只移植 UE 的“局部光面 / Mip / 页表 / 斜率 / 射线的数学结构”；半透明与 SLW 则使用主场景设备深度，按项目约定（若反 Z，则 `GreaterEqual`）处理。不要把两套深度在同一 Shader 中混用而不做显式换算。

---

## 参考文件清单（只读）

- 局部光 VSM：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.{h,cpp}`、`VirtualShadowMapCacheManager.{h,cpp}`、`VirtualShadowMapProjection.{h,cpp}`、`Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp`、`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp`、`ShadowRendering.{h,cpp}`、`Engine/Source/Runtime/Engine/Private/Components/{PointLightComponent,SpotLightComponent}.cpp`、`Engine/Source/Runtime/Engine/Private/LocalLightSceneProxy.cpp`
- 局部光 Shader：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush`、`VirtualShadowMapProjectionSpot.ush`、`VirtualShadowMapProjectionStructs.ush`、`VirtualShadowMapPageAccessCommon.ush`、`VirtualShadowMapPageCacheCommon.ush`、`VirtualShadowMapPageMarking.usf`、`VirtualShadowMapPageManagement.usf`、`VirtualShadowMapPhysicalPageManagement.usf`、`VirtualShadowMapCacheInvalidation.ush`、`VirtualShadowMapCacheGPUInvalidation.usf`、`VirtualShadowMapProjectionFilter.ush`、`VirtualShadowMapProjection.usf`、`VirtualShadowMapSMRTTemplate.ush`、`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h`
- 半透明 / 水体：`Engine/Source/Runtime/Renderer/Private/SingleLayerWaterRendering.{h,cpp}`、`TranslucentRendering.{h,cpp}`、`BasePassRendering.cpp`、`MeshDrawCommands.cpp`、`FogRendering.cpp`、`DeferredShadingRenderer.cpp`、`Engine/Source/Runtime/Renderer/Public/MeshPassProcessor.h`、`Engine/Source/Runtime/RHI/Public/RHIDefinitions.h`
- 水体 Shader：`Engine/Shaders/Private/SingleLayerWater{Common,Shading}.ush`、`SingleLayerWaterComposite.usf`、`SingleLayerWaterRefractionCulling.usf`、`DistortionCommon.ush`、`Common.ush`、`HeightFogCommon.ush`、`SkyAtmosphereCommon.ush`、`BasePassPixelShader.usf`
- 数学：`Engine/Source/Runtime/Core/Public/Math/PerspectiveMatrix.h`、`Engine/Source/Runtime/Core/Public/Math/Matrix.inl`

（报告完）
