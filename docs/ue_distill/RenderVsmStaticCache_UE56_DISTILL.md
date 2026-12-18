# UE 5.6 方向光虚拟阴影静态页缓存与失效机制蒸馏

只读核对 UE 5.6 源码与着色器。源码路径相对 `Engine/`，未运行引擎，也未做设备实测。文中 `R` 表示 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/`，`S` 表示 `Engine/Shaders/Private/VirtualShadowMaps/`。与 [VSM 投影身份、滚动和失效](RenderVsmCache.md)、[VSM 页请求、映射和物理预算](RenderVsmPages.md)、[VSM 灯视角剔除与光栅](RenderVsmRaster.md) 合读。

## 0. 符号核对（避免沿用不存在的名字）

| 任务中的常见记法 | 本树实际符号与位置 |
| --- | --- |
| `bForceInvalidateDirectionalVSM` | 不存在。实际是 `CVarForceInvalidateDirectionalVSM`（`R/VirtualShadowMapClipmap.cpp:23-27`，CVar `r.Shadow.Virtual.Cache.ForceInvalidateDirectional`，默认 0），写入 `FVirtualShadowMapClipmapConfig::bForceInvalidate`（同文件 `167-182`），并在构造 Clipmap 时并入 `bUncached`（同文件 `315`）。 |
| `VSM_PHYSICAL_PAGE_ANY_DYNAMIC_VALID` / `STATIC_VALID` / `UNUNCACHED` / `DIRTY` | 不存在这组名字。实际有两套位：页标志 `VSM_FLAG_ALLOCATED`、`VSM_FLAG_DYNAMIC_UNCACHED`、`VSM_FLAG_STATIC_UNCACHED`、`VSM_FLAG_DETAIL_GEOMETRY`，以及物理页元数据扩展位 `VSM_EXTENDED_FLAG_INVALIDATE_DYNAMIC` / `INVALIDATE_STATIC` / `VIEW_UNCACHED` / `DIRTY` / `UNREFERENCED` / `FORCE_CACHED`（`S/VirtualShadowMapPageAccessCommon.ush:12-43`）；页表项另有 `VSM_PHYSICAL_PAGE_ANY_MIP_VALID_FLAG`、`VSM_PHYSICAL_PAGE_VALID_FOR_RENDERING_FLAG`、`VSM_PHYSICAL_PAGE_INVALID`（同文件 `238-265`）。 |
| `VirtualShadowMapPageCacheCommon.ush` 里的主要状态 | 该文件本身只做 WPO/静态-动态分类判断；页标志宏在 `S/VirtualShadowMapPageAccessCommon.ush`，逐实例决定静态/动态在 `S/VirtualShadowMapPageCacheCommon.ush:79-101`。 |
| `MergeStaticPhysPages` | 实际是 `FSelectPagesToMergeCS` / `FMergeStaticPhysicalPagesIndirectCS`（`R/VirtualShadowMapArray.cpp:1447-1502`），逐像素合并函数为 `MergePhysicalPixel`（`S/VirtualShadowMapPhysicalPageManagement.usf:740-747`）。 |
| `CopyFromPrev` | 不存在。静态层拷贝发生在 `InitializePhysicalPagesIndirectCS`（`S/VirtualShadowMapPhysicalPageManagement.usf:868-892`）：静态已缓存时从数组切片 1 复制到切片 0，否则清零。 |
| `PackFreePages` | 实际是 `FPackAvailablePagesCS`（`S/VirtualShadowMapPhysicalPageManagement.usf:618-660`）与 `AppendPhysicalPageLists`（同文件 `662-735`；调用点 `R/VirtualShadowMapArray.cpp:2394-2412`、`:2565-2567`）。 |
| 每帧 `ProcessInvalidations` 位于页分配内部 | 不在。失效收集在场景更新阶段（`R/VirtualShadowMapCacheManager.cpp:1842-1893`、`:1947-2013`），结果写入上一帧的页请求表，再由本帧的物理页更新读取（`R/VirtualShadowMapArray.cpp:1756-1768`、`S/VirtualShadowMapPhysicalPageManagement.usf:204-213`）。 |

## 1. 结论先行

- **跨帧存活的是物理池、物理页元数据和页分配列表，不是页表。** 页表、页标志和页请求表每帧重建（`R/VirtualShadowMapArray.cpp:2332-2333`、`:2006-2007`）；`UpdatePhysicalPages` 根据上帧保存的 `PageTable`/`PageFlags`/`ProjectionData`/`PhysicalPageLists`/`PageRequestFlags` 重建本帧映射（`R/VirtualShadowMapCacheManager.cpp:1078-1090`、`:1249-1322`；`R/VirtualShadowMapArray.cpp:2339-2376`）。
- **缓存状态的核心是物理页元数据**：哪些物理页仍被分配、它们属于哪个虚拟页/哪个 VSM 的哪一层、本帧是否被请求、是否带失效标志、上一次被请求的场景帧号（`S/VirtualShadowMapPageAccessCommon.ush:59-67`、`R/VirtualShadowMapCacheManager.h:239-246`）。
- **每个 Clipmap 级可以平移复用**：当相机在灯空间页网格中平移时，CPU 用当前与上一帧的 `PageSpaceLocation` 做差，得到有符号整页偏移（`R/VirtualShadowMapCacheManager.cpp:186-256`），GPU 逐物理页按该偏移更新所有者地址，越界则清有效标志（`S/VirtualShadowMapPhysicalPageManagement.usf:154-220`）。深度范围或整页半径越界仍会使该级失效。
- **静态缓存与动态缓存是两个数组切片，最后按 texel 取 max 合并**（`R/VirtualShadowMapArray.cpp:741`、`:838-842`；`S/VirtualShadowMapPhysicalPageManagement.usf:740-747`、`:920-930`）。静态实例只在静态页未缓存时被绘制；动态实例只在动态页未缓存时被绘制；两层无失效时都可保留；静态页的复制/清零在深度写入之前完成（`S/VirtualShadowMapPhysicalPageManagement.usf:782-892`）。
- **只有未缓存页面才进入剔除、光栅、清页、合并和 HZB 重建**：页标志掩码为 `VSM_FLAG_DYNAMIC_UNCACHED` 或 `VSM_FLAG_STATIC_UNCACHED`（`S/VirtualShadowMapPageOverlap.ush:313-325`），页初始化跳过全缓存页（`S/VirtualShadowMapPhysicalPageManagement.usf:789-820`），合并只处理带 `DIRTY` 且非 `UNREFERENCED` 的页（同文件 `897-916`），HZB 只在脏/未缓存且本帧被引用时重建（同文件 `983-1023`）。
- **失效必须同时考虑旧投影和新投影**：删除与移动前用旧数据收集，更新后用新数据再收集（`R/VirtualShadowMapCacheManager.cpp:1866-1891`、`:1998-2011`）；只处理新位置会留下旧投影。

## 2. CPU 侧持久状态与生命周期

### 2.1 逐灯缓存条目

- 键由 `ViewUniqueID`、`LightSceneId`、`ShadowTypeId` 组成（`R/VirtualShadowMapCacheManager.h:248-260`），灯槽号或临时 VSM 编号相等不足以证明可复用。
- 每个键对应 `FVirtualShadowMapPerLightCacheEntry`，保存前/后帧绘制状态、是否未缓存、是否远距灯、是否使用接收掩码、上一帧被绘制的图元位图和 `ShadowMapEntries`（`R/VirtualShadowMapCacheManager.h:99-200`）。
- 每个 Clipmap 级对应一个 `FVirtualShadowMapCacheEntry`，保存当前/上一帧 HZB 视图参数、投影 shader 数据和 `FClipmapInfo`（`PageSpaceLocation`、`ViewCenterZ`、`ViewRadiusZ`、WPO 距离阈值平方）（`R/VirtualShadowMapCacheManager.h:42-97`）。

### 2.2 逐级有效性检查

`FVirtualShadowMapCacheEntry::UpdateClipmapLevel`（`R/VirtualShadowMapCacheManager.cpp:186-256`）：

- 无上一帧 VSM 编号、上一帧未成功绘制则无效（`:200`、`:225`）。
- 关闭平移 CVar 时，`PageSpaceLocation` 任一分量变化即无效（`:202-211`）。
- 深度检查：`|ViewCenterZ - 旧ViewCenterZ| + LevelRadius > 0.9 × 旧ViewRadiusZ` 即无效（`:214-222`）。有效时保留旧的深度中心和范围，只把页空间平移交给 `UpdateNextData`（`:247-252`）。
- `ViewRadiusZ` 变化即无效（`:228`）；WPO 阈值变化仅在对应 CVar 开启时使该级失效（`:230-239`）。
- 无效时用新值重建该级的深度范围；有效时沿用旧范围（`:241-252`）。构造 Clipmap 时，有效缓存会拿回旧的中心/半径并据此重建正交投影（`R/VirtualShadowMapClipmap.cpp:423-447`）。

### 2.3 逐灯/逐级几何与模式检查

`FVirtualShadowMapPerLightCacheEntry::UpdateClipmap`（`R/VirtualShadowMapCacheManager.cpp:318-360`）：

- 灯方向或起始绝对级变化、强制失效时，上一帧绘制编号置为无效（`:327-332`）。
- 接收掩码开关变化会失效（`:337-341`）。
- 上一帧没有有效绘制则本帧走未缓存路径；在缓存/未缓存路径之间切换时再次失效（`:349-356`）。
- 灯被删除时移除对应缓存条目（`:1709-1719`、`:1834-1840`）；屏幕外或暂时不用的灯最多保留 10 帧（`r.Shadow.Virtual.Cache.MaxLightAgeSinceLastRequest`，`:90-95`、`:1183-1221`），期间重新分配 VSM 编号并标记 `VSM_PROJ_FLAG_UNREFERENCED`。

### 2.4 资源所有权与池重建

- 物理页池、HZB 池、物理元数据和缓存条目由 `FVirtualShadowMapArrayCacheManager` 持有（`R/VirtualShadowMapCacheManager.h:493-503`），不随每帧 `FVirtualShadowMapArray` 销毁。
- `SetPhysicalPoolSize` 在尺寸、数组层数、最大物理页数或创建标志变化时重建池并 `Invalidate`（`R/VirtualShadowMapCacheManager.cpp:954-1007`）；`Invalidate` 清空所有缓存条目、上一帧资源引用并清零物理页元数据（`:1055-1071`）。
- `IsCacheDataAvailable` 要求缓存开关打开且上一帧池、元数据、页表、页标志、未缓存页矩形、已分配页矩形、投影数据、物理页列表、页请求表全部存在（`:1078-1090`）；任一缺失时走 `FHasCacheDataDim=false` 的无历史路径（`R/VirtualShadowMapArray.cpp:2343-2366`）。
- 帧末 `ExtractFrameData` 总是保留页表、页标志、矩形范围和接收掩码；缓存开启时额外保留投影数据、物理页列表、页请求表与 uniform 参数（`R/VirtualShadowMapCacheManager.cpp:1277-1302`）。新阴影图集出现或不允许持久数据时丢弃上一帧资源（`:1257-1267`）。复制通过 RDG 队列提取，因此只对成功完成的图可见。

## 3. 帧内调度顺序

实际顺序与常见缩写不完全相同。同一帧中，`FSceneRenderer::FinishInitDynamicShadows` 里的 `DispatchVirtualShadowMapViewAndCullingSetup` 先调用 `UpdatePhysicalPageAddresses`（`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:6718-6733`；`Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp:726-740`）；随后渲染阶段的 `RenderVirtualShadowMaps` 调用 `BuildPageAllocations`、绘制与 `PostRender`（`Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp:793-817`）。`BuildPageAllocations` 内部顺序：

1. 准备逐视图投影数据、统计缓冲、页列表/矩形缓冲、`DirtyPageFlags`（`R/VirtualShadowMapArray.cpp:1804-2051`）。
2. 逐视图：`MarkCoarsePages`（`:2077-2101`），然后 `GeneratePageFlagsFromPixels`（或 froxel 版本）（`:2157-2324`）。
3. 分配本帧页表与页标志并清零（`:2328-2333`）。
4. `UpdatePhysicalPages`：在上帧物理页元数据与本帧请求的基础上，保留缓存页、标记未缓存、输出页表/页标志/物理页标志（`:2339-2376`）。
5. `PackAvailablePages`（`:2394-2408`）；把本帧变空的页追加到可用列表（`:2412`）。
6. `AllocateNewPageMappings`：只给没有页标志映射的请求分配新物理页（`:2414-2433`）。
7. `GenerateHierarchicalPageFlags`：生成层级页标志和每级已分配/未缓存页的矩形范围（`:2435-2461`）。
8. `PropagateMappedMips`：为未映射页找到最近的已映射粗级，写 `LODOffset`（`:2464-2478`）。
9. `InitializePhysicalPages`：筛选需要清页的物理页，静态层已缓存则复制静态层，否则清零；全部在深度写入前（`:2480-2528`）。
10. 之后才进行 Nanite/非 Nanite 的阴影绘制与 HZB 更新（`:3231-3374`、`:3377` 起）。
11. 帧末 `PostRender`：先把本帧的 `DirtyPageFlags` 合并回物理页元数据并清零（`:1430-1445`），再按需选择并合并静态/动态页（`:1447-1502`）。
12. 最后把剩余可用页放回列表（`:2565-2567`）。

失效收集发生在场景更新阶段，而不是 `BuildPageAllocations` 内部：

- 失效收集器在旧数据仍可读的 `PreSceneUpdate` 中处理“持续失效图元”、删除和变换（`R/VirtualShadowMapCacheManager.cpp:1842-1893`），并在 `PostGPUSceneUpdate` 中处理新增和更新（`:1947-2013`）。
- 收集到的实例区间由 `FInvalidateInstancePagesLoadBalancerCS` 写入（`:1781-1810`），shader 端按投影身份逐页做 HZB 可见性和页标志检查，然后把失效位 OR 到 `OutPageRequestFlags`（`S/VirtualShadowMapCacheInvalidation.ush:41-148`）。该缓冲正是上一帧的页请求表（`R/VirtualShadowMapCacheManager.cpp:1757-1768`、`:1766`）。

## 4. 物理页、页标志与页表编码

### 4.1 页标志层次

- 虚拟页层级标志（可逐级 OR 汇总，用于剔除跳过）：
  - `VSM_FLAG_ALLOCATED`（1<<0）
  - `VSM_FLAG_DYNAMIC_UNCACHED`（1<<1）
  - `VSM_FLAG_STATIC_UNCACHED`（1<<2）
  - `VSM_FLAG_DETAIL_GEOMETRY`（1<<3）
  - 组合：`VSM_FLAG_ANY_UNCACHED = DYNAMIC_UNCACHED | STATIC_UNCACHED`
  - 位置：`S/VirtualShadowMapPageAccessCommon.ush:12-21`、`:42`。
- 页标志纹理每级有层级 mip 金字塔，每个 HMIP 占 4 bit，用于按页层级快速测试；`GenerateHierarchicalPageFlags` 逐物理页把稀疏页标志向上传播（`S/VirtualShadowMapPageAccessCommon.ush:45-51`；`S/VirtualShadowMapPageManagement.usf:162-263`）。
- 物理页元数据扩展位（只用于物理页，不参与层级查找）：
  - `VSM_EXTENDED_FLAG_INVALIDATE_DYNAMIC`（1<<4）
  - `VSM_EXTENDED_FLAG_INVALIDATE_STATIC`（1<<5）
  - `VSM_EXTENDED_FLAG_VIEW_UNCACHED`（1<<6）
  - `VSM_EXTENDED_FLAG_DIRTY`（1<<7）
  - `VSM_EXTENDED_FLAG_UNREFERENCED`（1<<8）
  - `VSM_EXTENDED_FLAG_FORCE_CACHED`（1<<9）
  - 组合 `VSM_EXTENDED_FLAG_ANY_INVALIDATED`（`S/VirtualShadowMapPageAccessCommon.ush:23-43`）。

### 4.2 物理页元数据

`FPhysicalPageMetaData`（`S/VirtualShadowMapPageAccessCommon.ush:59-67`；C++ 对应 `R/VirtualShadowMapCacheManager.h:239-246`）：

```
uint Flags;                         // 页标志与扩展位
uint LastRequestedSceneFrameNumber; // 年龄/淘汰
uint VirtualShadowMapId;            // 当前虚拟阴影图编号（-1/无效值表示无主）
uint MipLevel;
uint2 PageAddress;                  // 本帧对应的虚拟页坐标
```

- 物理页索引到二维页地址：`VSMPhysicalIndexToPageAddress` 用 `PhysicalPageRowMask` / `PhysicalPageRowShift` 把线性索引拆成行对齐的二维地址（`S/VirtualShadowMapPageAccessCommon.ush:212-218`）。因此物理池按行对齐、不能整除时会有余量。
- 物理池是 2D 数组纹理；`SetPhysicalPoolSize` 用 `FPooledRenderTargetDesc::Create2DArrayDesc` 创建 R32_UINT 池，并单独创建结构化元数据缓冲（`R/VirtualShadowMapCacheManager.cpp:978-1001`）。
- 缓存开启时池数组大小至少为 2（动态切片 0、静态切片 1），可视化时可能再加一层（`R/VirtualShadowMapArray.cpp:726-745`、`:760-762`）；`StaticCachedArrayIndex` 在缓存开启时设为 1（`:687-699`）。
- `GetTotalAllocatedPhysicalPages()` 在静态/动态分离时为 `2 × MaxPhysicalPages`，用于初始化/合并选择缓冲的大小（`R/VirtualShadowMapArray.cpp:838-842`）；但物理页索引仍只覆盖 `[0, MaxPhysicalPages)`，静态页用同一索引加数组切片 1（`R/VirtualShadowMapArray.h:330-334`）。

### 4.3 页表项

- 每级一张 128×128 的页表（页表纹理按 2D 打包；`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:10-29`）。方向光每个 Clipmap 级使用该级自己的页表，内部只有 mip 0。
- 页表项位布局：`[0:9]` 物理页 X、`[10:19]` 物理页 Y、`[20:25]` `LODOffset`、`[30]` 本级可用于渲染、`[31]` 任意 LOD 有效；`0` 表示无效（`S/VirtualShadowMapPageAccessCommon.ush:221-265`）。
- `bThisLODValid = bAnyLODValid && LODOffset == 0`；有效用于渲染的页才可接收光栅写入（同文件 `256-265`、`:277-286`）。
- 写页表时带 `bValidForRendering` 决定是“仅可采样/回退”还是“可写”（同文件 `242-254`；`S/VirtualShadowMapPhysicalPageManagement.usf:392-395`）。

### 4.4 页请求表与失效暂存

- 每帧独立请求表 `PageRequestFlags` 先清零（`R/VirtualShadowMapArray.cpp:2006-2007`）。
- 标记 PASS 写入的是本帧请求位/详细几何位等（`S/VirtualShadowMapPageMarking.usf:70` 起；`S/VirtualShadowMapPhysicalPageManagement.usf:346-351`、`:451`）。
- 失效 PASS 写入的是**上一帧**的 `PrevPageRequestFlags`，因此本帧的分配能读取它们（`S/VirtualShadowMapCacheInvalidation.ush:18-20`、`:137-140`；`R/VirtualShadowMapCacheManager.cpp:1763-1768`）。
- 上帧请求表在 `UpdatePhysicalPageAddresses` 中逐物理页取 `PrevFlags & VSM_EXTENDED_FLAG_ANY_INVALIDATED` 并并入元数据（`S/VirtualShadowMapPhysicalPageManagement.usf:204-213`），再由 `UpdatePhysicalPages` 翻译为 `VSM_FLAG_*_UNCACHED`（同文件 `308-332`）。

### 4.5 物理页列表

- 四张列表：LRU、AVAILABLE、EMPTY、REQUESTED（`S/VirtualShadowMapPhysicalPageManagement.usf:33-43`）；每张表头是 `MaxPhysicalPages + 1` 个 int，最后一个元素是原子计数（`:45-69`）。
- 入栈先自增计数，越界则不写入并返回失败，不能把溢出索引当成有效页（`:71-87`）；出栈先减计数，负值返回 `INDEX_NONE`（`:89-105`）。
- 页分配优先弹 AVAILABLE（`:429-430`）；新分配页若原主仍有效，要先清旧页表项和页标志（`:439-449`）；新页初始为 `ALLOCATED | DYNAMIC_UNCACHED | STATIC_UNCACHED`，即新页必未缓存（`:451-456`）。
- `PackAvailablePages` 把 LRU 中剩余项压紧；`AppendPhysicalPageLists` 把 EMPTY 追加到 AVAILABLE 或写回计数（`:618-735`，调用点 `R/VirtualShadowMapArray.cpp:2394-2412`、`:2565-2567`）。

## 5. 页地址滚动与失效时序

### 5.1 平移与页滚动

- CPU 在 `UpdateClipmapLevel` 中只保存上帧的 `PageSpaceLocation`；在缓存有效时把 `当前页空间位置 - 上帧页空间位置`（有符号整页偏移）通过 `UpdateNextData` 传给 GPU（`R/VirtualShadowMapCacheManager.cpp:247-255`；`R/VirtualShadowMapArray.cpp:580-597`；`FNextVirtualShadowMapData` 布局见 `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:129-134`）。
- `UpdatePhysicalPageAddresses` 逐物理页查上帧元数据，按 `NextVirtualShadowMapData.PageAddressOffset` 加偏移，若目标地址通过 `IsVirtualShadowMapPageAddressValid`，则更新其 VSM 编号和页地址并保留；否则清空 `Flags`（`S/VirtualShadowMapPhysicalPageManagement.usf:172-219`）。
- 保留的页同时继承上一帧请求表上的失效位（同文件 `202-213`）。
- `UpdatePhysicalPages` 根据本帧请求/年龄/取消引用状态处理：本帧被请求的页进入 REQUESTED 列表并更新时间戳；未被请求但年龄不超过 `MaxPageAgeSinceLastRequest` 的页保留并打 `UNREFERENCED`；太旧的页进入 EMPTY（同文件 `271-305`、`:402-409`）。
- 页的“槽已分配”“地址有效”“内容已绘制”“本帧可用于渲染”是不同条件，不能用一个有效位合并（同文件 `226-415` 全段）。

### 5.2 失效收集

- 删除、移动、持续变化的投射物、新增、更新、可见性变化通过 `FInvalidatingPrimitiveCollector` 收集（`R/VirtualShadowMapCacheManager.h:356-409`；`R/VirtualShadowMapCacheManager.cpp:1871-1888`、`:1998-2008`）。
- 收集器按实例区间生成负载均衡批次，设备失效 PASS 用上一帧的投影数据、页表、页标志、已分配页矩形和（可选）上帧 HZB 测试页是否可见，然后把失效位写入上帧请求表（`R/VirtualShadowMapCacheManager.cpp:1721-1810`；`S/VirtualShadowMapCacheInvalidation.ush:41-148`）。
- 只移动后对盒做失效会留下旧投影；因此先旧后新各做一次，删除物必须在其旧边界仍可读时收集。
- 失效是按实例的球形/盒形包围体与页矩形的交，不是只以屏幕当前可见像素为准；`bDirectionalLight` 时不做灯半径距离裁剪（`S/VirtualShadowMapCacheInvalidation.ush:45-59`）。

### 5.3 会触发整级/整灯/整池失效的条件

| 条件 | 代码位置 | 行为 |
| --- | --- | --- |
| 缓存开关关闭 | `R/VirtualShadowMapCacheManager.cpp:34-39`、`:1073-1076` | 走无缓存路径；页表每帧从空开始。 |
| 灯方向或起始绝对级变化 | `R/VirtualShadowMapCacheManager.cpp:327-332` | 上一帧绘制号无效，本帧重绘。 |
| 接收掩码开关变化 | `R/VirtualShadowMapCacheManager.cpp:337-341` | 同上。 |
| 上一帧无有效绘制 | `R/VirtualShadowMapCacheManager.cpp:349-356` | 进入未缓存路径；切换回缓存时再失效。 |
| Clipmap 级的深度中心/半径越出保护范围 | `R/VirtualShadowMapCacheManager.cpp:213-239` | 该级缓存无效，重建深度范围。 |
| 每级页空间平移（允许） | `R/VirtualShadowMapCacheManager.cpp:247-252`、`S/VirtualShadowMapPhysicalPageManagement.usf:186-190` | 不失效；按有符号页偏移滚动物理页，越界才失效。 |
| WPO 距离禁用阈值变化 | `R/VirtualShadowMapCacheManager.cpp:230-239` | 仅对应 CVar 开启时使该级失效。 |
| 灯被删除 | `R/VirtualShadowMapCacheManager.cpp:1709-1719`、`:1834-1840` | 移除缓存条目。 |
| 物理池尺寸/切片/上限/创建标志变化 | `R/VirtualShadowMapCacheManager.cpp:954-1007` | 重建池并清空所有缓存。 |
| 显式 `Invalidate` | `R/VirtualShadowMapCacheManager.cpp:1055-1071` | 清空缓存条目、上一帧资源和物理页元数据。 |
| 同一键的阴影图数量变化 | `R/VirtualShadowMapCacheManager.cpp:1126-1138` | 删除该灯条目并重建。 |
| 请求的 detailed geometry 标志与缓存页不一致 | `S/VirtualShadowMapPhysicalPageManagement.usf:343-351` | 强制静态与动态均未缓存。 |
| 接收掩码开启 | `S/VirtualShadowMapPhysicalPageManagement.usf:327-331` | 每帧强制动态未缓存，避免不完整页被缓存。 |
| WPO 允许但页面当前被强制视为缓存 | `S/VirtualShadowMapPhysicalPageManagement.usf:376-390` | 只给层级页标志补动态未缓存，用于 WPO 距离判断，不真正清页。 |

## 6. 静态层与动态层的隔离

### 6.1 实例分类

- 每个视图下每个实例决定是否作为静态缓存：`ShouldCacheInstanceAsStatic`（`S/VirtualShadowMapPageCacheCommon.ush:79-101`）要求：视图非未缓存、不允许 WPO、图元未标记为动态、该实例未标记为动态。
- WPO 是否允许由 `VirtualShadowMapIsWPOAllowed` 决定（同文件 `26-44`），并考虑实例 WPO 禁用距离与 Clipmap 级阈值（同文件 `36-41`）。
- 材质/图元的 WPO 以及 `AlwaysEvaluateWPO` 是否触发失效由 `ShouldMaterialInvalidateShadowCache` 决定（同文件 `11-21`）。此外变形网格（`HasDeformableMesh`）和“从剔除变为可见”的图元也会触发失效（`R/VirtualShadowMapCacheManager.cpp:1150-1181`）。
- 图元/实例“静态/动态”状态位由缓存管理器按视图维护上传（`R/VirtualShadowMapCacheManager.h:554-569`；`S/VirtualShadowMapPageCacheCommon.ush:46-77`）。

### 6.2 渲染目标与合并

- 静态实例的页标志掩码是 `VSM_FLAG_STATIC_UNCACHED`，动态实例是 `VSM_FLAG_DYNAMIC_UNCACHED`；刚由动态转为静态的实例额外使用 `VSM_FLAG_ALLOCATED | VSM_FLAG_DYNAMIC_UNCACHED`，确保切换后至少绘制一次（`S/VirtualShadowMapPageOverlap.ush:313-325`）。
- 剔除时使用上述掩码判断“重叠页中是否有需要绘制的页”；非 Nanite 的裁剪矩形还先裁到本帧未缓存页矩形（`S/VirtualShadowMapBuildPerPageDrawCommands.usf:281-299`；`S/VirtualShadowMapPageOverlap.ush:35-61`）。
- 层级粗剔除对静态/动态未缓存统一使用 `VSM_FLAG_ANY_UNCACHED`（`Engine/Shaders/Private/Nanite/NaniteInstanceHierarchyCulling.usf:180-189`）。
- 静态页写入数组切片 1，动态页/未缓存视图写切片 0；目标切片由页信息 `bStaticPage` 决定（`S/VirtualShadowMapPageAccessCommon.ush:330-355`；`Engine/Shaders/Private/ShadowDepthPixelShader.usf:116-121`；`Engine/Shaders/Private/Nanite/NaniteRasterizer.usf:231`、`:2040`）。
- 清页前：静态已缓存且视图非未缓存时，把静态切片 1 复制到动态切片 0；否则清零；未缓存视图只清动态页（`S/VirtualShadowMapPhysicalPageManagement.usf:868-892`；筛选逻辑 `:782-821`）。
- 绘制后：仅对本帧被引用、非未缓存视图、带 `DIRTY` 的页，把切片 0 与切片 1 逐纹素取 max 后写回切片 0（`S/VirtualShadowMapPhysicalPageManagement.usf:897-930`；`R/VirtualShadowMapArray.cpp:1447-1502`）。
- `DIRTY` 的置位由逐页/逐簇剔除时决定，包含 HZB、动态失效、静态失效、WPO 允许四个独立通道（`S/VirtualShadowMapPageOverlap.ush:374-435`）；绘制后 `UpdateAndClearDirtyFlags` 把这些通道写回物理页扩展位并清零（`S/VirtualShadowMapPhysicalPageManagement.usf:938-965`；调用点 `R/VirtualShadowMapArray.cpp:1430-1445`）。

### 6.3 为什么静态与动态必须隔离

`SelectPagesToInitialize` 的注释指出“动态已缓存、静态未缓存”是当前不维护的状态：因为绘制后要先把静态层合并到动态层，无法只重绘静态部分而保留动态层（`S/VirtualShadowMapPhysicalPageManagement.usf:804-820`）。因此只要未完全缓存，就必然同时重绘动态部分；静态层可缓存的前提是动态层被单独存放，在需要时重建，并在静态层重建后按 max 合并。若不隔离，任何动态投射物都会使所在页的全部内容失效，静态复用会被动态内容拖垮。

## 7. 边界条件与工程约束

1. **页表每帧清空**（`R/VirtualShadowMapArray.cpp:2332-2333`），因此复用不能依赖页表内容；一切复用判断必须来自上帧物理页元数据和请求表。任何新实现若直接持久化页表，需要自己承担页请求/失效/回退状态的同步风险。
2. **请求、分配、有效、可渲染、已缓存是五个不同状态**，至少要分别表达，不能合并成一个 `Valid`（物理页可见状态与页表可见状态见 `S/VirtualShadowMapPageAccessCommon.ush:221-265`、`:277-286`；已缓存状态见同文件 `:12-43`）。
3. **页分配失败必须上报**。弹不出可用页时不写页表/页标志，也不能伪造成功（`S/VirtualShadowMapPhysicalPageManagement.usf:467-474`）；老页被复用时先清旧映射（`:439-449`）。
4. **页列表溢出需要保护**（`:71-87`、`:89-105`）；空列表返回 `INDEX_NONE`，不能转为物理地址。
5. **接收掩码语义**：开启时动态内容每帧未缓存（`S/VirtualShadowMapPhysicalPageManagement.usf:327-331`），且静态绘制不可用接收掩码，以免把不完整页缓存下来（`S/VirtualShadowMapBuildPerPageDrawCommands.usf:248-251`）。
6. **WPO/变形网格/可见性变化**会引入失效（`R/VirtualShadowMapCacheManager.cpp:1150-1181`）；不能只以变换是否变化为唯一判断。
7. **GPU 多卡**：缓存数据可用性带 GPU mask（`R/VirtualShadowMapCacheManager.h:326-350`；`R/VirtualShadowMapArray.cpp:2343-2344`）。新 GPU 上的首帧必须走无缓存路径。
8. **拒绝提交不能推进历史**：上一帧资源通过 RDG 提取，只有成功完成的图才会出现在下一帧（`R/VirtualShadowMapCacheManager.cpp:1249-1322`）；设备端失效写入的是上一帧请求表，不能在本帧尚未提交时提前消费。
9. **HZB 是额外历史依赖**：上一帧 HZB 只有在本帧页表匹配时才可用于剔除（`R/VirtualShadowMapArray.cpp:3326-3335`）；HZB 只为脏/未缓存页重建（`S/VirtualShadowMapPhysicalPageManagement.usf:983-1023`）。
10. **视锥外投射物与旧投影**：方向光需完整投射切面；失效收集不能只取当前屏幕可见集合（`S/VirtualShadowMapPageOverlap.ush` 与 `R/VirtualShadowMapCacheManager.cpp:1781-1810`）。

## 8. 可复用项与本项目落地边界

| UE 机制 | 位置 | 复用级别与说明 |
| --- | --- | --- |
| 页标志位集与层级 OR 汇总 | `S/VirtualShadowMapPageAccessCommon.ush:12-51`；`S/VirtualShadowMapPageManagement.usf:162-263` | 可直接移植位定义与层级汇总算法；层级纹理布局可换成本项目已有的页缓冲区布局。 |
| 页表项位布局 | `S/VirtualShadowMapPageAccessCommon.ush:221-265` | 可直接沿用位域划分；注意本项目物理页预算与页地址位宽。 |
| 物理页元数据与四张页列表 | `S/VirtualShadowMapPhysicalPageManagement.usf:33-105`；`S/VirtualShadowMapPageAccessCommon.ush:59-67` | 直接移植状态机与原子列表；需适配项目自己的队列同步模型。 |
| 地址滚动与越界清有效 | `S/VirtualShadowMapPhysicalPageManagement.usf:154-220` | 必须同时移植有符号偏移、范围检查、失效位继承三部分；只做地址平移会留下旧失效。 |
| 逐级有效性与深度保护 | `R/VirtualShadowMapCacheManager.cpp:186-256` | 直接移植判断顺序和 0.9 半径保护；单位需从厘米换算。 |
| 静态/动态双切片与按 texel 取 max | `R/VirtualShadowMapArray.cpp:741`；`S/VirtualShadowMapPhysicalPageManagement.usf:740-747`、`:868-930` | 需要渲染器提供逐实例静态/动态分类与两个深度切片；不能只移植合并函数。 |
| 页失效收集（旧新两次） | `R/VirtualShadowMapCacheManager.cpp:1842-1893`、`:1947-2013` | 需要此前状态仍可读的提交节奏；先旧后新收集是正确性要求。 |
| 逐页标志剔除与未缓存矩形 | `S/VirtualShadowMapPageOverlap.ush:313-325`；`S/VirtualShadowMapBuildPerPageDrawCommands.usf:281-299` | 适配项目的剔除/任务粒度；注意“按级掩码”不足以表达逐页未缓存，需要增加逐页判定。 |
| 静态层初始化复制/清零 | `S/VirtualShadowMapPhysicalPageManagement.usf:868-892` | 直接移植；必须在深度写入前完成。 |
| 合并前的 dirty flag 归并 | `S/VirtualShadowMapPageOverlap.ush:374-435`；`S/VirtualShadowMapPhysicalPageManagement.usf:938-965` | 四通道 dirty 与清除顺序可直接借鉴。 |

本项目当前的裁剪范围：

- 只有方向光、单投影、每级 mip 0；不需要 UE 的多点/聚光 mip 尾、单页 VSM、跨视图缓存、WPO、接收掩码上限等分支。但“每级独立页表 + 物理池 + 失效暂存 + 静态/动态隔离”是跨场景正确性的必要条件，不应因范围收窄而删掉。
- UE 的物理池是 2D 数组纹理（`R/VirtualShadowMapCacheManager.cpp:978-989`）；本项目若使用线性缓冲，可保留同一元数据语义，但页行对齐、物理页地址到索引的映射（`S/VirtualShadowMapPageAccessCommon.ush:212-218`）必须自己保持一致。
- UE 页表使用 128×128 二维纹理并打包多张表（`R/VirtualShadowMapArray.cpp:1922-1947`）；本项目页表是连续字数组，布局转换本身不影响缓存语义，但每级页表、父级回退偏移和越界检查必须继续按同级尺寸做。
- 不要把 UE 的 `Snapshot`/`FrameNumber` 语义直接当作内容修订号：UE 用 `SceneFrameNumber` 只是页年龄，失效由显式失效通道驱动（`S/VirtualShadowMapPhysicalPageManagement.usf:276-282`、`:340`）；缓存键仍须包含投影身份、灯身份、几何/材质绑定修订和视图身份。

## 9. 验收要点（与上述源码性质对应）

1. 静止多帧：第二次及以后不重新绘制已缓存页；页表仍可解析采样；页报告中的“本帧实际绘制页”小于“已映射页”。
2. 相机在页网格内平移、以及跨越一个吸附格：按页偏移保留重叠页，只失效移出范围或 depth 保护范围外的页；对照同输入全重绘结果。
3. 灯方向变化、起始级变化、分辨率/视场/近平面变化、接收掩码切换、强制失效 CVar：按上表触发整级或整灯失效，不得出现旧投影或半旧深度。
4. 场景删除/移动/新增：旧投影位置和新投影位置都失效；只移动新盒的测试必须失败。
5. Clipmap 页偏移越界：越界物理页清有效标志；不得把越界偏移写入页表。
6. 静态/动态隔离：仅动态投射物移动不失效静态层；静态投射物移动只失效其覆盖静态页；动态页在未缓存时重建，静态层重建后按 max 合并采样。
7. HZB 路径：上一帧 HZB 仅在与本帧页表匹配时使用；HZB 仅为 dirty/未缓存页重建；关闭 HZB 缓存时结果仍正确。
8. 提交拒绝/在途帧：不被设备失效写入污染；上一帧资源保留到成功提取；首帧、缓存关闭和池重建均走无缓存路径。
9. 预算：物理池恰满、少一页、空闲列表溢出、请求超池容量；统计可区分“请求未获本级槽”“可回退粗页”“完全无法满足”。
