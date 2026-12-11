# VSM 页标记 / 物理页分配 / 缺页采样 —— UE 5.6 源码逐行蒸馏

> **定位**：回答 Maho 在室内厂房场景出现"硬边方块状错误阴影"时，UE 5.6 的虚拟阴影贴图（VSM）到底是**怎么标页、怎么分配物理页、缺页时怎么采样**的三段工业闭环。本文只做源码考古，**未修改 UE 目录任何文件、未修改 Maho 任何源码、未执行任何编译**。
>
> **只读语料库（仅这 3 个根）**
> - `Engine/Shaders`（含 `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h`）
> - `Engine/Source`
> - `Engine/Plugins`（本次全库 glob 对 `*VirtualShadowMap*` **零命中**，VSM 不在任何插件里）
>
> **证据标记**
> - `[原文]` = 直接引用的 UE 源码行；
> - `[读码推导]` = 由已引用的原语做代数/位运算推导得出的工程结论，**不是 UE 注释原话**；
> - `[Maho 对照]` = 与任务书描述的 Maho 现状的对照，不含 Maho 源码断言。
>
> **纪律**：本文每条结论后面都跟 `Engine/...:行号`。凡是 UE 5.6 **不存在**的符号，统一在「〇」节列成校正表 —— 按错误名字去 grep 会得到"UE 没有这个功能"的假结论。
>
> **章节编号说明**：任务书要求的 ⑦（对 Maho 清单）与 ⑧（风险与坑）在本文对应 **⑧** 与 **⑨**；本文多出的 **⑦** 是 E13/E14（方向光粗级别语义 + 室内场景判断题）的完整证据链，因为它同时依赖 ②③④⑤ 四章的机制，无法并入任何单章。十六个提问 → 章节的映射见下表：
>
> | 提问 | 章节 | 提问 | 章节 |
> |---|---|---|---|
> | A1 / A2 / A3 | ② | C7 / C8 / C9 | ④ ＋ ⑥ |
> | B4 / B5 / B6 | ③ | D10 / D11 / D12 | ⑤ |
> | E13 / E14 | ⑥（ZRangeScale）+ ⑦ | F15 / F16 | ⑧ |

---

## 〇、先校正 11 个会导致误判的符号 / 路径

| 任务书里的名字 | UE 5.6 真实符号或事实 | 证据 |
|---|---|---|
| `GeneratePageFlagsFromPixelsCS`（kernel 名） | **kernel 入口名是 `GeneratePageFlagsFromPixels`**；`GeneratePageFlagsFromPixelsCS` 只是 C++ 侧 `FGlobalShader` 类名，通过 `IMPLEMENT_GLOBAL_SHADER(..., "GeneratePageFlagsFromPixels", SF_Compute)` 绑定 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:446`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:934-975` |
| `MarkPageLocal` | **不存在**。局部光直接调 `MarkPage(...)`；froxel 路径调 `MarkPageFroxel(...)` | `VirtualShadowMapPageMarking.usf:742`、`:919`、`:182` |
| `VirtualShadowMapGetAllocatedPage` | **不存在**。只有名字相近但用途完全不同的 `VirtualShadowMapGetAllocatedPageRect()`（给 GPU 失效算矩形，不参与采样） | `VirtualShadowMapPageOverlap.ush:27`；`VirtualShadowMapCacheInvalidation.ush:108` |
| `VirtualShadowMapGetPageTableEntry` | **不存在**。读页表用 `ShadowGetPhysicalPage(FVSMPageOffset)` / `ShadowDecodePageTable(uint)` | `VirtualShadowMapPageAccessCommon.ush:256-270` |
| `VirtualShadowMapSample`（函数） | **不存在**。真实是一组：`SampleVirtualShadowMapLevel` / `SampleVirtualShadowMap` / `SampleVirtualShadowMapClipmap` / `SampleVirtualShadowMapDirectional` / `SampleVirtualShadowMapLocal` | `VirtualShadowMapProjectionCommon.ush:102,121,193,378,452` |
| `VirtualShadowMapGetClampedPage` / `GetAllocatedVirtualPage` | **不存在**。"向上找最近已分配页"不是采样期函数，而是**每帧一次的 GPU 传播 pass** `PropagateMappedMips`，结果写进页表 `LODOffset` 位段 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageManagement.usf:267-399`；`VirtualShadowMapArray.cpp:2463-2478` |
| `AllocatePhysicalPages` | **不存在**（`AllocateNewPageMappings` 是它的实际对应物） | `VirtualShadowMapPhysicalPageManagement.usf:417,607` |
| `VirtualShadowMapClearPageTable` / `VirtualShadowMapUpdatePageTable` | **不存在**。真实 kernel：`ClearPageTableCS`、`UpdatePhysicalPages`、`UpdatePhysicalPageAddresses`、`AllocateNewPageMappingsCS`、`GenerateHierarchicalPageFlags`、`PropagateMappedMips` | `VirtualShadowMapPhysicalPageManagement.usf:574,227,155,607`；`VirtualShadowMapPageManagement.usf:163,394` |
| `r.Shadow.Virtual.PageDilationBorderSize` | **不存在单一 CVar**。拆成两个：`r.Shadow.Virtual.PageDilationBorderSizeDirectional` = `0.05`、`r.Shadow.Virtual.PageDilationBorderSizeLocal` = `0.05` | `VirtualShadowMapArray.cpp:118-124`、`:151-157` |
| `UncachedPagePoolSize` | **不存在**。`Engine/Source/Runtime/Renderer` 与 `Engine/Shaders` 全量 grep 零命中。UE 5.6 用**单页 VSM**（`VSM_MAX_SINGLE_PAGE_SHADOW_MAPS = 1024*8`）+ 时间切片更新替代 | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:55`；`VirtualShadowMapPageAccessCommon.ush:54-57` |
| `VirtualMaxResolution` | 常量名是 `VSM_VIRTUAL_MAX_RESOLUTION_XY` = `VSM_LEVEL0_DIM_PAGES_XY * VSM_PAGE_SIZE` = `128 * 128` = **16384**；C++ 别名 `FVirtualShadowMap::VirtualMaxResolutionXY` | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:15-18`；`VirtualShadowMapArray.h:72-75` |

**任务书里"我自己发明的整层 Mip7 粗页兜底"与 UE 的对应关系（这是全文最重要的一条校正）**：UE 的 Mip7 粗页**只用于局部光 / distant light 的单一投影**（`VirtualShadowMapPageMarking.usf:999-1010`，`VSM_MAX_MIP_LEVELS-1 = 7`，页地址固定 `(0,0)`），**方向光 clipmap 的粗页标在 mip 0**（`VirtualShadowMapPageMarking.usf:974-997`）。方向光的"整层"语义不是 mip7，而是"**另一个 clipmap level（第 15~18 级）的 mip0 页**"。把 mip7 当成方向光兜底，是 Maho 方块阴影的第一个可疑根因。

---

## ① 总览与调用链

### 1.1 一张 ASCII 图（CPU 建投影 → GPU 标页 → GPU 分配 → GPU 光栅 → 采样）

```text
┌──────────────────────── CPU（RenderThread，每帧一次） ────────────────────────────┐
│ ShadowSceneRenderer                                                        │
│  · AddDirectionalLightShadow → FVirtualShadowMapClipmap::ctor              │
│      FirstLevel=6, LastLevel=22, FirstCoarse=15, LastCoarse=18            │
│      每级一个 VSM ID（clipmap level == 一个独立 VSM，只有 mip0）            │
│      ClipmapLevel / ClipmapLevelCountRemaining / ClipmapCornerRelativeOffset│
│  · AddLocalLightShadow → GetConservativeMipLevelLocal → MinMipLevel         │
│      distant light 判定 → Allocate(bSinglePage=true)                        │
│         ▼                                                                   │
│ FVirtualShadowMapArray::BuildPageAllocations（Array.cpp:1804-2575，14 段）    │
└───────────────────────────────────┬─────────────────────────────────────────┘
                                    ▼  RDG 单帧图
  ① InitPageRectBounds            （清零 RectBounds + 填满 4 条页链表计数）
  ② MarkCoarsePages               （每 VSM 一次：方向光 coarse level 中心 4 页 / 局部光 mip7 单页）
  ③ PruneLightGridCS              （把无 VSM 的灯从灯格剔除，distant light 排到尾部）
  ④ GeneratePageFlagsFromPixels   （逐像素：深度→世界位置→选 clipmap level / 局部光 mip+face→标页）
     GeneratePageFlagsFromFroxelsCS（可选：每 froxel 代表 8x8 像素，r.Shadow.Virtual.MarkPagesUseFroxels）
  ⑤ ClearPageTableCS              （PageTable / PageFlags / 请求 / 掩码全部清零）
  ⑥ UpdatePhysicalPages           （上一帧物理页 ↔ 本帧请求匹配；LRU/EMPTY/REQUESTED 重排）
  ⑦ PackAvailablePages + AppendPhysicalPageLists（前缀和打包可用页，EMPTY→AVAILABLE）
  ⑧ AllocateNewPageMappingsCS     （从 AVAILABLE 弹页 → 写 PageTable 编码 + PageFlags）
  ⑨ GenerateHierarchicalPageFlags （建 Hmip 层级页标志 + 层级 receiver mask，供剔除用）
  ⑩ PropagateMappedMips           （★ 缺页回退链：细页未映射 → 指向同位置更粗页，写 LODOffset）
  ⑪ SelectPagesToInitializeCS → InitializePhysicalPagesIndirectCS（间接 dispatch 清页/拷静态页）
                                    ▼
  ⑫ Nanite / 非 Nanite 页级光栅 → PhysicalPagePool（+ 每页 HZB）
     FVSMVisibleInstanceCmd 列表 + 5-uint 间接 draw args + 页级 HZB
                                    ▼
  ⑬ 采样：SampleVirtualShadowMapDirectional / Local
       页表查 (bAnyLODValid, LODOffset, PhysicalAddress) → 取 mip / clipmap level
       未映射 → 返回"全亮"（ShadowFactor = 1.0, bValid = false）
                                    ▼
  ⑭ FeedbackStatusCS → GPU message → CacheManager（页池压力 → GlobalResolutionLodBias 上扬）
