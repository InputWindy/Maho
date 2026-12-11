# VSM GPU 标页 / 物理页分配 / CSM 深度范围 / 光照解析积分 —— UE 5.6 源码工业蒸馏

> **用途**：Maho 移植「VSM GPU 标页（page marking）→ 物理页分配 → 页表重建 → 采样端射线长度」与「CSM 正交深度范围」「点/管/矩形光解析积分」时的**唯一施工依据**。
> **语料**：仅 `Engine/Shaders`、`Engine/Source`、`Engine/Plugins`，全程只读（红线 R20）。
> **证据纪律**：
> - 每条结论后跟 `Engine/...:行号`，行号均为实际读到的行；侦察员没给的内容本文件一律不写（见附录 A）。
> - `[原文]` = 直接引自 UE 源码；`[推导]` = 由已引用的原文做代数/位运算推出的工程量（含全部 Maho 侧设计），**不是 UE 注释原话**。
> **一句话总纲**：UE 的标页**不是世界空间采样**，而是「**全屏 1/4 密度像素 + froxel tile + 每盏灯的 clipmap/mip 选择 + 页膨胀 + 接收者掩码原子或**」五条通路共同写入一张与 page table 同尺寸的 `RWTexture2D<uint> PageRequestFlags`；物理页分配是**完全 GPU 化的四链表 LRU 栈分配器**；CSM 深度范围靠**对称钳制 ±5000 撑大正交 z 范围**而不是推远光源眼点；方向光 SMRT 射线长度 **∝ 视深**，点/管光衰减是**解析积分（LineIrradiance）而非 1/d² 近似**。

---

## 〇、先校正 8 个会直接导致误判的符号事实

按错误名字去 grep 会得到「UE 没这个功能」的假结论，所以先立此表。所有条目均来自本次侦察。

| 常见误称 | UE 5.6 的真实情况 | 证据 |
|---|---|---|
| `FVSMPageDrawCommands`（页级间接绘制参数结构） | **5.6 里不存在**。全 `Engine/Source` + `Engine/Shaders` 无此符号（唯一命中是 `IndirectArgsNumWords`）。页级绘制命令由三件东西组合表达：①每 draw 1 个 uint 的 `FDrawCommandDesc`；②每(页-实例) 12 B 的 `FVSMVisibleInstanceCmd`；③真正的 `FRHIDrawIndexedIndirectParameters` 5 dword | `Engine/Shaders/Private/InstanceCulling/InstanceCullingCommon.ush:16-34`；`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:116-121`；`Engine/Source/Runtime/Renderer/Public/InstanceCulling/InstanceCullingContext.h:94` |
| 像素标页 kernel 名带 `CS` 后缀 | **HLSL 入口名是 `GeneratePageFlagsFromPixels`（无 CS）**，带 CS 的是 C++ `FGlobalShader` 类名 `FGeneratePageFlagsFromPixelsCS`。而 froxel 通路的 kernel 名**确实带 CS**：`GeneratePageFlagsFromFroxelsCS` | kernel 声明 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:444-450`；froxel kernel `:776-792`；C++ 类名 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2157-2324` |
| 页内 tile 数 = 32 | **`TILES_PER_PAGE_1D = 16`**（页 128² = 4×4 个 32×32 tile，每 tile 16×16 线程 × 每线程 2×2 texel） | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:749-768` |
| 页表能编码 16 bit 物理页地址 | **页表里 x/y 各只有 10 bit（`&0x3FF`）**，单轴 ≤1024 页；16 bit 的 `PhysicalPageAddressBits` 是另一回事。**页表编码才是真瓶颈** | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:238-263` |
| `MaxPhysicalPages` = cvar 值 | cvar `r.Shadow.Virtual.MaxPhysicalPages` 默认 **2048**，但实际值被**向上取整到 `PhysicalPagesX` 的整数倍**：`MaxPhysicalPages = PhysicalPagesX * PhysicalPagesY` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:91-100, 682-685` |
| 页链表 = 5 条 | **4 条**：LRU / AVAILABLE / EMPTY / REQUESTED | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:29-43` |
| `DepthRangeClamp` 是上限 | 它是**下限**：只把小 cascade 的深度范围**撑大**，绝不缩小；且 `5000` 是**硬编码**、无 CVar（源码注释 `//@todo - expose this value to the ini`） | `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1053-1059`；`:1056` |
| 点光衰减是 `1/(d²+r²)` | **是 `1/(d²+1)`**，`+1` 与半径无关（`DistBiasSqr = 1` 常数），注释原文 `// Sphere falloff (technically just 1/d2 but this avoids inf)` | `Engine/Shaders/Private/DeferredLightingCommon.ush:320, 512` |

---

## ① 逐像素标页 `GeneratePageFlagsFromPixels` + froxel 标页 `GeneratePageFlagsFromFroxelsCS`

### 1.1 因果链（两条通路共用后半段）

```
[像素通路] SceneDepth.Load → DeviceZ → ConvertFromDeviceZ → SvPosition → ×View.SVPositionToTranslatedWorld → TranslatedWorld
[Froxel通路] FroxelIndex → FroxelCoord → view-space AABB → 在 shadow clip 空间做 BoxCull → 屏幕矩形 → 页矩形
                                                    ↓
        每盏相关灯：TranslatedWorldToShadowUVMatrix → ShadowUVz → (mip: clipmap 级 或 local footprint) → PageAddress(>>7)
                                                    ↓
        CalcPageOffset → PageOffset.GetResourceAddress() → OutPageRequestFlags[texel] = Flags
                                                    ↓
        bEnableReceiverMasks ? InterlockedOr(OutPageReceiverMasks[addr*2+quadrant], bit) : ∅
```
[推导，依据 `VirtualShadowMapPageMarking.usf:403-422, 492, 596-667, 87-142`]

### 1.2 `GeneratePageFlagsFromPixels` 的 numthreads / dispatch / PixelStride

**线程组尺寸复用单层水（SLW）的 tile 尺寸**，注释写明原因（tile mask 测试要同尺寸才能高效标量化）：

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:444-450`
```hlsl
// Note: we use the tile size defined by the water as the group-size - this is needed because the tile mask testing code relies on the size being the same to scalarize efficiently.
[numthreads(SLW_TILE_SIZE_XY, SLW_TILE_SIZE_XY, 1)]
void GeneratePageFlagsFromPixels(
	uint3 InGroupId : SV_GroupID,
	uint  GroupIndex : SV_GroupIndex,
	uint3 GroupThreadId : SV_GroupThreadID,
	uint3 DispatchThreadId : SV_DispatchThreadID)
```
- `SLW_TILE_SIZE_XY = 8` → **8×8 = 64 线程/组**。`Engine/Shaders/Shared/SingleLayerWaterDefinitions.h:10`

C++ 侧 GridSize（两级 `DivideAndRoundUp`）：

`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2238-2240`
```cpp
const FIntPoint StridedPixelSize = FIntPoint::DivideAndRoundUp(View.ViewRect.Size(), PixelStride);
// Note: we use the tile size defined by the water as the group-size ...
const FIntPoint GridSize = FIntPoint::DivideAndRoundUp(StridedPixelSize, SLW_TILE_SIZE_XY);
```
dispatch（Z 恒为 1）：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2265-2270`
```cpp
FComputeShaderUtils::AddPass(..., RDG_EVENT_NAME("GeneratePageFlagsFromPixels(%s,%s%sNumShadowMaps=%d,{%d,%d})", ...),
    ComputeShader, PassParameters, FIntVector(GridSize.X, GridSize.Y, 1));
```

**dispatch 尺寸公式 `[推导，由上两式代入]`**
```
GridSize = ceil( ceil(ViewRect.Size() / PixelStride) / 8 )
总线程数 = GridSize.x * GridSize.y * 64
```
默认 `PixelStride = (2,2)`，一个 8×8 组覆盖 **16×16 屏幕像素**，即**每 4 个像素采 1 个、扫满整个 viewport**（不是采固定数量的世界点）。

`PixelStride` 的来源与默认值（两个 cvar，默认都是 **2**，运行时 clamp 到 [1,128]）：

`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:383-396`
```cpp
static TAutoConsoleVariable<int32> CVarVirtualShadowMapPageMarkingPixelStrideX(
	TEXT("r.Shadow.Virtual.PageMarkingPixelStrideX"), 2,
	TEXT("During page marking, instead of testing every screen pixel, test every Nth pixel.\n") ...
static TAutoConsoleVariable<int32> CVarVirtualShadowMapPageMarkingPixelStrideY(
	TEXT("r.Shadow.Virtual.PageMarkingPixelStrideY"), 2, ...
```
`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2191-2193, 2236`
```cpp
const FIntPoint PixelStride(
	FMath::Clamp(CVarVirtualShadowMapPageMarkingPixelStrideX.GetValueOnRenderThread(), 1, 128),
	FMath::Clamp(CVarVirtualShadowMapPageMarkingPixelStrideY.GetValueOnRenderThread(), 1, 128));
...
PassParameters->PixelStride = PixelStride;
```

HLSL 侧声明 `uint2 PixelStride;`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:386`）；像素索引用**全局线程 ID 乘 stride**（不是 group 内 ID）：

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:467-473`
```hlsl
const uint2 PixelLocalPos = DispatchThreadId.xy * PixelStride;
const uint2 PixelPos = uint2(View.ViewRectMin.xy) + PixelLocalPos;

if (any(PixelPos >= uint2(View.ViewRectMin.xy + View.ViewSizeAndInvSize.xy)))
{
	return;
}
```

两条间接 dispatch 变体（同一函数，改参数来源）：HairStrands 走 `TileIndirectDispatchBuffer`（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2249-2256`），Froxel 走 `FroxelArgsRDG`（`:2300-2306`）。

### 1.3 深度 → 世界：`InitPositionData` 完整函数体 `[原文]`

深度读取是**直接 Load 场景深度**，不经任何滤波：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:492` `DeviceZ = LookupDeviceZ(PixelPos);`，其定义 `Engine/Shaders/Private/SceneTexturesCommon.ush:86-93`
```hlsl
float LookupDeviceZ(uint2 PixelPos)
{
#if SCENE_TEXTURES_DISABLED
	return SCENE_TEXTURES_DISABLED_SCENE_DEPTH_VALUE;
#else
	return SceneTexturesStruct.SceneDepthTexture.Load(int3(PixelPos, 0)).r;
#endif
}
```

反投影唯一入口 `InitPositionData`（**四元组：DeviceZ → 线性 SceneDepth → SvPosition → TranslatedWorld**）：

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:403-422`
```hlsl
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
`FPositionData` 字段顺序 `[原文]` / 偏移 `[推导]`：`SceneDepth@0, SvPosition@4(float4), TranslatedWorldPosition@20(float3), DeviceZ@32`，共 **36 B**（HLSL 局部 struct 按 4 B 对齐）。

两个被调用的数学：
- `SvPositionToTranslatedWorld`（`Engine/Shaders/Private/Common.ush:1578-1583`）：
```hlsl
float3 SvPositionToTranslatedWorld(float4 SvPosition)
{
	float4 HomWorldPos = mul(float4(SvPosition.xyz, 1), View.SVPositionToTranslatedWorld);
	return HomWorldPos.xyz / HomWorldPos.w;
}
```
- `ConvertFromDeviceZ`（`Engine/Shaders/Private/Common.ush:1427` 起，透视/正交统一）把 depth buffer 的 Z/W 变成线性世界深度；其输出供 `CalculateResolutionBiasFromDepthOfField`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:425-438`）与局部光 footprint 使用。

**一个像素最多产生 3 个世界位置**，各自都要标页：Primary（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:596`）、Water（`:599`，`PERMUTATION_WATER_DEPTH`）、Translucency 前层（`:603`，`PERMUTATION_TRANSLUCENCY_DEPTH`）；标页调用分别在 `:653 / :659 / :667`。

### 1.4 五个 Mark 函数完整函数体 `[原文]`

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:70-74`（唯一的页标志写入口）
```hlsl
void MarkPageAddress(FVSMPageOffset PageOffset, uint Flags)
{
	// checkStructuredBufferAccessSlow(OutPageRequestFlags, PageOffset.GetResourceAddress());
	OutPageRequestFlags[PageOffset.GetResourceAddress()] = Flags;
}
```

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:76-85`（8×8 接收者掩码 → 4×4 子掩码 + 2×2 象限，原子或）
```hlsl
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
```

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:87-142`（单像素 → mip 页 → 可选页膨胀）
```hlsl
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
	bool bInClip = ShadowUVz.w > 0.0f && 
		all(and(ShadowUVz.xyz <= ShadowUVz.w,
				ShadowUVz.xyz >= float3(-ShadowUVz.ww, 0.0f)));
	if (!bInClip)
	{
		return;
	}
	// Normal pages marked through pixel processing are not "coarse" and should include "detail geometry"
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
> 注意 `bInClip` 的**非对称**判据：`xyz <= w` 而 `xyz >= (-w, -w, 0)` —— **z 只判 `≥0`**（reverse-Z 的近平面），xy 判 `±w`。这是能同时兼容正交与透视的写法。

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:144-158`（clipmap 级选择）
```hlsl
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
级别公式：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:49-53`
```hlsl
int GetBiasedClipmapLevel(FVirtualShadowMapProjectionShaderData BaseProjectionData, float3 TranslatedWorldPosition, float ExtraBias)
{
	float BiasedLevel = CalcAbsoluteClipmapLevel(BaseProjectionData, TranslatedWorldPosition) + BaseProjectionData.ResolutionLodBias + VirtualShadowMap.GlobalResolutionLodBias + ExtraBias;
	return int(floor(BiasedLevel));
}
```
其中 `CalcAbsoluteClipmapLevel = log2(length(TranslatedWorldPosition + (-ClipmapWorldOriginOffset + ViewToShadowTranslation)))`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:15-21`）。
**关键因果** `[推导，由该式]`：clipmap 级**只由「到 clipmap 原点的世界距离」决定，与屏幕分辨率无关** → 阴影分辨率随距离衰减是几何因果，不是启发式。

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:929-936`（整页接收者掩码：四条 uint 直接写，**非原子**）
```hlsl
void MarkFullPageReceiverMask(FVSMPageOffset PageOffset)
{
	// atomic or the mask onto the approapriate sub-word
	OutPageReceiverMasks[PageOffset.GetResourceAddress() * 2u + uint2(0,0)] = 0xFFFFu;
	OutPageReceiverMasks[PageOffset.GetResourceAddress() * 2u + uint2(1,0)] = 0xFFFFu;
	OutPageReceiverMasks[PageOffset.GetResourceAddress() * 2u + uint2(0,1)] = 0xFFFFu;
	OutPageReceiverMasks[PageOffset.GetResourceAddress() * 2u + uint2(1,1)] = 0xFFFFu;
}
```

**页膨胀抖动图案**（每线程按 `GroupIndex` 取一对对角方向，只标 2 个额外页）：

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:606-612`
```hlsl
// Dither pattern for page dilation
// We don't need to to check all 8 adjacent pages; as long as there's at least a single pixel near the edge
// the adjacent one will get mapped. In practice only checking one diagonal seems to work fine and have minimal overhead.
const float2 PageDilationDither = float2(
	(GroupIndex & 1) ? 1.0f : -1.0f,
	(GroupIndex & 2) ? 1.0f : -1.0f);
```

### 1.5 输出 UAV 的格式、尺寸与寻址公式

声明（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:33-35`）：
```hlsl
RWTexture2D<uint> OutPageRequestFlags;
RWTexture2D<uint> OutPageReceiverMasks;
StructuredBuffer<int> DirectionalLightIds;
```
C++ 绑定与清零（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2005-2017`）：
```cpp
// TODO: should be uint8 - but atomics prevent this
PageRequestFlagsRDG = AllocatePageTable(false, PF_R32_UINT, TEXT("Shadow.Virtual.PageRequestFlags"));
AddClearPageTableUAVPass(GraphBuilder, PageRequestFlagsRDG, 0u);
if (UniformParameters.bEnableReceiverMasks)
{
	// TODO: should be uint16 - but atomics prevent this
	PageReceiverMasksRDG = AllocatePageTable(true, PF_R32_UINT, TEXT("Shadow.Virtual.PageReceiverMasks"), 2u);
	AddClearPageTableUAVPass(GraphBuilder, PageReceiverMasksRDG, 0u, 2u);
}
```
`AllocatePageTable` 的尺寸/格式/mip 公式（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1937-1948`）：
```cpp
return GraphBuilder.CreateTexture(
	FRDGTextureDesc::Create2D(
		PageTableTextureSize * SampleStride, 
		PixelFormat, 
		FClearValueBinding(0), 
		TexCreate_ShaderResource | TexCreate_UAV | TexCreate_AtomicCompatible,
		// Technically one Hmip too little but the 1x1 level is meaningless as it mixes the info from all the various mip levels. 
		bAllocateMipLevels ? (VSM_LOG2_PAGE_SIZE + SampleStride / 2u): 1u), 
	DebugName);
```
→ `[推导，代入 SampleStride]`
| 资源 | 尺寸 | 格式 | mip | 证据 |
|---|---|---|---|---|
| `PageRequestFlags` | `PageTableTextureSize` | `PF_R32_UINT` | **1** | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2006, 1937-1948` |
| `PageReceiverMasks` | `2·PageTableTextureSize`（X、Y **各乘 2**） | `PF_R32_UINT` | **8**（`7 + 2/2`） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2011` |

`PageTableTextureSize = (NumPageTablesEntriesPerRow·128) × (NumPageTableRows·192)`（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1928-1931`），其中 `192 = VSM_PAGE_TABLE_TEX2D_SIZE_Y = 128 + 64`（`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:28-29`）。

**页表寻址全公式 `[原文 + 推导]`（全部来自 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush`）**
```
LevelTexelOffset = CalcPageTableLevelOffset(VSMTexelId, Mip)                 // :124-144
  single-page SM: y = Id >> 7 ;  x = Id & (VSM_PAGE_SIZE-1)                   //   :131-132
  full SM:        FullId = (Id - VSM_MAX_SINGLE_PAGE_SHADOW_MAPS) + 1         //   :137
                  y = (FullId >> PageTableRowShift) * 192                     //   :141
                  x = (FullId & PageTableRowMask) * 128 + CalcLevelOffsets(Mip)//   :141 (mip tail 布局 :84-97)
PageOffset        = LevelTexelOffset + PageAddress                             // :181-193
PageOffset        = CalcPageOffset(Id, Mip, PageAddress)                      // :195-199
资源地址           = PageOffset.GetResourceAddress()  // = 2D texel 坐标，不是线性索引   // :159-162
PageFlags 地址     = PageOffset.GetResourceAddress()
ReceiverMask 地址  = GetResourceAddress()*2 + MaskQuadrant(0..1,0..1)          // PageMarking.usf:84
                     其中 MaskAddress = (VirtualAddress >> 4) & 3, bit6 = 象限    // :80-82
```
页表条目（物理页指针）位编码 `[原文]`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:221-254`）：
```
[0:9]   PageAddress.x        [10:19] PageAddress.y
[20:25] LODOffset（指向更粗一级的已映射页）   [30] bValidForRendering   [31] bAnyLODValid
```

### 1.6 `GeneratePageFlagsFromFroxelsCS`：froxel → 屏幕矩形 → 页矩形 → 逐页标记

