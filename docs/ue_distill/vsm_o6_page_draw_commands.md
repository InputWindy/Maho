# UE 5.6 → Maho：VSM 页级绘制命令（O6）蒸馏与接口对照

> 只读语料：`Engine/Shaders/Private/VirtualShadowMaps/*`、`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/*`。
> 本文件只记录**结论与接口对照**，不含任何本机路径。行号即 UE 5.6 语料行号。

---

## 1. UE 侧：`VirtualShadowMapBuildPerPageDrawCommands.usf` 到底产出什么

`CullPerPageDrawCommandsCs`（`:150-430`）的输入是**实例**（primitive instance），不是"页的几何合并体"：

| 步骤 | 行号 | 语义 |
|---|---|---|
| 取实例 AABB / 变换 | `:202-230` | `FInstanceSceneData` + `LocalToTranslatedWorld` |
| 视图级剔除 | `:232-271` | 距离、`ScreenSize`、全局裁剪面、（可选）HZB |
| 逐 mip 的页矩形 | `:284-298` | `VirtualShadowMapGetPageRect(Rect)`，`Rect = GetScreenRect(ViewRect, FrustumCull, 4)`，即 **8 角 AABB 投影后的屏幕矩形**（保守） |
| 页有效性 | `:299` | `OverlapsAnyValidPage(...)`：只保留真的有有效页覆盖的 mip |
| 脏标记 | `:318-368` | 小作业单线程写入，大作业进 group 队列并行写（`MAX_SINGLE_THREAD_MARKING_AREA = 8`） |
| **可见实例记录** | `:60-82, 373` | `WriteCmd` → `FVSMVisibleInstanceCmd{ PackedPageInfo(ViewId, bStaticPage), InstanceIdAndFlags, IndirectArgIndex }` 追加到 `VisibleInstancesOut`，游标是 `VisibleInstanceCountBufferOut[0]` 的原子值 |
| 每批实例数 | `:393` | `InterlockedAdd(DrawIndirectArgsBufferOut[ArgIndex*5 + 1], ThreadTotalForAllViews)` —— **`+1` 字就是该批的 instanceCount**，由 GPU 累加 |
| 输出重排 | `:442-491` | `AllocateCommandInstanceOutputSpaceCs` 给每个间接参数分配连续区间；`OutputCommandInstanceListsCs` 把 `InstanceId / CullingFlags / PackedPageInfo` 落到最终列表 |

因此 UE 的"每页绘制命令"实际是 **`(caster, page)` 对**：
* 一条间接绘制 = 一个**网格批次**（`IndirectArgIndex`），其 `instanceCount` = 该批次可见的 `(caster,page)` 对数由 GPU 原子累加；
* 每个实例通过 `PackedPageInfo`（`PackedPageInfo = PageInfo{ViewId=MipViewId, bStaticPage}`）**在顶点阶段**解出它是哪一页；
* `PageInfo` 是 `uint` 位打包（`VirtualShadowMapPageOverlap.ush` / `VirtualShadowMapDefinitions.h`），不是 `[first,count)` 索引区间。

**结论（本单最关键的一条）：** UE 的页光栅**没有任何**"每页一个 `FirstIndex/IndexCount` 区间"的记录。它是"每个 caster 一次间接绘制、instance = 页"。页的裁剪信息（哪一页、什么 clip）在**实例维度**里，几何完全不需要按页复制或合并。

## 2. UE 侧：页光栅与 `PhysicalPageManagement` 的接口

`VirtualShadowMapPhysicalPageManagement.usf` 负责**物理池**：页分配、页表、`PagesToRaster` 列表、以及每页 `16` 个线程组的 1D 间接 dispatch 参数累加（`:749-779`，`args[0] += TILES_PER_PAGE_1D`）。它**不产生**页的绘制命令；绘制命令由上面的实例剔除产生，二者只通过"页表（虚拟页 → 物理页）"和"页列表"耦合：

```
marking → 页表重建 + PagesToRaster  →  每页 dispatch 参数(args[0]+=16)
                                   ↘  实例剔除：每 (caster, page) 一条可见实例
页光栅：viewport 固定为整张池；顶点阶段用 PackedPageInfo 查页表得到物理页地址，
        把该页的 NDC 仿射到池内矩形（因此 ONE render area、无需每页 viewport）
```

## 3. Maho 现状：三个 SSBO 已存在，缺的是"谁来填 caster 区间"