```

### 1.2 BuildPageAllocations 的 14 段与行号对照（本报告的主干索引）

| # | 段 | 行号 | 本报告章节 |
|---|---|---|---|
| 1 | 投影数据 scatter 上传（`FVirtualShadowMapProjectionShaderData` per VSM slot） | `Array.cpp:1860-1887` | ④.1 |
| 2 | 页表尺寸/纹理分配（`AllocatePageTable`） | `Array.cpp:1922-1948` | ④.1 |
| 3 | 请求标志 + receiver mask 纹理创建与清零 | `Array.cpp:2005-2017` | ②.10 |
| 4 | DirtyPageFlags / PhysicalPageLists / RectBounds 分配 | `Array.cpp:2019-2031` | ④.2 |
| 5 | `InitPageRectBounds` | `Array.cpp:2033-2051` | ④.3 |
| 6 | `MarkCoarsePages`（**必须最先跑**） | `Array.cpp:2076-2101` | ③ |
| 7 | `PruneLightGridCS` | `Array.cpp:2103-2155` | ②.4 |
| 8 | `GeneratePageFlagsFromPixels` / `...FromFroxelsCS` | `Array.cpp:2157-2324` | ② |
| 9 | PageTable / PageFlags 分配 + 清零 | `Array.cpp:2328-2333` | ④.4 |
| 10 | `UpdatePhysicalPages` | `Array.cpp:2340-2392` | ④.4 |
| 11 | `PackAvailablePages` + `AppendPhysicalPageList(true)` | `Array.cpp:2394-2412` | ④.5 |
| 12 | `AllocateNewPageMappingsCS` | `Array.cpp:2414-2433` | ④.6 |
| 13 | `GenerateHierarchicalPageFlags` + `PropagateMappedMips` | `Array.cpp:2435-2478` | ④.7 / ⑤.1 |
| 14 | `SelectPagesToInitializeCS` + `InitializePhysicalPagesIndirectCS` + 反馈 + `AppendPhysicalPageList(false)` | `Array.cpp:2480-2569` | ④.8 |

### 1.3 关键资源清单（谁写、谁读）

| 资源 | 类型/形状 | 写者 | 读者 | 证据 |
|---|---|---|---|---|
| `PageRequestFlags` | `Texture2D<uint>`，与页表同形（R32_UINT，无 mip） | 标页 kernel（**普通 store，非原子**） | `UpdatePhysicalPages`、`AllocateNewPageMappings`、`GenerateHierarchicalPageFlags`、剔除 | `Array.cpp:2006-2007`；`VirtualShadowMapPageMarking.usf:70-74` |
| `PageReceiverMasks` | `Texture2D<uint>`，**2 倍分辨率**（`SampleStride=2`）+ 7 级 Hmip | 标页 kernel（`InterlockedOr`） | 层级构建、实例剔除、采样期 mip 选择 | `Array.cpp:2011-2012`；`PageMarking.usf:76-85` |
| `PageTable` | `Texture2D<uint>` R32_UINT，每 texel 一个页（32-bit ABI） | `UpdatePhysicalPages`、`AllocateNewPageMappings`、`PropagateMappedMips` | 采样期一切 | `Array.cpp:2328,2540`；`PageAccessCommon.ush:221-265` |
| `PageFlags` | `Texture2D<uint>` + `VSM_LOG2_PAGE_SIZE+1` = 8 级 Hmip | 标页 / 分配 / 层级 | 剔除、缓存判定、调试 | `Array.cpp:2330,2440-2452` |
| `PhysicalPageMetaData` | `StructuredBuffer<FPhysicalPageMetaData>`，`MaxPhysicalPages` 项 | 分配链 | 分配链、页初始化、HZB | `PageAccessCommon.ush:59-67`；`CacheManager.cpp:995` |
| `PhysicalPageLists` | `StructuredBuffer<int32>`，`4 * (MaxPhysicalPages+1)` | 分配链 | 分配链 | `Array.cpp:2024-2026`；`PhysicalPageManagement.usf:34-43` |
| `PhysicalPagePool` | `Texture2DArray<uint>`，`PhysicalPoolSize × ArraySize(1~3)` | 页级光栅、页初始化 | 采样（`VirtualShadowMap.PhysicalPagePool.Load`） | `Array.cpp:741-745`；`ProjectionCommon.ush:97-100` |

---

## ② 逐像素标页细节（A1 / A2 / A3）

### 2.1 线程映射：一个线程 = 1 个像素，跨 2 像素采样；一个 group = 8×8 线程 = 16×16 像素

```hlsl
// VirtualShadowMapPageMarking.usf:444-473
// Note: we use the tile size defined by the water as the group-size - this is needed because the tile mask testing code relies on the size being the same to scalarize efficiently.
[numthreads(SLW_TILE_SIZE_XY, SLW_TILE_SIZE_XY, 1)]
void GeneratePageFlagsFromPixels(
	uint3 InGroupId : SV_GroupID,
	uint  GroupIndex : SV_GroupIndex,
	uint3 GroupThreadId : SV_GroupThreadID,
	uint3 DispatchThreadId : SV_DispatchThreadID)
{
...
	const uint2 PixelLocalPos = DispatchThreadId.xy * PixelStride;
	const uint2 PixelPos = uint2(View.ViewRectMin.xy) + PixelLocalPos;

	if (any(PixelPos >= uint2(View.ViewRectMin.xy + View.ViewSizeAndInvSize.xy)))
	{
		return;
	}
```

- `SLW_TILE_SIZE_XY = (8U)` → **每 group 8×8 = 64 线程**（`Engine/Shaders/Shared/SingleLayerWaterDefinitions.h:10`）。
- `PixelStride` 是 uniform `uint2`（`PageMarking.usf:386`），C++ 侧默认 `(2,2)`：`r.Shadow.Virtual.PageMarkingPixelStrideX/Y` 默认 **2**（`VirtualShadowMapArray.cpp:383-396`），并 `Clamp(1,128)`（`Array.cpp:2191-2193`）。
- dispatch 尺寸：`StridedPixelSize = ceil(ViewRectSize / PixelStride)`，`GridSize = ceil(StridedPixelSize / SLW_TILE_SIZE_XY)`（`Array.cpp:2238-2240`），`FIntVector(GridSize.X, GridSize.Y, 1)`（`Array.cpp:2270`）。
- **[读码推导]** 默认配置下：每个线程处理 1 个像素，每 2×2 像素取 1 个 → 一个 64 线程 group 覆盖 16×16 像素区域，`PixelStride` 的语义是"跳采样"而不是"一线程多像素"。
- 任务书原文的 "512 个点 CPU 稀疏采样" 与 UE 的差别：UE 是 **GPU 全屏网格 + 每 2 像素一个点（标页 64 万点量级）**，并且除了"点"还有 §2.8 的页膨胀补边。点密度差 3 个数量级，这是方块边的直接来源之一。

### 2.2 从 SceneDepth 反投影得到 world position

```hlsl
// VirtualShadowMapPageMarking.usf:403-422
struct FPositionData
{
	float SceneDepth;
	float4 SvPosition;
	float3 TranslatedWorldPosition;
	float DeviceZ;
};

FPositionData InitPositionData(uint2 PixelPos, float DeviceZ, bool bIsValid)
{
	FPositionData Out = (FPositionData)0;
	if (bIsValid)
	{
		Out.DeviceZ = DeviceZ;
		Out.SceneDepth = ConvertFromDeviceZ(Out.DeviceZ);
		Out.SvPosition = float4(float2(PixelPos) + 0.5f, Out.DeviceZ, 1.0f);
		Out.TranslatedWorldPosition = SvPositionToTranslatedWorld(Out.SvPosition);
	}
	return Out;
}
```

- 深度来源：`DeviceZ = LookupDeviceZ(PixelPos)`（`PageMarking.usf:492`）。
- 有效性：`bIsValid = GBufferData.ShadingModelID != SHADINGMODELID_UNLIT`（`PageMarking.usf:505`，注释写明"Excluding unlit to avoid including processing sky dome"）；Substrate 路径用 `SubstratePixelHeader.IsSubstrateMaterial()`（`:498`）。三者全无效直接 `return`（`:591-594`）。
- 水面额外位置 `FPositionData Water`（`:598-600`）、半透前层额外位置 `FPositionData Translucency`（`:602-604`），各自独立标页（`:656-669`）。

### 2.3 方向光：该像素选哪个 clipmap level（含 LOD bias）

```hlsl
// VirtualShadowMapPageMarking.usf:49-53
int GetBiasedClipmapLevel(FVirtualShadowMapProjectionShaderData BaseProjectionData, float3 TranslatedWorldPosition, float ExtraBias)
{
	float BiasedLevel = CalcAbsoluteClipmapLevel(BaseProjectionData, TranslatedWorldPosition) + BaseProjectionData.ResolutionLodBias + VirtualShadowMap.GlobalResolutionLodBias + ExtraBias;
	return int(floor(BiasedLevel));
}
```

```hlsl
// VirtualShadowMapProjectionCommon.ush:15-21
float CalcAbsoluteClipmapLevel(FVirtualShadowMapProjectionShaderData BaseProjectionData, float3 TranslatedWorldPosition)
{
	float3 ViewToShadowTranslation = DFFastLocalSubtractDemote(BaseProjectionData.PreViewTranslation, PrimaryView.PreViewTranslation);
	float3 TranslatedWorldOrigin = -BaseProjectionData.ClipmapWorldOriginOffset + ViewToShadowTranslation;
	float DistanceToClipmapOrigin = length(TranslatedWorldPosition + TranslatedWorldOrigin);
	return log2(DistanceToClipmapOrigin);
}
```

**选级公式（[原文] 组合）**：

```
ClipmapLevel = floor( log2(|p - clipmapOrigin|) + ResolutionLodBias + GlobalResolutionLodBias + ExtraBias )
```

四项 bias 的来源：
1. `BaseProjectionData.ResolutionLodBias` —— per-light，由 `r.Shadow.Virtual.ResolutionLodBiasDirectional`（默认 **-0.5**，`VirtualShadowMapClipmap.cpp:29-34`）、moving 变体（默认 +0.5，`:36-42`）、以及"分辨率/视口宽度"自动项组成：`ResolutionLodBias = Interpolate(Static, Moving, LightMobilityFactor) + log2(LodScale)`，`LodScale = 0.5 / ProjScale.X * VirtualMaxResolutionXY / CameraViewportWidth`（`VirtualShadowMapClipmap.cpp:230-239`）。
2. `VirtualShadowMap.GlobalResolutionLodBias` —— 全局动态项，页池逼近上限时上扬，上限 `r.Shadow.Virtual.DynamicRes.MaxResolutionLodBias` = **2.0**（`VirtualShadowMapCacheManager.cpp:110-116, 706-763`）。
3. `ExtraBias` —— DOF 失焦降分辨率 `CalculateResolutionBiasFromDepthOfField`（`PageMarking.usf:425-438`，强度 `r.Shadow.Virtual.MaxDOFResolutionBias` 默认 1.0）、第一人称几何偏置 `FirstPersonPixelRequestBias`（默认 2.0，`Array.cpp:126-132`）。
4. `MinLevelClamp`（第一人称 `r.FirstPerson.Shadow.Virtual.Clipmap.RequestMinLevelClamp` 默认 8，`Array.cpp:134-140`）。

```hlsl
// VirtualShadowMapPageMarking.usf:144-158  —— 选级之后立刻变成"标哪一个 VSM 的 mip0 页"
void MarkPageClipmap(
	FVirtualShadowMapProjectionShaderData ProjectionData,
	bool bUsePageDilation, 
	float2 PageDilationOffset,
	float3 TranslatedWorldPosition,
	float ExtraBias = 0.0f,
	int MinLevelClamp = 0)
{
	const int ClipmapLevel = max(MinLevelClamp, GetBiasedClipmapLevel(ProjectionData, TranslatedWorldPosition, ExtraBias));
	int ClipmapIndex = max(0, ClipmapLevel - ProjectionData.ClipmapLevel);
	if (ClipmapIndex < ProjectionData.ClipmapLevelCountRemaining)
	{
		MarkPage(ProjectionData.VirtualShadowMapId + ClipmapIndex, 0, TranslatedWorldPosition, bUsePageDilation, PageDilationOffset);
	}
}
```

**关键事实**：`MarkPageClipmap` 里 mip 参数**硬编码 0**（`:156`）。因为"一个 clipmap level 就是一个独立 VSM，且只有 mip0"——`VirtualShadowMapPerPageDispatch.ush:67-70` 明确 `if (LightType == LIGHT_TYPE_DIRECTIONAL) MipLevelEnd = 1u;`，即方向光只遍历 mip0。

方向光调用点（含背面剔除、第一人称、水面/半透）：

```hlsl
// VirtualShadowMapPageMarking.usf:625-671（节选）
	// Directional lights
	{
		const bool bUsePageDilation = PageDilationBorderSizeDirectional > 0.0f;
		const float2 PageDilationOffset = PageDilationBorderSizeDirectional * PageDilationDither;

		for (uint Index = 0; Index < NumDirectionalLightSmInds; ++Index)
		{
			int VirtualShadowMapId = DirectionalLightIds[Index];
			...
			// Backface test if requested
			if (bBackfaceCull && IsBackfaceToDirectionalLight(WorldNormal, ProjectionData.LightDirection, ProjectionData.LightSourceRadius))
			{
				bMarkPrimary = false;
			}
			...
			if (bMarkPrimary)
			{
				MarkPageClipmap(ProjectionData, bUsePageDilation, PageDilationOffset, Primary.TranslatedWorldPosition, PrimaryExtraBias, PrimaryMinLevelClamp);
			}
```

### 2.4 局部光：mip 与 cube face 怎么算

```hlsl
// VirtualShadowMapPageMarking.usf:55-68
uint GetMipLevelLocal(FVirtualShadowMapProjectionShaderData ProjectionData, float3 TranslatedWorldPosition, float SceneDepth, /* >= 0 */ float ExtraBias = 0.0f)
{
	// If local lights are near the primary view the combined offset should be small
	float3 ViewToShadowTranslation = DFFastLocalSubtractDemote(ProjectionData.PreViewTranslation, PrimaryView.PreViewTranslation);
	float3 ShadowTranslatedWorldPosition = TranslatedWorldPosition + ViewToShadowTranslation;

	float Footprint = VirtualShadowMapCalcPixelFootprintLocal(ProjectionData, ShadowTranslatedWorldPosition, SceneDepth);
	return GetMipLevelLocal(Footprint, VirtualShadowMap.MipModeLocal, ProjectionData.ResolutionLodBias, VirtualShadowMap.GlobalResolutionLodBias, ExtraBias);
}
```

```hlsl
// VirtualShadowMapProjectionCommon.ush:33-55
float VirtualShadowMapCalcPixelFootprintLocal(...)
{
	float2 RadiusXY = 1.0f / (View.ViewSizeAndInvSize.xy * View.ViewToClip._m00_m11);
	float RadiusScreen = min(RadiusXY.x, RadiusXY.y);
	float DepthScale = SceneDepth * View.ViewToClip[2][3] + View.ViewToClip[3][3];
	float RadiusWorld = DepthScale * RadiusScreen;

	float4 ShadowUVz = mul(float4(ShadowTranslatedWorldPosition, 1.0f), ProjectionData.TranslatedWorldToShadowUVMatrix);
	float4 RadiusClipH = mul(float4(RadiusWorld, 0.0f, ShadowUVz.w, 1.0f), ProjectionData.ShadowViewToClipMatrix);
	float RadiusClip = abs(RadiusClipH.x / RadiusClipH.w);
	float Footprint = RadiusClip * float(2 * VSM_VIRTUAL_MAX_RESOLUTION_XY);   // 2 * 16384
	return Footprint;
}
```

```hlsl
// Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:136-155
inline uint GetMipLevelLocal(float Footprint, uint MipMode, float ShadowMapResolutionLodBias, float GlobalResolutionLodBias, float ExtraBias = 0.0f)
{
	float MipLevelFloat = log2(Footprint) + ShadowMapResolutionLodBias + GlobalResolutionLodBias + ExtraBias;
	uint MipLevel = uint(max(floor(MipLevelFloat), 0.0f));
	MipLevel = min(MipLevel, (VSM_MAX_MIP_LEVELS - 1U));    // 上限 7

	if (MipMode == 1) { MipLevel &= ~(1U); }                // 只用偶数 mip
	else if (MipMode == 2) { MipLevel |= 1U; }              // 只用奇数 mip
	return MipLevel;
}
```

cube face（point light 每面一个 VSM）：

```hlsl
// VirtualShadowMapPageMarking.usf:734-742
			int VirtualShadowMapId = LightData.Internal.VirtualShadowMapId;
			bool bSpotLight = GetLightSpotAngles(LightData).x > -2.0f;
			if( !bSpotLight )
			{
				VirtualShadowMapId += VirtualShadowMapGetCubeFace(-ToLight);
			}

			uint MipLevel = GetMipLevelLocal(VirtualShadowMapId, Primary.TranslatedWorldPosition, Primary.SceneDepth, LocalExtraBias);
			MarkPage(VirtualShadowMapId, MipLevel, Primary.TranslatedWorldPosition, bUsePageDilation, PageDilationOffset);
```

局部光循环前的**逐灯筛选**（缺任一条都会标错页）：灯格取灯 → `IsSinglePageVirtualShadowMap` 则 `break`（distant light 排在尾部，`PageMarking.usf:688-692`）→ 半径平方测试（`:696-701`）→ 聚光锥测试 `dot(ToLight, LightDir) < GetLightSpotAngles().x`（`:707-710`，注释"froxels are pretty coarse at times"）→ rect light 背面剔除（`:715-723`）→ 背面 `IsBackfaceToLocalLight`（`:727-733`）。

### 2.5 `MarkPage` 精确函数体（页坐标 + 膨胀 + mask）

```hlsl
// VirtualShadowMapPageMarking.usf:70-142（完整）
void MarkPageAddress(FVSMPageOffset PageOffset, uint Flags)
{
	// checkStructuredBufferAccessSlow(OutPageRequestFlags, PageOffset.GetResourceAddress());
	OutPageRequestFlags[PageOffset.GetResourceAddress()] = Flags;
}

void MarkPageReceiverMask(FVSMPageOffset PageOffset, uint2 VirtualAddress)
{
	// 8x8 address in the mask
	// 4x4 sub mask
	uint2 MaskAddress = (VirtualAddress >> (VSM_LOG2_PAGE_SIZE - VSM_LOG2_RECEIVER_MASK_SIZE)) & VSM_RECEIVER_MASK_SUBMASK;
	// 2x2 quadrant mask
	uint2 MaskQuadrant = (VirtualAddress >> (VSM_LOG2_PAGE_SIZE - 1u) & 1u);
	// atomic or the mask onto the approapriate sub-word
	InterlockedOr(OutPageReceiverMasks[PageOffset.GetResourceAddress() * 2u + MaskQuadrant], 1u << (MaskAddress.y * 4u + MaskAddress.x));
}

void MarkPage(uint VirtualShadowMapId, uint MipLevel, float3 TranslatedWorldPosition, bool bUsePageDilation, float2 PageDilationOffset)
{
	FVirtualShadowMapProjectionShaderData ProjectionData = GetVirtualShadowMapProjectionData(VirtualShadowMapId);

	// MarkPage (or mark pixel pages) should never run for a distant light.
	checkSlow(!IsSinglePageVirtualShadowMap(VirtualShadowMapId));

	float3 ViewToShadowTranslation = DFFastLocalSubtractDemote(ProjectionData.PreViewTranslation, PrimaryView.PreViewTranslation);
	float3 ShadowTranslatedWorldPosition = TranslatedWorldPosition + ViewToShadowTranslation;
	float4 ShadowUVz = mul(float4(ShadowTranslatedWorldPosition, 1.0f), ProjectionData.TranslatedWorldToShadowUVMatrix);
	ShadowUVz.xyz /= ShadowUVz.w;

	// Check overlap vs the shadow map space
	// NOTE: XY test not really needed anymore with the precise cone test in the caller, but we'll leave it for the moment
	bool bInClip = ShadowUVz.w > 0.0f && 
		all(and(ShadowUVz.xyz <= ShadowUVz.w,
				ShadowUVz.xyz >= float3(-ShadowUVz.ww, 0.0f)));
	if (!bInClip)
	{
		return;
	}
	// Normal pages marked through pixel processing are not "coarse" and should include "detail geometry" - i.e., all geometry
	uint Flags = VSM_FLAG_ALLOCATED | VSM_FLAG_DETAIL_GEOMETRY;

	uint MaxVirtualAddress = CalcLevelDimsTexels(MipLevel) - 1U;
	float2 VirtualAddressFloat = ShadowUVz.xy * CalcLevelDimsTexels(MipLevel);
	uint2 VirtualAddress = clamp(uint2(VirtualAddressFloat), 0U, MaxVirtualAddress);
	uint2 PageAddress = VirtualAddress >> VSM_LOG2_PAGE_SIZE;
	FVSMPageOffset PageOffset = CalcPageOffset(VirtualShadowMapId, MipLevel, PageAddress);
	MarkPageAddress(PageOffset, Flags);

	BRANCH
	if (VirtualShadowMap.bEnableReceiverMasks)
	{
		MarkPageReceiverMask(PageOffset, VirtualAddress);
	}

	// PageDilationBorderSize == 0 implies PageDilationOffset.xy == 0
	if (bUsePageDilation)
	{
		uint MaxPageAddress = MaxVirtualAddress >> VSM_LOG2_PAGE_SIZE;
		float2 PageAddressFloat = VirtualAddressFloat / float(VSM_PAGE_SIZE);
		uint2 PageAddress2 = clamp(uint2(PageAddressFloat + PageDilationOffset), 0U, MaxPageAddress);
		FVSMPageOffset PageOffset2 = CalcPageOffset(VirtualShadowMapId, MipLevel, PageAddress2);
		if (PageOffset2.GetPacked() != PageOffset.GetPacked())
		{
			MarkPageAddress(PageOffset2, Flags);
		}
		uint2 PageAddress3 = clamp(uint2(PageAddressFloat - PageDilationOffset), 0U, MaxPageAddress);
		FVSMPageOffset PageOffset3 = CalcPageOffset(VirtualShadowMapId, MipLevel, PageAddress3);
		if (PageOffset3.GetPacked() != PageOffset.GetPacked())
		{
			MarkPageAddress(PageOffset3, Flags);
		}
	}
}
```

**页坐标数学**（`VirtualShadowMapPageAccessCommon.ush`）：

```hlsl
// :195-199
FVSMPageOffset CalcPageOffset(uint VirtualShadowMapId, uint Level, uint2 PageAddress)
{
	FVirtualSMLevelOffset LevelOffset = CalcPageTableLevelOffset(VirtualShadowMapId, Level);
	return CalcPageOffset(LevelOffset, Level, PageAddress);
}
// :181-193 —— 全尺寸 VSM：页地址就是页内偏移；单页 VSM：整页摊在 (0,0)
FVSMPageOffset CalcPageOffset(FVirtualSMLevelOffset LevelOffset, uint Level, uint2 PageAddress)
{
	FVSMPageOffset Result;
	Result.TexelAddress = LevelOffset.LevelTexelOffset;
	if (!LevelOffset.bIsSinglePageSM)
	{
		Result.TexelAddress += CalcPageOffsetInFullLevel(Level, PageAddress);   // == PageAddress
	}
	return Result;
}
// :124-144 —— 每个 VSM 在页表纹理里的基址（按行打包，128 页宽）
FVirtualSMLevelOffset CalcPageTableLevelOffset(uint VirtualShadowMapId, uint MipLevel)
{
	...
	uint FullId = uint(VirtualShadowMapId - VSM_MAX_SINGLE_PAGE_SHADOW_MAPS) + 1u; 
	Result.LevelTexelOffset.y = (FullId >> VirtualShadowMap.PageTableRowShift) * VSM_PAGE_TABLE_TEX2D_SIZE_Y;
	Result.LevelTexelOffset.x = (FullId & VirtualShadowMap.PageTableRowMask) * VSM_PAGE_TABLE_TEX2D_SIZE_X;
	Result.LevelTexelOffset += CalcLevelOffsets(MipLevel);   // :84-97，mip tail 折行
}
// :69-82
uint CalcLog2LevelDimsPages(uint Level) { return VSM_LOG2_LEVEL0_DIM_PAGES_XY - Level; }
uint CalcLevelDimsPages(uint Level)     { return 1u << CalcLog2LevelDimsPages(Level); }
uint CalcLevelDimsTexels(uint Level)    { return uint(VSM_VIRTUAL_MAX_RESOLUTION_XY) >> Level; }
```

即 `虚拟分辨率(mip n) = 16384 >> n` 纹素，`页数(mip n) = 128 >> n`，页地址 `= texel >> 7`。

### 2.6 `PageDilationBorderSize` 膨胀到底几页

```hlsl
// VirtualShadowMapPageMarking.usf:606-612
	// Dither pattern for page dilation
	// We don't need to to check all 8 adjacent pages; as long as there's at least a single pixel near the edge
	// the adjacent one will get mapped. In practice only checking one diagonal seems to work fine and have minimal
	// overhead.
	const float2 PageDilationDither = float2(
		(GroupIndex & 1) ? 1.0f : -1.0f,
		(GroupIndex & 2) ? 1.0f : -1.0f);
```

- 默认值：`r.Shadow.Virtual.PageDilationBorderSizeDirectional = 0.05`、`...Local = 0.05`（`VirtualShadowMapArray.cpp:118-124`、`:151-157`）。
- 语义（CVar 注释原文）："If a screen pixel falls within this fraction of a page border for directional lights, the adacent page will also be mapped. Higher values can reduce page misses at screen edges or disocclusions, but increase total page counts."（`Array.cpp:121-122`）。
- **[读码推导] 膨胀量 = 1 页，方向由 group 内线程奇偶决定的对角 ±(1,1)**：`PageDilationOffset = BorderSize * dither`，加在**页地址（不是纹素地址）**上（`:128`），只有超过整数页边界时 `uint2()` 才会取到相邻页；因此 0.05 表示"像素落在页边 5% 以内（=128×0.05≈6.4 texel）才多标这一邻页"。两个候选（`:129`、`:135`）各自与主页比较 `GetPacked()` 去重（`:131-140`）。
- 抖动在 group 粒度（`GroupIndex & 1/2`，`:610-612`），froxel 路径用 `FroxelIndex & 1/2`（`:830-832`）。目的：让相邻 group 覆盖不同对角，整体等效于"四角都被覆盖"，避免每像素查 8 邻域。
- 膨胀页继承同样的 `Flags`（含 `VSM_FLAG_DETAIL_GEOMETRY`），即膨胀页是"正常精细页"，不是粗页（`:133`、`:139` 传的 `Flags` 来自 `:109`）。

### 2.7 receiver mask 的 4×4 子页位图怎么写、为什么要 mask

**写（像素路径）**：见 §2.5 `MarkPageReceiverMask`（`PageMarking.usf:76-85`）。
- `VSM_LOG2_PAGE_SIZE = 7`、`VSM_LOG2_RECEIVER_MASK_SIZE = 3`、`VSM_RECEIVER_MASK_SUBMASK = (8-1)>>1 = 3`（`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:11,22-25`）→ 每页掩码是 **4×4 子页网格 + 位 6 选 x 半区字**，每字 16 bit，位索引 `y*4+x`，`InterlockedOr` 累加。
- 掩码纹理是**页表的 2 倍分辨率**（`AllocatePageTable(true, PF_R32_UINT, "...PageReceiverMasks", 2u)`，`Array.cpp:2011`），并且带 `VSM_LOG2_PAGE_SIZE+SampleStride/2` 级 Hmip（`Array.cpp:1946`）。

**写（froxel 路径，一次 OR 一个矩形）**：

```hlsl
// VirtualShadowMapPageMarking.usf:263-290
	BRANCH
	if (VirtualShadowMap.bEnableReceiverMasks)
	{
		// Rect in 2x page space storing 4x4 masks in each uint
		uint4 MaskFPRect = uint4(Rect.Pixels) >> (VSM_LOG2_PAGE_SIZE - 1u);
		// Rect in mask space (8x8 per page)
		uint4 MaskRect = uint4(Rect.Pixels) >> (VSM_LOG2_PAGE_SIZE - VSM_LOG2_RECEIVER_MASK_SIZE);
		for (uint y = MaskFPRect.y; y <= MaskFPRect.w; ++y)
		{
			for (uint x = MaskFPRect.x; x <= MaskFPRect.z; ++x)
			{
				uint2 SubMaskOffset = uint2(x, y);
				// clip the mask rect to the current 4x4
				uint2 LocalMaskMin = clamp(int2(MaskRect.xy) - int2(SubMaskOffset * 4), 0, 3);
				uint2 LocalMaskMax = clamp(int2(MaskRect.zw) - int2(SubMaskOffset * 4), 0, 3);
				uint LocalRectMask = MakeMask4x4(LocalMaskMin, LocalMaskMax);
				if (LocalRectMask != 0u)
				{
					uint2 SubMaskAddress = PageTableLevelOffset.LevelTexelOffset * 2u + uint2(x, y);
					InterlockedOr(OutPageReceiverMasks[SubMaskAddress], LocalRectMask);
				}
			}
		}
	}
```

`MakeMask4x4`（`:168-179`）用 `BitFieldMaskU32` 把 [Min,Max] 矩形压成 16 位掩码：`XMask * RowMult`，`RowMult = 0x1111 & YMask`。

**层级化**：`GenerateHierarchicalPageFlags` 里 8×8 → 4×4 → 2×2 逐级 `InterlockedOr`：

```hlsl
// VirtualShadowMapPageManagement.usf:238-261
		BRANCH
		if (VirtualShadowMap.bEnableReceiverMasks)
		{
			uint2 MaskAddress = GlobalPageTableEntryIndex.GetResourceAddress() * 2u;
			// 1. load 2x2 mask from level 0
			uint4 Mask8x8 = GatherReceiverMask(MaskAddress);
			//   construct 4x4 mask
			uint Mask4x4 = MipMask8x8(Mask8x8);
			//   Store back
			MaskAddress = MaskAddress >> 1u;
			uint PreviousMask4x4 = 0u;
			InterlockedOr(OutPageReceiverMaskMips_0[MaskAddress], Mask4x4, PreviousMask4x4);
			// 2. propagate upwards ...
			ProcessMaskMip4x4(OutPageReceiverMaskMips_1, Mask4x4, MaskAddress);
			... 直到 _6
```

`MipMask8x8`/`MipMask8x4`/`MipMask4x4` 是纯位运算的 2x2 折叠（`PageManagement.usf:56-107`，注释里画了位图）。

**为什么要 mask（UE 原文给出的两个理由）**：

1. **剔除效率**：`r.Shadow.Virtual.UseReceiverMaskDirectional` 注释 "Use receiver page masks with directional lights. This enables much more effective culling especially at lower resolutions."（`VirtualShadowMapClipmap.cpp:145-150`，默认 **0/关闭**）。
2. **采样期 mip 必须与标页一致**（这条直接决定漏光）：

```hlsl
// VirtualShadowMapProjectionCommon.ush:476-484
	// When using receiver mask, we also must compute the base mip level to use
	// We cannot use greedy mip selection in this case since the higher res mips may not have the rendered
	// geometry that covers the requested mask at this receiver. We must use a similar-or-lower mip than the
	// one that we marked.
	uint MipLevel = 0;
	if (SceneDepth >= 0.0f)
	{
		MipLevel = VirtualShadowMapGetMipLevelLocalFromReceiver(ProjectionData, ShadowTranslatedWorldPosition, SceneDepth);
	}
```

启用掩码后，实例是否被画进某页由掩码决定（`OverlapsAnyValidPage(..., bDetailGeometry)`，`VirtualShadowMapPageOverlap.ush:78-106`；小实例阈值见 `:344-370`）。掩码未置位的页，其内容**不完整**，采样时若贪心取最细 mip 就会读到"没画过的 0 深度"→ 全亮漏光。所以 UE 用"接收者深度算 mip"强制对齐。

### 2.8 标页 kernel 的输出是什么，后续谁消费

**输出（2 张 UAV 纹理，没有独立 request 队列、没有 atomic page request list）**：

```hlsl
// VirtualShadowMapPageMarking.usf:32-35
// Flags generated by per-pixel pass to determine which pages are required to provide shadow for the visible geometry
RWTexture2D<uint> OutPageRequestFlags;
RWTexture2D<uint> OutPageReceiverMasks;
StructuredBuffer<int> DirectionalLightIds;
```

`OutPageRequestFlags` 的形状与 `PageTable` **完全相同**（同一套 `CalcPageOffset`、`VSM_PAGE_TABLE_TEX2D_SIZE_X/Y` 布局），每个 texel 对应一个虚拟页。写入是**普通 store**：

```hlsl
// VirtualShadowMapPageMarking.usf:70-74
void MarkPageAddress(FVSMPageOffset PageOffset, uint Flags)
{
	OutPageRequestFlags[PageOffset.GetResourceAddress()] = Flags;
}
```

**为什么不用原子**（UE 原文）：

```cpp
// VirtualShadowMapArray.cpp:2077-2081
			// Mark coarse pages
			// NOTE: Must do this *first*. In the case where bIncludeNonNaniteGeometry is false we need to ensure that the request
			// can be over-written by any pixel pages that *do* want Non-Nanite geometry. We avoid writing with atomics since that
			// is much slower.
			// Because of this we also cannot overlap this pass with the following ones.
```

→ **粗页先写，像素页后写覆盖**；这也解释了为什么 `MarkCoarsePages` 必须排在 `GeneratePageFlagsFromPixels` 之前，且两者不能并行（`Array.cpp:2082-2101` 与 `:2158-2270` 的顺序是硬约束）。

**消费者（按顺序）**：

| 消费者 | 用途 | 证据 |
|---|---|---|
| `UpdatePhysicalPages` | 判断"上一帧已有的物理页本帧是否仍被请求" | `VirtualShadowMapPhysicalPageManagement.usf:272-274` |
| `AllocateNewPageMappings` | 给新请求的页弹物理页并写页表 | `:417-477` |
| `GenerateHierarchicalPageFlags` | 建 Hmip 层级页标志/掩码/页矩形 | `VirtualShadowMapPageManagement.usf:184-263` |
| `OverlapsAnyValidPage`（实例剔除） | 实例是否与"已标页"重叠 | `VirtualShadowMapPageOverlap.ush:78-106` |
| `VirtualShadowMapGetPageFlag` | 缓存/失效判定 | `VirtualShadowMapPageAccessCommon.ush:272-275` |
| GPU 失效 | 把 invalidation 直接 OR 进请求标志 | `VirtualShadowMapCacheInvalidation.ush:140` |

### 2.9 froxel 变体（可选替代路径，`r.Shadow.Virtual.MarkPagesUseFroxels` 默认 1，`Array.cpp:56-62`）

`GeneratePageFlagsFromFroxelsCS`（`PageMarking.usf:776-922`）：每线程一个 froxel，一个 froxel 代表 8×8 像素（CVar 注释 "Is approximate as it only marks the center of each froxel representing 8x8 pixels."，`Array.cpp:60`）。它调 `MarkPageClipmapFroxel` → `MarkPageFroxel`（`:182-291`），后者用 **froxel 的世界 AABB（`FFroxelViewBounds`）做 frustum cull → 屏空间矩形 → 逐页标 + 逐 4×4 掩码 OR**：

```hlsl
// VirtualShadowMapPageMarking.usf:211-261（节选）
	FFrustumCullData Cull = BoxCullFrustum(...);
	if (!Cull.bIsVisible) { return; }
	FScreenRect Rect = GetScreenRect(int4(0, 0, VSM_VIRTUAL_MAX_RESOLUTION_XY >> MipLevel, VSM_VIRTUAL_MAX_RESOLUTION_XY >> MipLevel), Cull, 4);
	uint4 RectPages = uint4(Rect.Pixels) >> VSM_LOG2_PAGE_SIZE;
	...
	for (uint y = RectPages.y; y <= RectPages.w; ++y)
		for (uint x = RectPages.x; x <= RectPages.z; ++x)
		{
			FVSMPageOffset PageFlagOffset = CalcPageOffset(PageTableLevelOffset, MipLevel, uint2(x, y));
			MarkPageAddress(PageFlagOffset, Flags);
		}
```

**[Maho 对照]** 对 Maho 最有价值的是这条 froxel 路径：它标的是**矩形覆盖**（可能会标多）而不是稀疏点，天然抗"点之间漏页"。若 Maho 暂不做 froxel，退化方案是"点 + 3×3 或 5×5 邻域"，等价于把 UE 的 `PageDilationBorderSize` 从 1 页放大到 N 页（代价：页数线性上升）。

---

## ③ 粗页机制（B4 / B5 / B6）

### 3.1 `MarkCoarsePages` 完整语义（`VirtualShadowMapPageMarking.usf:926-1011`）

```hlsl
// :926-1011（完整）
uint bMarkCoarsePagesLocal;
uint bIncludeNonNaniteGeometry;

void MarkFullPageReceiverMask(FVSMPageOffset PageOffset)
{
	// atomic or the mask onto the approapriate sub-word
	OutPageReceiverMasks[PageOffset.GetResourceAddress() * 2u + uint2(0,0)] = 0xFFFFu;
	OutPageReceiverMasks[PageOffset.GetResourceAddress() * 2u + uint2(1,0)] = 0xFFFFu;
	OutPageReceiverMasks[PageOffset.GetResourceAddress() * 2u + uint2(0,1)] = 0xFFFFu;
	OutPageReceiverMasks[PageOffset.GetResourceAddress() * 2u + uint2(1,1)] = 0xFFFFu;
}

[numthreads(VSM_DEFAULT_CS_GROUP_X, 1, 1)]
void MarkCoarsePages(uint DispatchThreadId : SV_DispatchThreadID)
{
	// Remap thread ID [0..NumShadowMaps) to full / single page ranges.
	uint VirtualShadowMapId = DispatchThreadId;
	if (VirtualShadowMapId < VirtualShadowMap.NumFullShadowMaps)
	{
		VirtualShadowMapId += VSM_MAX_SINGLE_PAGE_SHADOW_MAPS;
	}
	else
	{
		VirtualShadowMapId -= VirtualShadowMap.NumFullShadowMaps;
		if (VirtualShadowMapId >= VirtualShadowMap.NumSinglePageShadowMaps)
		{
			return;
		}
	}

	FVirtualShadowMapProjectionShaderData ProjectionData = GetVirtualShadowMapProjectionData(VirtualShadowMapId);
		
	// NOTE: Coarse pages are very large and tend to get invalidated a lot due to anything in the scene moving
	// Rendering non-nanite geometry into these pages can be very expensive and thus isn't always desirable.
	uint Flags = VSM_FLAG_ALLOCATED;
				
	if (ProjectionData.bUnreferenced)
	{
		// Don't mark any pages for lights not referenced this render
	}
	else if (ProjectionData.LightType == LIGHT_TYPE_DIRECTIONAL)
	{
		// Idea here is the clipmaps already cover supersets of lower levels
		// Thus to get coarser pages we can just mark the center page(s) offset by a level/LOD bias
		// The limit on how far dense data goes out from the camera then becomes the world space size of the marked page(s) on the coarses clipmap
		// We could of course mark a broader set of pages in the coarses clipmap level, but the effective radius
		// even from just marking a single one is usually already large enough for the systems that need this
		// data (volumetric fog, translucent light volume).
		if (ProjectionData.bIsCoarseClipLevel)
		{
			// TODO: Optimize this... can be boiled down to be just in terms of the snap offsets
			float3 OriginTranslatedWorld = ProjectionData.ClipmapWorldOriginOffset;
			float4 ShadowUVz = mul(float4(OriginTranslatedWorld, 1.0f), ProjectionData.TranslatedWorldToShadowUVMatrix);
			float2 VirtualTexelAddressFloat = ShadowUVz.xy * float(CalcLevelDimsTexels(0));
			float2 PageAddressFloat = VirtualTexelAddressFloat * float(1.0f / VSM_PAGE_SIZE);
			// NOTE: Page addresses round down/truncate normally, so grab the surrounding 4
			int4 PageAddressLowHigh = int4(floor(PageAddressFloat - 0.5f), ceil(PageAddressFloat - 0.5f));

			MarkPageAddress(CalcPageOffset(VirtualShadowMapId, 0, PageAddressLowHigh.xy), Flags);
			MarkPageAddress(CalcPageOffset(VirtualShadowMapId, 0, PageAddressLowHigh.xw), Flags);
			MarkPageAddress(CalcPageOffset(VirtualShadowMapId, 0, PageAddressLowHigh.zy), Flags);
			MarkPageAddress(CalcPageOffset(VirtualShadowMapId, 0, PageAddressLowHigh.zw), Flags);

			BRANCH
			if (VirtualShadowMap.bEnableReceiverMasks)
			{
				MarkFullPageReceiverMask(CalcPageOffset(VirtualShadowMapId, 0, PageAddressLowHigh.xy));
				MarkFullPageReceiverMask(CalcPageOffset(VirtualShadowMapId, 0, PageAddressLowHigh.xw));
				MarkFullPageReceiverMask(CalcPageOffset(VirtualShadowMapId, 0, PageAddressLowHigh.zy));
				MarkFullPageReceiverMask(CalcPageOffset(VirtualShadowMapId, 0, PageAddressLowHigh.zw));
			}
		}
	}
	// Note: always mark last mip for "distant" light
	else if (bMarkCoarsePagesLocal != 0U || IsSinglePageVirtualShadowMap(VirtualShadowMapId))
	{
		// Mark last mip
		FVSMPageOffset PageOffset = CalcPageOffset(VirtualShadowMapId, VSM_MAX_MIP_LEVELS - 1, uint2(0, 0));
		MarkPageAddress(PageOffset, Flags);
		BRANCH
		if (VirtualShadowMap.bEnableReceiverMasks)
		{
			MarkFullPageReceiverMask(PageOffset);
		}
	}
}
```

**逐条回答 B4**：

- **给哪些 projection 标**：遍历**全部** shadow map（full + single-page；线程 ID 先按 `NumFullShadowMaps` 重映射到 `[VSM_MAX_SINGLE_PAGE_SHADOW_MAPS, ...)` 与 `[0, NumSinglePageShadowMaps)` 两段，`:942-954`）。但只有 `bIsCoarseClipLevel` 的方向光、以及（`bMarkCoarsePagesLocal` 打开 或 本身是单页 VSM 的）局部光/distant light 实际标页（`:962-1010`）。
- **标在哪个 mip**：
  - 方向光 → **mip 0**（`:984-987` 硬编码 `CalcPageOffset(VirtualShadowMapId, 0, ...)`）。**不是 mip7，也不是 `MaxMipLevels-1`**。
  - 局部光 / 单页 VSM → **`VSM_MAX_MIP_LEVELS - 1` = 7**，页地址固定 `(0,0)`（`:1003`）。
- **方向光只给哪些 clipmap level**：`bIsCoarseClipLevel` 由 CPU 侧置位：
  ```cpp
  // VirtualShadowMapClipmap.cpp:548-556
  	if (Config.FirstCoarseLevel >= 0)
  	{
  		if ((ClipmapLevel >= Config.FirstCoarseLevel && ClipmapLevel <= Config.LastCoarseLevel)
  			// Always mark coarse pages in the last level for clouds/skyatmosphere
  			|| 	ClipmapLevelCountRemaining == 1)
  		{
  			Data.Flags |= VSM_PROJ_FLAG_IS_COARSE_CLIP_LEVEL;
  		}
  	}
  ```
  默认 `FirstCoarseLevel = 15`、`LastCoarseLevel = 18`（`VirtualShadowMapClipmap.cpp:57-69`），**外加"最后一个 level 永远算 coarse"**（为云/大气）。`Config.FirstCoarseLevel` 在 `r.Shadow.Virtual.MarkCoarsePagesDirectional = 0` 时被设成 -1，即整条路径关闭（`VirtualShadowMapClipmap.cpp:174-175`、`:129-135`）。
- **标几页**：方向光 coarse level **4 页**（以 `ClipmapWorldOriginOffset` 投影为中心的 floor/ceil ±0.5 四角，`:977-987`，注释 "Page addresses round down/truncate normally, so grab the surrounding 4"）。局部光 **1 页**（mip7 的 (0,0)，`:1003`）。
- **局部光是否也标**：是，由 `r.Shadow.Virtual.MarkCoarsePagesLocal`（默认 **1**，`VirtualShadowMapArray.cpp:176-182`）控制，`bMarkCoarsePagesLocal` 由 C++ 传入（`Array.cpp:2082,2089`）。
- **`bIncludeNonNaniteGeometry` 在本 kernel 里没用到**：`PassParameters->bIncludeNonNaniteGeometry`（`Array.cpp:2090`）虽然传了，但 `MarkCoarsePages` 里标页用的 `Flags = VSM_FLAG_ALLOCATED`（`:960`）**不含 `VSM_FLAG_DETAIL_GEOMETRY`** —— 这才是"非 Nanite/细节几何不进粗页"的真正机制（配合 `OverlapsAnyValidPage` 的 `bDetailGeometry` 过滤与 `CoarsePagePixelThreshold*` 阈值，`VirtualShadowMapPageOverlap.ush:78-106, 344-370`）。**[读码推导]** 该 uniform 在本 kernel 里是冗余的；真正生效的是 `Flags` 缺 DETAIL 位。

### 3.2 粗页的 receiver mask：为什么写满

`MarkFullPageReceiverMask`（`:929-936`）把该页对应的 **4 个掩码字全部写 `0xFFFF`**（不是 `InterlockedOr`，是直接 store）。原因链：
- 掩码的语义是"这一页里哪些 4×4 子块有接收者"（§2.7）。
- 粗页是"全场景兜底页"，**整个页都可能被采样**（尤其被体雾/半透光的体积采样，见 §3.3 注释），若只标部分子块，剔除阶段会认为其余子块"没人要"而漏画几何 → 采样到 0 深度 → 全亮漏光。
- 因此粗页必须声明"整页都是接收者"。**[读码推导]** 这是"粗页 = 保守全覆盖"的体现，与"精细页 = 精确覆盖"相反。

### 3.3 如果没有粗页会发生什么（UE 注释怎么说）

1. **CVar 描述就是需求文档**：
   - 方向光：`"Marks coarse pages in directional light virtual shadow maps so that low resolution data is available everywhere."`（`VirtualShadowMapClipmap.cpp:132-133`）
   - 局部光：`"Marks coarse pages in local light virtual shadow maps so that low resolution data is available everywhere."`（`VirtualShadowMapArray.cpp:179-180`）
   - 两者都补一句：`"Ability to disable is primarily for profiling and debugging."` → **生产环境必须开**。
2. **谁需要粗页**（唯一明确点名的消费方）：`"the systems that need this data (volumetric fog, translucent light volume)"`（`PageMarking.usf:972-973`）。即：**不是不透明像素的主路径**，而是"没有屏幕像素去标页的体采样点"。这解释了为什么"只标 1~4 页"就够。
3. **粗页的代价（UE 明说的坑）**：`"NOTE: Coarse pages are very large and tend to get invalidated a lot due to anything in the scene moving. Rendering non-nanite geometry into these pages can be very expensive and thus isn't always desirable."`（`PageMarking.usf:958-959`）。
4. **没有粗页时的行为**：采样期等价于"该位置没有任何 mapped page" → 返回全亮（`VirtualShadowMapProjectionCommon.ush:350-362` + `:524`，详见 §5）。
5. **粗页也不能解决"页池耗尽"**：`"We end up here if we're out of physical pages, this means some parts get no physical backing provided. Post this error condition back to the host somehow!"`（`VirtualShadowMapPhysicalPageManagement.usf:467-471`）。

---

## ④ 物理页分配与页表重建（C7 / C8）

### 4.1 数据流总述（GPU 标页结果 → 物理页 → 页表 → 间接参数）

```text
标页 kernel（§2）
   │  PageRequestFlags[texel-of-page] = VSM_FLAG_ALLOCATED[|DETAIL]
   │  PageReceiverMasks[2x texel]      |= 4x4 子页位（原子）
   ▼
UpdatePhysicalPages（256 线程/kernel，一次性覆盖 MaxPhysicalPages）
   │  拿上一帧 PhysicalPageMetaData[i] → 经 NextVirtualShadowMapData 重映射 clipmap 平移
   │  读本帧 PageRequestFlags → 命中则保持"缓存"，否则进 EMPTY
   │  写 PageTable/PageFlags（缓存页）+ 4 条页链表重排
   ▼
PackAvailablePages（单 group 1024 线程前缀和）→ AVAILABLE 列表压实
AppendPhysicalPageLists（EMPTY→AVAILABLE 拷贝；第二批只更新计数）
   ▼
AllocateNewPageMappingsCS（逐页 dispatch：每 VSM 每 mip 的页）
   │  仅处理 PageRequestFlags != 0 且 PageFlags==0（本帧还没映射）
   │  PopPhysicalPageList(AVAILABLE) → 拿到物理页索引（可能为 -1 = 池满）
   │  写 PageTable = ShadowEncodePageTable(物理页坐标, bValidForRendering=true)
   │  写 PageFlags = ALLOCATED | DYNAMIC_UNCACHED | STATIC_UNCACHED | DETAIL?
   │  写 PhysicalPageMetaData[i] = {Flags, 帧号, VSM ID, mip, page}
   ▼
GenerateHierarchicalPageFlags（每物理页一线程）→ PageFlags Hmip + 掩码 Hmip + RectBounds
PropagateMappedMips（逐页 dispatch）→ ★ 写 LODOffset（缺页回退链）
   ▼
SelectPagesToInitializeCS → EmitPageToProcess → 间接 dispatch args
InitializePhysicalPagesIndirectCS → 清页 / 从静态页拷贝
   ▼
Nanite / 非 Nanite 页级光栅：FVSMVisibleInstanceCmd + 5-uint 间接 draw args + 页级 HZB
```

### 4.2 四条页链表（唯一的状态机）

```hlsl
// VirtualShadowMapPhysicalPageManagement.usf:29-43
// A series of lists used to track various page states (free, used)
// Each list is MaxPhysicalPages + 1 uint counter
RWStructuredBuffer<int> OutPhysicalPageLists;

// Stores available pages (i.e. ones not used this frame) for allocation in LRU order
#define PHYSICAL_PAGE_LIST_LRU 0
// Packed available list
// Pages invalidated this frame will be added to the end. Allocations come from the end.
#define PHYSICAL_PAGE_LIST_AVAILABLE 1
// Stores invalidated/empty pages temporarily before they are re-added to the AVAILABLE list
#define PHYSICAL_PAGE_LIST_EMPTY 2
// Stores pages requested/used this frame, not available for allocation
#define PHYSICAL_PAGE_LIST_REQUESTED 3
// Number of page lists
#define PHYSICAL_PAGE_LIST_COUNT 4
```

- 计数器是每条链表的**最后一个元素**（`:45-69`），`Push`/`Pop` 用 **wave 级原子**（`WaveInterlockedAddScalar_`，`:76`、`:96`）。`Pop` 从尾部取，所以"最近被 invalidate 的页优先被复用"（`:36` 注释："Pages invalidated this frame will be added to the end. Allocations come from the end."）。
- C++ 侧同步分配：`PhysicalPageListsCount = 4`、`ItemsPerPhysicalPageList = MaxPhysicalPages + 1`（`VirtualShadowMapArray.cpp:2023-2026`）。
- 溢出保护：`PushPhysicalPageList` 检查 `Offset < MaxPhysicalPages`，否则返回 false（`:78-86`，注释 "We have to guard against overflow as it will overwrite the counter and potentially into other lists"）。

### 4.3 逐 kernel 说明

| kernel | 行号 | 职责（源码注释/行为） |
|---|---|---|
| `InitPageRectBounds` | `:116-144` | 清零 `Uncached/AllocatedPageRectBounds`；把 4 条链表计数置为"LRU 满、其余空"（`:138-142`） |
| `UpdatePhysicalPageAddresses` | `:154-220` | 跨帧映射：`PrevMetaData` → `NextVirtualShadowMapData[PrevId].NextVirtualShadowMapId` + `PageAddressOffset`（clipmap 平移），越界则丢弃（`:176-199`）；保留 invalidation flags（`:204-213`） |
| `UpdatePhysicalPages` | `:226-415` | **核心状态机**：本帧是否被再次请求 → 缓存/失效/入 REQUESTED 或 EMPTY；维护 LRU 顺序（`:413-414`） |
| `AllocateNewPageMappings` | `:417-477` | 弹可用页、清旧映射（`:439-449`）、写新页表（`:455-456`）；池满走空分支（`:467-474`） |
| `ClearPageTableCS` | `:574-579` | 页表/标志/掩码清零（含 Hmip，`SampleStride==2` 时 2×2 展开，`:523-545`） |
| `AllocateNewPageMappingsCS` | `:607-612` | 逐页 dispatch 包装（`FPerPageDispatchSetup`，每 VSM 每 mip 遍历） |
| `PackAvailablePages` | `:621-658` | 单 group、1024 线程、`ThreadGroupPrefixSum` 压实 LRU→AVAILABLE（`:627-657`） |
| `AppendPhysicalPageLists` | `:667-735` | EMPTY→AVAILABLE / AVAILABLE→REQUESTED 拼接；含"绝不能丢页"的断言注释（`:690-706`） |
| `SelectPagesToInitializeCS` | `:781-821` | 过滤出需要清/需从静态页拷贝的物理页，发间接参数 |
| `InitializePhysicalPagesIndirectCS` | `:868-892` | 每页 16 个 tile group；静态页优先拷贝（`:875-883`），否则清 0（`:886-891`） |
| `SelectPagesToMergeCS` / `MergeStaticPhysicalPagesIndirectCS` | `:897-930` | 静态/动态页合并（`MergePhysicalPixel`，`:741-747`） |
| `UpdateAndClearDirtyFlagsCS` / `SelectPagesForHZBAndUpdateDirtyFlagsCS` | `:968-1045` | 脏页 → 间接 HZB 参数（两段：页级 tile 数与页数） |
| `BuildHZBPerPageCS` / `BuildHZBPerPageTopCS` | `:1152-1260` | 每页 HZB（`NumHZBLevels = Log2PageSize = 7`，`VirtualShadowMapArray.h:82`） |
| `FeedbackStatusCS` / `LogPageListStatsCS` | `:1262-1295` | 把页池压力回传 CPU（`GPUMessage`，C++ 在 `Array.cpp:2546-2563` 绑 `CacheManager->GetStatusFeedbackMessageId()`） |

**池满时的驱逐策略（C8 的正面回答）**：UE 5.6 **没有"随机驱逐"或"rotate 页池"**，只有三层：

1. **LRU 顺序 + 年龄阈值**（`bAllocateViaLRU` 默认 1，`Array.cpp:283-288`）：
   ```hlsl
   // PhysicalPageManagement.usf:276-282
   			const int PhysicalPageRequestedAge = int(VirtualShadowMap.SceneFrameNumber - PrevMetaData.LastRequestedSceneFrameNumber);
   			// If the light is unreferenced we also allow its pages to live (unless reallocated) regardless of age for now
   			// since we won't be rendering into them so they don't do a lot of harm being present.
   			const FVirtualShadowMapProjectionShaderData Projection = GetVirtualShadowMapProjectionData(VirtualShadowMapId);
   			if (bRequestedThisFrame || Projection.bUnreferenced || PhysicalPageRequestedAge <= MaxPageAgeSinceLastRequest)
   ```
   `MaxPageAgeSinceLastRequest` = `r.Shadow.Virtual.Cache.MaxPageAgeSinceLastRequest` 默认 **1000** 帧（`CacheManager.cpp:82-88`），且注释写明"At this point it should be fairly safe and minimal performance impact to have this function 'functionally unlimited'"。
2. **池满 = 直接放弃该页**（不驱逐、不替换）：
   ```hlsl
   // PhysicalPageManagement.usf:467-474
   			else
   			{
   				// We end up here if we're out of physical pages, this means some parts get no physical backing provided.
   				// Post this error condition back to the host somehow!
   				// Probably want to know if we're getting close even.
   				//OutPageTable[GlobalPageOffset] = 0;
   				//OutPageFlags[GlobalPageOffset] = 0;
   			}
   ```
   **[读码推导]** 该页 `PageRequestFlags != 0` 但 `PageTable` 保持 0 → 采样期 `bAnyLODValid == false` → **该像素全亮**。这是"页池不够 → 漏光"的**唯一**路径，也是 Maho 方块亮的首要怀疑点。
3. **CPU 侧全局降分辨率（压力反馈的闭环）**：`FeedbackStatusCS` 把 `1 - FreePages/MaxPhysicalPages` 回传，CPU 用 `log2(AllocationRatio)` 抬高 `GlobalResolutionLodBias`，上限 2.0：
   ```cpp
   // CacheManager.cpp:728-744
   					float CurrentAllocation = 1.0f - (LastFreePhysicalPages / static_cast<float>(MaxPhysicalPages));
   					...
   						float TargetLodBias = FMath::Max(0.0f, LastGlobalResolutionLodBias + FMath::Log2(AllocationRatio));
   						...
   						GlobalResolutionLodBias = FMath::Lerp(GlobalResolutionLodBias, TargetLodBias, ResolutionUpExpLerpFactor);
   						...
   						GlobalResolutionLodBias = FMath::Lerp(GlobalResolutionLodBias, TargetLodBias, ResolutionDownExpLerpFactor);
   					GlobalResolutionLodBias = FMath::Clamp(GlobalResolutionLodBias, 0.0f, MaxLodBias);
   ```
   该 bias 在标页（`PageMarking.usf:51`）与采样（`ProjectionCommon.ush:24-29`）**同时**生效 → 保证"标页选的级别"与"采样选的级别"一致。

**`UncachedPagePoolSize` 与 distant light rotation 的真相**：5.6 无 `UncachedPagePoolSize`（§0）。对应机制是 **单页 VSM + 时间切片**：
- 单页 VSM 的 ID 段固定在最前 `VSM_MAX_SINGLE_PAGE_SHADOW_MAPS = 1024*8`（`Definitions.h:55`），整张 VSM 只占页表里 (0,0) 一个页表项（`PageAccessCommon.ush:128-133`），mip 恒等于 7（`PageAccessCommon.ush:321`、`PerPageDispatch.ush:57-61`）。
- distant light 判定 + 调度门：`ShadowSceneRenderer.cpp:407-427`（`bIsDistantLight = MinMipLevel == MaxMipLevels-1` 或屏半径阈值）、`:444`（`if (bIsDistantLight && PerLightCacheEntry->Prev.ScheduledFrameNumber == Scene.GetFrameNumber())` → 本帧不重画，真正"轮转"落在这里）、`:450`（`Allocate(bIsDistantLight, NumMaps)` 走单页分配）。
- 缓存判定：`IsFullyCached() = bIsDistantLight && Prev.RenderedFrameNumber >= 0`（`VirtualShadowMapCacheManager.h:113`）。
- **粗页对 distant light 的兜底**：`else if (bMarkCoarsePagesLocal != 0U || IsSinglePageVirtualShadowMap(VirtualShadowMapId))` → 单页 VSM **无条件**标 mip7 那一页（`PageMarking.usf:999-1010`，注释 "Note: always mark last mip for 'distant' light"）。

### 4.4 页表 32-bit ABI（重建设时逐位写）

```hlsl
// VirtualShadowMapPageAccessCommon.ush:221-265
// Current page table format:
// NOTE: Some redundancy in flags and encoding, but we have spare bits for now
//   [0:9] PageAddress.x
//   [10:19] PageAddress.y
//   [20:25] LODOffset
//   [26:29] (currently unused)
//   [30] bThisLODValidForRendering
//   [31] bAnyLODValid
struct FShadowPhysicalPage
{
	uint2 PhysicalAddress;	// Physical page address X, Y
	uint LODOffset;			// 0 if page is mapped at this mip/clipmap level; 1 if mapped at next courser level, etc. [0..64)
	bool bAnyLODValid;		// Valid physical page mapped at some LOD level
	bool bThisLODValidForRendering;		// Valid physical page mapped for rendering into
	bool bThisLODValid;		// Valid page mapped at this specific level (equivalent to bAnyMipValid && LODOffset == 0)
};

#define VSM_PHYSICAL_PAGE_VALID_FOR_RENDERING_FLAG	0x40000000
#define VSM_PHYSICAL_PAGE_ANY_MIP_VALID_FLAG		0x80000000
#define VSM_PHYSICAL_PAGE_INVALID					0x00000000

uint ShadowEncodePageTable(uint2 PhysicalAddress, bool bValidForRendering)
{
	return (PhysicalAddress.y << 10) | (PhysicalAddress.x) |
		(bValidForRendering ?
			(VSM_PHYSICAL_PAGE_ANY_MIP_VALID_FLAG | VSM_PHYSICAL_PAGE_VALID_FOR_RENDERING_FLAG) :
			(VSM_PHYSICAL_PAGE_ANY_MIP_VALID_FLAG)) ;
}
uint ShadowEncodePageTable(uint2 PhysicalAddress, uint LODOffset)
{
	// These are hierarchical pointers to coarser pages that are mapped, so never valid for rendering directly
	// See PropagateMappedMips
	return VSM_PHYSICAL_PAGE_ANY_MIP_VALID_FLAG | (LODOffset << 20) | (PhysicalAddress.y << 10) | (PhysicalAddress.x);
}

FShadowPhysicalPage ShadowDecodePageTable(uint Value)
{
	FShadowPhysicalPage Result;
	Result.PhysicalAddress = uint2(Value & 0x3FF, (Value >> 10) & 0x3FF);
	Result.LODOffset = (Value >> 20) & 0x3F;
	Result.bAnyLODValid = (Value & VSM_PHYSICAL_PAGE_ANY_MIP_VALID_FLAG) != 0;
	Result.bThisLODValidForRendering = (Value & VSM_PHYSICAL_PAGE_VALID_FOR_RENDERING_FLAG) != 0;
	Result.bThisLODValid = Result.bAnyLODValid && Result.LODOffset == 0;
	return Result;
}
```

**三种编码状态（[读码推导]，移植时必须一对一复刻）**：

| 状态 | 编码 | 含义 |
|---|---|---|
| 无映射 | `0` | 该页什么都没 → 采样期全亮 |
| 本帧可渲染的实页 | `ANY_MIP \| VALID_FOR_RENDERING \| (y<<10) \| x` | LODOffset=0，可光栅、可采样 |
| 指向更粗页的"层级指针" | `ANY_MIP \| (LODOffset<<20) \| (y<<10) \| x` | **不可光栅**，仅可采样（`bThisLODValid=false`） |

页表重建的物理实现：整张页表每帧**清 0**（`ClearPageTableCS`，`Array.cpp:2332`）→ 缓存页由 `UpdatePhysicalPages` 重写（`:394-395`）→ 新页由 `AllocateNewPageMappings` 写（`:455-456`）→ 最后 `PropagateMappedMips` 补 LODOffset（`:2463-2478`）。

### 4.5 间接参数结构（C7 的"argument buffer 结构是什么"）

VSM 这一帧有 **4 类**间接缓冲，别混用：

**(a) 页初始化/合并/HZB 的间接 dispatch（1D）**

```cpp
// RendererPrivateUtils.h:482-485
inline FRDGBufferRef CreateAndClearIndirectDispatchArgs1D(FRDGBuilder& GraphBuilder, ERHIFeatureLevel::Type FeatureLevel, const TCHAR* Name)
{
	return CreateAndClearIndirectDispatchArgs(GraphBuilder, FeatureLevel, Name, FIntVector3(0,1,1), 1u, sizeof(FRHIDispatchIndirectParameters) / 4u);
}
```
→ **3 个 uint（X/Y/Z group 数）**，Y/Z 清成 1。写入端：

```hlsl
// VirtualShadowMapPhysicalPageManagement.usf:770-779
RWBuffer<uint> OutInitializePagesIndirectArgsBuffer;
RWStructuredBuffer<uint> OutPhysicalPagesToInitialize;

void EmitPageToProcess(RWBuffer<uint> OutIndirectArgsBuffer, RWStructuredBuffer<uint> OutSelectedPhysicalIndexBuffer, uint PhysicalPageIndex)
{
	int GroupCount = 0;
	// Each page needs TILES_PER_PAGE_1D groups launched
	WaveInterlockedAddScalar_(OutIndirectArgsBuffer[0], TILES_PER_PAGE_1D, GroupCount);
	OutSelectedPhysicalIndexBuffer[GroupCount >> LOG2_TILES_PER_PAGE_1D] = PhysicalPageIndex;
}
```
`TILES_PER_PAGE_1D = 1u << (2 * LOG2_TILES_PER_PAGE_XY)`，其中 tile 为 32×32 texel（`LOG2_TILE_SIZE_XY = 4+1 = 5`），页 128×128 → 4×4 = **16 groups/页**（`:749-768`）。
HZB 那条是 **2 个 arg × stride 4**（第二个 uint 当原子计数用）：`Array.cpp:3826`、`PhysicalPageManagement.usf:1017,1021`。

**(b) 实例剔除/页级 draw 的间接 draw（5 uint/draw）**

```cpp
// Engine/Source/Runtime/Renderer/Public/InstanceCulling/InstanceCullingContext.h:94
	static constexpr uint32 IndirectArgsNumWords = 5;
```
```hlsl
// VirtualShadowMapBuildPerPageDrawCommands.usf:393
		InterlockedAdd(DrawIndirectArgsBufferOut[Payload.IndirectArgIndex * INDIRECT_ARGS_NUM_WORDS + 1], ThreadTotalForAllViews);
```
→ 每个 draw 5 个 uint（标准 indexed indirect：IndexCount / InstanceCount / FirstIndex / BaseVertex / FirstInstance），`+1` 即累加 InstanceCount。

**(c) 可见实例命令表（VSM 独有的"页-实例"关联）**

```hlsl
// Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:116-127
struct FVSMVisibleInstanceCmd
{
	uint PackedPageInfo;
	uint InstanceIdAndFlags;
	uint IndirectArgIndex;
};

struct FVSMCullingBatchInfo
{
	uint FirstPrimaryView;
	uint NumPrimaryViews;
};
```
```hlsl
// VirtualShadowMapBuildPerPageDrawCommands.usf:60-82
bool WriteCmd(uint MipViewId, uint InstanceId, uint IndirectArgIndex, uint CullingFlags, bool bStaticPage)
{
	FPageInfo PageInfo;
	PageInfo.ViewId = MipViewId;
	PageInfo.bStaticPage = bStaticPage;

	FVSMVisibleInstanceCmd VisibleInstanceCmd;
	VisibleInstanceCmd.PackedPageInfo = PackPageInfo(PageInfo);
	VisibleInstanceCmd.InstanceIdAndFlags = (CullingFlags << INSTANCE_ID_NUM_BITS) | InstanceId;
	VisibleInstanceCmd.IndirectArgIndex = IndirectArgIndex;

	uint VisibleInstanceOutputOffset = 0U;
	WaveInterlockedAddScalar_(VisibleInstanceCountBufferOut[0], 1U, VisibleInstanceOutputOffset);
	if (VisibleInstanceOutputOffset < VisibleInstancesBufferNum)
	{
		VisibleInstancesOut[VisibleInstanceOutputOffset] = VisibleInstanceCmd;
		return true;
	}
	...
}
```
`FPageInfo` 打包 = `ViewId | (bStaticPage ? 1<<16 : 0)`（`PageAccessCommon.ush:330-350`）。溢出时 `WriteCmd` 返回 false → `bVisibleInstancesOverflow |= ...`（`:373`）→ 置溢出统计位 `StatsBufferInterlockedEnableFlags(VSM_STAT_OVERFLOW_FLAGS, VSM_STAT_OVERFLOW_FLAG_VISIBLE_INSTANCES, ...)`（`:389-390`，标志位定义在 `Definitions.h:85,91-95`）。C++ 侧按页拆 draw 的入口在 `VirtualShadowMapArray.cpp:2964-3138`（`DrawIndirectArgsRDG` / `AllocateCommandInstanceOutputSpaceCs` / `OutputCommandInstanceListsCs`）。

**(d) 页级 HZB 间接**：`Array.cpp:3821-3903`（2 个 arg，stride 4，`Shadow.Virtual.PagesForHZBIndirectArgs`）。

### 4.6 `PropagateMappedMips`：缺页回退链的唯一生成点（C 与 D 的接缝）

```hlsl
// VirtualShadowMapPageManagement.usf:267-399
struct FMappedMipPropagator
{
	void Run(FPerPageDispatchSetup Setup)
	{
		if (IsSinglePageVirtualShadowMap(Setup.VirtualShadowMapId)) { return; }
		FVirtualShadowMapProjectionShaderData ProjectionData = GetVirtualShadowMapProjectionData(Setup.VirtualShadowMapId);
	
		if (ProjectionData.LightType == LIGHT_TYPE_DIRECTIONAL)
		{
			const uint NumLevel0Entries = VSM_LEVEL0_DIM_PAGES_XY * VSM_LEVEL0_DIM_PAGES_XY;
			uint LoopEndXY = Setup.GetLoopEnd(0);
			for (uint PageY = ...; ...)
			{
				...
					// Directional lights propagate pages to their coarser/larger clipmap levels (and only use mip0 pages)
					// Each clipmap level is a separate VSM, so we gather any mapped coarser pages as necessary and write only our own page output
					FVSMPageOffset Page0Offset = CalcPageOffset(Setup.VirtualShadowMapId, 0, Level0Page);
					FShadowPhysicalPage pPage0 = ShadowDecodePageTable(OutPageTable[Page0Offset.GetResourceAddress()]);

					BRANCH
					if (!pPage0.bThisLODValid)
					{
						const int OffsetScale = (VSM_LEVEL0_DIM_PAGES_XY >> 2);
						int2 BaseOffset = OffsetScale * ProjectionData.ClipmapCornerRelativeOffset;
						int2 BasePage   = int2(Level0Page) - BaseOffset;

						// Search for first mapped page past this one
						uint RemainingLevels = ProjectionData.ClipmapLevelCountRemaining;
						for (uint ClipmapOffset = 1; ClipmapOffset < RemainingLevels; ++ClipmapOffset)
						{
							const int ClipmapLevelId = Setup.VirtualShadowMapId + int(ClipmapOffset);
							...
							int2 LevelPage = (BasePage + (LevelOffset << ClipmapOffset)) >> ClipmapOffset;
							if (IsVirtualShadowMapPageAddressValid(LevelPage, 0))
							{
								FVSMPageOffset LevelPageOffset = CalcPageOffset(ClipmapLevelId, 0, uint2(LevelPage));
								FShadowPhysicalPage pPage = ShadowDecodePageTable(OutPageTable[LevelPageOffset.GetResourceAddress()]);
								if (pPage.bThisLODValid)
								{
									OutPageTable[Page0Offset.GetResourceAddress()] = ShadowEncodePageTable(pPage.PhysicalAddress, ClipmapOffset);
									break;
								}
							}
							else
							{
								// TODO: We're off the edge... can this ever even happen in practice given the construction?
							}
						}
					}
			}
		}
		else
		{
			int MinLevel = Setup.MipLevelStart;
			...
					// Local lights propagate pages to their coarser mips
					int MappedPageLevel = -1;
					uint2 MappedPhysicalAddress = 0;

					for (int Level = (VSM_MAX_MIP_LEVELS - 1); Level >= MinLevel; --Level)
					{
						int LevelDelta = Level - MinLevel;
						uint2 vPage = MinLevelPage >> LevelDelta;
						FVSMPageOffset PageOffset = CalcPageOffset(Setup.VirtualShadowMapId, Level, vPage);
						FShadowPhysicalPage pPage = ShadowDecodePageTable(OutPageTable[PageOffset.GetResourceAddress()]);

						BRANCH
						if (pPage.bThisLODValid)
						{
							// This page is mapped, so leave it alone and propagate downwards
							MappedPageLevel = Level;
							MappedPhysicalAddress = pPage.PhysicalAddress;
						}
						else if( MappedPageLevel >= 0 )
						{
							// This page is not mapped; replace it with our suitably offset parent mapped page
							// Ensure only one thread writes each value to avoid races, but we read on all threads as the broadcast
							// Note that this can race with the other threads reading this value, but since bThisLODValid will
							// always be false on these updated pages the values will be ignored. As long as the writes to the page
							// table are atomic (currently a single DWORD), this is safe.
							if (all((vPage << LevelDelta) == MinLevelPage))
							{
								uint MipOffset = MappedPageLevel - Level;
								OutPageTable[PageOffset.GetResourceAddress()] = ShadowEncodePageTable(MappedPhysicalAddress, MipOffset);
							}
						}
					}
			}
		}
	}
};
```

**这就是任务书 Q11 问的"向上找最近已分配页"**，只是它不在采样期，而是**每帧一次的 GPU 传播 pass**（`Array.cpp:2463-2478`，注释 "Propagate mapped mips down the hierarchy to allow O(1) lookup of coarser mapped pages"）：
- **方向光：跨 clipmap level 查找**（`for ClipmapOffset = 1 .. RemainingLevels-1`，即 level 越来越粗），写入 `LODOffset = ClipmapOffset`。
- **局部光：同一 VSM 内跨 mip 查找**，方向是**从最粗 mip7 向 MinLevel 递减扫描**（`for Level = 7 down to MinLevel`），第一个 mapped 的页成为"父页"，之后更细的未映射页都指向它，`LODOffset = MappedPageLevel - Level`。
- 采样期只做一次页表读 + 一次位段解包，**O(1)**，不存在"循环向上找"的采样开销。

---

## ⑤ 采样侧：页缺失时的行为（D10 / D11 / D12）—— 本节最关键

### 5.1 三个层次的读取原语

```hlsl
// VirtualShadowMapPageAccessCommon.ush:267-297
FShadowPhysicalPage ShadowGetPhysicalPage(FVSMPageOffset VSMPageOffset)
{
	return ShadowDecodePageTable(VirtualShadowMap.PageTable[VSMPageOffset.GetResourceAddress()]);
}

uint VirtualShadowMapGetPageFlag(FVSMPageOffset VSMPageOffset)
{
	return VirtualShadowMap.PageFlags[VSMPageOffset.GetResourceAddress()];
}

// Returns true if the page is valid *for rendering*
bool VirtualToPhysicalTexelForRendering(FVirtualSMLevelOffset PageTableLevelOffset, uint Level, uint2 VirtualTexelAddress, inout uint2 PhysicalTexelAddress)
{
	uint VPageX = VirtualTexelAddress.x >> VSM_LOG2_PAGE_SIZE;
	uint VPageY = VirtualTexelAddress.y >> VSM_LOG2_PAGE_SIZE;
	FShadowPhysicalPage PhysicalPageEntry = ShadowGetPhysicalPage(CalcPageOffset(PageTableLevelOffset, Level, uint2(VPageX, VPageY)));
	PhysicalTexelAddress = PhysicalPageEntry.PhysicalAddress * VSM_PAGE_SIZE + (VirtualTexelAddress & VSM_PAGE_SIZE_MASK);
	return (PhysicalPageEntry.bThisLODValidForRendering);
}

bool VirtualToPhysicalTexel_PageTableLevelOffset(FVirtualSMLevelOffset PageTableLevelOffset, uint Level, uint2 VirtualTexelAddress, inout uint2 PhysicalTexelAddress)
{
	...
	return (PhysicalPageEntry.bThisLODValid);
}

bool VirtualToPhysicalTexel(uint ShadowMapID, uint Level, uint2 VirtualTexelAddress, inout uint2 PhysicalTexelAddress)
{
	return VirtualToPhysicalTexel_PageTableLevelOffset(CalcPageTableLevelOffset(ShadowMapID, Level), Level, VirtualTexelAddress, PhysicalTexelAddress);
}
```

**注意：即使 `bThisLODValid == false`，`PhysicalTexelAddress` 也已经被写成"该页表项指向的物理页 + 页内偏移"** —— 这就是"用粗页采样"的物理基础：地址永远指向一个真实存在（或曾经存在）的物理页，只是 `LODOffset != 0`。

### 5.2 方向光：mip0 页缺失 → (a) 回退到更粗 clipmap level；找不到 → (c) 全亮

```hlsl
// VirtualShadowMapProjectionCommon.ush:191-264（完整）
// Will sample from the given clipmap level Id, onwards to coarser levels if no valid data is present
// ShadowMapUVs are in terms of the given clipmap level/virtual shadow map
FVirtualShadowMapSample SampleVirtualShadowMapClipmap(int VirtualShadowMapId, float2 ShadowMapUV)
{
	FVirtualShadowMapSample Result = InitVirtualShadowMapSample();

#define DEBUG_VSM_CLIPMAP_LEVEL_SEARCH 0
#if !DEBUG_VSM_CLIPMAP_LEVEL_SEARCH
	uint2 BasePage = uint2(ShadowMapUV * VSM_LEVEL0_DIM_PAGES_XY);
	FShadowPhysicalPage PhysicalPageEntry = ShadowGetPhysicalPage(CalcPageOffset(VirtualShadowMapId, 0, BasePage));
	if (PhysicalPageEntry.bAnyLODValid)
	{	
		uint ClipmapLevelOffset = PhysicalPageEntry.LODOffset;
		int ClipmapLevelId = VirtualShadowMapId + ClipmapLevelOffset;

		Result.VirtualTexelAddressFloat = ShadowMapUV * float(CalcLevelDimsTexels(0));
		Result.VirtualTexelAddress = uint2(Result.VirtualTexelAddressFloat);
		float DepthLevelScale = 1.0f;
		float DepthLevelBias = 0.0f;

		// Need to use a coarser clipmap to find a valid page
		if (ClipmapLevelOffset > 0)
		{
			// Compute the virtual page in the offset level by integer math and clamp to the edges to avoid any precision
			// issues at borders that may cause us to miss the mapped page.
			uint2 vPage = CalcClipmapOffsetLevelPage(BasePage, VirtualShadowMapId, ClipmapLevelOffset);
			uint2 VirtualTexelAddressMin = vPage * VSM_PAGE_SIZE;
			uint2 VirtualTexelAddressMax = VirtualTexelAddressMin + (VSM_PAGE_SIZE - 1);

			FVirtualShadowMapClipmapRelativeTransform Transform = CalcClipmapRelativeTransform(VirtualShadowMapId, ClipmapLevelOffset);
			float2 ClipmapUV = ShadowMapUV * Transform.Scale + Transform.Bias.xy;
			DepthLevelScale = Transform.Scale;
			DepthLevelBias = Transform.Bias.z;

			// NOTE: Do not clamp the float address as it messes with optimal slope bias calculations
			Result.VirtualTexelAddressFloat = ClipmapUV * float(CalcLevelDimsTexels(0));
			Result.VirtualTexelAddress = clamp(uint2(Result.VirtualTexelAddressFloat), VirtualTexelAddressMin, VirtualTexelAddressMax);

			PhysicalPageEntry = ShadowGetPhysicalPage(CalcPageOffset(ClipmapLevelId, 0, vPage));
		}

		// NOTE: This really should be valid if we got here
		if (PhysicalPageEntry.bThisLODValid)
		{
			Result.PhysicalTexelAddress = 
				PhysicalPageEntry.PhysicalAddress * VSM_PAGE_SIZE +
				(Result.VirtualTexelAddress & VSM_PAGE_SIZE_MASK);

			// Convert depth into back into the original reference clipmap level range
			Result.Depth = (SampleVirtualShadowMapPhysicalDepth(Result.PhysicalTexelAddress) - DepthLevelBias) / DepthLevelScale;
			Result.MipLevel = 0;
			Result.VirtualShadowMapId = ClipmapLevelId;
			Result.bValid = true;
		}
	}
```

配套的坐标/深度换算（跨 level 采样必须做，否则深度语义错）：

```hlsl
// VirtualShadowMapProjectionCommon.ush:157-189
FVirtualShadowMapClipmapRelativeTransform CalcClipmapRelativeTransform(int ClipmapId, int LevelOffset)
{
	...
	FVirtualShadowMapClipmapRelativeTransform Result;
	Result.Scale = LevelOffset >= 0 ? rcp(float(1U << LevelOffset)) : float(1U << (-LevelOffset));
	Result.Bias.xy = 0.25f * (OffsetB - Result.Scale * OffsetA);

	// NOTE: relative Z bias can change when caching is enabled due to cached levels pinning the depth range
	float OffsetZA = ProjectionDataA.ShadowViewToClipMatrix[3][2];
	float OffsetZB = ProjectionDataB.ShadowViewToClipMatrix[3][2];
	Result.Bias.z = OffsetZB - Result.Scale * OffsetZA;
	return Result;
}

// Transforms a virtual page in a given clipmap level to a page in the offset coarser level
// This offset must be positive or else the page would not be guaranteed to exist in the target level
// This is done entirely in integer math as well to avoid precision issues when looking up coarser fallback pages
uint2 CalcClipmapOffsetLevelPage(uint2 BasePage, int ClipmapId, uint LevelOffset)
{
	...
	const int OffsetScale = (VSM_LEVEL0_DIM_PAGES_XY >> 2);
	int2 BasePageOffset  = OffsetScale * ProjectionDataA.ClipmapCornerRelativeOffset;
	int2 LevelPageOffset = OffsetScale * ProjectionDataB.ClipmapCornerRelativeOffset;
	return (BasePage - BasePageOffset + (LevelPageOffset << LevelOffset)) >> LevelOffset;
}
```

**上层消费（`SampleVirtualShadowMapDirectional`）**：

```hlsl
// VirtualShadowMapProjectionCommon.ush:390-441（节选）
	const int ClipmapLevel = int(floor(CalcBiasedAbsoluteClipmapLevelForSampling(BaseProjectionData, TranslatedWorldPosition)));
	int ClipmapIndex = max(0, ClipmapLevel - BaseProjectionData.ClipmapLevel);

	// Check if sample is within the clipmap range (from camera)
	FVirtualShadowMapSampleResult Result = InitVirtualShadowMapSampleResult();
	if (ClipmapIndex < BaseProjectionData.ClipmapLevelCountRemaining)
	{
		...
		SmSample = SampleVirtualShadowMapClipmap(ClipmapLevelVirtualShadowMapId, ShadowUVz.xy);
		if (SmSample.bValid)
		{
			...
			float BiasedDepth = SmSample.Depth - OptimalSlopeBias - RayStartBias;
			if (BiasedDepth > ShadowUVz.z)
			{
				Result.ShadowFactor = 0.0f;
				Result.OccluderDistance = ComputeOccluderDistanceOrtho(...);
			}
		}
	}
	return Result;
```

而"无效"的初值就是**全亮**：

```hlsl
// VirtualShadowMapProjectionCommon.ush:350-362
FVirtualShadowMapSampleResult InitVirtualShadowMapSampleResult()
{
	FVirtualShadowMapSampleResult Result;
	Result.bValid = false;
	Result.ShadowFactor = 1.0f;
	Result.OccluderDistance = -1.0f;
	...
}
```

SMRT 路径同一语义，且注释直说"全亮"：

```hlsl
// VirtualShadowMapProjectionDirectional.ush:189-200
	FVirtualShadowMapSampleResult Result = InitVirtualShadowMapSampleResult();
	Result.bValid = true;	// TODO: false if all samples of all rays miss pages?
	Result.ShadowFactor = 1.0f;

	// Find the best resolution mapped clipmap at the ray origin location
	const int ClipmapId = GetMappedClipmapId(VirtualShadowMapId, TranslatedWorldPosition);
	if (ClipmapId < 0)
	{
		// TODO: False for valid probably? But make sure that doesn't do anything weird as we have no fallback here
		Result.ShadowFactor = 1.0f;		// Fully lit outside clipmap range
		return Result;
	}
```

### 5.3 局部光：mip 页缺失 → (a) 回退到更粗 mip；找不到 → (c) 全亮

```hlsl
// VirtualShadowMapProjectionCommon.ush:313-328
// Finds the best-resolution mapped page at the given UV
FShadowPageTranslationResult ShadowVirtualToPhysicalUV(uint VirtualShadowMapID, float2 ShadowMapUV, uint MinMipLevel)
{
	uint2 vPage = uint2(ShadowMapUV * VSM_LEVEL0_DIM_PAGES_XY);
	FShadowPhysicalPage PhysicalPageEntry = ShadowGetPhysicalPage(CalcPageOffset(VirtualShadowMapID, MinMipLevel, vPage >> MinMipLevel));

	FShadowPageTranslationResult Result;
	Result.bValid = PhysicalPageEntry.bAnyLODValid;
	Result.LODOffset = IsSinglePageVirtualShadowMap(VirtualShadowMapID) ? (VSM_MAX_MIP_LEVELS - 1U) : (PhysicalPageEntry.LODOffset + MinMipLevel);
	// TODO: Can optimize this slightly based on relative offset
	Result.VirtualTexelAddressFloat = ShadowMapUV * float(CalcLevelDimsTexels(Result.LODOffset));
	Result.VirtualTexelAddress = uint2(Result.VirtualTexelAddressFloat);
	Result.PhysicalTexelAddress = PhysicalPageEntry.PhysicalAddress * VSM_PAGE_SIZE + (Result.VirtualTexelAddress & VSM_PAGE_SIZE_MASK);

	return Result;
}
```

```hlsl
// VirtualShadowMapProjectionCommon.ush:102-137
FVirtualShadowMapSample SampleVirtualShadowMapLevel(int VirtualShadowMapId, float2 ShadowMapUV, uint MipLevel)
{
	...
	bool PagePresent = VirtualToPhysicalTexel(VirtualShadowMapId, MipLevel, Result.VirtualTexelAddress, Result.PhysicalTexelAddress);
	if (PagePresent) { ... Result.bValid = true; }
	return Result;
}

FVirtualShadowMapSample SampleVirtualShadowMap(int VirtualShadowMapId, float2 ShadowMapUV, uint MinMipLevel)
{
	FShadowPageTranslationResult Page = ShadowVirtualToPhysicalUV(VirtualShadowMapId, ShadowMapUV, MinMipLevel);
	FVirtualShadowMapSample Result = InitVirtualShadowMapSample();
	if (Page.bValid)
	{
		Result.bValid = true;
		Result.MipLevel = Page.LODOffset;      // ★ 采样 mip = MinMipLevel + LODOffset（回退后的粗 mip）
		...
		Result.Depth = SampleVirtualShadowMapPhysicalDepth(Result.PhysicalTexelAddress);
	}
	return Result;
}
```

```hlsl
// VirtualShadowMapProjectionCommon.ush:486-524（节选）
	FVirtualShadowMapSample SmSample = SampleVirtualShadowMap(VirtualShadowMapId, ShadowUVz.xy, max(MipLevel, ProjectionData.MinMipLevel));
	if (SmSample.bValid)
	{
		...
		return Result;
	}

	// Invalid
	return InitVirtualShadowMapSampleResult();      // ★ 全亮
}
```

局部光的 SMRT 分支同样"miss → 亮"：`Result.ShadowFactor = float(RayMissCount) / float(RayCount);`（`VirtualShadowMapProjectionSpot.ush:483`），miss 即 1.0。

### 5.4 D10 的明确结论（三选一）

| 候选 | 是否成立 | 证据 |
|---|---|---|
| (a) 回退到更粗 mip / 更粗 clipmap level | **是，主路径** | 方向光 `ProjectionCommon.ush:203-230`（LODOffset 跨 level）+ `:128`；局部光 `:321`（`LODOffset + MinMipLevel`）；LODOffset 由 `PropagateMappedMips` 写入（`PageManagement.usf:310-332, 353-380`） |
| (b) clamp 到已分配的最粗页 | **不是 UE 的做法**。没有任何"clamp 到最粗"的采样代码。方向光若没有更粗的 mapped level，`bAnyLODValid == false` → 直接失败；局部光同理 | `ProjectionCommon.ush:201`、`:320` 只判 `bAnyLODValid`，失败即 `return InitVirtualShadowMapSampleResult()`（`:524`） |
| (c) 返回全亮（lit） | **是，最终兜底** | `ProjectionCommon.ush:350-362`（`ShadowFactor = 1.0f`）+ `:524` + `Directional.ush:198` 注释 "Fully lit outside clipmap range" |

**一句话**：UE 是 **(a) → 失败则 (c)**。**(b) 不存在**。这也解释了为什么"缺页"在 UE 里表现为**漏光（亮）**，而不是"变成黑块"或"沿用最粗页"。

### 5.5 D12：`VirtualShadowMapGetCubeFace` 逐行确认

```hlsl
// VirtualShadowMapProjectionCommon.ush:324-333（完整 5 行）
uint VirtualShadowMapGetCubeFace( float3 Dir )
{
	// TODO use v_cubeid_f32( Dir )
	if( abs(Dir.x) >= abs(Dir.y) && abs(Dir.x) >= abs(Dir.z) )
		return Dir.x > 0 ? 0 : 1;
	else if( abs(Dir.y) > abs(Dir.z) )
		return Dir.y > 0 ? 2 : 3;
	else
		return Dir.z > 0 ? 4 : 5;
}
```

- 面序：`0=+X, 1=-X, 2=+Y, 3=-Y, 4=+Z, 5=-Z`。
- 入参在标页侧是 **`-ToLight`**（`PageMarking.usf:738`），在采样侧是 **`ShadowTranslatedWorldPosition`**（`ProjectionCommon.ush:468`，即从光位置指向接收点的向量）。两处都是"从该面中心向外的方向"，因此一致。
- **[读码推导]** 这是一个 `v_cubeid_f32` 的等价实现：先 X 轴支配、再 Y 轴支配、否则 Z。注意第二个分支是 `abs(Dir.y) > abs(Dir.z)`（严格大于），与第一个分支的 `>=` 不对称 —— 边界值（|x|==|y|==|z|）归到 +X/-X。移植时若写成全 `>=` 会在面对角线产生半像素差异，不影响正确性但会让逐像素对拍出现 0.4% 差异。
- 局部光 VSM 的"6 面"是 **6 个独立 VSM ID**（`VirtualShadowMapId + face`），每面一套完整页表（`ProjectionCommon.ush:466-470`；CPU 侧 `Allocate(false, NumMaps)` 一次分配 6 个 ID，`ShadowSceneRenderer.cpp:450`）。

---

## ⑥ 页池 / 分辨率默认参数表

### 6.1 几何常量（`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h`）

| 常量 | 值 | 行号 | 含义 |
|---|---|---|---|
| `VSM_LOG2_PAGE_SIZE` / `VSM_PAGE_SIZE` | 7 / **128** | `:11-13` | 页 = 128×128 texel |
| `VSM_LOG2_LEVEL0_DIM_PAGES_XY` / `..._XY` | 7 / **128** | `:15-16` | 虚拟地址空间 mip0 = 128×128 页 |
| `VSM_MAX_MIP_LEVELS` | **8** | `:17` | mip 0..7 |
| `VSM_VIRTUAL_MAX_RESOLUTION_XY` | **16384** | `:18` | 虚拟分辨率 = 128 页 × 128 texel |
| `VSM_RASTER_WINDOW_PAGES` | 4 | `:19` | 光栅窗口步进 |
| `VSM_LOG2_RECEIVER_MASK_SIZE` | 3（子页 8×8 网格） | `:22-25` | receiver mask 粒度 |
| `VSM_PAGE_TABLE_TEX2D_SIZE_X/Y` | 128 / 192 | `:28-29` | 单个 VSM 的页表块尺寸（Y 含 mip tail 折行） |
| `VSM_PACKED_CLIP_LEVEL_BIAS` | 1024 | `:45` | clipmap level 打包偏移 |
| `VSM_MAX_SINGLE_PAGE_SHADOW_MAPS` | **8192** | `:55` | 单页 VSM 的 ID 段大小 |
| `VSM_PROJ_FLAG_IS_COARSE_CLIP_LEVEL` | `1<<3` | `:50` | 粗级别标志位 |

C++ 侧镜像：`FVirtualShadowMap::{PageSize, Level0DimPagesXY, MaxMipLevels, VirtualMaxResolutionXY, RasterWindowPages, NumHZBLevels=7}`（`VirtualShadowMapArray.h:69-85`）。

### 6.2 页池 / 分辨率 CVar 默认值

| CVar | 默认值 | 文件:行 | 说明 |
|---|---|---|---|
| `r.Shadow.Virtual.MaxPhysicalPages` | **2048** | `VirtualShadowMapArray.cpp:91-100` | 物理页池目标页数 |
| （池宽，非 CVar） | `GetMax2DTextureDimension()` = **16384** texel → `16384/128` = **128 页宽** | `VirtualShadowMapCacheManager.cpp:1498-1502`；`Array.cpp:680-685` | `PhysicalPagesX` 必须是 POT（注释 `Array.cpp:678-679`） |
| （池高） | `ceil(2048/128)` = **16** → 实际 `MaxPhysicalPages = 128*16 = 2048`；池纹理 **16384×2048** | `Array.cpp:683-685, 701-713` | `MaxPhysicalTextureDimPages = 1<<16`（`Array.h:78-80`） |
| `r.Shadow.Virtual.ResolutionLodBiasDirectional` | **-0.5** | `VirtualShadowMapClipmap.cpp:29-34` | "-1.0 doubles resolution, 1.0 halves it" |
| `r.Shadow.Virtual.ResolutionLodBiasDirectionalMoving` | **0.5** | `:36-42` | 移动光源额外降分辨率 |
| `r.Shadow.Virtual.ResolutionLodBiasLocal` | **0.0** | `Shadows/ShadowSceneRenderer.cpp:77-82` | |
| `r.Shadow.Virtual.ResolutionLodBiasLocalMoving` | **1.0** | `:84-90` | |
| `r.Shadow.Virtual.DynamicRes.MaxResolutionLodBias` | **2.0** | `VirtualShadowMapCacheManager.cpp:110-116` | 页池压力反馈的 bias 上限（0=关） |
| `r.Shadow.Virtual.Clipmap.FirstLevel` | **6** | `VirtualShadowMapClipmap.cpp:44-49` | |
| `r.Shadow.Virtual.Clipmap.LastLevel` | **22** | `:50-55` | |
| `r.Shadow.Virtual.Clipmap.FirstCoarseLevel` | **15** | `:57-62` | |
| `r.Shadow.Virtual.Clipmap.LastCoarseLevel` | **18** | `:64-69` | |
| `r.Shadow.Virtual.Clipmap.ZRangeScale` | **1000.0** | `:71-76` | 深度范围 = 半径 × 1000 |
| `r.Shadow.Virtual.MarkCoarsePagesDirectional` | **1** | `:129-135` | 关掉则 `FirstCoarseLevel=-1`（`:174`） |
| `r.Shadow.Virtual.MarkCoarsePagesLocal` | **1** | `Array.cpp:176-182` | |
| `r.Shadow.Virtual.NonNanite.IncludeInCoarsePages` | **1** | `Array.cpp:184-190` | |
| `r.Shadow.Virtual.MarkPixelPages` | **1** | `Array.cpp:159-164` | |
| `r.Shadow.Virtual.PageMarkingPixelStrideX/Y` | **2 / 2** | `Array.cpp:383-396` | 每 2×2 像素标 1 点 |
| `r.Shadow.Virtual.PageDilationBorderSizeDirectional` | **0.05** | `Array.cpp:118-124` | 页边 5% 内多标 1 邻页 |
| `r.Shadow.Virtual.PageDilationBorderSizeLocal` | **0.05** | `Array.cpp:151-157` | |
| `r.Shadow.Virtual.MarkPixelPagesMipModeLocal` | **0** | `Array.cpp:166-174` | 0=8 级全用 / 1=4 高分辨率 mip / 2=4 低分辨率 mip |
| `r.Shadow.Virtual.UseReceiverMaskDirectional` | **0** | `VirtualShadowMapClipmap.cpp:145-150` | 默认关 |
| `r.Shadow.Virtual.Cache.MaxPageAgeSinceLastRequest` | **1000** 帧 | `VirtualShadowMapCacheManager.cpp:82-88` | 缓存页存活帧数 |
| `r.Shadow.Virtual.Cache.MaxLightAgeSinceLastRequest` | **10** 帧 | `:90-95` | 灯存活帧数 |
| `r.Shadow.Virtual.Cache.FramesStaticThreshold` | **100** 帧 | `:97-101` | 转静态缓存阈值 |
| `r.Shadow.Virtual.Cache.AllocateViaLRU` | **1** | `Array.cpp:283-288` | 按 LRU 保留近期请求页 |
| `r.Shadow.Virtual.CoarsePagePixelThresholdDynamic` | **16.0** px² | `Array.cpp:260-265` | 小于此不画进粗页 |
| `r.Shadow.Virtual.CoarsePagePixelThresholdStatic` | **1.0** px² | `:267-273` | |
| `r.Shadow.Virtual.CoarsePagePixelThresholdDynamicNanite` | **4.0** px² | `:275-281` | |
| `r.Shadow.Virtual.MarkPagesUseFroxels` | **1** | `Array.cpp:56-62` | 有 Froxel 时优先 froxel 标页 |
| `r.Shadow.Virtual.NormalBias` | **0.5** | `Array.cpp:406-409` | 随距离缩放（`ProjectionCommon.ush:140-145`） |
| `r.Shadow.Virtual.ScreenRayLength` | **0.015** | `Array.cpp:399-404` | SMRT 预推长度 |
| `r.Shadow.Virtual.MaxDOFResolutionBias` | **1.0** | `Array.cpp:142-149` | |
| `r.Shadow.Virtual.Enable` | **0** | `Array.cpp:78-89` | 默认关闭，项目要在 ini 打开 |

### 6.3 内存量（[读码推导]，便于 Maho 对预算）

- 页池：`16384 × 2048` texel × 4 B × ArraySize(1~3) = **128 MB / 256 MB / 384 MB**（`ArraySize` 由 `ShouldCacheStaticSeparately()` 与 Nanite 可视化决定，`Array.cpp:741`）。
- 页表：每 VSM 一块 `128×192` texel，按 `GetMax2DTextureDimension()/2` 行打包（`Array.cpp:1928-1931`）；HZB = 页池的 1/4（`Array.cpp:107` 注释 "doubles the memory cost of the HZB (1/4 of the page pool)"）。
- 页表项数上界：`GetNumFullShadowMaps() * 128 + 8192`（单页段整段塞进首页，`Array.cpp:1922-1925`）。

---

## ⑦ 方向光粗级别与"整层页"语义（E13 / E14）

### 7.1 粗级别到底是什么（`VirtualShadowMapClipmap.cpp`）

```cpp
// :57-69
TAutoConsoleVariable<int32> CVarVirtualShadowMapClipmapFirstCoarseLevel(
	TEXT("r.Shadow.Virtual.Clipmap.FirstCoarseLevel"),
	15,
	TEXT("First level of the clipmap to mark coarse pages for. Lower values allow higher resolution coarse pages near the camera but increase total page counts."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

TAutoConsoleVariable<int32> CVarVirtualShadowMapClipmapLastCoarseLevel(
	TEXT("r.Shadow.Virtual.Clipmap.LastCoarseLevel"),
	18,
	TEXT("Last level of the clipmap to mark coarse pages for. Higher values provide dense clipmap data for a longer radius but increase total page counts."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);
```

```cpp
// :160-165
float FVirtualShadowMapClipmap::GetLevelRadius(float AbsoluteLevel)
{
	// NOTE: Virtual clipmap indices can be negative (although not commonly)
	// Clipmap level rounds *down*, so radius needs to cover out to 2^(Level+1), where it flips
	return FMath::Pow(2.0f, AbsoluteLevel + 1.0f);
}
```

- **"粗级别"= clipmap 的远端 level（15~18）**，不是 mip。每一级是一个独立 VSM，只有 mip0。`LevelRadius = 2^(Level+1)` 世界单位（UE 世界单位 = cm）。
- 每级的覆盖：`RawLevelRadius = GetLevelRadius(AbsoluteLevel)`（`:347`），`HalfLevelDim = 2.0 * RawLevelRadius`（`:349`），`SnapSize = RawLevelRadius`（`:350`），虚拟分辨率固定 16384 texel → 每 texel 世界尺寸 = `2*RawLevelRadius / 16384`。
- **[读码推导]** level 15：半径 = 2^16 cm = 655 m，一个 128-texel 页 ≈ 10.2 m × 10.2 m，每 texel ≈ 8 cm。level 18：半径 5.2 km，一页 ≈ 82 m，每 texel ≈ 64 cm。**所以"室内厂房（几十米）落在 coarse level 15 的一个页里"是成立的** —— 这确实是 Maho 把 mip7 当兜底后出现"整块屋顶压到地面"的等价场景。

### 7.2 `ViewRadiusZ` / `ZRangeScale` 与消费点

```cpp
// :339 与 :383
	const double ViewRadiusZScale = CVarVirtualShadowMapClipmapZRangeScale.GetValueOnRenderThread();
	...
		double ViewRadiusZ = RawLevelRadius * ViewRadiusZScale;
```

- 默认 `ZRangeScale = 1000.0`（`:71-76`），CVar 描述明确警告："Should generally be at least 10 or it will result in excessive cache invalidations. Values that are too large cause depth imprecisions and shadow flickering."
- 消费点：`ViewRadiusZ` 传给缓存管理器 `ClipmapLevelEntry->UpdateClipmapLevel(..., RawLevelRadius, ViewCenter.Z, ViewRadiusZ, ...)`（`:413-421`）；随后若该 level 有有效缓存，则**用缓存钉死的深度范围覆盖**：
  ```cpp
  // :423-426
  		// Update min/max Z based on the cached page (if present and valid)
  		// We need to ensure we use a consistent depth range as the camera moves for each level
  		ViewCenterDeltaZ = ViewCenter.Z - ClipmapLevelEntry->Clipmap.ViewCenterZ;
  		ViewRadiusZ = ClipmapLevelEntry->Clipmap.ViewRadiusZ;
  ```
  → 然后进入 `Level.ViewToClip` 构造（正交投影 z 近远 = `ViewCenter.Z ± ViewRadiusZ`）。**这也是"跨 clipmap level 采样必须做 z 换算"的原因**（`ProjectionCommon.ush:169-172` 的 `NOTE: relative Z bias can change when caching is enabled due to cached levels pinning the depth range`）。

### 7.3 E14 关键判断题：UE 的"一页覆盖整层"在室内会不会把屋顶阴影错投到地面？

**直接答案：UE 的粗页机制在室内封闭场景下确实"一个页覆盖几十米"，但 UE 不让它参与近处不透明像素的着色 —— 靠的是下面 5 条被源码明确写死的机制，而不是"粗页只用于极远"这种推断。**

**(1) 逐像素标页保证"近处每个可见像素都有自己的细页"（主机制）**

- 每个可见 GBuffer 像素都按 `floor(log2(距离)) + bias` 算出**它自己那一级** clipmap level，并标该级 mip0 页（`PageMarking.usf:49-53, 144-158, 630-654`）。
- 采样端用**同一个公式**（`ProjectionCommon.ush:24-29, 390`）→ 标与采严格同构，不存在"标在粗级、采在细级"。
- 因此"室内地面像素"请求的是 level ≈ 6~9 的细页，而 coarse 的 15~18 级**根本不参与**，除非细页缺失（§5.2 的 LODOffset 回退）。

**(2) 页膨胀（dilation）把边缘/新露出区域的多余页也标上**

`PageMarking.usf:606-612, 124-141` + 默认 0.05：像素落在页边 5% 内就多标一邻页。这是"屏幕边缘/去遮挡"的专用补丁。

**(3) 回退链永远"同位置、更粗"，绝不会"换到别处"**

`PropagateMappedMips`（`PageManagement.usf:310-332` / `:353-380`）保证 `LODOffset` 指向的是**同一世界位置在更粗级/更粗 mip 上的页**，坐标由 `CalcClipmapOffsetLevelPage`（`ProjectionCommon.ush:180-189`）整数换算。所以回退只会造成"分辨率变粗/变糊"，不会造成"位置错位"。

**(4) 粗页被禁止包含细节几何，且小实例被剔除**

- 粗页 `Flags = VSM_FLAG_ALLOCATED`，**没有** `VSM_FLAG_DETAIL_GEOMETRY`（`PageMarking.usf:960` vs 精细页 `:109`）。
- 该位的语义（原文）：`"Marks pages that are _not_ coarse (i.e., "normal" pages) that should include all geometry and conversely to mark geometry that is "detail geometry" and which can skip rendering to coarse pages"`（`PageAccessCommon.ush:19-21`）。
- 剔除端：`OverlapsAnyValidPage(..., bDetailGeometry)` 要求 `(PageFlags & VSM_FLAG_DETAIL_GEOMETRY) != 0` 才接受（`PageOverlap.ush:99-100`）；小实例按 `CoarsePagePixelThreshold*`（16/1/4 px²，`Array.cpp:260-281`）从粗页剔除（`PageOverlap.ush:344-370`）。

**(5) 粗页只标"中心 4 页"，不标满整级**

`PageMarking.usf:977-987`：以 clipmap 原点投影为中心的 4 页。**UE 明确算过"这是不够覆盖整层的"，并且认为够用** —— 原文（`:968-973`）：

```
		// Idea here is the clipmaps already cover supersets of lower levels
		// Thus to get coarser pages we can just mark the center page(s) offset by a level/LOD bias
		// The limit on how far dense data goes out from the camera then becomes the world space size of the marked page(s) on the coarses clipmap
		// We could of course mark a broader set of pages in the coarses clipmap level, but the effective radius
		// even from just marking a single one is usually already large enough for the systems that need this
		// data (volumetric fog, translucent light volume).
```

**（E14 结论）** UE 不会"把屋顶阴影错投到地面"，因为它**从不用粗页去回答不透明像素的可见性问题**：粗页只服务"无法由屏幕像素驱动标页"的消费方（体雾、半透光体积），且不透明像素的近处页由机制 (1)(2) 保证、缺失时由 (3) 降级为"同位置更粗"。**真正会出现方块硬边的场景，恰恰是机制 (1) 或 (3) 失效**：标页点太稀（Maho 的 512 点）、页池不够（§4.3 空分支）、或错误地让粗页参与近处着色（Maho 的 mip7 兜底）。**[读码推导]** 这解释了为什么 Maho 的现象是"硬边方块"而不是"糊"：方块边界 = 页/块边界，说明是页级粒度直接进入了可见着色，而非平滑的 mip 降级。

---

## ⑧ 对 Maho 的最小正确实现清单（F15 / F16）

### 8.1 "要让屏幕每个像素都有一张正确页"所必需的机制（3–6 条）

| # | 机制 | UE 的 kernel / 函数 | 证据 | 必需 or 可选 |
|---|---|---|---|---|
| 1 | **逐像素（或逐 2×2 像素）GPU 标页**，从 SceneDepth 反投影、按 `floor(log2(距离))+bias` 选级、标该级 mip0 页 | `GeneratePageFlagsFromPixels` | `PageMarking.usf:446, 49-53, 144-158, 630-654`；`Array.cpp:2158-2270` | **必需**（没有它就没有"哪些页要画"的信息源） |
| 2 | **页请求表 + 页表 32-bit ABI + 页池 + 分配**（含"本帧可渲染 / 层级指针 / 无映射"三态） | `AllocateNewPageMappings` + `ShadowEncode/DecodePageTable` | `PhysicalPageManagement.usf:417-477`；`PageAccessCommon.ush:221-265` | **必需** |
| 3 | **缺页回退链**：细页缺失时指向同位置更粗页（`LODOffset`），并且**页表写入是单 DWORD 原子** | `PropagateMappedMips` | `PageManagement.usf:267-399`；`Array.cpp:2463-2478` | **必需**（没有它，任何一次缺页都是全亮/漏光；这正是"方块亮"的直接成因） |
| 4 | **未映射 = 全亮**（而不是黑、不是脏内存、不是最近页） | `InitVirtualShadowMapSampleResult` + `SampleVirtualShadowMapClipmap`/`SampleVirtualShadowMap` | `ProjectionCommon.ush:350-362, 201, 320, 524`；`Directional.ush:198` | **必需**（语义唯一化，否则调试无从下手） |
| 5 | **标与采同一套选级公式**（含同一份 `ResolutionLodBias`、`GlobalResolutionLodBias`、DOF/第一人称 bias） | `GetBiasedClipmapLevel` ↔ `CalcBiasedAbsoluteClipmapLevelForSampling` | `PageMarking.usf:49-53` ↔ `ProjectionCommon.ush:24-29, 390` | **必需**（不一致 = 系统性缺页） |
| 6 | **粗页兜底**（体雾/半透/远处的最低分辨率数据） | `MarkCoarsePages` + `MarkFullPageReceiverMask` | `PageMarking.usf:929-1011`；`Array.cpp:2076-2101` | **必需（但只对 volume/translucency）**；对不透明主路径是可选 |

### 8.2 可选优化（只影响性能/质量，不影响正确性）

| 机制 | 证据 | 何时引入 |
|---|---|---|
| 页膨胀（`PageDilationBorderSize` 0.05 + 对角抖动） | `PageMarking.usf:606-612, 124-141` | 出现"屏幕边缘/去遮挡处黑边或漏光"时 |
| receiver mask（4×4 子页位图 + 层级 mip） | `PageMarking.usf:76-85, 263-290`；`PageManagement.usf:238-261` | 要提升实例剔除效率、或解决"高分辨率 mip 没画该几何导致漏光"时（`ProjectionCommon.ush:476-484`） |
| froxel 标页（1 froxel ≈ 8×8 像素，矩形覆盖） | `PageMarking.usf:776-922` | 标页点密度不够、或已有 clustered light grid 时（**对 Maho 收益最大**） |
| per-page HZB + 间接 HZB 构建 | `PhysicalPageManagement.usf:934-1260`；`Array.cpp:3821-3903` | 页数多、overdraw 成瓶颈时 |
| 静态/动态双页合并（ArraySize=2） | `PhysicalPageManagement.usf:741-747, 897-930`；`Array.cpp:687-699` | 场景静态为主时（厂房很契合） |
| LRU + 年龄缓存（`MaxPageAgeSinceLastRequest`） | `PhysicalPageManagement.usf:226-415`；`CacheManager.cpp:82-88` | 相机移动慢、页复用率高时 |
| 页池压力 → 全局 LOD bias 反馈 | `CacheManager.cpp:706-763` | 页池一定不够时的优雅降级 |

### 8.3 对 Maho 现状的差异化建议（[Maho 对照]，只给方向不给代码）

1. **把"512 点 CPU 稀疏采样"换成 GPU 逐像素/逐 2×2 像素标页**（机制 1）。512 点在 1080p 下密度不足 1/4000，室内厂房的页边界必然落在采样点之间 → 硬边方块。
2. **删掉"整层 mip7 兜底"参与不透明着色**。若保留，只让它服务体雾/半透（照 UE 的 `bMarkCoarsePagesLocal` 语义），并对方向光改成"coarse clipmap level（相对相机距离的远端级）的 mip0 页"。
3. **必须实现 LODOffset 回退链**（机制 3）。这是"缺页 → 更糊"而不是"缺页 → 全亮方块"的唯一分界线。
4. 检查页池容量与页数预算：UE 默认 2048 页 @ 128 texel/page ≈ 128 MB；Maho 若远小于此，"池满空分支"（§4.3）会直接产生方块亮区。

---

## ⑨ 风险与坑（UE 注释中明说的 edge case）

| # | 坑 | UE 原文 / 证据 | 后果 |
|---|---|---|---|
| 1 | **粗页必须最先写，且不能与像素标页并行** | `Array.cpp:2077-2081`（"Must do this *first*" / "We avoid writing with atomics since that is much slower" / "we also cannot overlap this pass"） | 顺序错了 → 粗页覆盖精细页 → 细节几何丢失 |
| 2 | **页池耗尽时是"静默放弃"，不是驱逐** | `PhysicalPageManagement.usf:467-474`（"some parts get no physical backing provided. Post this error condition back to the host somehow!"） | 大块区域全亮；只能在 CPU 侧靠 `FeedbackStatusCS` 发现 |
| 3 | **`LODOffset` 传播存在已知数据竞争，靠"单 DWORD 原子 + 只读 bThisLODValid 页"兜住** | `PageManagement.usf:370-373`；`Array.cpp:2329`（"TODO: should be uint8 - but atomics prevent this"） | 若把页表换成非原子多字段写入 → 撕裂 |
| 4 | **clipmap 平移会让上一帧的页表项失效** | `PhysicalPageManagement.usf:184-199`（`NextVirtualShadowMapData` + `PageAddressOffset`，越界即丢页） | 相机快速移动时整帧掉页 → 闪烁 |
| 5 | **缓存的 level 会钉死深度范围**，所以跨 level 采样的 z 换算依赖缓存状态 | `ProjectionCommon.ush:169-172`（"relative Z bias can change when caching is enabled due to cached levels pinning the depth range"） | 跨 level 回退时深度偏差 → 自阴影/漏光 |
| 6 | **`ZRangeScale` 太小会疯狂失效，太大则深度精度不足/闪烁** | `VirtualShadowMapClipmap.cpp:74`（CVar 描述原文） | 默认 1000，别随便调小 |
| 7 | **receiver mask + 贪心 mip = 必然漏光** | `ProjectionCommon.ush:476-480`（"We cannot use greedy mip selection in this case since the higher res mips may not have the rendered geometry"） | 用了 mask 就必须用接收者深度算 mip |
| 8 | **粗页极易被失效、且非 Nanite 几何进粗页很贵** | `PageMarking.usf:958-959` | 粗页覆盖率一高，帧时间爆炸 |
| 9 | **单页 VSM 必须全部塞进首页** | `Array.cpp:1922-1923`（`static_assert(VSM_MAX_SINGLE_PAGE_SHADOW_MAPS <= VSM_PAGE_SIZE * VSM_PAGE_SIZE, "All single-page SMs must fit in a single page.")`） | 改常量会编译期炸 |
| 10 | **Hmip 位数上限 8 级** | `Array.h:85`（`static_assert(MaxMipLevels <= 8, ">8 mips requires more PageFlags bits.")`）；`PageAccessCommon.ush:45-51` | 加 mip → 要重排页标志位 |
| 11 | **页表/请求表都用 R32_UINT，因为需要原子** | `Array.cpp:2005, 2010, 2329`（"TODO: should be uint8 - but atomics prevent this"） | 别为了省内存改成 R8 |
| 12 | **`AppendPhysicalPageLists` 若丢一个索引就永久丢一个物理页** | `PhysicalPageManagement.usf:690-706`（"If we were to lose any indices or list entries then we would also (permanently) lose actual physical pages"） | 移植时这条前缀和逻辑必须逐行对拍 |
| 13 | **`EPageFlags` 只允许 `VSM_FLAG_*`（不能带 `VSM_EXTENDED_*`）参与层级查找** | `PageOverlap.ush:75-77`；`PageAccessCommon.ush:23-25`（"These are *NOT* valid to be used with hierarchical flag lookups!"） | 用错位段 → 剔除全错 |
| 14 | **`MarkPage` 对单页 VSM 是硬错误** | `PageMarking.usf:91-92`（`checkSlow(!IsSinglePageVirtualShadowMap(VirtualShadowMapId))` + 注释 "MarkPage (or mark pixel pages) should never run for a distant light."） | 给 distant light 走像素标页路径会直接踩断言 |

---

## 附录 A：本报告引用的全部文件（相对路径）

| 文件 | 引用行号 |
|---|---|
| `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h` | 11-29, 45-55, 91-95, 116-134, 136-155 |
| `Engine/Shaders/Shared/SingleLayerWaterDefinitions.h` | 10 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf` | 32-142, 144-158, 168-179, 182-291, 294-301, 386-473, 484-745, 776-922, 926-1011 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush` | 12-57, 59-97, 99-199, 201-218, 221-328, 330-350 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush` | 15-29, 33-72, 74-137, 139-189, 191-264, 313-333, 350-362, 378-442, 452-525 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush` | 38-71, 124-140, 189-200 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush` | 42-48, 114-133, 308-309, 426-487 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionStructs.ush` | 10-116 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageManagement.usf` | 43-52, 56-107, 154-263, 267-399 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf` | 22-144, 154-220, 226-415, 417-477, 479-614, 616-735, 741-1045, 1152-1295 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPerPageDispatch.ush` | 30-99 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageOverlap.ush` | 27, 70-141, 344-370 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheInvalidation.ush` | 92, 108, 140 |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapBuildPerPageDrawCommands.usf` | 20-109, 373-396, 443-486 |
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp` | 56-62, 78-100, 118-190, 255-290, 383-409, 600-775, 1804-2575, 2577-2593, 2964-3138, 3821-3903 |
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h` | 60-94, 332, 355, 451 |
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp` | 27-76, 129-155, 160-165, 174-182, 230-239, 339-429, 500-568 |
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.h` | 31-32 |
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp` | 78-123, 706-763, 1498-1502 |
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.h` | 113, 161, 284, 503 |
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapShaders.h` | 12-59 |
| `Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp` | 77-104, 330-347, 380-450 |
| `Engine/Source/Runtime/Renderer/Private/RendererPrivateUtils.h` | 462-485 |
| `Engine/Source/Runtime/Renderer/Public/InstanceCulling/InstanceCullingContext.h` | 94 |

## 附录 B：与已有蒸馏报告的关系

同目录已有 `VSM_AND_GTAO_UE56_DISTILL.md`（VSM + GTAO 全链路总览版）。本文是它的**专题深挖**，不重复其 GTAO 部分；两文在以下事实上一致，本文给出了逐行证据：

- 页表 32-bit ABI 与 `LODOffset` 是"细 mip 没页时用粗 mip"的唯一合法路径；
- 未映射页在采样端等价于"全亮"；
- 方向光 coarse levels = 15~18，局部光/distant = mip 7；
- 页池 2048 页，压力反馈走全局 LOD bias。

本文**新增**的、原文未展开的内容：`MarkCoarsePages` 的 4 页/1 页精确语义与"方向光 mip0 vs 局部光 mip7"的分野、`PropagateMappedMips` 的双分支（跨 clipmap level / 跨 mip）逐行、4 条页链表状态机、间接参数 4 类结构、`MarkFullPageReceiverMask` 必须写满的原因链、以及 E14 室内场景判断题的 5 条机制证据。