kernel 头与线程映射：**1 线程 = 1 froxel**（既不是 1 像素，也不是 1 页），dispatch 用 froxel 的**间接参数**：

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:776-792`
```hlsl
[numthreads(FROXEL_INDIRECT_ARG_WORKGROUP_SIZE, 1, 1)]      // = 64
void GeneratePageFlagsFromFroxelsCS(uint FroxelIndex : SV_DispatchThreadID)
{
	uint FroxelCount = FroxelArgs[3];
	if (FroxelIndex >= FroxelCount) { return; }
	int3 FroxelCoord = LoadFroxel(FroxelIndex);

	float3 FroxelCenterView = GetFroxelViewSpaceCenter(FroxelCoord);
	float3 FroxelCenterTranslatedWorld = mul(float4(FroxelCenterView, 1.0f), View.ViewToTranslatedWorld).xyz;
	FFroxelViewBounds FroxelViewAabb = GetFroxelViewSpaceAABB(FroxelCoord);
```
- `FROXEL_INDIRECT_ARG_WORKGROUP_SIZE = 64`（`Engine/Shaders/Private/Froxel/FroxelDefinitions.h:14`）；`FROXEL_TILE_SIZE = 8`（`:10`）。
- froxel view-space 中心 `Engine/Shaders/Private/Froxel/Froxel.ush:88-97`（透视时 `TMPXY * Z`）、AABB `:105-129`（含 `FroxelRadius`）。
- C++ dispatch：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2300-2306`（`ArgsOffset` 区分主视图与 SLW 第二个 pass）。

**核心：用 froxel 的 view-space AABB 在 shadow 的 clip 空间做一次 box-frustum 裁剪，取紧屏幕矩形，再 `>>7` 得页矩形**（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:200-225`）：
```hlsl
	float4x4 UVToClip;
	UVToClip[0] = float4(2, 0, 0, 0);
	UVToClip[1] = float4(0, -2, 0, 0);
	UVToClip[2] = float4(0, 0, 1, 0);
	UVToClip[3] = float4(-1, 1, 0, 1);

	float3 ViewToShadowTranslation = DFFastLocalSubtractDemote(ProjectionData.PreViewTranslation, PrimaryView.PreViewTranslation);

	float4x4 ViewToShadowTranslatedWorld = PrimaryView.ViewToTranslatedWorld;
	ViewToShadowTranslatedWorld[3].xyz += DFFastLocalSubtractDemote(ProjectionData.PreViewTranslation, PrimaryView.PreViewTranslation);
	// Get the culled footprint in the clipmap level
	FFrustumCullData Cull = BoxCullFrustum(
		(FroxelViewAabb.Max + FroxelViewAabb.Min) * 0.5f,
		(FroxelViewAabb.Max - FroxelViewAabb.Min) * 0.5f, 
		ViewToShadowTranslatedWorld,
		mul(ProjectionData.TranslatedWorldToShadowUVMatrix, UVToClip),
		ProjectionData.ShadowViewToClipMatrix,
		bIsOrtho, bNearClip, false /*bSkipFrustumCull*/);

	if (!Cull.bIsVisible)
	{
		return;
	}

	FScreenRect Rect = GetScreenRect(int4(0, 0, VSM_VIRTUAL_MAX_RESOLUTION_XY >> MipLevel, VSM_VIRTUAL_MAX_RESOLUTION_XY >> MipLevel), Cull, 4);
	uint4 RectPages = uint4(Rect.Pixels) >> VSM_LOG2_PAGE_SIZE;
```
`UVToClip` 的位含义 `[原文]`：`x = 2u−1`、`y = 1−2v`、`z = z`、`w = 1` —— 即**UV 原点左上、NDC y 向上**（D3D 约定）。这是第 ⑥ 章 GLSL/Vulkan Y 方向换算的第一个点。
`GetScreenRect`（`Engine/Shaders/Private/Nanite/NaniteHZBCull.ush:71-107`）用**像素中心覆盖**做紧包围（不是 floor/ceil 保守包围）；`DesiredFootprintPixels=4` 只影响 HZB mip 选择，**不影响 `Pixels`**。

逐页标记 + 接收者掩码矩形（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:253-290`）：
```hlsl
	FVirtualSMLevelOffset PageTableLevelOffset = CalcPageTableLevelOffset(ProjectionData.VirtualShadowMapId, MipLevel);
	for (uint y = RectPages.y; y <= RectPages.w; ++y)
	{
		for (uint x = RectPages.x; x <= RectPages.z; ++x)
		{
			FVSMPageOffset PageFlagOffset = CalcPageOffset(PageTableLevelOffset, MipLevel, uint2(x, y));
			MarkPageAddress(PageFlagOffset, Flags);
		}
	}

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
				// Offset to 4x4 sub mask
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
`MakeMask4x4`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:168-179`）—— 一条乘法生成 16 bit 的 2D 矩形掩码：
```hlsl
uint MakeMask4x4(uint2 Min, uint2 Max)
{
	uint NumXBits = Max.x - Min.x + 1u;
	uint XMask = BitFieldMaskU32(NumXBits, Min.x);

	uint MaxY4 = Max.y << 2u;
	uint MinY4 = Min.y << 2u;
	uint NumYBits = MaxY4 - MinY4 + 4u;
	uint YMask = BitFieldMaskU32(NumYBits, MinY4);
	uint RowMult = 0x1111u & YMask;
	return XMask * RowMult;
}
```
两条入口：方向光/局部光分别走 `MarkPageClipmapFroxel(...)`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:294-321`）与 `MarkPageFroxel(...)`（`:841-853`）。局部光先按 cube face 偏移 VSM id，再按 footprint 定 mip：

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:909-919`
```hlsl
			int VirtualShadowMapId = LightData.Internal.VirtualShadowMapId;
			bool bSpotLight = GetLightSpotAngles(LightData).x > -2.0f;
			if( !bSpotLight )
			{
				VirtualShadowMapId += VirtualShadowMapGetCubeFace(-ToLight);
			}

			FVirtualShadowMapProjectionShaderData ProjectionData = GetVirtualShadowMapProjectionData(VirtualShadowMapId);
			uint MipLevel = GetMipLevelLocal(ProjectionData, FroxelCenterTranslatedWorld, FroxelCenterView.z, LocalExtraBias);

			MarkPageFroxel(ProjectionData, bUsePageDilation, PageDilationOffset, FroxelCenterTranslatedWorld, FroxelViewAabb, MipLevel, false, DebugDrawSetup);
```
footprint → mip（`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:137-155`，纯 log2 + `MipMode` 强制奇偶）：
```hlsl
inline uint GetMipLevelLocal(float Footprint, uint MipMode, float ShadowMapResolutionLodBias, float GlobalResolutionLodBias, float ExtraBias = 0.0f)
{
	float MipLevelFloat = log2(Footprint) + ShadowMapResolutionLodBias + GlobalResolutionLodBias + ExtraBias;
	uint MipLevel = uint(max(floor(MipLevelFloat), 0.0f));
	MipLevel = min(MipLevel, (VSM_MAX_MIP_LEVELS - 1U));
	if (MipMode == 1)      { MipLevel &= ~(1U); }   // Even mips
	else if (MipMode == 2) { MipLevel |= 1U; }      // Odd mips
	return MipLevel;
}
```
局部光 footprint 的物理含义 `[原文]`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:33-55`）：把「一个相机像素在该深度处的世界半径」投到光源 clip 空间，量纲为 `RadiusClip * 2*VSM_VIRTUAL_MAX_RESOLUTION_XY`。

### 1.7 两个必须先跑的配套 kernel（否则像素通路会遍历无穷多灯）

1. **`PruneLightGridCS`**（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:328-384`，`[numthreads(VSM_DEFAULT_CS_GROUP_X,1,1)]` = 256）：把 light grid 里**没有 VSM 的灯剔除**，并把 distant(single-page) 灯**排序到末尾**；于是像素循环遇到 distant 灯即可 `break`（注释 `If we hit a distant light, we're done as we sorted those to the end. See PruneLightGridCS.`，见 `:688-692`、`:868-872`）。
2. **`MarkCoarsePages`**（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:938-1011`，256 线程）：线程 ID 在「full SM 段」与「single-page SM 段」之间重映射：
```hlsl
	uint VirtualShadowMapId = DispatchThreadId;
	if (VirtualShadowMapId < VirtualShadowMap.NumFullShadowMaps)
	{
		VirtualShadowMapId += VSM_MAX_SINGLE_PAGE_SHADOW_MAPS;
	}
	else
	{
		VirtualShadowMapId -= VirtualShadowMap.NumFullShadowMaps;
		if (VirtualShadowMapId >= VirtualShadowMap.NumSinglePageShadowMaps) { return; }
	}
	...
	uint Flags = VSM_FLAG_ALLOCATED;      // 粗页只有 ALLOCATED，没有 DETAIL_GEOMETRY
```
方向光粗页只标 clipmap 中心周围**4 页**（mip 0）：
```hlsl
	else if (ProjectionData.LightType == LIGHT_TYPE_DIRECTIONAL)
	{
		if (ProjectionData.bIsCoarseClipLevel)
		{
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
```
语义（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:958-973` 注释 `[原文]`）：粗页很大、极易被任何移动物体失效，所以默认只标 clipmap 中心 4 页；靠「clipmap 已覆盖更细层级的超集」保证「离相机越远、粗页有效半径越大」。
C++ dispatch `DivideAndRoundUp(GetNumShadowMaps(), 256)`（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2099`），且**必须在像素通路之前**跑（`:2076-2083`：粗页写 Flags 无原子，后面像素页会覆盖它）。

### 1.8 ① 章可照抄清单

**常量（全部 `[原文]`）**
| 常量 | 值 | 出处 |
|---|---|---|
| `SLW_TILE_SIZE_XY` | 8（线程组 8×8） | `Engine/Shaders/Shared/SingleLayerWaterDefinitions.h:10` |
| `r.Shadow.Virtual.PageMarkingPixelStrideX/Y` | 2 / 2，clamp [1,128] | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:383-396, 2191-2193` |
| `VSM_LOG2_PAGE_SIZE` / `VSM_PAGE_SIZE` / `_MASK` | 7 / 128 / `0x7F` | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:11-13` |
| `VSM_LOG2_RECEIVER_MASK_SIZE` / `VSM_RECEIVER_MASK_SUBMASK` | 3（8×8）/ 2（4×4） | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:22-25` |
| `VSM_VIRTUAL_MAX_RESOLUTION_XY` | 16384 | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:18` |
| `FROXEL_TILE_SIZE` / `FROXEL_INDIRECT_ARG_WORKGROUP_SIZE` | 8 / 64 | `Engine/Shaders/Private/Froxel/FroxelDefinitions.h:10, 14` |
| 标页 Flags（像素/froxel 通路） | `VSM_FLAG_ALLOCATED \| VSM_FLAG_DETAIL_GEOMETRY` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:87-142, 294-321` |
| 标页 Flags（粗页通路） | `VSM_FLAG_ALLOCATED` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:938-1011` |
| 页膨胀邻域 | 2 个对角页 + `GroupIndex` 抖动 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:125-141, 606-612` |

**dispatch 尺寸**
| pass | 尺寸 | 出处 |
|---|---|---|
| `GeneratePageFlagsFromPixels` | `FIntVector(ceil(ceil(ViewRect/Stride)/8).xy, 1)`，64 线程/组 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2238-2240, 2265-2270` |
| `GeneratePageFlagsFromFroxelsCS` | 间接：`ceil(FroxelCount/64)` 组，1 线程/froxel | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:776-792`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2300-2306` |
| `PruneLightGridCS` | `GetGroupCount(NumLightGridCells, 256)` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2103-2155` |
| `MarkCoarsePages` | `ceil(GetNumShadowMaps()/256)`，**必须最先跑** | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2099, 2076-2083` |

**Uniform 字段（本次侦察确认到的）**
| 字段 | 类型 | 出处 |
|---|---|---|
| `PixelStride` | `uint2` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:386`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2236` |
| `FVirtualShadowMapUniformParameters`（`VirtualShadowMap.*`） | 见 ② 章 / ④ 章 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:145-213` |
| `FBaseGeneratePageFlagsParameters` | 含 PageDilation 尺寸、backface cull、DOF bias、FirstPerson bias、CocModel（**逐字段字节偏移未展开**） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2164-2184` |
| `OutPageRequestFlags` / `OutPageReceiverMasks` | `RWTexture2D<uint>` → `PF_R32_UINT` + `TexCreate_AtomicCompatible` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:33-34`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1937-1948` |
| `DirectionalLightIds` | `StructuredBuffer<int>` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:35` |

---

## ② 物理页分配与页表重建：`BuildPageAllocations` 的 14 段 + `VirtualShadowMapPhysicalPageManagement.usf` 逐 kernel

> 定位：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1804-2575`（函数体 772 行）。实测 **RDG pass 18 个**（含 Clear 系列），按职责归并为 **14 个逻辑阶段**。全部阶段在同一个 `FRDGBuilder` 内按序添加。

### 2.1 四条页链表的布局（`MaxPhysicalPages + 1` 的含义）

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:29-43`
```hlsl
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
**布局 = 单个 `StructuredBuffer<int>`，长度 `4 * (MaxPhysicalPages + 1)`**；第 i 条链表占 `[i*(N+1), i*(N+1)+N]`，**最后一个元素是计数器**：

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:45-69`
```hlsl
int GetPhysicalPageListStart(int PageList) { return PageList * (VirtualShadowMap.MaxPhysicalPages + 1); }
int GetPhysicalPageListItem(uint PageList, int Index) { return OutPhysicalPageLists[GetPhysicalPageListStart(PageList) + Index]; }
void SetPhysicalPageListItem(uint PageList, int Index, int Value) { OutPhysicalPageLists[GetPhysicalPageListStart(PageList) + Index] = Value; }
int GetPhysicalPageListCount(int PageList) { return OutPhysicalPageLists[GetPhysicalPageListStart(PageList) + VirtualShadowMap.MaxPhysicalPages]; }
void SetPhysicalPageListCount(int PageList, int NewCount) { OutPhysicalPageLists[GetPhysicalPageListStart(PageList) + VirtualShadowMap.MaxPhysicalPages] = NewCount; }
```
C++ 分配（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2023-2026`）：
```cpp
// One additional element as the last element is used as an atomic counter
const uint32 ItemsPerPhysicalPageList = GetMaxPhysicalPages() + 1;
const uint32 PhysicalPageListsCount = 4;		// See VirtualShadowMapPhysicalPageManagement.usf
PhysicalPageListsRDG = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(int32), PhysicalPageListsCount * ItemsPerPhysicalPageList), TEXT("Shadow.Virtual.PhysicalPageLists"));
```
计数器初值（`InitPageRectBounds`，`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:134-143`）：
```hlsl
	// Clear the various list counters
	if (Index.x == 0)
	{
		// Thiese lists are going to start "full" before packing
		SetPhysicalPageListCount(PHYSICAL_PAGE_LIST_LRU, VirtualShadowMap.MaxPhysicalPages);
		// These start empty and are added to as elements are removed from the LRU one
		SetPhysicalPageListCount(PHYSICAL_PAGE_LIST_AVAILABLE, 0);
		SetPhysicalPageListCount(PHYSICAL_PAGE_LIST_EMPTY, 0);
		SetPhysicalPageListCount(PHYSICAL_PAGE_LIST_REQUESTED, 0);
	}
```
**生命周期是「不动点」设计（一页都不丢）** `[推导，依据下列四处]`：
`LRU(保序、被移出位置写 INDEX_NONE)` → `PackAvailablePages`（前缀和压实成 AVAILABLE）→ `AppendPhysicalPageLists(AVAILABLE→REQUESTED)` → **REQUESTED 即下一帧的 LRU 输入**（`UpdatePhysicalPages` 读 `PrevPhysicalPageLists[REQUESTED + i]`，`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:243-252`）。

### 2.2 push / pop（Wave 级标量原子 + 溢出保护）

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:71-105`
```hlsl
bool PushPhysicalPageList(uint PageList, int PhysicalPageIndex)
{
	uint PageListStart = GetPhysicalPageListStart(PageList);
	// NOTE: Counter is the final element of the list
	int Offset = 0;
	WaveInterlockedAddScalar_(OutPhysicalPageLists[PageListStart + VirtualShadowMap.MaxPhysicalPages], 1, Offset);
	// We have to guard against overflow as it will overwrite the counter and potentially into other lists
	if (Offset < VirtualShadowMap.MaxPhysicalPages)
	{
		OutPhysicalPageLists[PageListStart + Offset] = PhysicalPageIndex;
		return true;
	}
	else
	{
		return false;
	}
}

// Returns <0 if none available, otherwise returns the actual value
int PopPhysicalPageList(uint PageList)
{
	uint PageListStart = GetPhysicalPageListStart(PageList);
	int Offset = 0;
#if 1
	WaveInterlockedAddScalar_(OutPhysicalPageLists[PageListStart + VirtualShadowMap.MaxPhysicalPages], -1, Offset);
#else
	InterlockedAdd(OutPhysicalPageLists[PageListStart + VirtualShadowMap.MaxPhysicalPages], -1, Offset);
#endif
	// We want the value *after* decrement in this case
	--Offset;
	return Offset < 0 ? INDEX_NONE : OutPhysicalPageLists[PageListStart + Offset];
}
```
→ 这是 **LIFO 栈**；`Pop` 从尾部取。注释（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:36-37`）说明：本帧失效的页被追加到尾部、分配也从尾部取，从而**优先复用「刚失效」的页而不是「仍有有效缓存」的页**。

### 2.3 `BuildPageAllocations` 的 14 段（行号 = `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp`）

| 阶段 | 行号 | 做什么 | shader / RDG 操作 |
|---|---|---|---|
| 0. 前置 | `1815-1826` | 空判（无 SM / 无 view 直接返回）、RDG 事件作用域 | — |
| 1. ProjectionData 上传 + per-page 分箱 | `1860-1887` | 建 `Shadow.Virtual.ProjectionData`（`sizeof(FVirtualShadowMapProjectionShaderData)=288B` × `GetNumShadowMapSlots()`，`:135` 有 static_assert），用 `FRDGScatterUploadBuffer` 按 VSM ID 散写上载；同时按 `MinMipLevel` 把每个 VSM 分到 4 个 bin（`FVirtualShadowMapPerPageShader::FDispatcher`，`:1116-1258`） | `FRDGScatterUploadBuffer`；`PerPageShaderDispatcher.Init` |
| 2. Stats buffer | `1908-1916` | `VSM_STAT_NUM + 2*MaxPageAreaDiagnosticSlots` 个 uint，清零后用 `SkipBarrier` UAV | `AddClearUAVPass` |
| 3. 间接参数 | `1918` | `Shadow.Virtual.InitializePagesIndirectArgs`（1 组 × 3 dword），清零 | `CreateAndClearIndirectDispatchArgs1D` |
| 4. 请求标志 / 掩码页表 | `1920-2017` | 算 `PageTableTextureSize`（`:1928-1931`）与 `PageTableRowShift/Mask`、`PageTableTextureSizeInvSize`；分配 `PageRequestFlags`（1 mip）与 `PageReceiverMasks`（stride 2，8 mips）并清零；未开掩码时用 dummy | `FClearPageTableCS`（`AddClearPageTableUAVPass`，`:1949-1972`）；`GetOrCreatePageTableDummy`（`:1973-2001`） |
| 5. dirty flags + 四链表 + 页 rect | `2019-2051` | `DirtyPageFlags`(4×N)、`PhysicalPageLists`(4×(N+1))、`Uncached/AllocatedPageRectBounds`（`RoundUpPow2(NumShadowMapSlots*8)` 个 `FIntVector4`）；`InitPageRectBounds` 初始化 rect 与四链表计数器 | `FInitPageRectBoundsCS`，dispatch `ceil(NumPageRectsToClear/256)`（`:2044-2050`） |
| 6. 每视图：粗页 | `2074-2101` | 只写 `VSM_FLAG_ALLOCATED`（无 detail），**必须在像素标页前** | `FMarkCoarsePagesCS`，`ceil(GetNumShadowMaps()/256)` |
| 7. 每视图：剪灯网格 | `2103-2155` | 建 `LightGridData` / `NumCulledLightsGrid` 的剪枝副本（无 VSM 的灯剔除、distant 灯排到末尾），写入 `PerViewData` | `FPruneLightGridCS`，`GetGroupCount(NumLightGridCells,256)` |
| 8. 每视图：像素 / froxel 标页 | `2157-2324` | 组织 `FBaseGeneratePageFlagsParameters`（`:2164-2184`）；`FroxelRenderer.IsEnabled() && r.Shadow.Virtual.MarkPagesUseFroxels` 时走 froxel（主视图 pass0 标局部光，SLW pass1 不标局部光，`:2309-2314`），否则走 GBuffer 像素 `GeneratePageFlags(GBuffer)`（`:2318`），有 HairStrands 再补一遍（`:2320-2323`） | `FGeneratePageFlagsFromFroxelsCS`（间接，64 线程）/ `FGeneratePageFlagsFromPixelsCS`（8×8，间接或 `(GridSize.X,GridSize.Y,1)`） |
| 9. PageTable + PageFlags | `2328-2337` | `PageTable`（1 mip）+ `PageFlags`（7 mips）分配并清零；`NanitePerformanceFeedback` buffer | `AddClearPageTableUAVPass` / `AddClearUAVPass` |
| 10. 物理页状态更新 | `2339-2392` | 上帧缓存有效时走 `HAS_CACHE_DATA=1`：输入 `PrevPhysicalPageLists`、`MaxPageAgeSinceLastRequest`、`bDynamicPageInvalidation`、`bAllocateViaLRU`；dispatch `ceil(MaxPhysicalPages/256)`；MIGPU 下复制链表 | `FUpdatePhysicalPages` |
| 11. 压实 + 追加 | `2394-2412` | `PackAvailablePages`（**单 group**，1024 线程，`FIntVector(1,1,1)`）；`AppendPhysicalPageList(EMPTY→AVAILABLE)`（copy 256 + counts 1） | `FPackAvailablePagesCS` / `FAppendPhysicalPageListsCS` |
| 12. 新页映射 | `2414-2433` | 未映射的请求页 → `Pop(AVAILABLE)` 兜底分配，写 page table / flags / meta | `FAllocateNewPageMappingsCS`（8×8 per-page 分箱调度） |
| 13. 层级标志 + mip 传播 | `2435-2478` | 逐物理页把 flag 沿 6 个 h-mip 层级 OR 上去、算 `Allocated/UncachedPageRectBounds`（interlocked min/max）；再 `PropagateMappedMips`（仅当有 full SM）把粗页物理地址以 `LODOffset` 下推 | `FGenerateHierarchicalPageFlagsCS`（256，`ceil(MaxPhysicalPages/256)`）、`FPropagateMappedMipsCS`（8×8 per-page） |
| 14. 物理页清零 + 回读 + 收尾 | `2480-2569` | ①`SelectPagesToInitialize`（256）→ ②`InitializePhysicalMemoryIndirect`（16×16，间接）→ ③可视化 slice2 清零（`:2533-2538`）→ ④`UniformParameters` 接线（`:2540-2544`）→ ⑤`Feedback Status`（1 线程，回传 AVAILABLE 剩余 + LOD bias）→ ⑥`AppendPhysicalPageList(AVAILABLE→REQUESTED)`（`:2567`，**必须在 feedback 之后**）→ ⑦`UpdateCachedUniformBuffers` | `FSelectPagesToInitializeCS` / `FInitializePhysicalPagesIndirectCS` / `FVirtualSmFeedbackStatusCS` / `FAppendPhysicalPageListsCS` |

**调用位置与顺序**（`Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp`）：`DispatchVirtualShadowMapViewAndCullingSetup` 内先 `UpdatePhysicalPageAddresses`（`:729`）→ Nanite 渲染（`:709`）→ NonNanite 渲染（`:720`）→ `PostRender`（`:723`，dirty flags 清 + static/dynamic 合并）；`RenderVirtualShadowMaps` 内 `BuildPageAllocations`（`:805`）。

### 2.4 `VirtualShadowMapPhysicalPageManagement.usf` 逐 kernel

> 本表「行号」列全部属于 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf`（下称 `.usf`）。

| # | kernel | numthreads | 输入 | 输出 | 核心算法 | 行号 |
|---|---|---|---|---|---|---|
| 1 | `InitPageRectBounds` | `VSM_DEFAULT_CS_GROUP_X`=256 | — | `OutUncachedPageRectBounds`,`OutAllocatedPageRectBounds`,`OutPhysicalPageLists` | 把 `(NumFull+NumsSingle)*VSM_MAX_MIP_LEVELS` 个 rect 初始化成 `(128,128,0,0)` 空矩形；full SM 的 rect 偏移 +`VSM_MAX_SINGLE_PAGE_SHADOW_MAPS*8`；thread0 初始化四链表计数器 | `:116-144` |
| 2 | `UpdatePhysicalPageAddresses` | 256 | `NextVirtualShadowMapData`,`PrevPageRequestFlags` | `OutPhysicalPageMetaData` | 跨帧 VSM ID / 页地址重映射：`PageAddress + NextData.PageAddressOffset`（clipmap 平移），非法则 `Flags=0` 释放；把上帧请求标志的 invalidation 位**传播**到物理页 | `:154-220` |
| 3 | `UpdatePhysicalPages` | 256 | `PageRequestFlags`,`PrevPhysicalPageLists`,`PhysicalPageMetaData` | `OutPhysicalPageMetaData`,`OutPageTable`,`OutPageFlags`,`OutPhysicalPageLists` | 本帧有效性判定：`bRequestedThisFrame \| bUnreferenced \| age<=MaxPageAgeSinceLastRequest`；命中则写 page table/flags，未命中→`EMPTY` 链表；DETAIL_GEOMETRY 位不匹配→整体失效；`bUseReceiverMask`→强制 dynamic 失效 | `:226-415` |
| 4 | `AllocateNewPageMappings`（含 `AllocateNewPageMappingsCS`，8×8 per-page 调度） | 8×8 | `PageRequestFlags`,`OutPageFlags` | `OutPageTable`,`OutPageFlags`,`OutPhysicalPageMetaData`,`OutPhysicalPageLists` | 未被映射的请求页 → `Pop(AVAILABLE)`；**先把旧物理页的 page table 条目清零**再复用；写 `ALLOCATED\|DYNAMIC_UNCACHED\|STATIC_UNCACHED\|detail` | `:417-477`, `:583-614` |
| 5 | `ClearPageTableCS` | 8×8 | `SampleStride`,`ClearValue` | `OutDestBuffer`(+7 mip UAV) | 按 page table 的 mip 布局清零，`SampleStride==2` 时一次清 2×2（receiver mask 用） | `:479-581` |
| 6 | `PackAvailablePages` | **1024**，1 group | LRU 链表 | AVAILABLE 链表 | `ThreadGroupPrefixSum` 把带 `INDEX_NONE` 空洞的 LRU **压实**（单 group、uniform 循环、`GroupMemoryBarrierWithGroupSync`） | `:616-658` |
| 7 | `AppendPhysicalPageLists` | 256（copy）+1（counts） | 两条链表 | 两条链表 | 两遍：copy pass（`ThreadId<CopyCount` 顺序拷贝，尾接）+ counts pass（thread0 只改计数）；`EMPTY→AVAILABLE` 或 `AVAILABLE→REQUESTED`；带 `checkSlow(NewOutputCount == MaxPhysicalPages)` 防丢页 | `:662-735` |
| 8 | `SelectPagesToInitializeCS` | 256 | `PhysicalPageMetaData` | `OutInitializePagesIndirectArgsBuffer`,`OutPhysicalPagesToInitialize` | `ALLOCATED && !unreferenced && !fullyCached && !forceCached` 才 `EmitPageToProcess`；若 `STATIC_UNCACHED` 再额外 emit 一项（static slice），编码 `Page + MaxPhysicalPages` | `:781-821` |
| 9 | `InitializePhysicalPagesIndirectCS` | 16×16，间接 1D | `PhysicalPagesToInitialize`,`PhysicalPageMetaData` | `OutPhysicalPagePool` | 每线程 2×2 像素：static 仍缓存→从 slice1 拷贝，否则写 0；同时处理 slice0/1 | `:868-892` |
| 10 | `SelectPagesToMergeCS` | 256 | `PhysicalPageMetaData` | `OutMergePagesIndirectArgsBuffer`,`OutPhysicalPagesToMerge` | `ALLOCATED && !VIEW_UNCACHED && DIRTY && !UNREFERENCED` 才 emit | `:897-916` |
| 11 | `MergeStaticPhysicalPagesIndirectCS` | 16×16 | `PhysicalPagesToMerge` | `OutPhysicalPagePool` | `max(slice0, slice1)` 逐像素合并（`MergePhysicalPixel`，`:741-747`） | `:920-930` |
| 12 | `UpdateAndClearDirtyFlagsCS` | 256 | `DirtyPageFlagsInOut`（4 段 × MaxPhysicalPages） | `OutPhysicalPageMetaData`,`DirtyPageFlagsInOut` | 把 dirty/invalidateStatic/invalidateDynamic/WPO 四个 boolean 位 OR 进页 flags 后清零 | `:938-976` |
| 13 | `SelectPagesForHZBAndUpdateDirtyFlagsCS` | 256 | 同上 | `OutPagesForHZBIndirectArgsBuffer`,`OutPhysicalPagesForHZB` | 需重建 HZB 判定 `(dirty\|staticUncached\|needDynamic) && !unreferenced`；**两套间接参数**：`[0] += TILES_PER_PAGE_1D`（页数×16 组）、`[0+4] += 1`（top-mip 每页 1 组） | `:983-1024` |
| 14 | `BuildHZBPerPageCS` | 16×16 | `PhysicalPagesForHzb`,`PhysicalPagePool` | `FurthestHZBArrayOutput_0..4` | 每线程 Gather 2×2 → 写 HZB mip0（页半分辨率 64×64），再用 LDS + wave 归约建 32/16/8/4 四级；static slice 与 dynamic slice 各建一次并取 max 合并 | `:1084-1180` |
| 15 | `BuildHZBPerPageTopCS` | 4×4 | `ParentTextureArrayMip` | `FurthestHZBArrayOutput_0..1` | 顶两级（2×2、1×1）收尾 | `:1197-1256` |
| 16 | `FeedbackStatusCS` | 1×1 | `PhysicalPageLists` | GPU message | 把 AVAILABLE 剩余数量 + 本帧 `GlobalResolutionLodBias` 回传 CPU（溢出/池耗尽诊断） | `:1261-1274` |
| 17 | `LogPageListStatsCS` | 1×1 | `PhysicalPageLists` | ShaderPrint | 可视化四条链表计数 | `:1280-1295` |

> **「邻居 kernel」校正**：5.6 的物理页管理里**没有**基于邻居扩散/队列的核（无 BFS / 无邻域传播）。页级「邻居」语义只出现在两处：
> ① 标页阶段的 **2 对角页膨胀**（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:125-141, 606-612`）；
> ② `PropagateMappedMips`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageManagement.usf:393-399`，算法在 `:270-385`）沿 **clipmap 层级 / mip 层级（不是页的 8 邻居）** 把「更粗一级已映射页」的物理地址以 `LODOffset` 写到未映射页，实现 O(1) 的粗页回退查询：
```hlsl
							// This page is not mapped; replace it with our suitably offset parent mapped page
							if (all((vPage << LevelDelta) == MinLevelPage))
							{
								uint MipOffset = MappedPageLevel - Level;
								OutPageTable[PageOffset.GetResourceAddress()] = ShadowEncodePageTable(MappedPhysicalAddress, MipOffset);
							}
```

### 2.5 页级间接参数结构（这是「页 → 工作项」的唯一映射公式）

#### 2.5.1 先纠正：`FVSMPageDrawCommands` 不存在

5.6 的「页级绘制命令」由三件东西组合表达 `[原文]`：

**① 打包的 draw command 描述（每 draw call 1 个 uint）** `Engine/Shaders/Private/InstanceCulling/InstanceCullingCommon.ush:16-34`
```hlsl
struct FDrawCommandDesc
{
	bool bMaterialUsesWorldPositionOffset;
	bool bMaterialAlwaysEvaluatesWorldPositionOffset;
	uint MeshLODIndex;
	float MinScreenSize;
	float MaxScreenSize;
};

FDrawCommandDesc UnpackDrawCommandDesc(uint PackedData)
{
	FDrawCommandDesc Desc;
	Desc.bMaterialUsesWorldPositionOffset = (PackedData & 1U) != 0;
	Desc.bMaterialAlwaysEvaluatesWorldPositionOffset = ((PackedData >> 1U) & 1U) != 0;
	Desc.MeshLODIndex = (PackedData >> 2U) & 0xFU;
	Desc.MinScreenSize = (float)((PackedData >> 6U) & 0x1FFFU) / (float)(1 << 10);
	Desc.MaxScreenSize = (float)((PackedData >> 19U) & 0x1FFFU) / (float)(1 << 10);
	return Desc;
}
```
位布局：`[0] WPO, [1] AlwaysEvalWPO, [2:5] MeshLODIndex, [6:18] MinScreenSize(13b,/1024), [19:31] MaxScreenSize(13b,/1024)`。

**② 每「页-实例」可见性命令（12 B）** `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:116-121`
```hlsl
struct FVSMVisibleInstanceCmd
{
	uint PackedPageInfo;      // @0  FPageInfo: ViewId[0:15] | bStaticPage<<16
	uint InstanceIdAndFlags;  // @4  (CullingFlags << 24) | InstanceId
	uint IndirectArgIndex;    // @8
};
```
`PackedPageInfo` 的 pack/unpack 在 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:336-350`；写入在 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapBuildPerPageDrawCommands.usf:60-82`（**每 (实例, mip 视图) 一条，`WaveInterlockedAddScalar_` 追加到全局可见实例列表并做容量保护**）：
```hlsl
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
	return false;
}
```
**③ 真正的绘制间接参数**：`INDIRECT_ARGS_NUM_WORDS = FInstanceCullingContext::IndirectArgsNumWords = 5`（`Engine/Source/Runtime/Renderer/Public/InstanceCulling/InstanceCullingContext.h:94`），即 `FRHIDrawIndexedIndirectParameters = {IndexCount, InstanceCount, FirstIndex, BaseVertex, FirstInstance}`，**20 B / draw**；shader 里只累加 `[+1]`（InstanceCount）：
`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapBuildPerPageDrawCommands.usf:392-393`
```hlsl
		// Accumulate total number of instances for each indirect argument, is also used to allocate space and output compact range of instances later
		InterlockedAdd(DrawIndirectArgsBufferOut[Payload.IndirectArgIndex * INDIRECT_ARGS_NUM_WORDS + 1], ThreadTotalForAllViews);
```
C++ 建 buffer / 上传 / 清计数：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:3011-3021`
```cpp
	FRDGBufferDesc IndirectArgsDesc = FRDGBufferDesc::CreateIndirectDesc(FInstanceCullingContext::IndirectArgsNumWords * IndirectArgs.Num());
	IndirectArgsDesc.Usage |= BUF_MultiGPUGraphIgnore;

	CullingResult.DrawIndirectArgsRDG = GraphBuilder.CreateBuffer(IndirectArgsDesc, TEXT("Shadow.Virtual.DrawIndirectArgsBuffer"));
	GraphBuilder.QueueBufferUpload(CullingResult.DrawIndirectArgsRDG, IndirectArgs.GetData(), IndirectArgs.GetTypeSize() * IndirectArgs.Num());
	...
	FInstanceCullingContext::AddClearIndirectArgInstanceCountPass(GraphBuilder, ShaderMap, CullingResult.DrawIndirectArgsRDG);
```
线程组：`CullPerPageDrawCommandsCs` = `FInstanceProcessingGPULoadBalancer::ThreadGroupSize`（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2812`）；`AllocateCommandInstanceOutputSpaceCs` / `OutputCommandInstanceListsCs` = 64（`:2889`, `:2927`）。

#### 2.5.2 `EmitPageToProcess` 的累加公式（每页 16 组）

常量 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:749-768`
```hlsl
// Log2 2D dimension of thread group size, 2^4 == 16, 
#define LOG2_TILE_THREAD_GROUP_SIZE_XY 4u
#define TILE_THREAD_GROUP_SIZE_XY (1u << LOG2_TILE_THREAD_GROUP_SIZE_XY)

// Each thread takes 2x2 samples to work with, so tile size is 2x thread group size
#define LOG2_TILE_SIZE_XY (LOG2_TILE_THREAD_GROUP_SIZE_XY + 1u)

// Number of tiles (thread groups) in each dimension to cover the page
#define LOG2_TILES_PER_PAGE_XY ( VSM_LOG2_PAGE_SIZE - LOG2_TILE_SIZE_XY )
// Log2 1D tile count to cover the page  LOG2_TILES_PER_PAGE_XY * LOG2_TILES_PER_PAGE_XY
#define LOG2_TILES_PER_PAGE_1D ( 2U * LOG2_TILES_PER_PAGE_XY )
// 1D tile count to cover the page  
#define TILES_PER_PAGE_1D ( 1U << LOG2_TILES_PER_PAGE_1D )
```
代入 `VSM_LOG2_PAGE_SIZE = 7`：`LOG2_TILES_PER_PAGE_XY = 7−5 = 2` → `LOG2_TILES_PER_PAGE_1D = 4` → **`TILES_PER_PAGE_1D = 16` 组/页**。
自校验 `[推导]`：16 组 × 16×16 线程 = 4096 线程/页，每线程 2×2 = 4 texel → **16384 = 128×128** ✅

累加与列表写入 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:773-779`
```hlsl
void EmitPageToProcess(RWBuffer<uint> OutIndirectArgsBuffer, RWStructuredBuffer<uint> OutSelectedPhysicalIndexBuffer, uint PhysicalPageIndex)
{
	int GroupCount = 0;
	// Each page needs TILES_PER_PAGE_1D groups launched
	WaveInterlockedAddScalar_(OutIndirectArgsBuffer[0], TILES_PER_PAGE_1D, GroupCount);
	OutSelectedPhysicalIndexBuffer[GroupCount >> LOG2_TILES_PER_PAGE_1D] = PhysicalPageIndex;
}
```
**公式**：`args[0] += 16`（每页）；本页在 `OutPhysicalPagesToInitialize` 里的槽位 = **`旧值 >> 4`**（即前序页数）。HZB 通路额外 `args[4] += 1`（每页顶归约 1 组，`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:1021`）。

消费端反解 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:823-848`
```hlsl
uint3 GetTileOffset(uint GroupIndex, StructuredBuffer<uint> PageIndexBuffer, inout FPhysicalPageMetaData OutMetaData)
{
	const uint PageInputIndex = GroupIndex >> LOG2_TILES_PER_PAGE_1D;
	uint PageIndex = PageIndexBuffer[PageInputIndex];
	int ArrayIndex = 0;

	if (PageIndex >= VirtualShadowMap.MaxPhysicalPages)
	{
		// Request to clear the static page
		PageIndex -= VirtualShadowMap.MaxPhysicalPages;
		ArrayIndex = 1;
	}

	OutMetaData = PhysicalPageMetaData[PageIndex];

	// Each page has 1 << LOG2_TILES_PER_PAGE_XY groups (aka tiles) assigned to work on it.
	const uint LocalTileIndex = GroupIndex & TILES_PER_PAGE_1D_MASK;
	// wrap to 2D tile coord
	const uint2 LocalTile = uint2(LocalTileIndex & TILES_PER_PAGE_XY_MASK, LocalTileIndex >> LOG2_TILES_PER_PAGE_XY);

	uint2 PhysPageAddress = VSMPhysicalIndexToPageAddress(PageIndex);
	// Pixel address of tile region for this thread group.
	const uint2 TileOffset = (PhysPageAddress << uint2(VSM_LOG2_PAGE_SIZE, VSM_LOG2_PAGE_SIZE)) + (LocalTile << uint2(LOG2_TILE_SIZE_XY, LOG2_TILE_SIZE_XY));

	return uint3(TileOffset, ArrayIndex);
}
```
即 **页 = 4×4 个 tile，tile = 32×32 像素（16×16 线程 × 每线程 2×2）**；`LocalTile = (index & 3, index >> 2)`；`TileOffset = (页地址 << 7) + (tile << 5)`。
间接参数 buffer 尺寸：`RendererPrivateUtils.h:482-485`（`sizeof(FRHIDispatchIndirectParameters)/4` = 3 dword）；HZB 用 2 组 × 4 dword（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:3821-3826`，第二组偏移 `4*sizeof(uint32)`，`:3904-3905`）。

### 2.6 物理页元数据布局与页表编码

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:59-67`
```hlsl
struct FPhysicalPageMetaData
{
	uint Flags;	// VSM_FLAG_* (not all relevant to physical pages) and VSM_EXTENDED_FLAG_*
	uint LastRequestedSceneFrameNumber;
	// Link back to the virtual shadow map & page table slot that references this physical page
	uint VirtualShadowMapId;
	uint MipLevel;
	uint2 PageAddress;
};
```
**字节布局 `[推导，按字段顺序]`**：`Flags@0, LastRequestedSceneFrameNumber@4, VirtualShadowMapId@8, MipLevel@12, PageAddress@16 (x@16, y@20)` → **24 B / 页**；数组长 `MaxPhysicalPages` 条（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:994-998`）。
标志位定义 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:14-43`：`VSM_FLAG_ALLOCATED = 1<<0` … `VSM_EXTENDED_FLAG_FORCE_CACHED = 1<<9`；每 h-mip 4 bit（`VSM_PAGE_FLAGS_BITS_PER_HMIP`，`:50-51`）。
页表条目编码见 §1.5（`[0:9] x, [10:19] y, [20:25] LODOffset, [30] bValidForRendering, [31] bAnyLODValid`）。

### 2.7 页池尺寸公式与全部常量

| 参数 | 值 / 公式 | 出处 |
|---|---|---|
| `VSM_LOG2_PAGE_SIZE` | **7**（页 = 128×128） | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:11-13` |
| `VSM_PAGE_SIZE` / `_MASK` | `128` / `0x7F` | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:12-13` |
| `VSM_LOG2_LEVEL0_DIM_PAGES_XY` | **7** → `VSM_LEVEL0_DIM_PAGES_XY = 128` 页/轴 | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:15-16` |
| `VSM_MAX_MIP_LEVELS` | **8**（`MaxMipLevels<=8` 有 static_assert） | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:17`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:85` |
| `VSM_VIRTUAL_MAX_RESOLUTION_XY` | `128×128 = 16384` texel | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:18` |
| `VSM_RASTER_WINDOW_PAGES` | 4 | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:19` |
| `VSM_LOG2_RECEIVER_MASK_SIZE` | 3 → 8×8 掩码，`SUBMASK = 2`（4×4） | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:22-25` |
| `VSM_PAGE_TABLE_TEX2D_SIZE_X/Y` | `128` / `128+64 = 192` | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:28-29` |
| `VSM_MAX_SINGLE_PAGE_SHADOW_MAPS` | `1024*8 = 8192` | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:55` |
| `r.Shadow.Virtual.MaxPhysicalPages` | 默认 **2048** | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:91-100` |
| 池宽（页） | `PhysicalPagesX = floor(GetMax2DTextureDimension() / 128)`，必须 POT | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:680-681`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:1498-1502` |
| 池高（页） | `PhysicalPagesY = ceil(max(1,MaxPhysicalPages) / PhysicalPagesX)` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:683` |
| 实际上限 | `MaxPhysicalPages = PhysicalPagesX * PhysicalPagesY`（**对齐到行宽整数倍，可能大于 cvar**） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:685` |
| 池纹理 | `PhysicalX = PhysicalPagesX*128`、`PhysicalY = PhysicalPagesY*128`，`PF_R32_UINT`，`TexCreate_ShaderResource\|UAV\|AtomicCompatible`，`ArraySize = 3(可视化) / 2(分离 static) / 1` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:701-713, 741-743`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:978-989` |
| 默认平台代入 `[推导]` | `16384/128 = 128` 列 → `PhysicalPagesY = 16` → 池 **16384 × 2048**，共 2048 页 | 由上面两式 |
| `RecPhysicalPoolSize` | `(1/PhysicalX, 1/PhysicalY, 1, 1)` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:711` |
| `PhysicalPageRowShift/Mask` | `FloorLog2(PhysicalPagesX)` / `PhysicalPagesX-1`（线性↔2D 用移位，强制 POT） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:709-710`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:207-218` |
| `MaxPhysicalTextureDimPages` | **`1U << 16 = 65536`** 页/轴；texel = `65536*128 = 8388608` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:78-80` |
| 页表实际可编码 | x/y 各 **10 bit** → 单轴 ≤1024 页（**真瓶颈**） | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:238-263` |
| HZB 池 | `max(RoundUpPow2(PhysicalPoolSize.X)>>1, 1) × max(...Y>>1, 1)`，`PF_R32_FLOAT`，数组 1/2 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:829-836`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:1019-1029` |
| 每页 HZB 级数 | `NumHZBLevels = Log2PageSize = 7`（128 → 64/32/16/8/4/2/1） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:82`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:1050-1054` |
| tile 常量 | 线程组 16×16，tile 32×32，**16 组/页** | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:749-768` |
| 池耗尽诊断 | `VSM_STATUS_MSG_PAGE_MANAGEMENT` 回传 AVAILABLE 计数 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:1261-1274`；`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:97-98` |

### 2.8 CPU→GPU 资源清单（大小公式）

| 资源 | 大小 | 出处 |
|---|---|---|
| `Shadow.Virtual.ProjectionData` | 288 B × `GetNumShadowMapSlots()`（**Scatter 上载，非全量**） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1865-1884`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:135` |
| `Shadow.Virtual.PerPageBinIds` | 4 B × NumShadowMaps | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1210` |
| `Shadow.Virtual.PageRequestFlags` | `PageTableTextureSize` × 4 B，1 mip | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2006, 1937-1948` |
| `Shadow.Virtual.PageReceiverMasks` | `2·PageTableTextureSize` × 4 B，8 mips | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2011` |
| `Shadow.Virtual.PageTable` | `PageTableTextureSize` × 4 B，1 mip | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2328` |
| `Shadow.Virtual.PageFlags` | `PageTableTextureSize` × 4 B，7 mips | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2330` |
| `PageTableDummy` | `128×192` × 4 B，8 mips | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1984-1991` |
| `Shadow.Virtual.DirtyPageFlags` | 4 B × `MaxPhysicalPages` × 4 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2020` |
| `Shadow.Virtual.PhysicalPageLists` | 4 B × 4 × (`MaxPhysicalPages`+1) | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2024-2026` |
| `Shadow.Virtual.PageRectBounds`（Allocated / Uncached） | 16 B × `RoundUpPow2(NumShadowMapSlots·8)` × 2 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2028-2031` |
| `Shadow.Virtual.PhysicalPageMetaData` | 24 B × `MaxPhysicalPages`（**跨帧持久化 external buffer**） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:994-998` |
| `Shadow.Virtual.PhysicalPagesToInitialize` | 4 B × (`GetTotalAllocatedPhysicalPages()`+1)，`Total = ShouldCacheStaticSeparately() ? 2N : N` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2486, 838-842` |
| `InitializePagesIndirectArgs` / `MergePagesIndirectArgs` | 3 dword（1 组） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1918, 1460`；`RendererPrivateUtils.h:482-485` |
| `PagesForHZBIndirectArgs` | 2 组 × 4 dword = 32 B | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:3821-3826` |
| `Shadow.Virtual.NanitePerformanceFeedback` | 4 B × (`2 + 2*GetNumShadowMapSlots()`) | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2335-2336`；`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:101-106` |
| `PhysicalPagePool` | 见 §2.7（**纹理数组，不是 buffer**） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:954-1007` |

### 2.9 ② 章可照抄清单（结构体 / 公式 / 尺寸）

**结构体布局**
| 结构 | 布局 | 出处 |
|---|---|---|
| 四链表 | `StructuredBuffer<int> [4*(N+1)]`，第 i 条 `[i*(N+1), i*(N+1)+N]`，`+N` 处为计数器 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:29-43, 45-69` |
| `FPhysicalPageMetaData` | `Flags@0, LastFrame@4, VSMId@8, Mip@12, PageAddr@16` = 24 B | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:59-67` |
| `FVSMVisibleInstanceCmd` | `PackedPageInfo@0, InstanceIdAndFlags@4, IndirectArgIndex@8` = 12 B | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:116-121` |
| `FDrawCommandDesc`（打包成 1 uint） | `[0]WPO [1]AlwaysWPO [2:5]LOD [6:18]MinSS [19:31]MaxSS` | `Engine/Shaders/Private/InstanceCulling/InstanceCullingCommon.ush:16-34` |
| 页表条目 | `[0:9]x [10:19]y [20:25]LODOffset [30]Valid [31]AnyLODValid` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:221-254` |

**页级间接参数公式**
```
每页组数            = TILES_PER_PAGE_1D = 1 << (2*(7-5)) = 16
args[0]            += 16                                // 每 emit 一页
页槽位             = 旧 args[0] >> 4                    // 写入 PhysicalPagesToInitialize
消费：pageSlot      = groupIndex >> 4
      localTile     = groupIndex & 15 → (tile&3, tile>>2)
      tileOffset    = (PhysPageAddress << 7) + (localTile << 5)
static slice 编码   = PageIndex + MaxPhysicalPages
HZB: args[4]       += 1                                 // 每页顶归约 1 组
```
**dispatch 尺寸**
| pass | 尺寸 | 出处 |
|---|---|---|
| `InitPageRectBounds` | `ceil(NumPageRectsToClear/256)` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2044-2050` |
| `UpdatePhysicalPages` | `ceil(MaxPhysicalPages/256)` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2339-2392` |
| `PackAvailablePages` | **`FIntVector(1,1,1)`，1024 线程单组** | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2394-2412` |
| `AllocateNewPageMappings` | 8×8 per-page 分箱 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2414-2433` |
| `GenerateHierarchicalPageFlags` | `ceil(MaxPhysicalPages/256)` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2435-2478` |
| `InitializePhysicalPagesIndirect` | 16×16，**间接 1D**，组数 = `args[0]` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:868-892` |
| `BuildHZBPerPage` / `Top` | 16×16 / 4×4 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:1084-1180, 1197-1256` |

---

## ③ CSM 正交深度范围的对称钳制（`DepthRangeClamp`）

> 语料提示：本机 UE 5.6 checkout 带 `// PM ENGINE MOD BY ...` 改动。下面三套机制本身是未改动的 UE 5.6 代码，但 CSM 整段被包在 `bDirectionalLight && CustomShadowInitializer == nullptr` 条件里（`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1051, 1069`）；移植时按「无条件分支」理解即可（见附录 A 的语料校正）。

### 3.1 `DepthRangeClamp` 完整代码

`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1053-1066`（位于 `FProjectedShadowInfo::SetupWholeSceneProjection()` 内）
```cpp
	{
		// Limit how small the depth range can be for smaller cascades
		// This is needed for shadow modes like subsurface shadows which need depth information outside of the smaller cascade depth range
		//@todo - expose this value to the ini
		const float DepthRangeClamp = 5000;
		MaxSubjectZ = FMath::Max(MaxSubjectZ, DepthRangeClamp);
		MinSubjectZ = FMath::Min(MinSubjectZ, -DepthRangeClamp);
		const FVector TransformedPosition = WorldToViewScaledInner.TransformPosition(-PreShadowTranslation);
		const int32 MaxDownsampleFactor = 4;
		const float SnapX = FMath::Fmod(TransformedPosition.X, (FVector::FReal)2.0f * MaxDownsampleFactor / InSnapResolutionX);
		const float SnapY = FMath::Fmod(TransformedPosition.Y, (FVector::FReal)2.0f * MaxDownsampleFactor / InSnapResolutionY);
		const FVector SnappedWorldPosition = WorldToViewScaledInner.InverseFast().TransformPosition(TransformedPosition - FVector(SnapX, SnapY, 0.0f));
		PreShadowTranslation = -SnappedWorldPosition;
	}
```
四个必须同时记住的点 `[原文]`：
1. **`DepthRangeClamp = 5000`（UE 单位 cm = 50 m），无 CVar，硬编码**，源码注释自认 `//@todo - expose this value to the ini`（`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1056`）。
2. 它是**下限**不是上限：只把小 cascade 的深度范围**撑大**，绝不缩小。
3. 它是**对称**钳制：`MaxSubjectZ ≥ +5000` 且 `MinSubjectZ ≤ −5000` → 正交深度范围**至少 10000 cm**，且关于光照空间 `z = 0`（cascade 包围球球心）对称。
4. 副作用：**texel snapping 与深度钳制在同一个 `if` 块里**（`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1060-1065`）——「CSM 深度钳制」与「CSM 纹素对齐」是同一段机制，移植时不要拆开各自理解。

### 3.2 从 cascade 包围球到 ±5000（完整推导）

钳制前的 `MaxSubjectZ / MinSubjectZ`：`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1032-1034`
```cpp
	MaxSubjectZ = TranslatedWorldToView.TransformPosition(Initializer.SubjectBounds.Origin).Z + Initializer.SubjectBounds.SphereRadius;
	MinSubjectZ = FMath::Max(MaxSubjectZ - Initializer.SubjectBounds.SphereRadius * 2,Initializer.MinLightW);
	MaxSubjectZ = FMath::Min(MaxSubjectZ, Initializer.MaxDistanceToCastInLightW);
```
平行光 CSM 的初始条件被写死为「球心在光照空间原点」：
- `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:528`：`PreShadowTranslation = -Bounds.Center`
- `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:531`：`SubjectBounds.Origin = FVector::ZeroVector`
- `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:532`：`WAxis = FVector4(0,0,0,1)`
- `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1018-1022` 断言 `WorldToLight` 无平移 → 光照空间 z 原点 = 0
- `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:535`：`MinLightW = FMath::Min<float>(-UE_OLD_HALF_WORLD_MAX, -SubjectBounds.SphereRadius)`（**极负**）
- `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:538`：`MaxDistanceToCastInLightW = MaxLightW - MinLightW`（**极大**）

设 cascade 包围球半径 `R = Bounds.W`，则 `[推导，逐行代入上式]`：

| 量 | 钳制前 | 钳制后 |
|---|---|---|
| `MaxSubjectZ` | `0 + R = +R` | `max(R, 5000)` |
| `MinSubjectZ` | `max(+R − 2R, MinLightW) = −R`（`MinLightW` 极负，不会先触发） | `min(−R, −5000)` |
| 深度范围 | `2R` | `max(R,5000) − min(−R,−5000)` |
| 近/远平面 | `[−R, +R]` | `[min(−R,−5000), max(+R,+5000)]` |

**结论公式（可直接照抄）**
```
DepthRangeClamp = 5000
MaxSubjectZ = max(+R, +DepthRangeClamp)
MinSubjectZ = min(-R, -DepthRangeClamp)
DepthRange  = MaxSubjectZ - MinSubjectZ   // 小 cascade 恒 = 10000
```
- 近处小 cascade（`R < 50 m`）深度范围**恒为 ±5000**；
- 远处大 cascade（`R > 50 m`）才是 `±R`。
- 这正是 UE 用来替代「把光源眼点推远到 300 m」的手段：**眼点（LightView）不动，只把正交投影的 z 映射对称撑开** `[推导，依据 3.3 的矩阵行]`。

### 3.3 只改投影 z 行，不改 LightView

`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1030, 1087-1102`
```cpp
	TranslatedWorldToView = Initializer.WorldToLight * FaceMatrix;      // :1030，纯旋转，不含深度
	...
	const float ClampedMaxLightW = FMath::Min(MinSubjectZ + Initializer.MaxDistanceToCastInLightW, (float)HALF_WORLD_MAX);   // :1087
	MinPreSubjectZ = Initializer.MinLightW;                             // :1088
	ViewToClipInner = InnerScaleMatrix  * FShadowProjectionMatrix(MinSubjectZ, MaxSubjectZ, Initializer.WAxis);   // :1090
	ViewToClipOuter = OuterScaleMatrix  * FShadowProjectionMatrix(MinSubjectZ, MaxSubjectZ, Initializer.WAxis);   // :1091
	TranslatedWorldToClipInnerMatrix = FMatrix44f(TranslatedWorldToView * ViewToClipInner);   // :1092
	TranslatedWorldToClipOuterMatrix = FMatrix44f(TranslatedWorldToView * ViewToClipOuter);   // :1093
	float MaxSubjectDepth = bDirectionalLight ? 1.0f : MinSubjectZ;     // :1096
	InvMaxSubjectDepth = 1.0f / MaxSubjectDepth;                       // :1098
	const FMatrix CasterOuterMatrix   = WorldToViewScaledInner * BorderScaleMatrix * FShadowProjectionMatrix(Initializer.MinLightW, MaxSubjectZ, Initializer.WAxis);  // :1101
	const FMatrix ReceiverInnerMatrix = WorldToViewScaledInner * FShadowProjectionMatrix(MinSubjectZ, ClampedMaxLightW, Initializer.WAxis);                        // :1102
```
→ **`TranslatedWorldToView` 只有旋转（+ texel 对齐的 `PreShadowTranslation`）**；深度完全由投影矩阵的 z 行编码。**深度钳制不改变 LightView 眼点** `[原文 + 推导]`。
→ 由此派生出两个不同视锥：投射者 `CasterOuterFrustum`（`MinLightW → MaxSubjectZ`）与接收者 `ReceiverInnerFrustum`（`MinSubjectZ → ClampedMaxLightW`），深度钳制把两者同时撑到覆盖 ±5000（`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1101-1102`）。

投影矩阵本体（注释 `// Reversed Z`）：`Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1703-1712`
```cpp
struct FShadowProjectionMatrix : FMatrix
{
	FShadowProjectionMatrix(FVector::FReal MinZ, FVector::FReal MaxZ, const FVector4& WAxis) :
		FMatrix(
			FPlane(1,	0,	0,														WAxis.X),
			FPlane(0,	1,	0,														WAxis.Y),
			FPlane(0,	0,      -(WAxis.Z * MinZ + WAxis.W) / (MaxZ - MinZ),	WAxis.Z),
			FPlane(0,	0, MaxZ *(WAxis.Z * MinZ + WAxis.W) / (MaxZ - MinZ),	WAxis.W)
			)
	{}
```
代入 `WAxis = (0,0,0,1)`（`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:532`）并注意 UE 是**行向量左乘、平移在第 4 行** `[推导]`：
```
D        = MaxZ - MinZ
M[2][2]  = -(0*MinZ + 1)/D = -1/D      M[3][2] = MaxZ*(1)/D = MaxZ/D
M[2][3]  = WAxis.Z = 0                 M[3][3] = WAxis.W = 1
clip.z   = z*(-1/D) + 1*(MaxZ/D) = (MaxZ - z)/D
clip.w   = 1
→ NDC z  = (MaxZ - z) / (MaxZ - MinZ)
→ z = MinZ → 1（近）    z = MaxZ → 0（远）
```
即 **`MinSubjectZ` 就是正交近平面、`MaxSubjectZ` 就是正交远平面，且是 Reversed-Z**。

### 3.4 下游消费者（不钳制就会精度/偏移灾难）

| 消费者 | 公式 | 出处 |
|---|---|---|
| CSM 深度偏移 | `DepthBias = r.Shadow.CSMDepthBias / (MaxSubjectZ - MinSubjectZ)`；钳制后分母 ≥ 10000 → `10/10000 = 0.001` 为上限，偏移永不失控 | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:2172` |
| world-space texel 缩放 | 用 `ShadowBounds.W / ResolutionX`，再按 `CascadeSettings.CascadeBiasDistribution` 做 `FMath::Lerp` 混合 | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:2173-2175`；`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:992`；clamp 到 [0,1] 见 `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:1133` |
| shader uniform | `ProjectionDepthBias = (ShaderDepthBias, ShaderSlopeDepthBias, ShaderReceiverDepthBias, MaxSubjectZ - MinSubjectZ)` ——**深度范围直接进 uniform 的 `.w`** | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1211` |
| SSS 透射密度 | `Settings.DensityMulConstant = Density * ProjectionDepthBiasParameters.w;` | `Engine/Shaders/Private/ShadowProjectionPixelShader.usf:328` |
| PCSS 半影核 | `float SW = 2.0 * ShadowInfo->ShadowBounds.W; float SZ = ShadowInfo->MaxSubjectZ - ShadowInfo->MinSubjectZ;` → `PCSSParameterValues = (TanLightSourceAngle * SZ / SW, MaxKernelSize / ResolutionX, 0, 0)` | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1775-1779` |
| 语义定义 | `/** Subject depth extents, in world space units. These can be used to convert shadow depth buffer values back into world space units. */ float MaxSubjectZ; float MinSubjectZ;` | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:334-339` |

### 3.5 CSM 正交 Near/Far 的完整推导链（不是 `SplitNear/SplitFar` 直给）

**四级推导：分割距离 → cascade 包围球 → 球在光照空间的 z 半径 → 对称正交范围**

**① 分割距离**：`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:810` `GetSplitDistance(const FSceneView& View, uint32 SplitIndex, ...)`；near/far 取相邻两级（`:944-945`）
```cpp
		float SplitNear = GetSplitDistance(View, ShadowSplitIndex, bPrecomputedLightingIsValid, bIsRayTracedCascade);
		float SplitFar  = GetSplitDistance(View, ShadowSplitIndex + 1, bPrecomputedLightingIsValid, bIsRayTracedCascade);
```
内部：`ComputeAccumulatedScale`（`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:779-802`，等比级数累加，`Exponent` = CascadeDistributionExponent）、`GetCSMMaxDistance`（`:738-750`：`Distance = WholeSceneDynamicShadowRadius * clamp(r.Shadow.DistanceScale, 0, 2)`，`ShadowNear = View.NearClippingDistance`）。

**② 相邻 cascade 的 fade 区（重叠）在这里加到 `SplitFar` 上**：`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:947-969`
```cpp
		float FadePlane = SplitFar;
		float LocalCascadeTransitionFraction = CascadeTransitionFraction * GetShadowTransitionScale();
		float FadeExtension = (SplitFar - SplitNear) * LocalCascadeTransitionFraction;
		// Add the fade region to the end of the subfrustum, if this is not the last cascade.
		if ((int32)ShadowSplitIndex < (int32)NumTotalCascades - 1)
		{
			SplitFar += FadeExtension;
		}
		// ... 最后一个 cascade 反而把 fade 面往里挪：
		else if (!(bPrecomputedLightingIsValid && bStaticShadowing))
		{
			...
			FadePlane -= FadeExtension;
		}
```
→ **非末尾 cascade 的包围球变大 → 正交 XY 与 Z 同时变大 → 相邻 cascade 在深度方向天然重叠**；末尾 cascade 不外扩，改用内部 fade 面收尾。

**③ cascade 包围球（理想球心闭式解）**：`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:889-916`
```cpp
		// Fx  = (Db^2 - da^2) / 2Fl + Fl / 2 
		float OptimalOffset = (DiagonalBSq - DiagonalASq) / (2.0f * FrustumLength) + FrustumLength * 0.5f;
		float CentreZ = SplitFar - OptimalOffset;
		CentreZ = FMath::Clamp( CentreZ, SplitNear, SplitFar );
		FSphere CascadeSphere(ViewOrigin + CameraDirection * CentreZ, 0);
		for (int32 Index = 0; Index < 8; Index++)
		{
			CascadeSphere.W = FMath::Max(CascadeSphere.W, FVector::DistSquared(CascadeFrustumVerts[Index], CascadeSphere.Center));
		}
		// Don't allow the bounds to reach 0 (INF)
		CascadeSphere.W = FMath::Max(FMath::Sqrt(CascadeSphere.W), 1.0f); 
```
同时产出精确裁剪体：`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:921` `ComputeShadowCullingVolume(...)`（实现 `:101-189`；`NearPlaneOut = SubFrustumPlanes[0]; FarPlaneOut = SubFrustumPlanes[5];` 在 `:143-144`）。

**④ 转成投影初始化器**：`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:513-542`
```cpp
	virtual bool GetViewDependentWholeSceneProjectedShadowInitializer(const FSceneView& View, int32 InCascadeIndex, bool bPrecomputedLightingIsValid, FWholeSceneProjectedShadowInitializer& OutInitializer) const override
	{
		FSphere Bounds = FDirectionalLightSceneProxy::GetShadowSplitBounds(View, InCascadeIndex, bPrecomputedLightingIsValid, &OutInitializer.CascadeSettings);
		// Round up to whole unit, to increase stability.
		Bounds.W = FMath::CeilToFloat(Bounds.W);
		...
		const float ShadowExtent = Bounds.W / FMath::Sqrt(3.0f);
		const FBoxSphereBounds SubjectBounds(Bounds.Center, FVector(ShadowExtent, ShadowExtent, ShadowExtent), Bounds.W);
		OutInitializer.PreShadowTranslation = -Bounds.Center;
		OutInitializer.WorldToLight = FInverseRotationMatrix(GetDirection().GetSafeNormal().Rotation());
		OutInitializer.Scales = FVector2D(1.0f / Bounds.W,1.0f / Bounds.W);
		OutInitializer.SubjectBounds = FBoxSphereBounds(FVector::ZeroVector,SubjectBounds.BoxExtent,SubjectBounds.SphereRadius);
		OutInitializer.WAxis = FVector4(0,0,0,1);
		// Use the minimum of half the world, things further away do not cast shadows,
		// However, if the cascade bounds are larger, then extend the casting distance far enough to encompass the cascade.
		OutInitializer.MinLightW = FMath::Min<float>(-UE_OLD_HALF_WORLD_MAX, -SubjectBounds.SphereRadius);
		// Range must extend to end of cascade bounds
		const float MaxLightW = SubjectBounds.SphereRadius;
		OutInitializer.MaxDistanceToCastInLightW = MaxLightW - OutInitializer.MinLightW;
```
**⑤ 最后落到 3.1 的 ±5000 钳制**（`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1032-1059`）。

**`FShadowCascadeSettings` 字段全表**（`Engine/Source/Runtime/Engine/Public/SceneManagement.h:961-1017`）

| 字段 | 行 | 含义 |
|---|---|---|
| `SplitNear` / `SplitFar` | 968 / 971 | 相机到本级 split 平面的线性距离（世界单位） |
| `SplitNearFadeRegion` | 974 | 只给 translucency lighting volume 的 near fade 用 |
| `SplitFarFadeRegion` | 977 | 与下一级重叠的 fade 长度 = `FadeExtension` |
| `FadePlaneOffset` | 982 | fade 起点；`SplitNear ≤ FadePlane ≤ SplitFar`（`:965`） |
| `FadePlaneLength` | 985 | `SplitFar − FadePlaneOffset` |
| `ShadowBoundsAccurate` | 988 | 精确凸包，用于 primitive culling |
| `NearFrustumPlane` / `FarFrustumPlane` | 990 / 991 | 相机子视锥的 near/far 平面 |
| `bFarShadowCascade` | 994 | 只渲染 `bCastFarShadows`（如 Landscape） |
| `ShadowSplitIndex` | 1000 | cascade 序号；`INDEX_NONE` = 距离场 / RayTraced |
| `CascadeBiasDistribution` | 1003 | 深度偏移沿 cascade 的分布强度 |

默认构造：`SplitFar(WORLD_MAX)`、`FadePlaneOffset(SplitFar)`、`CascadeBiasDistribution(1)`（`Engine/Source/Runtime/Engine/Public/SceneManagement.h:1005-1016`）。

### 3.6 相关 CVar 与默认值（全部注册行）

| CVar | 默认 | 注册位置 | 与本课题关系 |
|---|---|---|---|
| `r.Shadow.RadiusThreshold` | `0.01`（`float GMinScreenRadiusForShadowCaster = 0.01f;`） | `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:61-67` | 屏幕空间最小包围球半径，小于直接剔除投射者 |
| `r.Shadow.CSMDepthBias` | `10.0` | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:33-37` | **按深度范围归一化**（`:2172`） |
| `r.Shadow.CSMSlopeScaleDepthBias` | `3.0` | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:39-43` | 斜率缩放偏移（`:2177`） |
| `r.Shadow.CSMReceiverBias` | `0.9`（"Value between 0 and 1"） | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:77-81` | 接收者侧偏移 |
| `r.Shadow.TransitionScale` | `60.0` | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:71-75` | 投射者→受影点 fade-in 长度 |
| `r.Shadow.CSMDepthBoundsTest` | `1` | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:65-69` | 用 depth bounds 而非 stencil 裁 CSM 范围 |
| `r.Shadow.CSMSplitPenumbraScale` | `0.5` | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:59-63` | split 间半影缩放 |
| `r.Shadow.CSM.TransitionScale` | `1.0`（clamp 0..2） | `Engine/Source/Runtime/Core/Private/HAL/ConsoleManager.cpp:4103-4110`；取值 `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:763-768` | 乘到 `CascadeTransitionFraction` → **直接改 overlap 长度** |
| `r.Shadow.DistanceScale` | `1.0`（clamp 0..2） | `Engine/Source/Runtime/Core/Private/HAL/ConsoleManager.cpp:4244-4251`；`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:738-750` | 缩 CSM 总距离 → 改所有 split 距离 |
| `r.Shadow.MaxCSMResolution` | `2048` | `Engine/Source/Runtime/Core/Private/HAL/ConsoleManager.cpp:4097-4101` | CSM 方块最大边长 |
| `r.Shadow.CSMShadowDistanceFadeoutMultiplier` | `1.0` | `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:43-47` | 静态/动态阴影淡出 near 距离 |
| `r.Shadow.PerObjectCastDistanceRadiusScale` | `8.0` | `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:49-54` | per-object 平行光投射距离 = 8×半径 |
| `r.Shadow.PerObjectCastDistanceMin` | `UE_FLOAT_HUGE_DISTANCE / 32` | `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:55-61` | 同上限 |
| `r.MaxCSMRadiusToAllowPerObjectShadows` | `8000` | `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:24-29` | 超此半径不做 per-object inset shadow |
| `r.Shadow.UnbuiltWholeSceneDynamicShadowRadius` | `200000` | `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:31-35` | 未烘焙预览 CSM 半径（本 checkout 被 MOD，见 `:710-716`） |
| `r.Shadow.Virtual.Clipmap.ZRangeScale` | `1000` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:71-76` | VSM clipmap 深度范围 = radius × 1000 |

组件属性：`CascadeTransitionFraction` 默认 `0.1`（`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:1060`），编辑器 clamp `[UE_KINDA_SMALL_NUMBER, 0.3]`（`:1138`），文档注释 `Engine/Source/Runtime/Engine/Public/DirectionalLightComponent.h:98-108`（"0.1 = 10% overlap"）；`ShadowCascadeBiasDistribution` clamp `[0,1]`（`:1133`）；`CascadeDistributionExponent` clamp `[0.1, 10]`（`:1137`），未烘焙时强制 `4`（`:804-807`）。

### 3.7 VSM clipmap 的等效机制（同一套 CSM 语义，但比例化而非常数化）

`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1200` 在非保守剔除调试路径里调 `GetShadowSplitBoundsDepthRange(*DependentView, ViewOrigin, 10.0f, VirtualShadowMapClipmap->GetMaxRadius(), &CascadeSettings)`；真正的 clipmap 正交范围在 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:415-447`：
```
ViewRadiusZ = RawLevelRadius * ViewRadiusZScale                       // :383
ZScale  = 0.5 / ViewRadiusZ;  ZOffset = ViewRadiusZ + ViewCenterDeltaZ // :445-447
Level.ViewToClip = FReversedZOrthoMatrix(HalfLevelDim, HalfLevelDim, ZScale, ZOffset);
```
配合 `Math/OrthoMatrix.h:65-72` 的 `z' = 1 − ZScale·(z + ZOffset)` `[推导]` 得：**clipmap 深度范围 = ±(levelRadius × 1000)**。
> 这就是 `DepthRangeClamp = 5000` 在 VSM 里的对应物：**CSM 是常数下限，VSM clipmap 是比例下限**。语义一致（撑大正交 z 范围、不动眼点），量纲不同。
> 另注 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:334-339` 注释：这样也更好容纳 SMRT，避免射线走出该 clipmap 的 z 边界。

### 3.8 ③ 章可照抄清单

**公式**
```
R  = cascade 包围球半径（= FSphere.W，向上取整：Bounds.W = CeilToFloat(Bounds.W)）
MaxSubjectZ = max(+R, 5000)
MinSubjectZ = min(-R, -5000)
D           = MaxSubjectZ - MinSubjectZ          // 小 cascade 恒 10000
NDC_z(z)    = (MaxSubjectZ - z) / D              // reverse-Z：近=1，远=0，w=1
DepthBias   = CVarCSMDepthBias / D               // = 10 / D
```
**常量**
| 常量 | 值 |
|---|---|
| `DepthRangeClamp` | `5000`（cm）→ 深度范围下限 `10000` |
| `MaxDownsampleFactor`（texel snap） | `4`（`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1053-1066`） |
| CSM 深度偏移/斜率/接收者 | `10.0 / 3.0 / 0.9` |
| `CascadeTransitionFraction` 默认/clamp | `0.1` / `[ε, 0.3]` |
| VSM clipmap `ZRangeScale` | `1000` |

**结构体布局**：本层的「结构体」就是 `FShadowCascadeSettings` 全字段表（见 §3.5，`Engine/Source/Runtime/Engine/Public/SceneManagement.h:961-1017`）；投影侧只需要 `MaxSubjectZ / MinSubjectZ` 两个标量（语义见 `Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:334-339`）。

**Uniform 字段**
| 字段 | 内容 | 出处 |
|---|---|---|
| `ProjectionDepthBiasParameters` | `(ShaderDepthBias, ShaderSlopeDepthBias, ShaderReceiverDepthBias, MaxSubjectZ - MinSubjectZ)` | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1211` |
| `PCSSParameterValues` | `(TanLightSourceAngle * SZ / SW, MaxKernelSize / ResolutionX, 0, 0)`，`SW = 2*ShadowBounds.W`，`SZ = MaxSubjectZ - MinSubjectZ` | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1775-1779` |
| `MaxSubjectDepth` / `InvMaxSubjectDepth` | 平行光取 `1.0` / `1.0` | `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1096-1098` |

---

## ④ 方向光 SMRT 射线长度 与 点/管光 capsule 解析积分

### 4.1 方向光：`RayLength = RayLengthScale × 视深`

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:186-187`（先取视深）
```hlsl
	float3 ViewPosition = mul(float4(TranslatedWorldPosition, 1.0f), View.TranslatedWorldToView).xyz;
	float DistanceFromViewOrigin = length(ViewPosition);
```
`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:224-229`（**核心表达式 + 原注释**）
```hlsl
	// Compute max ray length based on view depth
	// This affects both how far we are willing to trace across the shadow map (for clipmaps this is related to view depth)
	// and the maximum size a penumbra can be.
	// Too high values will cause shadows to detach from their contact points (unless more samples are used).
	// Too low values will greatly restrict how large penumbras can be in screen space.
	float RayLength = VirtualShadowMap.SMRTRayLengthScale * DistanceFromViewOrigin;
```
该 `RayLength` 在 `:247-255` 传入 `SMRTClipmapRayInitialize(..., RayLength, ...)`，内部变换为 shadow UVZ 空间（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:94-98`）：
```hlsl
	float3 RayStart = RayOriginShadowTranslatedWorld + RayDir * RayStartOffset;
	float3 RayVector = RayDir * RayLength;
	float3 RayStartUVZ = mul(float4(RayStart, 1.0f), ProjectionData.TranslatedWorldToShadowUVMatrix).xyz;
	float3 RayStepUVZ  = mul(float4(RayVector, 0.0f), ProjectionData.TranslatedWorldToShadowUVMatrix).xyz;
```
**第二处（毛发/体素路径）用参数版**（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:340`）
```hlsl
	float RayLength = RayLengthScale * DistanceFromViewOrigin;
```
其 `RayLengthScale` 由 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:400-408` 传入 **`VirtualShadowMap.SMRTRayLengthScale * 100`**：
```hlsl
			#if DIRECTIONAL_LIGHT
				const bool bCastHairRay = GenerateRayDirectional(
					Light,
					PixelPos,
					TranslatedWorldPosition,
					VirtualShadowMap.SMRTRayLengthScale * 100,
					RayIndex,
					HairRayCount,
					RayStart,
					RayEnd);
```
> ⚠️ **毛发射线长度 = `1.5 × 100 × 视深` = 150 倍视深**，与表面 SMRT 的 1.5 倍相差两个数量级，**禁止混用**。

**取值链与 uniform**
| 项 | 内容 | 出处 |
|---|---|---|
| cvar | `r.Shadow.Virtual.SMRT.RayLengthScaleDirectional` 默认 **1.5**，描述 "Length of ray to shoot for directional lights, scaled by distance to camera." | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:499-506` |
| 上传 | `UniformParameters.SMRTRayLengthScale = CVarSMRTRayLengthScaleDirectional.GetValueOnRenderThread();` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:655`（`FVirtualShadowMapArray::Initialize()` 内） |
| uniform 字段 | `SHADER_PARAMETER(float, SMRTRayLengthScale)`，属于 `FVirtualShadowMapUniformParameters`（`END_GLOBAL_SHADER_PARAMETER_STRUCT()` 在 `:213`） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:196` |
| shader 访问名 | `VirtualShadowMap.SMRTRayLengthScale`（经 `FVirtualShadowMapSamplingParameters`，`SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FVirtualShadowMapUniformParameters, VirtualShadowMap)`） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:215-219` |

**同批 SMRT 全局参数**（同一函数内，`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:639-655`）
| 字段 | 来源 / 默认 | 出处 |
|---|---|---|
| `ScreenRayLength` | `r.Shadow.Virtual.ScreenRayLength` = `0.015` | `:399-404` |
| `NormalBias` | `r.Shadow.Virtual.NormalBias` = `0.5` | `:406-412` |
| `SMRTCotMaxRayAngleFromLight` | `1.0f / FMath::Tan(cvar)`，默认角 `0.03` rad → cot ≈ **33.3** | `:649` |

方向光 SMRT 采样器默认值（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp`）：`AdaptiveRayCount` = 1（`:414-419`）、`RayCountDirectional` = 7（`:468-473`）、`SamplesPerRayDirectional` = 8（`:475-480`）、`ExtrapolateMaxSlopeDirectional` = 5.0（`:482-489`）、`TexelDitherScaleDirectional` = 2.0（`:491-497`）；装配函数 `GetSMRTTraceSettingsDirectional()`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTCommon.ush:79-88`）。

### 4.2 局部光：射线长度 ∝ 到光源距离，被视角钳制

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush:302-305`（几何量）
```hlsl
	const float3 ToLight = Light.TranslatedWorldPosition - TranslatedWorldPosition;
	const float3 ConeAxis = normalize(ToLight);
	const float DistToLight = length(ToLight);
	const float ConeSin = Light.SourceRadius / DistToLight;
```
`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush:384-388`（**长度钳制**）
```hlsl
		float ClampedEnd = DistToLight * VirtualShadowMapGetClampedRayDistanceScaleLocal(CosTheta);
		float Start = min(RayStartOffset, ClampedEnd - 1e-6f);

		float3 RayStart = RayStartWithDither + Dir * Start;
		float3 RayEnd = RayStartWithDither + Dir * ClampedEnd;
```
钳制函数本体 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush:278-287`（完整）
```hlsl
float VirtualShadowMapGetClampedRayDistanceScaleLocal(float CosTheta)
{
	// The further afield our rays go the poorer our approximation is as the "bend" due to our testing
	// against a shadow map instead of along the ray increases. Thus we avoid going all the way to the light
	// where the projection becomes extreme.

	// This clamping function is a bit arbitrary but is fairly smooth and avoids the worst artifacts in practice
	float SinTheta = sqrt(1.0f - CosTheta * CosTheta);
	return 0.75f * saturate(1.5f / (CosTheta + VirtualShadowMap.SMRTCotMaxRayAngleFromLight * SinTheta));
}
```
`GenerateRayLocalLight` 复用同一条长度（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush:516`）：`float ClampedLength = DistToLight * VirtualShadowMapGetClampedRayDistanceScaleLocal(CosTheta);`

**对照结论** `[原文 + 推导]`
| 灯型 | 射线长度 | 钳制方式 |
|---|---|---|
| 方向光 | `RayLength = SMRTRayLengthScale(1.5) × 视深` | 无角度项；靠 clipmap 的 z 预算兜底（§3.7） |
| 局部光 | `ClampedEnd = DistToLight × 0.75 × saturate(1.5/(cosθ + cotMax·sinθ))` | 视角越大越短，`cotMax = 1/tan(0.03)` |
| 两者共同 | 射线末端都做 `max(1e-6f, ·)` 保护 | `VIRTUAL_SHADOW_MAP_MIN_OCCLUDER_DISTANCE = 1e-6f`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:13`；用于 `:308`、`:321`） |
| 遮挡距离反解 | `ComputeOccluderDistanceOrtho` / `ComputeOccluderDistancePerspective` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:299-322` |

### 4.3 点光 / 管光（capsule）的完整积分公式

**总出口**（唯一的标量衰减出口）`Engine/Shaders/Private/CapsuleLightIntegrate.ush:14-35`
```hlsl
float IntegrateLight( FCapsuleLight Capsule, bool bInverseSquared )
{
	float Falloff;

	BRANCH
	if( Capsule.Length > 0 )
	{
		float NoL;
		float LineCosSubtended = 1;
		LineIrradiance( 0, Capsule.LightPos[0], Capsule.LightPos[1], Capsule.DistBiasSqr, LineCosSubtended, Falloff, NoL );
	}
	else
	{
		float3 ToLight = Capsule.LightPos[0];
		float DistSqr = dot( ToLight, ToLight );
		Falloff = rcp( DistSqr + Capsule.DistBiasSqr );
	}

	Falloff = bInverseSquared ? Falloff : 1;

	return Falloff;
}
```
**解析线积分本体** `Engine/Shaders/Private/CapsuleLight.ush:78-92`
```hlsl
float3 LineIrradiance( float3 N, float3 Line0, float3 Line1, float DistanceBiasSqr, out float CosSubtended, out float BaseIrradiance, out float NoL )
{
	float LengthSqr0 = dot( Line0, Line0 );
	float LengthSqr1 = dot( Line1, Line1 );
	float InvLength0 = rsqrt( LengthSqr0 );
	float InvLength1 = rsqrt( LengthSqr1 );
	float InvLength01 = InvLength0 * InvLength1;

	CosSubtended = dot( Line0, Line1 ) * InvLength01;
	BaseIrradiance = InvLength01 / ( CosSubtended * 0.5 + 0.5 + DistanceBiasSqr * InvLength01 );
	NoL = 0.5 * ( dot(N, Line0) * InvLength0 + dot(N, Line1) * InvLength1 );
	
	float3 VectorIrradiance = ( BaseIrradiance * 0.5 ) * ( Line0 * InvLength0 + Line1 * InvLength1 );
	return VectorIrradiance;
}
```
输入约定 `[原文]`：`Line0/Line1` 是**从着色点指向胶囊两端的向量**（`Engine/Shaders/Private/DeferredLightingCommon.ush:321-322`）：
```
Capsule.LightPos[0] = ToLight - 0.5*Length*Tangent;
Capsule.LightPos[1] = ToLight + 0.5*Length*Tangent;
```
**等价闭式（可直接照抄）`[推导，把 InvLength01 = 1/(|L0||L1|) 代入并通分]`**
```
A        = |L0| * |L1|
c        = cosθ₁₂ = dot(L0,L1)/A
Falloff  = 1 / ( A * (1 + c) / 2 + DistBiasSqr )
```
三点自校验：
1. `DistBiasSqr = 1` 且点光退化为 `L0 = L1 = ToLight`、`A = d²`、`c = 1` → `Falloff = 1/(d² + 1)` ✅ 与 `Engine/Shaders/Private/CapsuleLightIntegrate.ush:28` 的 `rcp(DistSqr + DistBiasSqr)` **完全一致**；
2. 线段拉到无穷长时 `c → −1`、`A → ∞`，分母由 `A(1+c)/2` 主导，即退化为线光源的 1/距离 行为；
3. 分母恒 ≥ `DistBiasSqr` → **永不为 0**，不需要额外 epsilon。

**球面终结线（`SourceRadius > 0` 的唯一作用）** `Engine/Shaders/Private/CapsuleLightIntegrate.ush:65-73`
```hlsl
	if( Capsule.Radius > 0 )
	{
		// TODO Use capsule area?
		float SinAlphaSqr = saturate( Pow2( Capsule.Radius ) * Falloff );
		NoL = SphereHorizonCosWrap( NoL, SinAlphaSqr );
	}

	NoL = saturate( NoL );
	Falloff = bInverseSquared ? Falloff : 1;
```
`SphereHorizonCosWrap` `Engine/Shaders/Private/CapsuleLight.ush:95-128`（完整，含被 `#if 0` 关掉的**精确球面辐照度**参考式）
```hlsl
// Alpha is half of angle of spherical cap
float SphereHorizonCosWrap( float NoL, float SinAlphaSqr )
{
#if 1
	float SinAlpha = sqrt( SinAlphaSqr );

	if( NoL < SinAlpha )
	{
		NoL = max( NoL, -SinAlpha );
#if 0
		// Accurate sphere irradiance
		float CosBeta = NoL;
		float SinBeta = sqrt( 1 - CosBeta * CosBeta );
		float TanBeta = SinBeta / CosBeta;

		float x = sqrt( 1 / SinAlphaSqr - 1 );
		float y = -x / TanBeta;
		float z = SinBeta * sqrt(1 - y*y);

		NoL = NoL * acos(y) - x * z + atan( z / x ) / SinAlphaSqr;
		NoL /= PI;
#else
		// Hermite spline approximation
		// Fairly accurate with SinAlpha < 0.8
		// y=0 and dy/dx=0 at -SinAlpha
		// y=SinAlpha and dy/dx=1 at SinAlpha
		NoL = Pow2( SinAlpha + NoL ) / ( 4 * SinAlpha );
#endif
	}
#else
	NoL = saturate( ( NoL + SinAlphaSqr ) / ( 1 + SinAlphaSqr ) );
#endif

	return NoL;
}
```
> `Engine/Shaders/Private/CapsuleLight.ush:103-114` 的精确球面辐照度（`NoL/PI` 那一支）是**对称、可用于离线校验的参考实现**；运行时走 Hermite 近似（注释：`SinAlpha < 0.8` 时相当准）。

### 4.4 点光走哪条分支：只看 `Capsule.Length`，与 `SourceRadius` 无关

**结论 `[原文 + 推导]`：`SourceRadius` 完全不参与距离衰减分支判定，唯一判据是 `Capsule.Length`（= `LightData.SourceLength`）。**

1. 所有非矩形局部光一律走 `GetCapsule`（`Engine/Shaders/Private/DeferredLightingCommon.ush:443-449`）
```hlsl
			else
			{
				FCapsuleLight Capsule = GetCapsule( ToLight, LightData );

				#if REFERENCE_QUALITY
					Lighting = IntegrateBxDF( GBuffer, N, V, Capsule, Shadow, SVPos );
				#else
					Lighting = IntegrateBxDF( GBuffer, N, V, Capsule, Shadow, LightData.bInverseSquared );
				#endif
			}
```
2. 点光（`SourceLength == 0`）→ `Capsule.Length = 0` → `IntegrateLight` 走 `else`：**`Falloff = rcp(DistSqr + 1)`**，`+1` 来自 `Capsule.DistBiasSqr = 1`（`Engine/Shaders/Private/DeferredLightingCommon.ush:320`）。
3. `SourceRadius > 0` 只有三处作用：
   - 终结线软化：`Engine/Shaders/Private/CapsuleLightIntegrate.ush:65-70`；
   - 高光面积参数：`Engine/Shaders/Private/CapsuleLightIntegrate.ush:102-104`
     `Out.AreaLight.SphereSinAlpha = saturate( Capsule.Radius * InvDist * (1 - a) ); Out.AreaLight.SphereSinAlphaSoft = saturate( Capsule.SoftRadius * InvDist ); Out.AreaLight.LineCosSubtended = LineCosSubtended;`（`a = Pow2(Roughness)`，`:96`）；
   - 漫反射微高光权重：`Engine/Shaders/Private/CapsuleLightIntegrate.ush:100/110`（`const float SizeFadesOutDiffuseMicroRefl = 20.0;` → `SetAreaLightDiffuseMicroReflWeight(...)`）。
4. `SourceRadius == 0` 退化：`if (Capsule.Radius > 0)` 整段跳过 → `NoL = dot(N,L)`（`:62`）后仅 `saturate`（`:72`），`Falloff = rcp(d² + 1)` → **精确的 1/d²（带 +1 防 d→0 爆掉）**。
5. 简化路径同款（`Engine/Shaders/Private/DeferredLightingCommon.ush:509-516`）
```hlsl
	if (LightData.bInverseSquared)
	{
		// Sphere falloff (technically just 1/d2 but this avoids inf)
		DistanceAttenuation = 1 / ( DistanceSqr + 1 );
	
		float LightRadiusMask = Square( saturate( 1 - Square( DistanceSqr * Square(LightData.InvRadius) ) ) );
		DistanceAttenuation *= LightRadiusMask;
	}
```
6. **半径窗不是 1/d² 衰减**：`Engine/Shaders/Private/DeferredLightingCommon.ush:270` `LightMask = Square( saturate( 1 - Square( DistanceSqr * Square(LightData.InvRadius) ) ) );`（非平方反比时走 `RadialAttenuation(ToLight * LightData.InvRadius, LightData.FalloffExponent)`，`:282`）。
7. `bInverseSquared` 的来源：`Engine/Source/Runtime/Renderer/Private/LightRendering.cpp:673-677` 把 `FalloffExponent = 0.0f`（注释 "Ensure the light falloff exponent is set to 0 ... handle it as inverse-squared attenuated light"）；shader 侧 `Engine/Shaders/Private/LightData.ush:530` `Out.bInverseSquared = Out.FalloffExponent == 0 && (LightType != LIGHT_TYPE_DIRECTIONAL);`。
8. 管光的存在性：`UPointLightComponent` 同时有 `SourceRadius` 与 `SourceLength`（`PointLightComponent.h:44, 58`）→ **「点光 + `SourceLength>0`」就是管光**，此时才走 `LineIrradiance`；`Engine/Source/Runtime/Engine/Private/Components/PointLightComponent.cpp:339` `SourceLength = FMath::Max(0.0f, SourceLength);` 保证非负。

### 4.5 矩形光：精确 Lambert 积分（若 Maho 后续做面光，唯一正确出口）

当前构建**不走近似**：`Engine/Shaders/Private/RectLightIntegrate.ush:3` `#define CHEAP_RECT 0`；`:55-56`
```cpp
#if !CHEAP_RECT	// Optimized Lambert
	float3 L = RectIrradianceLambert( 0, Rect, Falloff, NoL );
```
精确式核心 `Engine/Shaders/Private/RectLight.ush:93-159`
```hlsl
	// normalize( cross( L0, L1 ) ) = cross( L0, L1 ) * rsqrt( 1 - dot( L0, L1 )^2 )
	// acos( x ) ~= sqrt(1 - x) * (1.5708 - 0.175 * x)

	float w01 = ( 1.5708 - 0.175 * c01 ) * rsqrt( max(c01 + 1, 1.0e-4f) );
	float w12 = ( 1.5708 - 0.175 * c12 ) * rsqrt( max(c12 + 1, 1.0e-4f) );
	float w23 = ( 1.5708 - 0.175 * c23 ) * rsqrt( max(c23 + 1, 1.0e-4f) );
	float w30 = ( 1.5708 - 0.175 * c30 ) * rsqrt( max(c30 + 1, 1.0e-4f) );
	...
	float3 L;
	L  = cross( L1, -w01 * L0 +  w12 * L2 );
	L += cross( L3,  w30 * L0 + -w23 * L2 );
	...
	// Vector irradiance
	L = L.x * Rect.Axis[0] + L.y * Rect.Axis[1] + L.z * Rect.Axis[2];

	float LengthSqr = dot( L, L );
	float InvLength = rsqrt( LengthSqr );
	float Length = LengthSqr * InvLength;

	// Mean light direction
	L *= InvLength;

	BaseIrradiance = 0.5 * Length;

	// Solid angle of sphere		= 2*PI * ( 1 - sqrt(1 - r^2 / d^2 ) )
	// Cosine weighted integration	= PI * r^2 / d^2
	// SinAlphaSqr = r^2 / d^2;
	float SinAlphaSqr = BaseIrradiance * (1.0 / PI);

	NoL = SphereHorizonCosWrap( dot( N, L ), SinAlphaSqr );
```
（`L0..L3` 是四个角点的归一化方向；`c01 = dot(L0,L1)` 等见 `Engine/Shaders/Private/RectLight.ush:100-103`；`rsqrt(max(c+1,1e-4))` 是 `1/|cross|` 的化简 + epsilon。）
LTC 边积分闭式（`Engine/Shaders/Private/RectLight.ush:320-342` `IntegrateEdge`，出处注释 `[ Hill et al. 2016, "Real-Time Area Lighting: a Journey from Research to Production" ]`）：
```hlsl
	float w01 = ( 0.8543985 + (0.4965155 + 0.0145206 * abs(c01)) * abs(c01) ) /
				( 3.4175940 + (4.1616724 + abs(c01)) * abs(c01) );
	
	w01 = c01 > 0 ? w01 : 0.5 * rsqrt( max(1 - c01 * c01, 1.0e-4f)  ) - w01;
```
另有 `PolygonIrradiance`（`:345-380`）与 LTC 路径 `RectApproxLTC`（`:468-533`，出处 `[ Heitz et al. 2016 ]`）。三条近似（**当前未启用**，仅备选）：`RectIrradianceApproxKaris`（`:162-195`，`BaseIrradiance = 4*Ex*Ey*rsqrt(((4/PI)*Ex²+d²)*((4/PI)*Ey²+d²))`）、`RectIrradianceApproxLagarde`（`:197-226`）、`RectIrradianceApproxDrobot`（`:228-292`）。
`FRect` 构造与 barn door 裁切在 `Engine/Shaders/Private/RectLight.ush:730-818`（默认 `Rect.Offset = 0; Rect.FullExtent = Rect.Extent;`，`:747-748`；barn door 有效阈值 `LightRectBarnCosAngle > 0.035f`，`:770`）。

### 4.6 epsilon / 常量全表（逐条可直接落库）

| 位置 | 内容 | 取值 |
|---|---|---|
| `Engine/Shaders/Private/DeferredLightingCommon.ush:320` | `Capsule.DistBiasSqr = 1;` —— **就是 `1/(d²+1)` 里的 1** | 1 |
| `Engine/Shaders/Private/DeferredLightingCommon.ush:575` | `Capsule.DistBiasSqr = 0;`（`GetIrradianceForLight`，靠 `BaseIrradiance` 分母的 `0.5c+0.5` 兜） | 0 |
| `Engine/Shaders/Private/DeferredLightingCommon.ush:512` | `1 / ( DistanceSqr + 1 )`，注释 `// Sphere falloff (technically just 1/d2 but this avoids inf)` | 1 |
| `Engine/Shaders/Private/DeferredLightingCommon.ush:270` | 半径窗 `Square( saturate( 1 - Square( DistanceSqr * Square(InvRadius) ) ) )` | — |
| `Engine/Shaders/Private/DeferredLightingCommon.ush:276` | mobile/legacy 额外 `LightMask *= 1.0f / (DistanceSqr + 1.0f);`（仅 `!bRectLight`） | 1 |
| `Engine/Shaders/Private/CapsuleLight.ush:87` | `BaseIrradiance = InvLength01 / ( CosSubtended*0.5 + 0.5 + DistanceBiasSqr*InvLength01 )` | 分母恒 ≥ 0 |
| `Engine/Shaders/Private/CapsuleLight.ush:98-121` | `Pow2(SinAlpha + NoL) / (4 * SinAlpha)`（依赖 `SinAlpha > 0`，由 `Radius>0` 保证） | — |
| `Engine/Shaders/Private/CapsuleLight.ush:109-114` | 精确球面辐照度参考式 `NoL /= PI;`（`#if 0`） | `1/π` |
| `Engine/Shaders/Private/CapsuleLightIntegrate.ush:68` | `SinAlphaSqr = saturate( Pow2(Capsule.Radius) * Falloff )` | saturate |
| `Engine/Shaders/Private/CapsuleLightIntegrate.ush:72` | `NoL = saturate( NoL )` | saturate |
| `Engine/Shaders/Private/CapsuleLightIntegrate.ush:95` | `Roughness = max( Roughness, View.MinRoughness )` | `View.MinRoughness` |
| `Engine/Shaders/Private/CapsuleLightIntegrate.ush:100` | `const float SizeFadesOutDiffuseMicroRefl = 20.0;` | 20.0 |
| `Engine/Shaders/Private/CapsuleLightIntegrate.ush:129-134` | `Capsule.Radius = max(1, Capsule.Radius);` / `SurfaceColor = 4.0 / SurfaceArea`，`SurfaceArea = 4πR² + 2πR·L` | — |
| `Engine/Shaders/Private/CapsuleLightIntegrate.ush:141` | `SineConeSqr = saturate(Pow2(Capsule.Radius) / DistanceSqr)` | saturate |
| `Engine/Shaders/Private/CapsuleLightIntegrate.ush:258/265` | `PDF = NoL / PI;` / `PDF[2] = 1.0 / UniformConeSolidAngle(SineConeSqr);` | `1/π` |
| `Engine/Shaders/Private/RectLightIntegrate.ush:3` | `#define CHEAP_RECT 0` | 0（走精确 Lambert） |
| `Engine/Shaders/Private/RectLightIntegrate.ush:50` | `if (Rect.Extent.x == 0 \|\| Rect.Extent.y == 0) return 0;` | 除零保护 |
| `Engine/Shaders/Private/RectLightIntegrate.ush:220` | `Out.AreaLight.SphereSinAlpha = sqrt( Falloff * (1.0 / PI) );` | `1/π` |
| `Engine/Shaders/Private/RectLightIntegrate.ush:255-259` | `if (IsRectVisible(Rect) && Distance > 0.001f)`（近共面剔除） | **0.001f** |
| `Engine/Shaders/Private/RectLightIntegrate.ush:262` | `GBuffer.Roughness = max(GBuffer.Roughness, 0.02);`（**在 `CreateRectIntegrateContext` 之后**才 clamp） | 0.02 |
| `Engine/Shaders/Private/RectLightIntegrate.ush:272-273` | `SurfaceArea = 4*Ex*Ey; SurfaceColor = 2.0 / SurfaceArea;` | — |
| `Engine/Shaders/Private/RectLightIntegrate.ush:364` | `if (t < 0 \|\| !InExtentX \|\| !InExtentY) continue;` | — |
| `Engine/Shaders/Private/RectLightIntegrate.ush:375` | `PDF[2] = dot(PointOnPlane, PointOnPlane) / (SurfaceArea * abs(dot(L, Rect.Axis[2])));` | — |
| `Engine/Shaders/Private/RectLight.ush:120-123` | `rsqrt( max(c01 + 1, 1.0e-4f) )` ×4 | **1.0e-4f** |
| `Engine/Shaders/Private/RectLight.ush:150/155` | `BaseIrradiance = 0.5 * Length;` / `SinAlphaSqr = BaseIrradiance * (1.0 / PI);` | `1/π` |
| `Engine/Shaders/Private/RectLight.ush:338` | `w01 = c01 > 0 ? w01 : 0.5 * rsqrt( max(1 - c01*c01, 1.0e-4f) ) - w01;` | `1.0e-4f` |
| `Engine/Shaders/Private/RectLight.ush:184` | Karis `BaseIrradiance = 4*Ex*Ey*rsqrt( ((4/PI)*Ex²+d²) * ((4/PI)*Ey²+d²) )` | `4/π` |
| `Engine/Shaders/Private/RectLight.ush:273/283` | `SolidAngle = g0+g1+g2+g3-2*PI;` / `PI / (DistanceSqr / ((4/PI)*Ex*Ey) + 1)`（Drobot） | `2π / π / 4/π` |
| `Engine/Shaders/Private/RectLight.ush:310-312` | `max(0.0001f, Rect.FullExtent)` / `rsqrt(max(0.0001f, FullExtent.x*FullExtent.y))` | `1e-4` |
| `Engine/Shaders/Private/RectLight.ush:439, 541/558/576` | `saturate(abs(NoV) + 1e-5)` | `1e-5` |
| `Engine/Shaders/Private/RectLight.ush:671` | `#define SPHERICAL_RECT_MIN_SOLIDANGLE 1e-3` | `1e-3` |
| `Engine/Shaders/Private/RectLight.ush:515` | `// Kill negative and NaN` / `Irradiance = -min(-Irradiance, 0.0);` | — |
| `Engine/Shaders/Private/RectLight.ush:770/786/799` | barn door：`> 0.035f` / `max(0.0001f, CosTheta*BarnLength)` / `CosEta = max(SProj.z, 0.001f)` | `0.035 / 1e-4 / 1e-3` |
| `Engine/Shaders/Private/RectLight.ush:833-837` | `bool IsRectVisible(FRect Rect) { return Rect.Extent.x != 0 && Rect.Extent.y != 0; }` | — |
| `Engine/Source/Runtime/Engine/Private/SceneView.cpp:79-86, 2884` | `ViewUniformShaderParameters.MinRoughness = Clamp(r.MinRoughnessOverride, 0.02f, 1.0f)` | **MinRoughness 默认 0.02** |
| `Engine/Source/Runtime/Engine/Private/Components/PointLightComponent.cpp:212/243` | `AreaInCm2 = (4 * UE_PI) * SourceRadius * (SourceRadius + 0.5f * SourceLength);`（胶囊表面积） | — |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:13` | `#define VIRTUAL_SHADOW_MAP_MIN_OCCLUDER_DISTANCE 1e-6f` | `1e-6` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush:385` | `float Start = min(RayStartOffset, ClampedEnd - 1e-6f);` | `1e-6` |

### 4.7 ④ 章可照抄清单

**公式**
```
// 方向光 SMRT
ViewPosition         = mul(float4(TranslatedWorldPosition,1), View.TranslatedWorldToView).xyz
DistanceFromViewOrigin = length(ViewPosition)
RayLength            = SMRTRayLengthScale * DistanceFromViewOrigin        // 1.5 × 视深
RayStartUVZ          = mul(float4(RayStart,1),  ProjectionData.TranslatedWorldToShadowUVMatrix).xyz
RayStepUVZ           = mul(float4(RayDir*RayLength,0), ProjectionData.TranslatedWorldToShadowUVMatrix).xyz
毛发路径              RayLength = SMRTRayLengthScale*100 * 视深            // 150 × 视深

// 局部光 SMRT
ClampedEnd = DistToLight * 0.75 * saturate( 1.5 / (CosTheta + cotMax*SinTheta) )
cotMax     = 1 / tan( 0.03 rad ) ≈ 33.3

// 点/管光衰减（唯一出口）
Length > 0 : Falloff = 1 / ( |L0||L1| * (1 + cosθ₁₂)/2 + DistBiasSqr )     // DistBiasSqr = 1
Length == 0: Falloff = rcp( dot(ToLight,ToLight) + DistBiasSqr )          // = 1/(d²+1)
SinAlphaSqr = saturate( Radius² * Falloff )
NoL         = SphereHorizonCosWrap( NoL, SinAlphaSqr )
             其中 NoL = 0.5*( dot(N,L0)/|L0| + dot(N,L1)/|L1| )
SphereHorizonCosWrap: NoL < SinAlpha 时 → Pow2(SinAlpha+NoL)/(4*SinAlpha)，再 saturate
```
**Uniform 字段（`FVirtualShadowMapUniformParameters` 中与本章相关者）**
| 字段 | 语义 | 出处 |
|---|---|---|
| `SMRTRayLengthScale` | 方向光射线长度 / 视深，默认 1.5 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:196`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:499-506, 655` |
| `SMRTCotMaxRayAngleFromLight` | 局部光视角钳制，≈33.3 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:649` |
| `ScreenRayLength` | 屏幕空间射线长度，0.015 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:399-404` |
| `NormalBias` | 0.5 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:406-412` |
| `GlobalResolutionLodBias` | 参与 clipmap 级与 mip 选择 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:51`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:655` 同批 |

**结构体字段（`FCapsuleLight`，只列已引用行中可见者；完整布局/偏移本次未展开）**
| 字段 | 语义 | 出处 |
|---|---|---|
| `LightPos[0..1]` | 从着色点指向胶囊两端的向量 | `Engine/Shaders/Private/DeferredLightingCommon.ush:321-322` |
| `Length` | = `SourceLength`；0 表示点光（走 `rcp(d²+bias)`），>0 走 `LineIrradiance` | `Engine/Shaders/Private/CapsuleLightIntegrate.ush:14-35` |
| `Radius` | = `SourceRadius`；>0 才做球面终结线（`SinAlphaSqr`） | `Engine/Shaders/Private/CapsuleLightIntegrate.ush:65-70` |
| `SoftRadius` | 软半径，只进 `SphereSinAlphaSoft`（高光面积） | `Engine/Shaders/Private/CapsuleLightIntegrate.ush:102-104` |
| `DistBiasSqr` | 常数 `1`（简化路径 `0`）；就是 `1/(d²+1)` 的 `1` | `Engine/Shaders/Private/DeferredLightingCommon.ush:320, 575` |

---

## ⑤ 对 Maho 的移植最小集

> 本章全部为 `[推导]`：由 ①–④ 章的 `[原文]` 机制推导出的 Maho 侧施工项。判定准则只有一条（AGENTS.md R0 自检 1）：**在任意场景 / 视角 / 光源数量 / 分辨率下是否成立**，而不是「这张截图看起来对」。

### 5.0 一句话最小集

> **把标页的采样域从「512/1024 世界点」换成「全屏 1/4 密度像素 + froxel」，把分配从 CPU 换成「GPU 四链表 LRU」，把每页工作项映射成「16 个 16×16 线程组」，把 CSM 的深度范围钳成对称 ±下限，把方向光射线长度改成 1.5 × 视深，把点光衰减改成 `1/(d²+1)`（管光换 `LineIrradiance`）。**

**为什么世界点采样必然不等价 `[推导]`**：UE 的因果链是 `深度像素 → 世界位置 → 灯 shadow UV → mip(footprint) → 页 → 页表槽`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:492-667`）。世界点在屏幕上的**投影密度与像素密度无关**：近处一个点覆盖上千像素会被漏标，远处上千点挤在几个像素上会重复标同页。**差别不在采样数量，而在采样域**。

### 5.1 必需项（没有它就不能正确）

| # | 必需机制 | 不做的后果 | UE 依据 | Maho 落点 |
|---|---|---|---|---|
| N1 | **标页采样域 = 全屏 1/4 密度像素网格**（`DispatchThreadId * PixelStride`，stride 2） | 页分配与实际可见像素脱钩：近景漏页（整片阴影缺失）、远景过标（页池瞬间耗尽） | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:444-450, 467-473`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2238-2240, 2265-2270` | VSM 门控 compute，参数 `PixelStride`，dispatch = `ceil(ceil(viewWH/2)/8)` |
| N2 | **深度→世界三段式反投影**（deviceZ → linear depth → SvPosition(+0.5) → world，除 w） | 世界位置偏移半个像素 / 深度非线性 → 标页整体漂移、斜视时页边界抖动 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:403-422`；`Engine/Shaders/Private/Common.ush:1578-1583`；`Engine/Shaders/Private/Common.ush:1427` | 自建 `SvPositionToTranslatedWorld` 等价矩阵（见 ⑥.2-1） |
| N3 | **方向光 clipmap 级 = `log2(到 clipmap 原点的世界距离)` + LOD bias** | 所有页按 mip0 标 → 池 100% 耗尽；或固定 mip → 近处糊/远处锯齿 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:49-53, 144-158`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:15-21` | 同一公式，`ClipmapLevelCountRemaining` 越界即丢弃 |
| N4 | **局部光 mip = `floor(log2(footprint)) + ResolutionLodBias + GlobalLodBias`，并 clamp 到 `[0, VSM_MAX_MIP_LEVELS-1]`** | 点光/聚光近处按最高 mip 标 → 一个灯吃掉全部页 | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:137-155`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:33-55` | 同一公式；footprint = 1 像素在该深度处的世界半径投到灯 clip 空间 |
| N5 | **页表（virtual→physical）与页标志（PageFlags）分离，且与 page table 同尺寸同布局** | 标志与指针混用 → 无法做跨帧复用，也无法表达「粗页有效」 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1928-1948, 2328-2337`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:124-199` | 3 张 R32_UINT：`PageRequestFlags`(1 mip) / `PageTable`(1 mip) / `PageFlags`(7 mips) |
| N6 | **GPU 侧四链表分配器 + 前缀和压实 + REQUESTED→下帧 LRU 的不动点** | CPU 分配与 GPU 标页差一帧 → **「标了但没分配」的漏页**（正是硬边方块阴影片的来源形态） | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:29-105, 616-735`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2023-2026` | 4×(N+1) int32 SSBO + `PackAvailablePages`（单组 1024 线程）+ `Append` 两遍 |
| N7 | **页膨胀：每像素只标 2 个对角邻页 + `GroupIndex` 抖动** | 8 邻居全标 → 标页量 ×9；完全不膨胀 → 斜接缝漏光 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:87-142, 606-612` | 同一抖动位：`((gid&1)?+1:-1, (gid&2)?+1:-1)` |
| N8 | **粗页（`MarkCoarsePages`）只标 clipmap 中心 4 页（mip0），且必须在像素标页之前** | 远景无页 → 远处无阴影；若在像素标页之后跑，无原子写会覆盖像素页标志 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:938-1011, 958-973`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2076-2083, 2099` | 独立 dispatch，`ceil(numShadowMaps/256)`，顺序硬约束 |
| N9 | **剪枝灯网格（剔除无 VSM 灯 + distant 灯排末尾，循环遇 distant 即 break）** | 每像素遍历全量灯 → 标页 compute 直接爆掉 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:328-384, 688-692` | 独立 dispatch，`ceil(lightGridCells/256)` |
| N10 | **每页 16 个线程组的页→工作项映射**（`pageSlot = gid>>4`、`tile = gid&15`，`tileOffset = (page<<7) + (tile<<5)`） | 页内工作项与页地址错位 → 清零/初始化写到别的页，表现为整页随机黑或残影 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:749-768, 773-779, 823-848` | 单一 1D 间接 dispatch，`args[0] += 16`/页 |
| N11 | **CSM 深度范围对称钳制 `[min(-R,-5000), max(+R,+5000)]`** | 小 cascade 深度范围过窄 → 深度偏移除以小分母 → 阴影偏移失控/SSS 透射截断 | `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1053-1059, 1032-1034` | 见 ⑤.4 的 uniform `DepthRange` |
| N12 | **深度偏移按深度范围归一化 + 按 `ShadowBounds.W/ResolutionX` 做 texel 缩放** | 分辨率或 cascade 大小一变，偏移量就错 | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:2172-2178` | `DepthBias = cvar / (MaxZ-MinZ) * texelScale` |
| N13 | **方向光 SMRT 射线长度 = 1.5 × 视深** | 固定长度：近处半影过小（阴影发硬）、远处半影过大（阴影脱离接触点） | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:224-229`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:499-506, 655` | uniform `SMRTRayLengthScale` |
| N14 | **点光衰减 `1/(d²+1)`；管光 `1/(|L0||L1|(1+cosθ)/2 + 1)`；`SourceRadius>0` 只做 `SphereHorizonCosWrap`** | 把 `r²` 加进分母 → 同距离下半径越大越暗（能量随半径漂移，违反 UE 语义）；管光用「最近点距离」代平方反比 → 沿灯管方向出现亮度台阶 | `Engine/Shaders/Private/CapsuleLightIntegrate.ush:14-35`；`Engine/Shaders/Private/CapsuleLight.ush:78-92`；`Engine/Shaders/Private/DeferredLightingCommon.ush:320` | 同一函数；`DistBiasSqr = 1` |
| N15 | **Reverse-Z 的 clip 判据**：`w>0 && xyz<=w && z>=-w`（z 只判 `≥0`，xy 判 `±w`） | 判据写成 `|x|<=w && |y|<=w && |z|<=w` 会把页反向标到别的 clipmap | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:87-142` | 同一判据（Maho 也是 Reverse-Z，见 ⑥.2-3） |

### 5.2 可后续优化项（不做不影响「正确」，只影响开销/精度上限）

| # | 机制 | 不做时的代价 | UE 依据 | 建议时机 |
|---|---|---|---|---|
| O1 | **接收者掩码（8×8 / 4×4 位图，`2×pageTable` 尺寸 R32_UINT，8 mips）** | 页被标 = 整页 128² 全渲染；阴影接触点周围多渲染 ~1 个页宽 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:76-85, 168-179, 253-290, 929-936`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2005-2017` | 第二阶段；**若目标是「接触硬化/薄物体阴影」则升级为必需** |
| O2 | **每页 HZB（`BuildHZBPerPage` + `Top`，7 级，`PF_R32_FLOAT`）** | 无页级遮挡剔除 → 全量页都要渲染 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:1084-1180, 1197-1256`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:829-836` | 第三阶段（需 HZB 基础设施先行） |
| O3 | **static / dynamic 页分离（池数组 slice 2、static slice 编码 `+MaxPhysicalPages`）** | 静态几何每帧重渲染；无法做 static 合并 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:897-916, 920-930`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:838-842, 741-743` | 第三阶段 |
| O4 | **`PropagateMappedMips`（粗页 `LODOffset` 下推，O(1) 粗页回退）** | 采样到未映射页时只能当作「无阴影」→ 远处阴影缺失/闪烁 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageManagement.usf:270-385, 393-399`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2435-2478` | 与 N5 同批做最省（页表已有 `[20:25] LODOffset` 位段） |
| O5 | **froxel 标页通路（`GeneratePageFlagsFromFroxelsCS`）** | 用像素通路也能覆盖（UE 本身就是二选一：`r.Shadow.Virtual.MarkPagesUseFroxels`） | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:776-792`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2300-2306` | 有 froxel 体积光/局部光大量聚集时再上（froxel 通路对局部光更省） |
| O6 | **GPU 页级实例剔除 + `FVSMVisibleInstanceCmd` 12 B 列表** | 先用 CPU 剔除 + 每页全量 draw 也能出正确图，只是 draw 数爆炸 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapBuildPerPageDrawCommands.usf:60-82, 392-393`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:3011-3021` | 第二阶段 |
| O7 | **HairStrands 标页（`TileIndirectDispatchBuffer` 间接）与毛发射线（×100）** | 无 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2249-2256`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:400-408` | 有毛发再上；**注意 150× 与 1.5× 不可混用** |
| O8 | **页池健康回传（`FeedbackStatusCS` + `VSM_STAT_OVERFLOW_FLAG_PAGE_POOL`）与 `LogPageListStatsCS`** | 池耗尽时无诊断，只能看到「阴影随机缺失」 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:1261-1274, 1280-1295`；`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:97-98` | 只要有分配器就该有（成本 1 线程）——建议提前到第二阶段 |
| O9 | **`Uncached/AllocatedPageRectBounds`（`FIntVector4` × `RoundUpPow2(slots*8)`）** | 只是 GPU 侧失效范围的加速结构 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:116-144`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2028-2031, 2435-2478` | 可延后 |
| O10 | **`NanitePerformanceFeedback`、per-page bin 调度（4 bin：8×8 / 4×4 / 1×1 / 1 线程）** | 只是调度效率（避免为不可达 mip 起线程） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1116-1258, 2335-2336`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPerPageDispatch.ush:17-130` | 可延后 |
| O11 | **`MaxPageAgeSinceLastRequest`（页龄容忍）** | 不设也能跑，只是缓存抖动更频繁 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:226-415`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2339-2392` | 调优项 |

### 5.3 Maho 侧需新增的数据结构

| 结构 | 布局（可直接照抄） | UE 出处 |
|---|---|---|
| `FVSMPageOffset` 等价物 | 打包的 (VSMId, Mip, PageAddr) → 一个 `uint`；`GetResourceAddress()` 返回 **2D texel 坐标**（不是线性索引），`GetPacked()` 用于「是否同一页」比较 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:159-162, 181-199`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:87-142` |
| `FPhysicalPageMetaData` | 24 B：`Flags, LastFrame, VSMId, Mip, PageAddr.xy` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:59-67` |
| 页表条目 | 32 bit：`[0:9]x [10:19]y [20:25]LODOffset [30]Valid [31]AnyLODValid` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:221-254` |
| 四链表 | `int32[4*(N+1)]`，尾部为计数器 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:29-69` |
| `FPageInfo` | `ViewId[0:15] \| bStaticPage<<16` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:336-350` |
| `FVSMVisibleInstanceCmd` | 12 B：`PackedPageInfo, InstanceIdAndFlags, IndirectArgIndex` | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:116-121` |
| `FDrawCommandDesc` | 1 uint：`[0]WPO [1]AlwaysWPO [2:5]LOD [6:18]MinSS [19:31]MaxSS` | `Engine/Shaders/Private/InstanceCulling/InstanceCullingCommon.ush:16-34` |
| `FCascadeSettings` 等价物 | 至少需要 `SplitNear/SplitFar/FadePlaneOffset/FadePlaneLength/ShadowBoundsAccurate/NearFrustumPlane/FarFrustumPlane/ShadowSplitIndex/CascadeBiasDistribution` | `Engine/Source/Runtime/Engine/Public/SceneManagement.h:961-1017` |
| `FPositionData` | 36 B：`SceneDepth, SvPosition, WorldPos, DeviceZ` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:403-422`（偏移为 `[推导]`） |

### 5.4 Maho 侧需新增的 uniform / 常量

| 名称 | 类型 / 值 | 来源 |
|---|---|---|
| `PixelStride` | `uvec2`，默认 (2,2)，clamp [1,128] | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:386`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:383-396` |
| `SMRTRayLengthScale` | float，默认 **1.5** | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:196`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:499-506` |
| `SMRTCotMaxRayAngleFromLight` | float，`1/tan(0.03) ≈ 33.3` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:649` |
| `ScreenRayLength` | float，0.015 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:399-404` |
| `NormalBias` | float，0.5 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:406-412` |
| `GlobalResolutionLodBias` | float，参与 clipmap 级与 mip 选择 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:49-53` |
| `MaxPhysicalPages` | uint，默认 2048，实际 = `PhysicalPagesX*PhysicalPagesY` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:91-100, 682-685` |
| `PhysicalPageRowShift/Mask` | `FloorLog2(PhysicalPagesX)` / `PhysicalPagesX-1` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:709-710` |
| `RecPhysicalPoolSize` | `vec4(1/PhysicalX, 1/PhysicalY, 1, 1)` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:711` |
| `PageTableRowShift/Mask`、`PageTableTextureSizeInvSize` | 由 `PageTableTextureSize` 派生 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1928-1931` |
| `bEnableReceiverMasks` | bool（决定掩码纹理是真实还是 dummy） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2005-2017, 1973-2001` |
| `MaxPageAgeSinceLastRequest` | uint（页龄容忍） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2339-2392` |
| `DepthRange` / `InvDepthRange` | `MaxSubjectZ-MinSubjectZ` / 其倒数；进 `ProjectionDepthBiasParameters.w` | `Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1211`；`Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:2172` |
| `DepthRangeClamp` | **5000**（UE cm），硬编码，需按 Maho 世界单位换算 | `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1053-1059` |
| `bIsOrtho` / `bNearClip` | bool，透射到 froxel 标页的 `BoxCullFrustum` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:200-225` |

### 5.5 Maho 侧需新增的缓冲区 / 纹理（含大小公式）

| 资源 | 大小公式 | 用途 | UE 出处 |
|---|---|---|---|
| PageRequestFlags | `PageTableSize` × 4 B，**1 mip**，R32_UINT，需 atomic | 标页输出 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2006, 1937-1948` |
| PageReceiverMasks | `2·PageTableSize` × 4 B，**8 mips**（O1 才需要） | 页内像素级掩码 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2011` |
| PageTable | `PageTableSize` × 4 B，1 mip | virtual→physical 指针 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2328` |
| PageFlags | `PageTableSize` × 4 B，**7 mips** | 采样端快速 reject | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2330` |
| PhysicalPageLists | `4 × (N+1) × 4 B` | 四链表 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2024-2026` |
| PhysicalPageMetaData | `N × 24 B`（**跨帧持久**） | 物理页状态 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:994-998` |
| DirtyPageFlags | `4 × N × 4 B` | 脏标记（可延后） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2020` |
| PhysicalPagesToInitialize | `(2N 或 N + 1) × 4 B` | 待清零页列表 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2486, 838-842` |
| InitializePagesIndirectArgs | 3 dword（1 组） | 间接 dispatch | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1918`；`RendererPrivateUtils.h:482-485` |
| PagesForHZBIndirectArgs（O2） | 2 组 × 4 dword = 32 B | 页级 HZB 间接 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:3821-3826` |
| PhysicalPagePool | `(PhysicalPagesX*128) × (PhysicalPagesY*128)`，R32_UINT，`AtomicCompatible`，array 1/2/3 | 物理页池 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:701-713, 741-743`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:978-989` |
| HZB 池（O2） | `max(RoundUpPow2(PoolX)>>1,1) × max(RoundUpPow2(PoolY)>>1,1)`，R32_FLOAT | 页级 HZB | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:829-836` |
| DrawIndirectArgs（O6） | `5 dword × numDraws`，20 B/draw | 绘制间接 | `Engine/Source/Runtime/Renderer/Public/InstanceCulling/InstanceCullingContext.h:94`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:3011-3021` |
| VisibleInstances（O6） | `12 B × maxInstances` | 可见实例列表 | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:116-121` |

默认平台代入 `[推导]`：`PhysicalPagesX = 16384/128 = 128` → `PhysicalPagesY = ceil(2048/128) = 16` → 池 **16384×2048**、共 2048 页、`PhysicalPageRowShift = 7`、`RowMask = 127`。

### 5.6 Maho 侧需新增的 dispatch 清单（尺寸公式）

| # | dispatch | 尺寸 | 组大小 | UE 出处 |
|---|---|---|---|---|
| 1 | 清页表 / 清掩码 | `ceil(pageTableWH / (8*stride))` × 2（stride=2 时） | 8×8 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:479-581` |
| 2 | `InitPageRectBounds` | `ceil(NumPageRectsToClear / 256)` | 256 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2044-2050` |
| 3 | `MarkCoarsePages`（**必须最先**） | `ceil(numShadowMaps / 256)` | 256 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2099` |
| 4 | `PruneLightGrid` | `ceil(lightGridCells / 256)` | 256 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2103-2155` |
| 5 | 标页（像素） | `(ceil(ceil(viewWH/2)/8).x, .y, 1)` | 8×8 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2238-2240, 2265-2270` |
| 6 | 标页（froxel，O5） | 间接 `ceil(froxelCount/64)` | 64×1 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2300-2306` |
| 7 | `UpdatePhysicalPages` | `ceil(MaxPhysicalPages / 256)` | 256 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2339-2392` |
| 8 | `PackAvailablePages` | **`(1,1,1)` 单组** | **1024** | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2394-2412` |
| 9 | `AppendPhysicalPageList` | copy=`ceil(count/256)` 组 + counts=`(1,1,1)` | 256 / 1 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:662-735` |
| 10 | `AllocateNewPageMappings` | 8×8 per-page 分箱 | 8×8 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2414-2433` |
| 11 | `GenerateHierarchicalPageFlags` | `ceil(MaxPhysicalPages / 256)` | 256 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2435-2478` |
| 12 | `PropagateMappedMips`（O4） | 8×8 per-page 分箱 | 8×8 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2435-2478` |
| 13 | `SelectPagesToInitialize` | `ceil(MaxPhysicalPages / 256)` | 256 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:781-821` |
| 14 | `InitializePhysicalPages` | **间接** `args[0]` 组 | 16×16 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:868-892` |
| 15 | `FeedbackStatus` | `(1,1,1)` | 1×1 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:1261-1274` |

### 5.7 落地顺序（每步都能独立验收，不产生一次性补丁）

| 里程碑 | 内容 | 验收口径（可测量） |
|---|---|---|
| **M1 标页正确** | N1+N2+N3+N4+N5+N7+N15 + PageRequestFlags/PageTable/PageFlags 三张 R32_UINT | 关闭物理页池（等价「所有请求页都分配」）时，任意视角下**阴影覆盖率**与「全屏深度是否被标到页」逐像素一致；把 stride 从 2 改成 1，画面只应更精细、不应出现新页 |
| **M2 分配正确** | N6+N8+N9+N10 + O8 | 池耗尽时 `AVAILABLE==0` 有回传；连续 600 帧不出现「页数单调增长」或「页泄漏」（`REQUESTED` 计数恒 = `MaxPhysicalPages`）；暂停相机后页集合稳定 |
| **M3 光照正确** | N11+N12+N13+N14 | 同一场景换 3 档 `Resolution`、3 档 `SourceRadius`、3 档 `SourceLength`，点光在固定距离的亮度变化 ≤ 量化误差；关掉 VSM 用 CSM 时阴影偏移不随 cascade 变小而爆炸 |
| **M4 开销收敛** | O1/O2/O3/O4/O6 按需 | 页数、draw 数、`VisibleInstance` 数三条曲线随视角变化连续、无尖峰 |

---

## ⑥ Maho 坐标 / 深度 / 着色语言差异与换算点

### 6.1 三处硬差异

| 维度 | UE 5.6（本语料） | Maho | 影响 |
|---|---|---|---|
| 手性 + 上方向 | **左手系、Z-up**（`FInverseRotationMatrix(...)` 直接当 `WorldToLight`，`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1030`） | **右手系、Y-up** | 所有 view/light 矩阵、叉积、绕序都要换；照抄 UE 矩阵会得到**镜像阴影** |
| 深度 | **Reverse-Z**，clip `z ∈ [0,1]`，近=1 远=0（`Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1703-1712`） | **Reverse-Z**（一致） | `bInClip` 的 `z >= 0` 判据、`NDC_z = (MaxZ-z)/(MaxZ-MinZ)` 全部**可原样保留** |
| NDC / 帧缓冲 y | NDC **y 向上**，UV 原点**左上**（`UVToClip` = `(2,0,0,0),(0,-2,0,0),(0,0,1,0),(-1,1,0,1)`，`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:200-225`） | GLSL 450 + Vulkan：NDC **y 向下** | `UVToClip` 的 y 行符号必须翻；`GetScreenRect` 等「UV 空间」代码可不动 |
| 着色语言 | HLSL（SM6） | **GLSL 450** | wave/原子/纹理/矩阵乘法全部要改写（见 6.3） |

### 6.2 逐条换算点

**换算点 1：`SvPositionToTranslatedWorld` 换成 Maho 的 SV→World 矩阵（含 y 翻转）**
UE 的 `SvPosition` 是 `(pixelX+0.5, pixelY+0.5, DeviceZ, 1)`，`View.SVPositionToTranslatedWorld` 内部已含「像素→NDC→clip→world」全链与 y 翻转（`Engine/Shaders/Private/Common.ush:1578-1583`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:403-422`）。
`[推导]` Maho 必须自建等价矩阵，且**翻转只能发生一次**：
```
// 约定：depth 纹理 row 0 = 屏幕顶；PixelPos.y 从顶向下计数
// Vulkan Y-down NDC：v=0(顶) → ndc.y = -1 ；v=1(底) → ndc.y = +1
clip = vec4( (pixel.xy / viewSize) * 2.0 - 1.0, deviceZ, 1.0 );
clip.y = -clip.y;                       // 若 viewSize 的 y 已按「顶向下」计
world = (ClipToTranslatedWorld * clip).xyz / w;
```
**校验**：把同一个世界点用「相机矩阵正向投影」再反投影，往返误差应 < 1e-3 世界单位；若镜像，说明 y 被翻了两次或零次。

**换算点 2：froxel 标页的 `UVToClip` y 行符号**
UE：`UVToClip[1] = float4(0, -2, 0, 0); UVToClip[3] = float4(-1, 1, 0, 1);` → `ndc.y = 1 - 2v`（v 从顶算，`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:200-225`）。
`[推导]` Vulkan Y-down 下若要**保持 UV 原点左上**：
```
UVToClip[1] = vec4(0, +2, 0, 0);
UVToClip[3] = vec4(-1, -1, 0, 1);      // ndc.y = 2v - 1
```
**禁止**的做法：矩阵不翻、再在采样端翻 —— 会导致 `BoxCullFrustum` 的 `bIsVisible` 与 `GetScreenRect` 的 `Pixels` 矩形不自洽，表现为 froxel 标页**上下颠倒**（局部光阴影只在上半屏出现）。

**换算点 3：深度语义（Reverse-Z 相同，但重构公式要按 Maho 的投影参数重写）**
- `bInClip` 的 `xyz >= float3(-w,-w, 0)` 与 `xyz <= w` **可原样保留**（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:87-142`）。
- `ConvertFromDeviceZ`（`Engine/Shaders/Private/Common.ush:1427` 起）**不能照抄数值**，必须用 Maho 自己的 near/far 与投影类型重新推导；其输出 `SceneDepth` 只用于 DOF bias 与 footprint。
- ⚠️ 语料里 `ConvertFromDeviceZ` 的 GLSL ES3.1 分支被项目方改过（`Engine/Shaders/Private/Common.ush:1431-1437`）；**移植时以原生分支 `:1438+` 为准**。

**换算点 4：右手系的 light view 矩阵**
UE：`OutInitializer.WorldToLight = FInverseRotationMatrix(GetDirection().GetSafeNormal().Rotation());`（`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:513-542`），因为 LH 下「光空间 = 旋转的逆」正好是 `lookAt` 的结果。
`[推导]` RH 下应写成标准 `lookAt(eye=0, center=-forward, up=...)`，**等价于 UE 的转置**（`M_RH = M_UE^T` 当且仅当两者都是正交旋转）。反向验证手段：`det(WorldToLight) == +1`（纯旋转）且 `WorldToLight * forward_LH == (0,0,1)` 的 RH 对应量。
若照抄 `FInverseRotationMatrix`，症状是**阴影相对物体镜像**（点光 cube face 的 `-ToLight` 选面也会跟着错，`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:909-919`）。

**换算点 5：`WorldToViewScaledInner` 与 texel snapping**
`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1060-1065` 的 snap 用 `FVector::Fmod(TransformedPosition.X, 2*MaxDownsampleFactor/InSnapResolutionX)`，直接在「view-scaled」空间按 X/Y 取模。RH/Y-up 下 **X/Y 仍是两个横向轴，逻辑不变**，但 `PreShadowTranslation` 的符号约定要与 Maho 的 view 矩阵方向一致（UE 是 `WorldToViewScaledInner.TransformPosition(-PreShadowTranslation)` 再取负回写）。

**换算点 6：`VSM_VIRTUAL_MAX_RESOLUTION_XY >> MipLevel` 的页矩形上界**
`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:200-225` 用 `int4(0,0, MAX>>Mip, MAX>>Mip)` 作为 `GetScreenRect` 的边界；这是**纯虚拟分辨率**（与屏幕无关），RH/Y-up 下完全不变。

**换算点 7：绕序与 backface cull**
标页本身不涉及光栅化，**不受绕序影响**；但 `FBaseGeneratePageFlagsParameters` 里有 backface cull 开关（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2164-2184`），它最终作用在**渲染 VSM 页**的管线状态上。RH + Vulkan Y 翻转会让三角形绕序整体反相，必须把 `VK_FRONT_FACE` 与 cull mode 一起校验，否则「阴影里出现自遮挡条纹」。

**换算点 8：世界单位**
`DepthRangeClamp = 5000` 是 **UE cm**（`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1053-1059`）。若 Maho 的 1 单位不是 1 cm，必须换算（`[推导]`：`DepthRangeClamp_maho = 50 m / unitScale`）。**不要**把它当成「和相机有关的魔法数」去调。

### 6.3 HLSL → GLSL 450 对照（逐构造，含陷阱）

| HLSL（UE） | GLSL 450 | 陷阱 |
|---|---|---|
| `RWTexture2D<uint> Out[...]` | `layout(r32ui) uniform uimage2D Out;` + `imageStore` | 需 `GL_EXT_texture_integer`/core 4.2+；R32_UINT 才能 atomic |
| `InterlockedOr(tex[...], mask)` | `imageAtomicOr(Out, ivec2(addr), mask)` | GLSL 450 core 有 `imageAtomicOr`，但**只对 r32ui**；`imageLoad` 后普通写会丢并发 |
| `StructuredBuffer<int>` | `layout(std430) buffer B { int v[]; };` | 结构体成员对齐（`FPhysicalPageMetaData` 24 B：GLSL 中 `uvec2` 对齐 8 → **必须显式 `layout(std430)` 或拆成 6 个 uint**，否则 stride 变 32 B） |
| `RWBuffer<uint>` | `buffer { uint v[]; }` + `atomicAdd` | 间接参数 buffer 必须是 **SSBO 或 buffer**，且 `vkCmdDispatchIndirect` 读的偏移要对齐 4 |
| `WaveInterlockedAddScalar_(buf[0], 1, Offset)` | `offset = atomicAdd(buf[0], 1u);` | GLSL 450 **没有 wave 级标量原子**；`GL_KHR_shader_subgroup_*` 需扩展 + 460。**必须提供原子回退路径**（性能差但正确），或保证同一 wave 只跑一个 lane（`subgroupElect`） |
| `ThreadGroupPrefixSum`（`PackAvailablePages`，`.usf:616-658`） | `shared` 数组 + `barrier()` 手写扫描 | 该 pass 是**单组 1024 线程**，GLSL 需要 `layout(local_size_x=1024)`；多数驱动上限 1024 正好卡边界，若 Maho 目标是移动/低端需改成两组两遍 |
| `[numthreads(8,8,1)]` | `layout(local_size_x=8, local_size_y=8) in;` | froxel 通路是 `(64,1,1)` |
| `SV_GroupID / SV_GroupThreadID / SV_DispatchThreadID / SV_GroupIndex` | `gl_WorkGroupID / gl_LocalInvocationID / gl_GlobalInvocationID / gl_LocalInvocationIndex` | 语义一一对应；`gl_GlobalInvocationID` 的 **origin 无空间含义**，row0=top 的约定要由 Maho 自己保证（见换算点 1） |
| `groupshared` | `shared` | 需 `barrier()`/`memoryBarrierShared()`，UE 用 `GroupMemoryBarrierWithGroupSync` |
| `mul(float4(p,1), M)`（**行向量**） | `M_T * p` 或 `p * M`（GLSL 允许 `vec * mat`） | ⚠️ **最常见的错**：直接把 UE 的 `FMatrix` 按行灌进 `mat4` 再 `M * p`，等价于转置 → 所有 shadowUV 全错。规则：**逐个矩阵决定「转置入 GLSL」还是「用 `p * M`」**，并在 C++ 侧注释 |
| `float4x4` 按行赋值（`UVToClip[0] = ...`） | GLSL `mat4` 的 `[]` 是**列** | `UVToClip[0]` 在 HLSL 是第 0 行、在 GLSL 是第 0 列 → 必须改写为 `mat4(行0, 行1, 行2, 行3)` 的转置构造 |
| `Reciprocal / rcp(x)` | `1.0/x` | 一致 |
| `rsqrt(x)` | `inversesqrt(x)` | 一致 |
| `saturate(x)` | `clamp(x, 0.0, 1.0)` | — |
| `BRANCH` / `#if` 分支 | 普通 `if` / `#ifdef` | UE 的 `BRANCH` 只是编译提示 |
| `FRHIDispatchIndirectParameters`（3 dword） | `VkDispatchIndirectCommand`（3×uint32） | **布局天然一致**，`args[0] += 16` 的累加逻辑可直接搬 |
| `FRHIDrawIndexedIndirectParameters`（5 dword） | `VkDrawIndexedIndirectCommand`（5×uint32） | 同上；`[+1]` 是 instanceCount，位置一致 |
| `checkSlow` / `RDG_EVENT_NAME` | 去掉 / `vkCmdBeginDebugUtilsLabelEXT` | 调试设施走 Maho 既有封装 |

### 6.4 移植自检清单（逐条可执行）

1. **镜像检测**：同一世界点分别用 UE 参考图与 Maho 渲染，阴影偏移方向应一致；若整体左右翻转 → 换算点 4（light view 手性）。
2. **上下颠倒检测**：只开一个点光、只开 froxel 标页，看阴影是否只在上半屏出现 → 换算点 2（`UVToClip` y 行）。
3. **半像素漂移检测**：把 `PixelStride` 从 2 改 1，页边界不应平移超过 1 texel → 换算点 1（`+0.5` 中心）。
4. **深度判据检测**：把相机贴到墙前 1 cm，`bInClip` 不应把页判到别的 clipmap（`z >= 0` 而非 `|z| <= w`）→ N15。
5. **矩阵转置检测**：把 `TranslatedWorldToShadowUVMatrix` 同时以「行优先」和「列优先」两种方式上传，**只有一种**能得到与参考一致的阴影；把结论写进代码注释（换算点 6.3 的 mul 行）。
6. **单位检测**：`DepthRangeClamp` 换算后，两个不同 `R` 的 cascade 深度范围满足 `max(R, C) - min(-R, -C)`（用 GPU 回读验证）。
7. **能量守恒检测**（N14）：固定距离、只改 `SourceRadius`，亮度变化应只在终结线附近（`SphereHorizonCosWrap`），**整体能量不变**。

---

## 附录 A：语料与未验证声明（诚实边界）

**本次侦察未读 / 未展开（不得在本报告基础上推断）**
1. `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf` 的采样端主循环与 `VirtualShadowMapScreenRayTrace.ush` 的 SMRT 步进实现（只读到方向光/局部光的射线长度与钳制入口）。
2. `FVirtualShadowMapUniformParameters` 的**逐字段字节偏移**未统计（只给字段清单与常量；结构定义在 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:145-213`，`END_GLOBAL_SHADER_PARAMETER_STRUCT()` 在 `:213`）。
3. `FVirtualShadowMapPerPageShader::FDispatcher` 的 4 个 bin 在真实场景下的分布（只读代码，无运行）。
4. `PhysicalPagePool` 的创建代码只在 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:954-1007` 读到，未逐行展开。
5. `FBaseGeneratePageFlagsParameters`（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2164-2184`）只读到语义级字段（PageDilation / backface cull / DOF bias / FirstPerson bias / CocModel），**无逐字段名字与偏移**。

**语料校正（避免误引为 UE 原版行为）**
1. 本 checkout 的 `FProjectedShadowInfo::SetupWholeSceneProjection` 中，方向光整段被 `CustomShadowInitializer` 钩子包裹（`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1037-1046, 1051, 1069`）。
2. `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:710-716` 的 `GetEffectiveWholeSceneDynamicShadowRadius` 被 MOD 改为无条件返回 `WholeSceneDynamicShadowRadius`（注释 `// PM ENGINE MOD BY JS`）；移植时不要当成 UE 原行为。
3. `Engine/Shaders/Private/Common.ush:1429`、`Engine/Shaders/Private/SceneTexturesCommon.ush:95` 等处有项目方 `PM ENGINE MOD` 痕迹；本报告引用仅限 VSM 链路上未被改写的函数。`ConvertFromDeviceZ` 的 GLSL ES3.1 分支被改过（`Engine/Shaders/Private/Common.ush:1431-1437`），**以原生分支 `:1438+` 为准**。
4. `DepthRangeClamp = 5000` 至今硬编码（`//@todo - expose this value to the ini`，`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1056`）；`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1086` 还留着 `// TODO: That does this clamp achieve?`（指 `ClampedMaxLightW`）——说明该常数是**经验值而非可调项**。Maho 若要参数化，必须自己定义语义（建议按「最小深度半程」命名，而不是 `ShadowDistance` 之类）。

**报告内所有 `[推导]` 项的复现方式**
- 结构体偏移：按字段顺序与 4 B 对齐手算（`FPositionData`、`FPhysicalPageMetaData`）。
- `Falloff` 闭式：由 `Engine/Shaders/Private/CapsuleLight.ush:87` 通分得到，并用「点光退化 → `1/(d²+1)`」在这一条上双向验证（与 `Engine/Shaders/Private/CapsuleLightIntegrate.ush:28` 完全一致）。
- 页内 tile 数：由 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:749-768` 代入 `VSM_LOG2_PAGE_SIZE=7`，再用 `16组 × 16×16线程 × 4texel = 128×128` 反证。
- `TILES_PER_PAGE_1D`、池尺寸、`PhysicalPagesY`、NDC z 映射：均可在给出的一条公式上直接代入复算。

**阅读约定**：表格若在表头或表前注释中声明了所属文件（如 §2.3 声明「行号 = `VirtualShadowMapArray.cpp`」、§2.4 声明「行号列属于 `.usf`」），则行号列只写 `:行号`；其余引用一律写全 `Engine/...:行号`，便于直接 grep。