| 数据 | 位置 | 状态 |
|---|---|---|
| `PagesToRaster`（`(PageX,PageY,Mip,VsmId)` 位打包） | `VsmPageRasterPacking.h` | 已实现（M4-B 写、M4-C 读） |
| `PageClip[]`（每页 `mat4` = `PageClip = VsmMakePageClipFromUv(PageX,PageY,Mip) * WorldToShadowUv`） | `VsmGpuPageWorkItems.h` / `KVsmBuildPageWorkItemsKernelGlsl.glsl:53-54` | 已实现；它是**页局部 NDC**（page uv → `[-1,1]`） |
| `DrawCommands[]`（`FirstInstance = pageSlot`、`InstanceCount = 1`、`IndexCount = CasterRange.IndexCount`） | 同上 `:56-69` | 结构已实现，`IndexCount` 恒 0（O6 未填） |
| `CasterRangePerPage[]`（`FirstIndex/IndexCount/VertexOffset/Reserved`，16 B） | `VsmGpuPageWorkItems.h:170-190` | 结构已冻结，无人填 |
| `DispatchArgs`（`args[0] += 16/页`） | `VsmGpuPageWorkItems.cpp` / kernel `:44` | 已实现，**尚无消费者** |

`KVsmPageRasterInstancedVertexBodyGlsl.glsl` 只读 `PageClip[gl_InstanceIndex]`，把世界坐标投到**页局部 NDC**；
而 `RecordMeshPhysicalPageRaster` 的每页绘制靠**每页 viewport**（`SetViewport(PhysPageX*128, …)`）把页局部 NDC 落到池内。
这两条路径的约定不同，正是 M4-D 的接口缺口（见 §5）。

## 4. Maho 现状：真实网格 caster 的几何形态（为什么 `[FirstIndex,IndexCount)` 装不下它）

`FVsmMeshCasterDraw`（`VsmTypes.h`）描述一个 caster：
`VertexBuffer` / `VertexBufferOffset` / `IndexBuffer` / `IndexCount` / `FirstIndex` / `VertexOffset` / `bIndex32` / `LocalToWorld` / `WorldBoundsMin/Max`。

即：**几何在 GPU 上（只有 handle）、每个 caster 自带变换**。由 §1 的结论可知，UE 的做法（instance = 页、draw = 每 caster）天然适配这种形态；
而"每页一条 `DrawIndexedIndirect`、`FirstInstance = pageSlot`、`[FirstIndex,IndexCount)` 指向一段**连续**索引"要求：

* 该页所有 caster 的**索引必须连续**（⇒ 按页复制索引，量级 `Σ_caster(IndexCount × 命中页数)`）；
* 且只能有**一个** `VertexOffset` / 一个变换 ⇒ 顶点必须**已烘焙成世界空间并合并**，而 CPU **无法读取** GPU 上的顶点缓冲。

结论：**冻结的 `CasterRangePerPage`（每页单区间）在真实网格路径上不可实现**（除非新增 GPU 侧"按页合并几何"的烘焙 pass，或改成 UE 的"每 caster 一次实例化绘制"）。

## 5. 本单落地了什么，以及 O6 剩下的一块

已落地（本树）：

1. **M4-A 的 `D32_SFloat` 采样变体**：`VSM_MARK_DEPTH_SAMPLER_FLOAT` 选择 `sampler2D` / `usampler2D`，两个 pipeline 在 `Initialize` 各编译一次，`Record` 按 `FVsmGpuPageMarkingPassDesc::DepthFormat`（= `IRenderKitService::GetSceneDepthFormat()`）逐帧选。
2. **O6 的 CPU 侧页级 caster 分桶**：`VsmBuildPageCasterBuckets`（`VsmMath.h` §3d）产出
   `OutCasterIndices`（每页一段连续的 caster 下标）+ `OutRanges[]`（`FVsmPageCasterRange = FVsmCasterRangePerPage` 字段逐一对应）+ 直方图/统计。
   保守性由 `VsmProjectWorldBoundsToPageRect`（8 角 AABB → 页矩形；角点在投影面后 ⇒ `bCoversAllPages`）保证。
   该函数是**唯一**实现：`VirtualShadowMapModule` 的真实网格光栅直接消费它的 ranges（不再逐页扫全表）。
3. **每页初始化取代整池清空**：`KVsmPageInitVertexBodyGlsl` + `PageInitPipeline`（全屏三角 + 原 fragment 写 `floatBitsToUint(gl_FragCoord.z)`），
   使物理池**跨帧持久**、页面缓存重新有意义；`Cache.InvalidateAll` 只在"太阳/本地光改变、clipmap 滚动、整池复位"时发生。

**剩下的唯一一块（阻塞项，需 GPU 侧 O6）**：把 `PagesToRaster`（设备端页列表）变成真实网格的绘制工作，需要移植
`CullPerPageDrawCommandsCs`：一个 compute pass 读 `PagesToRaster` + caster 记录（AABB、`LocalToWorld`、索引区间），
对每个 `(page, caster)` 写一条实例记录 + 原子累加该 caster 的 `instanceCount`；宿主再按 caster 发一条
`DrawIndexedIndirect`（`FirstInstance` = 该 caster 实例列表基址），顶点阶段用实例记录里的页身份查 `PageClip` 与页表得到池内矩形。
这条路**不需要** `CasterRangePerPage`（它服务于"合并几何"形态），是本树接口预留与 UE 语义的正确汇合点。
在它落地前 `IsGpuPageRasterAvailable()` 恒为 `false`，宿主不武装 GPU 链（武装只会"初始化池 + 一页不画"，即无阴影）。
