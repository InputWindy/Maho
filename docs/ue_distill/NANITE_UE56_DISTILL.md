# UE 5.6 Nanite 工业蒸馏：1 Object = 1 Instance 与 GPU 两级剔除

> **定位**：面向 Maho Engine（C++20、右手 +Y Up / -Z Forward、Reverse-Z、列主序 `FMat4`、Vulkan RHI + BDA、`R32G32_UInt` VisBuffer、全链路确定性红线）的虚拟几何落盘参考。服务下游产物：`<repo-root>/docs/NANITE_ARCHITECTURE.md`（架构契约）与 `Plugins/NanoMesh` + `Plugins/GPUDriven` 的改造执行单。
>
> **证据基线**：两名只读侦察员分别覆盖 ① C++ 资源/烘焙侧（`Runtime/Engine/Public/Rendering/NaniteResources.h` 全文 609 行、`Developer/NaniteBuilder/Private/*`、`Runtime/Renderer/Private/Nanite/*`）与 ② GPU 剔除着色器侧（`Engine/Shaders/Private/Nanite/` 全部 `*.usf/*.ush` 精读 11 个文件 + `Engine/Shaders/Shared/NaniteDefinitions.h`），并由汇总师直接复核了本文所有带 `[★]` 标记的行号区间。**未修改 UE 与 Maho 任何文件。**
>
> **路径脱敏**：UE 源码统一写作 `Engine/Source/...`、`Engine/Shaders/...`；Maho 统一写作 `<repo-root>/...`。本文不含盘符、用户名、主机名、组织名、内部项目代号。
>
> **证据标记**：
> - `[★]` 汇总师本次直接打开文件复核过的行号；
> - `[◆]` 两条侦察线交叉印证（独立读取同一符号）；
> - 无标记 = 单条侦察线实读（仍为源码事实，非记忆）；
> - `[推导]` 由已核验原语组合出的工程模板，**不是 UE 原文**；
> - `[语料外]` 实现位于本次未精读的模块，只给契约，不编造实现。
>
> **语料边界（必须知道的四件事）**：① `FPackedHierarchyNode` 是 **C++ 侧唯一份定义**，在 `Engine/Source/Runtime/Engine/Public/Rendering/NaniteResources.h:50-76`；它共享的位宽常量在 `Engine/Shaders/Shared/NaniteDefinitions.h`（由 `NaniteResources.h:15` include，C++/HLSL 共用常量，但**不共用结构体**——HLSL 侧是按 52 dword 手工解包，见 `NaniteDataDecode.ush:649-718`）。侦察记录中"结构体在 NaniteDefinitions.h"的说法经复核为**不成立**，已按实读更正。② 本机 UE 5.6 build 中 `NANITE_IMPOSTERS_SUPPORTED=0`、`NANITE_ASSEMBLY_DATA=0`、`NANITE_VOXEL_DATA=0`（`NaniteDefinitions.h:17,98,108`），因此候选簇 2 dword、可见簇 3 dword，imposter/assembly 分支是死代码。③ 原子队列的并发语义**无法只靠 C++ 自证**，必须交叉引用 `Engine/Shaders/Private/Nanite/*`，本文对这类结论均标注着色器出处。④ 本文对"NormalCone 簇级背面剔除"的结论是**UE 5.6 没有该功能**（见 §4.4）——课题清单里的这一项属于 Maho 自有增量，不应被写成 UE 移植。

---

## 〇、结论速览

1. **Nanite 的 CPU 端每帧只提交 `(InstanceId, ViewId)` 共 8 字节**（`FInstanceDraw`，`NaniteResources.h:335-339`）。几何的"展开"全部发生在 GPU：`InstanceCull` 把可见实例压成候选节点，`NodeCull` 沿 4-wide BVH 逐层下降，`ClusterCull` 只对**存活下来的**叶带簇做精确切分。**不存在任何"CPU 把物体按 Cluster 摊平"的阶段。** `[◆]`
2. **1 Object = 1 Instance 的物理落点是 `(RuntimeResourceID, HierarchyOffset)` 两个 uint32**，而不是一份簇列表：`FResources::HierarchyRootOffsets` 每 MeshIndex 一项，实例只带偏移（`NaniteResources.h:487-488, 503-505`；烘焙写入 `NaniteEncode.cpp:3650-3657`）。根节点索引恒为 0，基址在遍历时相加（`NaniteInstanceCulling.usf:461-503`、`NaniteDataDecode.ush:676-679`）。
3. **默认路径不是"持久线程单 dispatch"**：`r.Nanite.PersistentThreadsCulling` 默认 **0**，注释直言"不随 GPU 规模伸缩、依赖调度器行为、不推荐用于非固定硬件平台"（`NaniteCullRaster.cpp:334-340` `[★]`）。默认是**有界层同步 BFS**：`(0 .. MaxLevels)` 逐层 dispatch，双缓冲间接参数 ping-pong（`NaniteCullRaster.cpp:4272-4291` `[★]`），层数上限 `NANITE_MAX_CLUSTER_HIERARCHY_DEPTH = 14`（`NaniteDefinitions.h:69`）。
4. **两级队列是这套架构的心脏**：候选节点队列（2 dword/节点，post pass 3 dword）与候选簇队列（2 dword/簇，含 `InstanceId`）。**因为 `InstanceId` 被塞进了队列记录本身，`Instance × Cluster` 的笛卡尔积从不被物化**——内存是 O(存活工作)，不是 O(实例×几何)。这是"绝不能在 CPU 摊平"的第一性理由。
5. **节点展开与簇绘制是同一不等式的一对**：节点在 `ProjectedEdgeScales.x <= LODScale * UniformScale * MaxParentLODError` 时继续下降（`NaniteClusterCulling.usf:288-311` `[★]`），簇在 `ProjectedEdgeScale > UniformScale * LODError * LODScale` 时绘制（`:313-338` `[★]`）。`<=` 与 `>` 严格互补 ⇒ **兄弟不同绘、父子不同绘、无空洞**。
6. **`GetProjectedEdgeScales` 是全套剔除里最值得直接移植的数学**：球→屏幕的保守锥投影，含近平面切球的 `sqrt(R²-H²)` 修正与 ortho 退化（`:240-286` `[★]`）。它返回 `(min, max)` 两个缩放，一个用于"是否继续下降"，一个用于"是否大到该画"。
7. **`FPackedHierarchyNode` = 52 dword = 208 B**，没有任何填充（`NaniteResources.h:50-76`）；误差是**两个 binary16 挤进一个 dword**（`NaniteEncode.cpp:971`），页/页数/组大小挤进另一个：`PageIndex:16 | NumPages:5 | GroupPartSize:9 = 30 ≤ 32`（`NaniteEncode.cpp:961, 989`）。非叶节点的 `Misc2 = 0xFFFFFFFF`，与 `bEnabled = (Misc2 != 0)`、`bLeaf = (Misc2 != 0xFFFFFFFF)` 一起构成**零成本三态**（禁用 / 叶带 / 子节点）（`NaniteDataDecode.ush:669-670`）。
8. **UV 用自定义 20-bit 浮点（1 符号 + 5 指数 + 14 尾数），绝不用 UNORM16**：`[0,1]` 走 denormal 分支拿均匀精度，符号位反向（正值=1、负值=0 且指数尾数取反）以保持 **uint 单调**，从而能在簇内直接 `min/max` 做区间压缩；UV=1000 的平铺、UV=-3.7 的镜像都不截断（`NaniteEncode.cpp:1150-1229`；GPU 侧 `NaniteAttributeDecode.ush:86-160` `[★]`）。
9. **队列溢出不是"一个策略"，是三个不同语义**：节点队列满 ⇒ 静默丢整棵子树（局部消失）；候选簇满 ⇒ 主/post 相向分配后部分裁剪；可见簇满 ⇒ SW/HW 两段互裁。三者都用"先原子抢号、再边界判定、最后派发前 `min(counter, Max)` 钳制"的同一套骨架（`NaniteClusterCulling.usf:1029-1036` `[◆]`、`NaniteFeedback.cpp:29-46`）。
10. **可见簇缓冲是双端生长的**：SW 从 0 向上、HW 从 `MaxVisibleClusters-1` 向下，主 pass 与 post pass 同样相向（`NaniteClusterCulling.usf:627-659` `[◆]`）。这一个技巧让 4 个生产者共享一块缓冲而互不踩踏。
11. **溢出必须可观测**：GPU 把 `PeakNodes / PeakCandidateClusters / PeakVisibleClusters` 回传，CPU 侧对照 CVar 打 warning 并提示"调大 r.Nanite.MaxNodes"（`NaniteClusterCulling.usf:1077-1091`、`NaniteFeedback.cpp:29-53`，**仅非 Shipping**）。容量按 16 / 64 向下取整不是为了美观，而是让 `>= Max` 的无除法边界检查严格成立。
12. **UE 5.6 没有 8-wide 节点**：`NANITE_MAX_BVH_NODE_FANOUT_BITS = 2`（`NaniteDefinitions.h:100-103`）。8-wide 只在"簇组上限 511"与"光栅 bin 掩码"等相邻概念里出现。任何"8-wide 节点变换"都是**推导**，不是 UE 事实。
13. **UE 没有"簇级 NormalCone 背面剔除"**：背面剔除发生在光栅器的逐三角形层（`NaniteRasterizer.ush:25-52`），cone 只用于**位移包围盒扩张**（`NaniteSplit.usf:22-37`）。Maho 的 NM-10 是自研增量，可复用 UE 的 cone 代数，但不能假装 UE 有这条管线。
14. **对 Maho 的裁决**：`Plugins/NanoMesh` 的 4-wide BVH（128 B 节点、子节点连续、BFS 展平）**比 UE 的 208 B DFS 记录更适合 GPU 层同步遍历**，直接保留；但 `AppendNanoMeshInstances` 的"一簇一实例"展开与 `(instance × range)` 候选掩码必须废除——它与"1 Object = 1 Instance"在复杂度类上冲突，且其 8 MiB 掩码上限会在场景变大时**关掉层级剔除与 SW 光栅**（节流告警，见 `GPUDrivenModule.cpp:5834-5839`、`:5682`）。

---

## 一、工业实践总览与 UE 5.6 模块入口索引

### 1.1 三个时间尺度上的 Nanite

```text
┌─ 烘焙期（离线，分钟级） ─────────────────────────────────────────────────────────────┐
│ ClusterDAG: 簇化 → 简化 → 保守误差传播(ParentMax=max(ChildMax,SimplifyError))          │
│ NaniteEncode: 位置量化(21bit/轴) → UV(20bit 浮点) → 八面体法线 → 变长索引位流            │
│              → 每簇 FPackedCluster(128B) + 三段字节流 → 页表 → 层级"树之树" → 4-wide 节点 │
└───────────────────────────────┬─────────────────────────────────────────────────────┘
                                ▼  FResources（只读 GPU 缓冲，页可流式）
┌─ 每帧 CPU（微秒级） ─────────────────────────────────────────────────────────────────┐
│ GPUScene 实例上界 / 显式实例列表 → FInstanceDraw[] (8B/实例, 或零)                       │
│ 视图打包 FPackedView（LODScale = 0.5*P11*H / MaxPixelsPerEdge）→ 常量缓冲                 │
│ 分配：QueueState(13 dword) / NodesAndClusterBatches / CandidateClusters / VisibleClusters │
└───────────────────────────────┬─────────────────────────────────────────────────────┘
                                ▼  每视图、每 DrawPass
┌─ 每帧 GPU（两级剔除） ───────────────────────────────────────────────────────────────┐
│ ① InstanceCull : 1 线程/实例 → 视锥/距离/裁剪面/HZB → 推根节点(索引 0)                  │
│ ② NodeCull     : 1 线程/子节点，层同步 BFS（默认 14+1 层）→ 非叶继续、叶带推簇            │
│ ③ ClusterCull  : 1 线程/候选簇 → 精确 LOD cut + HW/SW 分类 → VisibleClusters(双端)      │
│ ④ Binning/Raster: SW compute / HW VS·MS·PS（每簇固定 384 顶点）→ VisBuffer → 着色         │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

### 1.2 文件职责表（UE 5.6 相对路径）

| 文件 | 行数 | 职责 | 关键符号 | 复用关注 |
|---|---:|---|---|---|
| `Engine/Source/Runtime/Engine/Public/Rendering/NaniteResources.h` | 609 | 运行时资源 POD：层级节点、簇头、页、实例绘制记录 | `FPackedHierarchyNode`(50-76)、`FPackedCluster`(94-128)、`FInstanceDraw`(335-339)、`FResources`(481-511)、`GetBits/SetBits`(78-90) | **direct-port**：位域原语 + 208 B 布局 |
| `Engine/Shaders/Shared/NaniteDefinitions.h` | 628 | C++/HLSL 共享的位宽与容量真源 | fanout=4(100-103)、depth=14(69)、group=64(105)、`NODE_SLICE_SIZE_DWORDS`(120-124)、UV 20bit(160-178)、`NUM_CULLING_FLAG_BITS`(189) | 一切位预算的起点 |
| `Engine/Source/Developer/NaniteBuilder/Private/NaniteEncode.cpp` | 5169 | 离线烘焙：量化、位打包、簇/页/层级 | `EncodeUVFloat/DecodeUVFloat`(1150-1229)、八面体(455-593)、`PackHierarchyNode`(941-1002)、树之树(3600-3637) | **direct-port** 的富矿 |
| `Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.{h,cpp}` | 99 / 1063 | 簇组 DAG、误差传播、LOD cut | `ParentMaxLODError`(929-947)、根哨兵(578-579)、`FindCut`(949-1030) | 误差单调性契约 |
| `Engine/Source/Developer/NaniteBuilder/Private/Cluster.h` | — | 簇/组构建期结构 | 簇顶点布局、组划分 | reference |
| `Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.{h,cpp}` | 238 / 7233 | Pass 编排：InstanceCull → NodeAndClusterCull → Binning → Rasterize | `DrawGeometry`(6152-6541)、`AddPass_NodeAndClusterCull`(4146-4305)、位预算 `static_assert`(42-53)、绘制发射(3454-3461) | **Pass 拓扑模板** |
| `Engine/Source/Runtime/Renderer/Private/Nanite/NaniteShared.{h,cpp}` | 937 / 394 | 视图打包、容量上限、LOD 尺度 | `UpdateLODScales`(81-89)、`GetMaxNodes`(341-344)、`GetMaxCandidateClusters`(321-333)、CVar(35-73) | **direct-port**：投影尺度公式 |
| `Engine/Shaders/Private/Nanite/NaniteInstanceCulling.usf` | — | 实例剔除内核（64 线程/组） | 入口(229-232)、早期拒绝(323-359)、`FBoxCull` 调用(389-414)、推根节点(461-503) | 逐实例 early-out 顺序 |
| `Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf` | 1092 | 节点/簇剔除内核 | `TransformNodeCullingBounds`(95-202)、`GetProjectedEdgeScales`(240-286)、`ShouldVisitChildInternal`(288-311)、`SmallEnoughToDraw`(313-338)、`EmitVisibleCluster`(627-659)、`CalculateSafeRasterizerArgs`(905-952) | **最高价值文件** |
| `Engine/Shaders/Private/Nanite/NaniteHierarchyTraversal.ush` | — | 节点 BFS（层同步 + 持久线程双形态） | `ProcessNodeBatch`(62-183)、`PersistentNodeAndClusterCull`(244-358)、`NodeCull`(364-404) | 队列协议 |
| `Engine/Shaders/Private/Nanite/NaniteHierarchyTraversalCommon.ush` | 24 | `FQueueState` 的唯一声明 | `FQueuePassState`(7-14)、`FQueueState`(16-20) | **逐字段照抄** |
| `Engine/Shaders/Private/Nanite/NaniteCulling.ush` | — | 候选节点打包 / 批计数 / 四段布局 | 段偏移(26-30)、`PackCandidateNode`(58-81)、`AddToClusterBatch`(188-221) | 位打包 + 哨兵法 |
| `Engine/Shaders/Private/Nanite/NaniteDataDecode.ush` | — | 簇/节点解包、可见簇打包、间接参数 | `FHierarchyNodeSlice`(145-160)、解包(649-679)、可见簇位流(301-352)、`WriteRasterizerArgsSWHW`(1062-1106) | direct-port |
| `Engine/Shaders/Private/Nanite/NaniteCullingCommon.ush` | 504 | `FBoxCull`：距离/裁剪面/视锥/HZB 四段剔除 | `InitNodeCullingBounds`(42-81)、`GlobalClipPlane`(200-231)、`FrustumHZB`(424-491)、变形尺度契约(32-39) | 四段剔除的顺序与 flag |
| `Engine/Shaders/Private/Nanite/NaniteHZBCull.ush` | — | HZB 采样与保守比较 | mip 选择(40-69)、4×4 min 深度(135-193)、`IsVisibleHZB`(195-201) | direct-port |
| `Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush` | — | UV 头 + 20-bit 浮点解码 | `FUVHeader`(86-128)、`DecodeUVFloat`(142-160) | **direct-port** |
| `Engine/Source/Runtime/Renderer/Private/Nanite/NaniteFeedback.cpp` | — | 峰值回传 → CVar 提示 | `PeakNodes/PeakCandidateClusters`(29-46, 64-95) | 容量调优闭环 |
| `Engine/Shaders/Private/Nanite/NaniteRasterizer.ush` | — | SW 光栅与逐三角形背面判定 | `bBackFace`(25-52) | 背面剔除的真实位置 |
| `Engine/Shaders/Private/Nanite/NaniteSplit.usf` | — | 位移包围盒的 cone 代数 | `DisplaceBounds`(22-37) | **cone 运算唯一原语** |
| `Engine/Shaders/Private/Nanite/NaniteInstanceHierarchyCulling.usf` | — | `[语料外]` GPU 驱动的实例层级剔除（可选上游） | 工作项生产者 | 本次未精读，只确认其为 InstanceCull 的上游 |
| `Engine/Source/Runtime/Renderer/Private/Nanite/NaniteRayTracing.{h,cpp}` / `NaniteSkinningSceneExtension.h` | — | 光追代理 / 蒙皮扩展 | 与本文主线正交 | 略 |

### 1.3 容量、开关与默认值（全部为源码实测）

| 项 | 默认值 | 语义 | 出处 |
|---|---:|---|---|
| `r.Nanite.MaxNodes` | `2 * 1048576` | 一次剔除的候选节点上限，按 **16** 向下取整 | `NaniteShared.cpp:35-41, 341-344` |
| `r.Nanite.MaxCandidateClusters` | `16 * 1048576` | 簇剔除前候选簇上限，按 **64** 向下取整 | `NaniteShared.cpp:43-49, 321-333` |
| `r.Nanite.MaxVisibleClusters` | `4 * 1048576` | 可见簇上限；硬顶 `MAX_CLUSTERS = 16M` | `NaniteShared.cpp:51-57, 335-339, 75` |
| `r.Nanite.MaxCandidatePatches` / `MaxVisiblePatches` | `2 * 1048576` | 曲面细分工作队列 | `NaniteShared.cpp:59-73` |
| `r.Nanite.PersistentThreadsCulling` | **0** | 节点+簇合并进持久线程内核（默认关闭） | `NaniteCullRaster.cpp:334-340` `[★]` |
| `r.Nanite.PrimaryRaster.PixelsPerEdgeScaling` | 30 (%) | 超时预算时把 `MaxPixelsPerEdge` 放大（降精度而非丢帧） | `NaniteCullRaster.cpp:343-347` `[★]` |
| `r.Nanite.ShadowRaster.PixelsPerEdgeScaling` | 100 (%) | 阴影不降精度 | `NaniteCullRaster.cpp:350-354` `[★]` |
| `r.Nanite.LargePageRectThreshold` | 128 (页) | 单簇跨越过多虚拟页时计入统计 | `NaniteCullRaster.cpp:327-332` `[★]` |
| `NANITE_MAX_CLUSTER_HIERARCHY_DEPTH` | 14 | 层级最大深度（有界 BFS 的层数硬顶） | `NaniteDefinitions.h:69` |
| `NANITE_MAX_BVH_NODE_FANOUT` | 4 | 节点扇出（`1 << 2`） | `NaniteDefinitions.h:100-103` |
| `NANITE_MAX_CLUSTERS_PER_GROUP` | 511（目标 128） | 一个叶带最多簇数（9 bit） | `NaniteDefinitions.h:65-67` |
| `NANITE_PERSISTENT_CLUSTER_CULLING_GROUP_SIZE` | 64 | 线程组大小 = 批大小 | `NaniteDefinitions.h:105` |
| `NANITE_MAX_INSTANCES` | `1 << 24` | 实例 ID 位宽 | `NaniteDefinitions.h:81-82` |
| `NANITE_MAX_NODES_PER_PRIMITIVE` | `1 << 16` | 每图元节点索引位宽 | `NaniteDefinitions.h:84` |
| `NANITE_MAX_CLUSTER_TRIANGLES` | 128 | HW 路径每簇固定 384 顶点 | `NaniteDefinitions.h:23-30` |
| `NANITE_MAX_COORDINATE_VALUE` | `1e12` | 世界坐标上界（"x³ 也能装进 float"） | `NaniteDefinitions.h:157` |

### 1.4 三个必须先纠正的误解

1. **"Nanite 用 `DrawIndexedIndirect` 画簇"**——错。HW 路径是**非索引** `DrawPrimitiveIndirect`（VS 路径）或 `DispatchIndirectMeshShader`（MS 路径），每簇固定 `128*3 = 384` 顶点/实例，簇内三角形靠 VS 从该簇自己的索引位流里解（`NaniteCullRaster.cpp:3454-3461`；`NaniteDataDecode.ush:1075-1106`）。Maho 若想沿用 `DrawIndexedIndirectCount`，必须解决"每实例索引区间不同"的问题（见 §6.4 M4）。
2. **"Nanite 默认靠持久线程做队列"**——错，见速览 3。持久线程只是固定硬件上的加速档，且注释自己承认不可移植。
3. **"簇是 BVH 的叶子"**——半对。叶节点是一个**簇组（group）**，一次推进 `NumChildren` 个簇；`NANITE_MAX_CLUSTERS_PER_GROUP = 511`(9 bit) 是它的容量。这个粒度决定了批（64 簇）与掩码的存在。

---

## 二、核心架构、GPU 两级管线与数据流图

### 2.1 端到端数据流（带字节数）

```text
 CPU / 每视图                                                       GPU / 每视图
┌──────────────────────────────┐
│ FInstanceDraw[8B] × N        │  或 0 字节（走 GPUScene 实例 ID 上界）
│   { InstanceId, ViewId }     │
└──────────────┬───────────────┘
               ▼
┌──────────────────────────────────────────────┐        ┌──────────────────────────────────────┐
│ InstanceCull  [numthreads(64,1,1)]           │        │ 输入：GPUScene 实例、PrimitiveData    │
│ 1 线程 = 1 实例                               │        │      （NaniteRuntimeResourceID、       │
│ 顺序：hidden → 非 Nanite → 图元过滤 → show flag│        │       HierarchyOffset、LocalBounds）   │
│      → 光照通道 → 距离 → 裁剪面 → 视锥 → HZB  │        └──────────────────────────────────────┘
│ 存活 → 原子抢 NodeWriteOffset → 写候选节点    │
│        {InstanceId:24|Flags:5, ViewId:12|Node:16} 8B
└──────────────┬───────────────────────────────┘
               ▼  QueueState.NodeWriteOffset / NodeCount
┌──────────────────────────────────────────────┐
│ NodeCull（层同步，默认 14+1 次 dispatch）      │  每个线程 = 一个节点的"一个 child"
│ 每层组数 = ceil(min(NodeWriteOffset,MaxNodes)/16)│  64 线程组 = 16 节点 × 4 child
│ 读 {InstanceId,NodeIndex} → 取 208B 节点切片   │
│  → 变换球 → 视锥/裁剪面/距离/HZB → 展开判据    │
│   ├─ 非叶 & 存活 → 写下层候选节点（+16B/节点）  │
│   └─ 叶带 & 存活 → 写 NumChildren 个候选簇(8B)  │
└──────────────┬───────────────────────────────┘
               ▼  QueueState.ClusterWriteOffset（以"簇"计）/ ClusterBatchReadOffset（以"批"计）
┌──────────────────────────────────────────────┐
│ ClusterCull（一次 dispatch，ceil(N/64) 组）    │  每线程 = 一个候选簇
│ 解包 → 取 FCluster(128B) → 变换包围球          │
│  → 距离/裁剪面/可编程光栅距离 → LOD cut        │
│  → HW/SW 分类 → 双端写 VisibleClusters(12B)    │
└──────────────┬───────────────────────────────┘
               ▼  SW 计数 / HW 计数（两个独立原子）
┌──────────────────────────────────────────────┐
│ CalculateSafeRasterizerArgs [numthreads(1,1,1)]│  把两段计数互裁到 MaxVisibleClusters
│ → 写 dispatch/draw 间接参数                    │
└──────────────┬───────────────────────────────┘
               ▼
┌──────────────────────────────────────────────┐
│ Binning（6 个 bin 状态）→ Rasterize            │  SW: compute（可见性缓冲 64-bit 原子）
│ HW: 非索引 DrawPrimitiveIndirect / MS dispatch │  HW: 384 顶点/簇 + 深度
└──────────────────────────────────────────────┘
```

**关键观察**：整条链上**唯一与"实例数 × 几何量"成正比的东西是候选队列的瞬时长度**，而它被 `MaxNodes` / `MaxCandidateClusters` 硬性截断。其余全部与"存活工作"成正比。

### 2.2 "1 Object = 1 Instance"的证据链

**(a) 每实例唯一的 CPU→GPU Nanite 记录是 8 字节**

```cpp
// NaniteResources.h:335-339
struct FInstanceDraw
{
    uint32 InstanceId;
    uint32 ViewId;
};
```

它只作为 `StructuredBuffer<FInstanceDraw>` 出现：输入 `NaniteCullRaster.cpp:962`，被遮挡实例回灌 `:965`。

**(b) 实例总量来自 GPUScene，而不是任何 Nanite 容器**

```cpp
// NaniteCullRaster.cpp:6223-6239
if (OptionalInstanceDraws) { ... NumInstancesPreCull = OptionalInstanceDraws->Num(); }
else { NumInstancesPreCull = Scene.GPUScene.GetInstanceIdUpperBoundGPU(); }
```

**(c) 线程映射 = 1 线程 / 1 实例，无任何展平**

```cpp
// NaniteCullRaster.cpp:4456-4462
FComputeShaderUtils::AddPass(..., FComputeShaderUtils::GetGroupCountWrapped(NumInstancesPreCull, 64));
```

**(d) 实例 → 几何的绑定是一个"偏移量"**

```cpp
// NaniteResources.h:487-488, 503-505
TArray<FPackedHierarchyNode> HierarchyNodes;      // 一个资源一份层级
TArray<uint32>               HierarchyRootOffsets; // 每个 MeshIndex 一个根偏移
uint32 RuntimeResourceID      = MAX_uint32;
uint32 HierarchyOffset        = MAX_uint32;
```

烘焙写入点 `NaniteEncode.cpp:3650-3657`；实例侧解包 `NaniteDataDecode.ush:676-679`
（`GetHierarchyNodeOffset(RootOffset, NodeIndex) = RootOffset + NodeIndex * 52`）。

**(e) 位宽把"实例"钉死为 24 bit、节点索引 16 bit，并编译期拦截**

```cpp
// NaniteCullRaster.cpp:42-53
static_assert(NANITE_NUM_CULLING_FLAG_BITS + NANITE_MAX_VIEWS_PER_CULL_RASTERIZE_PASS_BITS
            + NANITE_MAX_INSTANCES_BITS + ... <= 96, ...);
static_assert(1 + NANITE_NUM_CULLING_FLAG_BITS + NANITE_MAX_INSTANCES_BITS <= 32, ...);
static_assert(1 + NANITE_MAX_NODES_PER_PRIMITIVE_BITS + NANITE_MAX_VIEWS_PER_CULL_RASTERIZE_PASS_BITS <= 32, ...);
```

> **可移植结论**：实例记录必须是定长、无指针、无数组的 POD；物体内部复杂度只能体现为"GPU 侧层级缓冲里的一段连续区间"。CPU 端每实例成本 O(1)。

### 2.3 为什么是"两级队列"而不是一级

- **一级（只到簇）**：每个可见实例的每个簇都要做一次完整变换 + HZB。10⁴ 簇的物体在 100 m 外仍然跑 10⁴ 次。
- **两级**：先按节点球做**子树级**拒绝（视锥/裁剪面/距离/误差窗口），一个 fetch 干掉 4^k 个簇。UE 的注释把这笔账写得很直白（`NaniteHierarchyTraversal.ush` 头部与 `NaniteCullRaster.cpp:3133-3145` 的 Maho 对应注释）。
- **两级也是正确的截断点**：节点级拒绝全部是保守的（球在平面外、子树最大父误差已低于预算、球在遮挡体后），因此"节点层只产出候选，簇层做精确判定"是**像素不变**的。Maho 的 `GPUDriven.HierarchyCull` 头部注释复述了同一条契约（`GPUDrivenShaders.h:3146-3152`）。

### 2.4 为什么**绝不能**在 CPU 把物体按 Cluster 提前平铺展开（核心论证）

#### 2.4.1 这是复杂度类的错误，不是"慢一点"

| 维度 | CPU 摊平（cluster-as-instance） | UE 的 1 Object = 1 Instance + GPU 遍历 |
|---|---|---|
| 记录数 | `I × C`（实例 × 平均簇数） | `O(存活节点)`，硬顶 `MaxNodes` |
| 内存 | 与场景几何总量成正比 | 与"本帧看得见的层级工作量"成正比 |
| 每帧上传 | `I × C × sizeof(instance)` | 8 B × I（或 0） |
| LOD 决策时机 | 提交前（CPU 必须知道 GPU 视图/HZB/驻留） | 遍历时（GPU 手上有全部输入） |
| 多视图 | × 视图数 | 每视图一份队列，实例表共享 |
| 流式页驻留变化 | 需重建记录表 | 队列里查页，缺页跳过 |
| 视锥/HZB 早退 | 每簇 5 次 HZB 采样 | 每节点 1 次，整棵子树省掉 |
| 上限风险 | 实例数上限（Maho 2^21） | 队列上限（可观测、可调） |
| 两 pass 遮挡 | 需 per-cluster 回灌计数 | 实例级回灌，天然对应 |

**一句话**：`I × C` 是**场景规模**，`O(存活节点)` 是**屏幕规模**。虚拟几何的全部商业价值就建立在"两者解耦"上；CPU 摊平把解耦又焊回去了。

#### 2.4.2 量化反例（用 Maho 自己的数字）

以 Maho 现状参数代入（`<repo-root>/Plugins/GPUDriven/Public/GPUDriven/IGPUDriven.h:129-134, 511-537`）：

- 实例记录 `FGPUDrivenInstanceGpu` = **112 B**；实例硬顶 `KGPUDrivenMaxInstances = 1 << 21 = 2,097,152`；网格区间硬顶 `KGPUDrivenMaxMeshRanges = 131072`。
- Nanite 资产按 `AppendNanoMeshInstances` 的语义"一簇一实例"展开（`:1244-1256` 与 `:511-537` 的注释明确写了这一点）。
- 取 10⁴ 个对象、每对象 2×10⁴ 簇：`2×10⁸` 条实例记录 × 112 B = **22.4 GB/帧**；即使压到 16 B/条也要 **3.2 GB**。
- 撞上 2^21 上限：`2,097,152 / 2×10⁴ ≈ 104` 个对象就满。第 105 个对象开始被截断。
- 撞上候选掩码上限：掩码位宽是 `实例数 × 区间数`（`GPUDrivenModule.cpp:5653`），上限 `KMaxHierarchyMaskBytes = 8 MiB`（`GPUDrivenInternal.h:616`）。`2.1M × 2×10⁴ = 4.2×10^10` bit ≈ 5.2 GB，**超上限约 600 倍** ⇒ `bMaskFits=false` ⇒ 层级剔除与 SW 光栅**双双不录制**（按节流频率告警，`GPUDrivenModule.cpp:5834-5839`），退化回"每簇一线程、全 HW 光栅"——恰好在最需要它的大场景里失效。

> 这不是 Maho 的 bug，而是"用 CPU 摊平表达几何"这一架构选择的必然结果。UE 用 **队列记录里带 `InstanceId`** 的方式绕开了整个笛卡尔积。

#### 2.4.3 六个具体失效模式（每一个都能独立杀死方案）

1. **内存/带宽**：见上。即使只在上传时重建，一次全量重建也是一次 GB 级 memcpy 与 PCIe 传输。
2. **视点相关性**：LOD cut 依赖 `LODScale`（投影矩阵 + 视口高 + `MaxPixelsPerEdge`）、相机距离、HZB、页驻留。CPU 想摊平就必须先知道 GPU 的可见性 ⇒ 回读 ⇒ 管线停顿。UE 把这件事整个放在 GPU，正是为了不产生这个环。
3. **上限截断的可见性不一致**：Maho 的掩码超限会**节流告警**并降级（不清零、不刷屏），实例表超限则截断。UE 的选择是"队列满就丢，但把峰值报上来并提示调 CVar"（`NaniteFeedback.cpp:29-53`，且**只在非 Shipping 构建存在**）——两种都可接受，但都必须做到"降级有据可查"。
4. **两级剔除退化**：每簇一个实例后，"实例剔除"这个层级失去意义（它剔除的是"簇实例"，不是物体），instance-level early-out 消失；一个背面物体仍然要为它的每个簇付一次 `FBoxCull` + HZB。
5. **流式/页粒度错位**：Nanite/Maho 的页是**簇的连续区间**。页被逐出后，属于该页的实例记录必须被标记/跳过（Maho 用 `Range.Range.w & 2`，`GPUDrivenShaders.h:900-905`）。记录仍然占表项与带宽。
6. **两 pass 遮挡与多视图相乘**：遮挡回灌、8 个阴影/反射视图，每个都要自己的摊平结果；内存 × N 或每帧重建 × N。

#### 2.4.4 正确的替代：把 `InstanceId` 放进队列记录

```hlsl
// Engine/Shaders/Private/Nanite/NaniteCulling.ush:58-81（候选节点 2 dword）
RawData.x = (InstanceId << NANITE_NUM_CULLING_FLAG_BITS /*5*/) | Flags;
RawData.y = (ViewId     << NANITE_MAX_NODES_PER_PRIMITIVE_BITS /*16*/) | NodeIndex;
RawData.z = EnabledBitmask;   // 仅 post pass
```

- 队列里的每一条都**自描述**（属于哪个实例、哪个视图、哪个节点），因此"实例 × 几何"的积**只对存活项物化**。
- 同一手法用于候选簇（`NaniteDataDecode.ush:326-352`：`Flags:5 | ViewId:12 | InstanceId:24 | ClusterRef:23`）。
- 于是容量规划变成两个独立常数：节点队列 `MaxNodes`、簇队列 `MaxCandidateClusters`，与实例数**解耦**。

#### 2.4.5 判定树：什么时候 CPU 展开仍然可以接受

```text
C = 单物体平均簇数，I = 实例数，V = 视图数
可接受 CPU 展开 ⇔ (C <= 64) ∧ (I*C <= 1e5) ∧ (V == 1 或 摊平结果可共享) ∧ (无页流式) ∧ (无两 pass 遮挡回灌)
```

`[推导]`（工程阈值，不是 UE 原文）：上述三个上界来自"几十个子网格可以摊平、10⁴ 簇不能"的经验分界，不是 UE 源码常量。结论：**普通 static mesh 路径**可以展开；**虚拟几何路径**（10³~10⁴ 簇/物体 + 流式 + 多视图）绝不可以。落地时把它写成运行时断言/日志，而不是靠约定。

### 2.5 LOD 决策点：两个互补不等式

```hlsl
// 示意（参数已缩写为 View/Inst/Dyn；逐字原文见 §4.1.1）
// 节点：继续下降？  Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:298-306  [★]
float2 ProjectedEdgeScales = GetProjectedEdgeScales(View, Inst, Dyn, Bounds.Sphere);
float  UniformScale = Bounds.MeshMinDeformScale * min3(Inst.NonUniformScale.xyz);
float  Threshold    = View.LODScale * UniformScale * MaxParentLODError;
if (ProjectedEdgeScales.x <= Threshold) { /* 继续 */ } else { /* 整棵子树剪掉 */ }

// 簇：画不画？  :323-325  [★]
float ProjectedEdgeScale = GetProjectedEdgeScales(View, Inst, Dyn, Bounds.Sphere).x;
bool  bVisible = ProjectedEdgeScale > UniformScale * LODError * View.LODScale;
```

- 两个判据用**同一个** `ProjectedEdgeScales.x`、同一个 `LODScale`、同一个 `UniformScale`；`<=` 与 `>` 互补 ⇒ 不存在父子同绘、也不存在都不绘。
- 节点用 `MaxParentLODError`（子树里最大的"被替换误差"），簇用自身 `LODError`。父子的误差必须**同源**，否则出现"父认为该展开、子认为不该画"的空洞——`NaniteCullingCommon.ush:32-39` 明确写了 `MeshMinDeformScale` 必须父子一致，"否则可能 missing clusters"。
- `LODScale = 0.5 * ViewToClip.M[1][1] * ViewSize.Y / MaxPixelsPerEdge`（`NaniteShared.cpp:81-89` `[◆]`）；语义是"世界单位 → 屏幕像素"。

### 2.6 两 pass 遮挡与可见簇的双端分配

```text
帧 N-1 的 HZB（furthest / VSM）             帧 N 的 HZB
        │                                        │
        ▼                                        ▼
 Pass 1: OCCLUSION_MAIN                  Pass 2: OCCLUSION_POST
   · 视锥/裁剪面/距离照常                   · 跳过视锥与裁剪面（上一帧已判过）
   · HZB 用「上一帧的包围盒 + 上一帧矩阵」   · 用「当前帧 HZB」重测上一帧判为遮挡者
   · 被遮挡实例 → OutOccludedInstances      · 只处理这张列表（indirect args 给实例数）
   · 被遮挡但已加载的子节点 → 位或进掩码     · 命中则补画
        │                                        │
        └──────────► 共享 VisibleClusters ◄──────┘
              SW: 0 ──────────────► 递增
              HW: Max-1 ──────────► 递减
              主 pass 段 / post pass 段再各自偏移
```

```text
候选簇缓冲（主 pass 与 post pass 相向）:
 低地址 [ main 簇 ...................... ][ ...................... post 簇 ] 高地址
         StoreIndex = offset                        StoreIndex = Max-1-offset
可见簇缓冲（SW 自底向上 / HW 自顶向下）:
 低地址 [ SW 簇 ........................ ][ ........................ HW 簇 ] 高地址
```

- post pass 的语义不是"再剔一次"，而是"**重测上一帧不可见的**"（`NaniteCullRaster.cpp:6457-6501`）。
- SW/HW 互裁发生在 `CalculateSafeRasterizerArgs`（`NaniteClusterCulling.usf:905-952`），它是唯一一个 `[numthreads(1,1,1)]` 的"收尾内核"，负责把两个计数裁到同一个 `MaxVisibleClusters` 预算内。

---

## 三、关键数据结构、GPU Buffer 布局与并发队列状态机

### 3.1 `FPackedHierarchyNode`：52 dword / 208 B，零填充

```cpp
// Engine/Source/Runtime/Engine/Public/Rendering/NaniteResources.h:50-76
struct FPackedHierarchyNode
{
    FVector4f  LODBounds[NANITE_MAX_BVH_NODE_FANOUT];                 // 52
    struct { FVector3f BoxBoundsCenter; uint32 MinLODError_MaxParentLODError; } Misc0[FANOUT]; // 54-58
    struct { FVector3f BoxBoundsExtent; uint32 ChildStartReference;          } Misc1[FANOUT]; // 60-64
    struct { uint32 ResourcePageIndex_NumPages_GroupPartSize;
    #if NANITE_ASSEMBLY_DATA
             uint32 AssemblyPartIndex;
    #endif
           } Misc2[FANOUT];                                            // 66-72
};
static_assert(NANITE_HIERARCHY_NODE_SLICE_SIZE_DWORDS == sizeof(FPackedHierarchyNode) / 4); // :76
```

| 区段 | 类型 | 单元素 | ×4 子节点 | dwords |
|---|---|---:|---:|---:|
| `LODBounds[4]` | `FVector4f`（xyz 球心 + w 半径） | 16 B | 64 B | 16 |
| `Misc0[4]` | `FVector3f` + 1 dword（两个 f16） | 16 B | 64 B | 16 |
| `Misc1[4]` | `FVector3f` + `uint32` | 16 B | 64 B | 16 |
| `Misc2[4]` | `uint32`（assembly 关时） | 4 B | 16 B | 4 |
| **合计** | | | **208 B** | **52** |

`NANITE_MAX_BVH_NODE_FANOUT = 1 << 2 = 4`，`NANITE_HIERARCHY_NODE_SLICE_SIZE_DWORDS = 52`（assembly 打开时 56）（`NaniteDefinitions.h:100-103, 120-124`）。

**逐字段语义与写入真源**（`NaniteEncode.cpp:941-1002`）：

| 打包字段 | 写入行 | 位域 / 编码 | 运行期用途 |
|---|---:|---|---|
| `LODBounds[i]` | 964 | `FVector4f(Center.xyz, W=Radius)`，**是球不是 AABB** | 唯一的 LOD 选择输入 |
| `Misc0.BoxBoundsCenter` | 967 | 3×float | 裁剪面 / VSM 页矩形 |
| `Misc0.MinLODError_MaxParentLODError` | 971 | `FFloat16(Min).Encoded \| (FFloat16(MaxParent).Encoded << 16)` | 展开判据只用 `MaxParent`；`Min` 当前**不参与**（§4.1） |
| `Misc1.BoxBoundsExtent` | 968 | 3×float（**half-extent**，非全尺寸） | AABB vs 平面 |
| `Misc1.ChildStartReference` | 972 | 子节点起始索引 / 叶带 `page:cluster` 复合索引；`0xFFFFFFFF` = 流式未加载 | 下降 or 落簇 |
| `Misc2.Page/NumPages/GroupPartSize` | 989 | `(PageIndexStart << 14) \| (NumPages << 9) \| GroupPartSize` | 流式请求 + 页裁剪 |
| `Misc2`（非叶） | 994 | `0xFFFFFFFF` | **哨兵**：非叶、无页；解包规则 `bEnabled = (Misc2 != 0)`、`bLeaf = (Misc2 != 0xFFFFFFFF)` ⇒ 该值得到"启用但非叶"（`NaniteDataDecode.ush:669-670`） |

位预算的编译期证明：

```cpp
// NaniteEncode.cpp:961
static_assert(NANITE_MAX_RESOURCE_PAGES_BITS + NANITE_MAX_CLUSTERS_PER_GROUP_BITS
            + NANITE_MAX_GROUP_PARTS_BITS <= 32, "");   // 16 + 9 + 5 = 30 ✓（最高 2 bit 留白）
```

**"树之树"（这是最容易被忽略的架构决策）**：不是把所有 mip 的簇混在一棵 BVH 里，而是**每个 mip 单独建树，再对这些"层根"建一棵顶层的树**（`NaniteEncode.cpp:3600-3637`）。注释（3600-3614）给出的理由是：混合 LOD 建树会让父节点的 bounds 与 error 被低精度簇**膨胀**，剔除率与可预测性都会变差。Maho 的 `NanoMeshHierarchy.h:29-36` 已经选择了"BFS 展平 + 一节点一记录"的偏离，但**没有**做"树之树"；若 NanoMesh 是多 mip 资产，建议补这一层（§6.5）。

### 3.2 `FPackedCluster`：32 dword / 128 B（摘要）

```cpp
// NaniteResources.h:94-128
uint32 NumVerts_PositionOffset;      // NumVerts:14 @0 | PositionOffset:18 @14
uint32 NumTris_IndexOffset;          // NumTris:8   @0 | IndexOffset:24  @8
uint32 ColorMin;                     // R|G<<8|B<<16|A<<24
uint32 ColorBits_GroupIndex;         // RGBA 各 4 bit | GroupIndex:16 @16
FIntVector PosStart;                 // 每簇整数原点（3 dword）
uint32 BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision;
        // BitsPerIndex:3(+1) | PosPrecision:6(+MIN) | PosBits:5×3 | Normal:4 | Tangent:4
FSphere3f LODBounds;                 // 4 dword
FVector3f BoxBoundsCenter; uint32 LODErrorAndEdgeLength;   // 2×FFloat16
FVector3f BoxBoundsExtent; uint32 Flags_NumClusterBoneInfluences;
uint32 AttributeOffset_BitsPerAttribute;   // 22 | 10
uint32 DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode;
uint32 UVBitOffsets;                 // UV0..3 各 8 bit（相对 UV 段起点）
uint32 PackedMaterialInfo;
uint32 ExtendedDataOffset_Num;  uint32 BrickDataOffset_Num;  uint32 Dummy0, Dummy1;
uint32 VertReuseBatchInfo[4];
```

| 观察 | 数值 | 意义 |
|---|---|---|
| 头大小 | 128 B | 4 个簇正好占 2 个 64 B cache line |
| 位置 | 21 bit/轴 + 每簇 32-bit 整数原点 | `(21*3=63) < 64`，三轴塞进 64 bit 不溢出 |
| 误差 + 边长 | 2×f16 共 1 dword | 精度足够（误差是单调量，不是坐标） |
| 索引 | 变长位流，`BitsPerTriangle = BitsPerIndex + 2*5` | 基索引 + 两个 5-bit 复用偏移 |

### 3.3 `FQueueState`：11 dword 实用 / 13 dword 分配

```hlsl
// Engine/Shaders/Private/Nanite/NaniteHierarchyTraversalCommon.ush:7-20  [★]
struct FQueuePassState
{
    uint ClusterBatchReadOffset;   // 以「批」为单位（1 批 = 64 簇）
    uint ClusterWriteOffset;       // 以「单簇」为单位
    uint NodeReadOffset;
    uint NodeWriteOffset;
    int  NodeCount;                // 注释：可暂时保守偏高
};
struct FQueueState { uint TotalClusters; FQueuePassState PassState[2]; };  // [0]=main [1]=post
```

```cpp
// NaniteCullRaster.cpp:3915  [★]
QueueState = GraphBuilder.CreateBuffer(
    FRDGBufferDesc::CreateStructuredDesc((6*2 + 1) * sizeof(uint32), 1), TEXT("Nanite.QueueState"));
```

- **C++ 分配 13 dword，着色器只用 11**：`TotalClusters(1) + PassState[0](5) + PassState[1](5)`。差的 2 dword 是每 pass 的结构体留白（`6` 而非 `5`）。**移植时以 C++ 分配尺寸为准**（structured buffer 的 stride 必须一致），否则 CPU/GPU 对同一块的偏移解释会错位。
- 两个"读"偏移各自单向前进，**永不回绕**；缓冲在下次 `DrawGeometry` 重新分配（候选簇的生命周期 = 单次 `DrawGeometry`，`NaniteCullRaster.cpp:6366`）。

**状态机（层同步路径）**

```text
                 ┌──────────────────────── InstanceCull ────────────────────────┐
                 │ visible && !occluded:                                        │
                 │   NodeWriteOffset += 1   (抢槽)                              │
                 │   NodeCount       += 1   (未完成工作 +1)                     │
                 │   if (slot < MaxNodes) 写 {InstanceId,ViewId,Node=0}         │
                 └──────────────────────────────┬──────────────────────────────┘
                                                ▼
      ┌───────────────── NodeCull level L（dispatch args 由 L-1 生成） ─────────────────┐
      │ NumNodes = min(NodeWriteOffset, MaxNodes)                                      │
      │ NumGroups = ceil(NumNodes / 16)                                                │
      │ 每组：16 节点 × 4 child；每线程一个 child                                       │
      │   ├ child 存活 & 非叶 → NodeWriteOffset += 1（写下一层）                        │
      │   └ child 存活 & 叶带 → ClusterWriteOffset += NumChildren（写簇）              │
      │ 批末：NodeCount += 本批新增数（写入前先加）                                      │
      └──────────────────────────────┬───────────────────────────────────────────────┘
                                     ▼  （14 层封顶，或 NodeCount==0 / 连续空层提前收）
      ┌───────────────── ClusterCull（一次 dispatch） ────────────────────────────────┐
      │ NumCandidateClusters = min(ClusterWriteOffset, MaxCandidateClusters)          │
      │ groups = ceil(N / 64)；每线程一个候选簇                                        │
      │   → 精确 cut + HW/SW → 双端写 VisibleClusters                                 │
      └──────────────────────────────┬───────────────────────────────────────────────┘
                                     ▼
      CalculateSafeRasterizerArgs（1×1×1）：SW/HW 互裁 → 写 draw/dispatch 间接参数
```

**四条不变式（照抄时必须全部成立）**

| # | 不变式 | 违反后的症状 | 出处 |
|---|---|---|---|
| I1 | `NodeCount` 只允许**偏高**（先加后写、批末再减），为 0 时必须真的没有待处理工作 | 偏低 ⇒ 提前终止 ⇒ 随机缺块（黑楔形） | `NaniteHierarchyTraversal.ush:95-99, 173-179` |
| I2 | 节点"就绪掩码"只消费**从 0 开始的连续前缀**（`firstbitlow(~mask)`），保证父先于子 | 乱序消费 ⇒ 读到尚未写入的记录 | `:301-308` |
| I3 | 所有写队列的地方都要 `if (idx < Max)`，所有消费计数器的地方都要 `min(counter, Max)` | 越界写 ⇒ 破坏相邻段；不钳制 ⇒ 派发越界组 | `NaniteClusterCulling.usf:1029-1036` `[◆]` |
| I4 | 数据写与"报数"之间必须有 `DeviceMemoryBarrier` | 消费者读到半写记录 ⇒ 随机缺块 | `NaniteHierarchyTraversal.ush:157-169` |

### 3.4 候选节点：2 dword（post 3 dword）与位预算

```hlsl
// Engine/Shaders/Private/Nanite/NaniteCulling.ush:58-81
// 注释：每个字段至少留 1 bit 不用，使 0xFFFFFFFF 永远不是合法值 —— 于是可用作「未写入」哨兵
RawData.x = (InstanceId << NANITE_NUM_CULLING_FLAG_BITS) | Flags;     // 24 + 5
RawData.y = (ViewId     << NANITE_MAX_NODES_PER_PRIMITIVE_BITS) | NodeIndex; // 4 + 16
RawData.z = EnabledBitmask;                                            // 仅 post：4-wide 全开 = 0xF
```

| 用途 | 字节 | 布局 | 出处 |
|---|---:|---|---|
| 主 pass 节点 | 8 | `InstanceId:24 \| Flags:5` + `ViewId:12 \| NodeIndex:16`（`ViewId` 位宽 = `NANITE_MAX_VIEWS_PER_CULL_RASTERIZE_PASS_BITS = 12`，`NaniteDefinitions.h:75-77`；y 字段共占 28 bit，最高 4 bit 留白） | `NaniteCulling.ush:23, 58-70` |
| post pass 节点 | 12 | 同上 + `EnabledBitmask:32`（哪些 child 还没被处理） | `NaniteCulling.ush:128-162` |
| 批计数 | 4 | 每批（64 簇）一个 dword，`InterlockedAdd` 计本批簇数 | `NaniteCulling.ush:188-221` |

编译期位预算（`NaniteCullRaster.cpp:42-53` `[◆]`）：

```cpp
// 扩展模式（assembly/voxel）：5 + 12 + 24 + 16(assembly) + 23(ref) + 8(depth bucket) <= 96
// 普通模式：                    5 + 12 + 24 + 23 <= 64          ← 正好 64
static_assert(1 + NANITE_NUM_CULLING_FLAG_BITS + NANITE_MAX_INSTANCES_BITS <= 32, ...);      // x 字段留 1 bit
static_assert(1 + NANITE_MAX_NODES_PER_PRIMITIVE_BITS + VIEW_BITS <= 32, ...);               // y 字段留 1 bit
static_assert(1 + NANITE_MAX_BVH_NODES_PER_GROUP <= 32, ...);                                // 16 节点组 + 1 bit
```

### 3.5 候选簇 / 可见簇

| 结构 | dword | 位流 | 出处 |
|---|---:|---|---|
| 候选簇（本 build） | 2 | `Flags:5 \| ViewId:12 \| InstanceId:24 \| PackedClusterRef:23` | `NaniteDataDecode.ush:326-352`、`NaniteDefinitions.h:110-116` |
| 可见簇 | 3 | 候选簇 + 1 dword（`AssemblyTransformIndex:16 \| DepthBucket:8`，或 VSM 的 `vPage.xy:13+13 \| delta:3+3`） | 同上 |

`NANITE_POOL_CLUSTER_REF_BITS = 32 - 9 = 23`（`NaniteDefinitions.h:71`）：`PackedClusterRef` 是**两级页号编码**——低 9 bit 是页内簇号，高位是页号；流式页与根页用不同簇位宽，解包时按 `min(page, MaxStreaming)` 分流（`NaniteDataDecode.ush:301-324`）。这是"一个 uint32 同时表达根页簇与流式页簇"的关键技巧，Maho 的 `NanoMeshPageDecode.h` 若已用 `(PageIndex << 9) | ClusterInPage` 则同构。

### 3.6 `NodesAndClusterBatches`：四段拼接，一段都不能挪

```cpp
// NaniteCullRaster.cpp:6339-6343  [★]
const uint32 MaxNodes          = Nanite::FGlobalResources::GetMaxNodes();
const uint32 MaxClusterBatches = Nanite::FGlobalResources::GetMaxClusterBatches();
FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(4, MaxClusterBatches * 2 + MaxNodes * (2 + 3));
```

| 段（按地址递增） | 大小 | 元素 | 谁写 | 谁读 |
|---|---|---|---|---|
| Main Cluster Batches | `MaxClusterBatches × 4 B` | 批计数 | 节点/簇剔除 | 光栅分箱（粗粒度调度） |
| Main Candidate Nodes | `MaxNodes × 8 B` | 2 dword/节点 | InstanceCull / NodeCull | 下一层 NodeCull |
| Post Cluster Batches | `MaxClusterBatches × 4 B` | 批计数 | post 通道 | post 光栅 |
| Post Candidate Nodes | `MaxNodes × 12 B` | 3 dword/节点 | post 通道 | post NodeCull |

段偏移由着色器函数统一给出（`NaniteCulling.ush:26-30`），**四段必须与 C++ 的 `2*B + 5*N` 逐字节吻合**。post 段多出的 dword 是 `EnabledBitmask`——它让 post pass 能"只重测主 pass 没测过的 child"，而不是整棵树重来。

### 3.7 溢出的三档语义与峰值反馈

| 队列 | 满时行为 | 代码 | 视觉后果 | 可观测性 |
|---|---|---|---|---|
| 候选节点 | `if (NodeOffset < MaxNodes)` 才写 ⇒ **整棵子树消失** | `NaniteInstanceCulling.usf:479`、`NaniteHierarchyTraversal.ush:120` | 物体局部消失 | `PeakNodes` 回传 + warning |
| 候选簇 | 主/post 相向分配后**部分裁剪** | `NaniteHierarchyTraversal.ush:135-142`（`CHECK_AND_TRIM_CLUSTER_COUNT`） | 边缘簇缺失（细碎空洞） | `PeakCandidateClusters` |
| 可见簇 | SW/HW 两段**互裁**到同一预算 | `NaniteClusterCulling.usf:905-952` | 超出的部分不画 | `PeakVisibleClusters` |

三者的共同骨架（应作为 Maho 的强制模板）：

```text
① 先原子抢号（可能超出容量）
② if (slot < Max) 才写数据
③ 计数器进 GPU 消息
④ 消费/派发前 min(counter, Max)
⑤ CPU 侧把峰值与 Max 比较，打日志提示调大哪个 CVar
```

```cpp
// Engine/Source/Runtime/Renderer/Private/Nanite/NaniteFeedback.cpp:29-53
if (NodeState.Update(PeakNodes, MaxNodes))
    UE_LOG(..., TEXT("Nanite node buffer overflow detected. ... Increase r.Nanite.MaxNodes to prevent potential visual artifacts."), ...);
if (CandidateClusterState.Update(PeakCandidateClusters, MaxCandidateClusters))
    UE_LOG(..., TEXT("... Increase r.Nanite.MaxCandidateClusters ..."), ...);
if (VisibleClusterState.Update(PeakVisibleClusters, MaxVisibleClusters))
    UE_LOG(..., TEXT("... Increase r.Nanite.MaxVisibleClusters ..."), ...);
```

> **注意**：整段 `FFeedbackManager` 包在 `#if !UE_BUILD_SHIPPING` 里（`NaniteFeedback.cpp:23`）。也就是说**发布构建里没有这条告警**——"可观测"只在 Dev/Debug 成立。Maho 若把溢出告警当运维手段，必须自己决定是否在 Release 保留（例如降级为节流的遥测计数）。

**容量按 16 / 64 向下取整的真实原因**：让 `NodeReadOffset >= MaxNodes` / `ClusterBatchReadOffset >= GetMaxClusterBatches()` 这两条**无除法**的边界检查严格成立。若 `MaxNodes` 不是 16 的倍数，最后一组会读到越界节点；若批数不是整数，`MaxClusterBatches = MaxCandidateClusters / 64` 会丢尾。Maho 若沿用 64 簇批，必须复刻这两条取整（`NaniteShared.cpp:321-344`）。

### 3.8 屏障与原子：正确性的一部分

| 屏障 | 位置 | 为什么必须是它 |
|---|---|---|
| `GroupMemoryBarrierWithGroupSync` | `NaniteHierarchyTraversal.ush:256, 265, 277, 329, 341` | groupshared 队列的生产/消费 |
| `AllMemoryBarrierWithGroupSync` | `:301` | 节点就绪掩码跨 lane 可见（含 UAV 读） |
| `DeviceMemoryBarrier` | `:158`、`NaniteClusterCulling.usf:874` | **簇数据写完 → 才 `AddToClusterBatch` 报数**；反序 = 读到半成品 |
| `DeviceMemoryBarrierWithGroupSync` | `:127, 174` | 子节点写完 → 才允许别人看到 `NodeCount` 递减 |
| `globallycoherent` | `Platform.ush:877-897`（`RWCoherentStructuredBuffer`） | 跨组生产者/消费者；仅持久线程路径需要 |
| 逐 lane 原子兜底 | `WaveOpUtil.ush:127-130` | 无 wave 支持平台（正确但慢） |

**波聚合原子**（每个 wave 只打一次全局原子）：

```hlsl
// Engine/Shaders/Private/WaveOpUtil.ush:53-60
#define WaveInterlockedAddScalar_(Dest, Value, OriginalValue) { \
    uint NumToAdd = WaveActiveCountBits(true) * Value; \
    OriginalValue = 0; \
    if (WaveIsFirstLane()) InterlockedAdd(Dest, NumToAdd, OriginalValue); \
    OriginalValue = WaveReadLaneFirst(OriginalValue) + WavePrefixCountBits(true) * Value; }
```

Maho 的 GLSL 侧没有直接等价物，但 `subgroupBallot` + `subgroupBroadcastFirst` + `subgroupExclusiveAdd` 可以逐字复刻；**不要手写 `if (laneId==0)`**——AMD wave64 与 NVIDIA wave32 的正确性相同、吞吐不同，前提是只用 wave intrinsic。

### 3.9 显存预算（UE 默认值下的实际字节）

| 缓冲 | 计算 | 字节 |
|---|---|---:|
| `QueueState` | 13 × 4 | 52 B |
| `NodesAndClusterBatches` | 4 × (262144×2 + 2097152×5) | 44,040,192 B ≈ **42 MB** |
| `CandidateClusters` | 16,777,216 × 2 dword × 4 | **128 MB** |
| `VisibleClusters` | 4,194,304 × 3 dword × 4 | **48 MB** |
| 合计（每视图、每 DrawGeometry） | | **≈ 218 MB** |

这就是"容量可调 + 峰值反馈"存在的理由：218 MB 对 4K/60 的高端机可以接受，对移动/集显必须下调，而下调后**必须**仍能正确降级（丢簇而不是崩）。

---

## 四、可复用复杂数学工具与算法清单

### 4.0 总表

| # | 算法 / 工具 | UE 出处 | 复用级别 | 依赖剥离 | 价值 |
|---|---|---|---|---:|---|
| 1 | `GetBits/SetBits` 位域存取 | `NaniteResources.h:78-90` | **direct-port** | 零 | 所有位打包的地基，自带 `check(Bits<=Mask)` |
| 2 | 球→屏幕保守投影 `GetProjectedEdgeScales`（含近平面切球修正） | `NaniteClusterCulling.usf:240-286` | **direct-port** | 仅需 view 的 `ViewForward/NearPlane/ViewToClip[3][3]` | ★★★★★ |
| 3 | 互补 LOD 判据对（节点 `<=` / 簇 `>`） | `NaniteClusterCulling.usf:288-338` | **direct-port** | 需 `MeshMinDeformScale` 契约 | ★★★★★ |
| 4 | `LODScale` 投影（世界单位→像素） | `NaniteShared.cpp:81-89` | **direct-port** | 矩阵约定需换算 | ★★★★★ |
| 5 | DAG 保守误差传播 + 根/叶哨兵 | `ClusterDAG.cpp:929-947, 578-579, 775` | **direct-port** | 需完整 DAG | ★★★★ |
| 6 | 4-wide 节点包围球变换（标量式 + 向量化推导） | `NaniteCullingCommon.ush:76-77`、`NaniteClusterCulling.usf:248` | **adapt-interface** | 需 `NonUniformScale.w` = 最大缩放 | ★★★★ |
| 7 | 20-bit 任意范围 UV 浮点编解码 | `NaniteEncode.cpp:1150-1229`、`NaniteAttributeDecode.ush:86-160` | **direct-port** | 零 | ★★★★★ |
| 8 | `VerifyUVFloatEncoding` 邻码点自检 | `NaniteEncode.cpp:1163-1184` | **direct-port**（单测） | 零 | ★★★★ |
| 9 | NormalCone 背面剔除（cone 代数 + 判据） | UE **无**簇级实现；cone 原语在 `NaniteSplit.usf:22-37` | **adapt-interface** | 需自建 cone | ★★★★ |
| 10 | `QueueState` 原子并发推进（wave 聚合 + 双计数器） | `NaniteHierarchyTraversal.ush:95-99, 244-358`、`WaveOpUtil.ush:53-60` | **adapt-interface** | 换成 Vulkan subgroup | ★★★★★ |
| 11 | 双端生长候选/可见队列 | `NaniteClusterCulling.usf:533-550, 627-659` | **direct-port** | 零 | ★★★★★ |
| 12 | 溢出三档 + 消费前钳制 + 峰值反馈 | `NaniteClusterCulling.usf:1029-1036, 1077-1091`、`NaniteFeedback.cpp:29-46` | **direct-port** | 零 | ★★★★★ |
| 13 | 位预算编译期断言模板 | `NaniteCullRaster.cpp:42-53` | **direct-port** | 零 | ★★★★ |
| 14 | 双缓冲间接参数 ping-pong（8 dword/层对齐） | `NaniteCullRaster.cpp:4185, 4272-4291` | **direct-port** | 零 | ★★★★★ |
| 15 | 5-arg 节点间接参数构造 | `NaniteClusterCulling.usf:1041-1071` | **direct-port** | 零 | ★★★★ |
| 16 | 八面体法线编码 + 精确邻码点搜索（SIMD/标量） | `NaniteEncode.cpp:455-593` | **direct-port** | 零 | ★★★★ |
| 17 | `ShortestWrap` N-bit 环形最短增量 | `NaniteEncode.cpp:1610-1625` | **direct-port** | 零 | ★★★ |
| 18 | ZigZag + Low/Mid/High 三字节平面流 | `NaniteEncode.cpp:1845-1866` | **direct-port** | 零 | ★★★ |
| 19 | 每簇属性范围压缩（min + ceilLog2 位宽） | `NaniteEncode.cpp:1540-1567, 1811-1843` | **direct-port** | 依赖 #7 的 uint 单调性 | ★★★★ |
| 20 | 位置量化（全局启发式 + 逐簇回退 + 每轴位宽） | `NaniteEncode.cpp:1004-1148` | **direct-port** | 零 | ★★★★ |
| 21 | HZB mip 选择（`firstbithigh`）+ 4×4 min 深度 | `NaniteHZBCull.ush:40-69, 135-201` | **direct-port** | 需 reverse-Z 约定 | ★★★★ |
| 22 | AABB vs 全局裁剪面（±Extent + `bNeedsClipping`） | `NaniteCullingCommon.ush:200-231` | **direct-port** | 零 | ★★★★ |
| 23 | "树之树"层级构建 | `NaniteEncode.cpp:3600-3637` | **reference-only** | 需多 mip 资产 | ★★★ |
| 24 | Mip 优先 + Morton 排序的页置换 | `NaniteEncode.cpp:2040-2070` | **direct-port** | 零 | ★★★ |
| 25 | 流式请求 wave 聚合 + 优先级打包 | `NaniteStreaming.ush:9-48` | **adapt-interface** | 零 | ★★ |
| 26 | 批计数（64 簇）+ 数据后屏障 | `NaniteCulling.ush:188-221`、`NaniteClusterCulling.usf:874-876` | **direct-port** | 零 | ★★★★ |

### 4.1 误差投影与单调 LOD 切分（核心中的核心）

#### 4.1.1 投影公式

```hlsl
// Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:240-286  [★] 逐字引用（仅去掉原注释外的排版）
float2 GetProjectedEdgeScales(FNaniteView NaniteView, FInstanceSceneData InstanceData,
                              FInstanceDynamicData DynamicData, float4 Bounds)   // float2(min, max)
{
	if( NaniteView.ViewToClip[ 3 ][ 3 ] >= 1.0f )
	{
		return float2( 1, 1 );                                   // Ortho
	}
	float3 Center = mul( float4( Bounds.xyz, 1.0f ), DynamicData.LocalToTranslatedWorld ).xyz;
	float Radius = Bounds.w * InstanceData.NonUniformScale.w;

	float ZNear = NaniteView.NearPlane;
	float DistToClusterSq = length2( Center );                    // camera origin in (0,0,0)
	float Z  = dot( NaniteView.ViewForward.xyz, Center );
	float XSq = DistToClusterSq - Z * Z;
	float X  = sqrt( max(0.0f, XSq) );
	float DistToTSq = DistToClusterSq - Radius * Radius;
	float DistToT = sqrt( max(0.0f, DistToTSq) );
	float ScaledCosTheta = DistToT;
	float ScaledSinTheta = Radius;
	float ScaleToUnit = rcp( DistToClusterSq );
	float By = (  ScaledSinTheta * X + ScaledCosTheta * Z ) * ScaleToUnit;
	float Ty = ( -ScaledSinTheta * X + ScaledCosTheta * Z ) * ScaleToUnit;

	float H = ZNear - Z;
	if( DistToTSq < 0.0f || By * DistToT < ZNear )
	{
		float Bx = max( X - sqrt( Radius * Radius - H * H ), 0.0f );
		By = ZNear * rsqrt( Bx * Bx + ZNear * ZNear );
	}
	if( DistToTSq < 0.0f || Ty * DistToT < ZNear )
	{
		float Tx = X + sqrt( Radius * Radius - H * H );
		Ty = ZNear * rsqrt( Tx * Tx + ZNear * ZNear );
	}

	float MinZ = max( Z - Radius, ZNear );
	float MaxZ = max( Z + Radius, ZNear );
	float MinCosAngle = Ty;
	float MaxCosAngle = By;

	if(Z + Radius > ZNear)
		return float2( MinZ * MinCosAngle, MaxZ * MaxCosAngle );
	else
		return float2( 0.0f, 0.0f );
}
```

**推导（一页纸）**：

- 设球心到相机距离 `d = |C|`，球半径 `r`，沿视线深度 `Z = C·f`，径向 `X = √(d²-Z²)`。
- 球在视锥内的**角半径** `α = asin(r/d)`；球心的**俯仰角** `θ = atan2(X, Z)`。
- 球对屏幕的角跨度是 `[θ-α, θ+α]`；透视投影下"每弧度对应的像素数"与该方向的深度成正比，因此像素尺度 `∝ Z' * cos(angle)`。
- `Ty = cos(θ+α) = (Z·D - X·r)/(d²)`，`By = cos(θ-α) = (Z·D + X·r)/(d²)`，其中 `D = √(d²-r²)`。代码正是这两行（用 `rcp(d²)` 提公因子）。
- 近平面切球：当球跨过 `Z=ZNear` 时 `θ±α` 失真，改用平面切圆修正——`sqrt(r²-H²)` 是球在近平面上的截圆半径，`By = ZNear/√(Bx²+ZNear²)` 把"最近可见点"的角度重算。**这就是那两行 `sqrt(Radius*Radius - H*H)` 的全部含义**，也是很多自研实现漏掉、导致贴近相机的物体闪烁的根因。
- 返回值语义：`min` = "该球在屏幕上能占的最小像素/世界单位"，用于**是否继续下降**；`max` = "最大"，用于流式优先级与 HW/SW 判定。

#### 4.1.2 切分公式与单调性

```text
节点：继续下降 ⇔ ProjectedEdgeScales.x <= LODScale * UniformScale * MaxParentLODError
簇  ：绘制     ⇔ ProjectedEdgeScales.x >  LODScale * UniformScale * LODError
其中 LODScale = 0.5 * ViewToClip.M[1][1] * ViewSize.Y / MaxPixelsPerEdge      (NaniteShared.cpp:83-86)
     UniformScale = MeshMinDeformScale * min3(NonUniformScale.xyz)              (NaniteClusterCulling.usf:299)
```

误差的**单调传播**由烘焙期强制（`ClusterDAG.cpp:929-947`）：

```cpp
ParentMaxLODError = FMath::Max(ChildMaxLODError, SimplifyError);  // :929
Clusters[Parent].LODError = ParentMaxLODError;                    // :935  父级强制同值（互相依赖）
Groups[G].MinLODError       = ChildMinLODError;                   // :941
Groups[G].MaxParentLODError = ParentMaxLODError;                  // :942
```

| 哨兵 | 值 | 含义 |
|---|---:|---|
| 根组 `MaxParentLODError` | `1e10f` | 永不被"过细"剪掉（`ClusterDAG.cpp:578-579`） |
| 叶簇 `MinLODError` | `-1.0f` | 叶标记（`ClusterDAG.cpp:775`） |
| 拓扑簇 `ParentError` | `1e30f` | 顶层簇不被替换（Maho 对应 `KNanoMeshRootParentError`，`INanoMesh.h:96-97`） |

**为什么 `Parent` 必须取 `max(child)` 而不是 `min`**：父节点的误差要代表"**整个子树里最坏的那个**被替换误差"。取 `max` 保证"父亲说还能用更粗的"时，子树里没有任何一个孩子已经需要更细——这是父子判据一致的必要条件。取 `min` 会让父级过早停止下降，产生空洞。

**已知缺口（必须知道，别当成特性）**：

```hlsl
// NaniteClusterCulling.usf:304（被注释掉）
// return (ProjectedEdgeScales.y >= LODScale * UniformScale * MinLODError); // TODO: Doesn't currently work with streaming.
```

`MinLODError` 已解码（`NaniteDataDecode.ush:661`）但**当前不参与展开判据**。它只用于数据一致性/流式切割讨论。所以"节点误差窗口是双边"这个说法在 UE 5.6 是**不成立的**——是单边（只看 `MaxParent`）。Maho 若实现双边，需要自己解决"流式导致的叶化"这一 TODO 所指向的问题。

**正交视图（CSM）特例**：`ViewToClip[3][3] >= 1` 时投影缩放恒为 1，切分退化成**纯物体空间比较**（`NaniteClusterCulling.usf:242-246`）。Maho 的 CPU twin 已经踩过这个坑并写了注释（`NanoMeshHierarchy.h:675-683`：`abs(ViewProj[1][1])` 对 ortho 无意义）。这条要保留。

### 4.2 4-wide 节点包围球变换（以及为什么 8-wide 是伪需求）

#### 4.2.1 UE 的标量形态（一个 lane 处理一个 child）

```hlsl
// Engine/Shaders/Private/Nanite/NaniteCullingCommon.ush:76-77（assembly part 的球变换）
Bounds.Sphere.xyz = mul(float4(Bounds.Sphere.xyz, 1.0f), AssemblyTransform).xyz;
Bounds.Sphere.w  *= MaxScale;                       // MaxScale = sqrt(max3(length2(rows)))

// Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:247-248（实例变换）
float3 Center = mul(float4(Bounds.xyz, 1.0f), Dyn.LocalToTranslatedWorld).xyz;
float  Radius = Bounds.w * Inst.NonUniformScale.w;  // w = max(|sx|,|sy|,|sz|)
```

**为什么用 `NonUniformScale.w`（最大轴缩放）而不是逐轴**：球的半径必须按**最大**缩放放大才是保守的；按最小会切掉球的一角。UE 在实例数据里预先存好 `w = max3(scale)`，正是为了避免每个线程再算一次 `sqrt`。Maho 的 `Inst.Model` 是矩阵，GLSL 侧用 `max(length(Model[0].xyz), ...)` 现算（`GPUDrivenShaders.h:3320-3321`），正确但多 3 次 `length`；建议在实例记录里预存 `MaxScale`。

#### 4.2.2 4-wide 向量化形态（推导，等价于 4 次标量）

一个节点切片带 4 个 child 球。若一个线程要一次判 4 个（而不是 4 个线程各判 1 个），可把它们打包成 `float4x3`：

```hlsl
// 行 i = 第 i 个 child 的球心；R4 = 4 个半径
float4x3 C4 = float4x3(C0, C1, C2, C3);
float4x4 WC4 = mul(C4, Model3x4);              // 行 i = (C_i,1) * M，其 .xyz 即世界球心（12 次点积）
float4  WR4  = R4 * MaxScale;                  // 4 个世界半径

// 一个平面 vs 4 个球：把 4 个球心的 x/y/z 各取成一列，一次算出 4 个有符号距离
float4 Cx = float4(WC4[0].x, WC4[1].x, WC4[2].x, WC4[3].x);   // Cy / Cz 同理
float4 Dist = Cx * Plane.x + Cy * Plane.y + Cz * Plane.z + Plane.w;
bool4  Out  = Dist < -WR4;                     // Out[i] ⇒ 球 i 完全在平面外
```

- **收益**：把 4 次"变换 + 6 平面测试"的控制流压成一次掩码运算，分支从 4 次变 1 次；适合"一 lane 一节点"的映射（此时 64 线程组覆盖 16 节点，正好是 `NANITE_MAX_BVH_NODES_PER_GROUP = 16`）。
- **代价要说实话**：乘法量并没有减少（`mul(float4x3, float3x4)` 本身就是 48 个 MAD，和 4 次标量变换相同），寄存器压力反而更大（4×4 结果 + 3 个 `float4` 列临时）。**收益在分支与指令发射，不在算术**。
- **代价 2**：剔除结果变成 4-bit 掩码，需要 `firstbitlow` 找"下一个要处理的 child"，控制流比"一 lane 一 child"复杂。
- **UE 的选择**：一 lane 一 child（`NaniteHierarchyTraversal.ush:65-66`：`LocalNodeIndex = GroupIndex >> 2`、`ChildIndex = GroupIndex & 3`），因为这样 `EnabledBitmask` 天然是每 lane 1 bit，且 post pass 的"只重测未测 child"变成一个位测试。**Maho 现有的 per-instance workgroup BFS 是"一 lane 一节点"**（`GPUDrivenShaders.h:3416-3424` 循环 push 子节点），第三种映射。三者都对，但**不要混**：掩码语义、队列条目数、屏障位置都随之变。

#### 4.2.3 8-wide 辨析

- UE 5.6 **没有** 8-wide 节点：`NANITE_MAX_BVH_NODE_FANOUT_BITS = 2`（`NaniteDefinitions.h:100-103`），`NANITE_BVH_NODE_ENABLE_MASK = 0xF`。任何"8-wide 节点"都是推导。
- 8-wide 的真实代价：记录从 208 B → ~400 B（每 child 仍要球 + 中心 + 误差 + 引用），L1 命中率下降；`EnabledBitmask` 从 1 dword 仍够（8 bit），但"一 lane 一 child"的组映射要改成 8 child × 8 节点 = 64，`NANITE_MAX_BVH_NODES_PER_GROUP` 变成 8，层同步的间接参数与批大小全要重算。
- **结论（对 Maho）**：不要加宽扇出。真正的收益在"两层"（节点 → 叶带）而不是"更宽"。Maho 的 128 B 记录已经比 UE 的 52 B/child 更密（32 B/child），且子节点连续，BFS 友好——保持 4-wide 即可。

### 4.3 UV 任意范围量化：20-bit 自定义浮点（绝不用 UNORM16）

#### 4.3.1 常量

```c
// Engine/Shaders/Shared/NaniteDefinitions.h:160-178
#define NANITE_UV_FLOAT_NUM_EXPONENT_BITS   5
#define NANITE_UV_FLOAT_MAX_MANTISSA_BITS   14
#define NANITE_UV_FLOAT_NUM_MANTISSA_BITS   14
#define NANITE_UV_FLOAT_MAX_BITS            (1 + 5 + 14)      // = 20 bit/分量
#define NANITE_MAX_TEXCOORD_COMPONENT_BITS  NANITE_UV_FLOAT_MAX_BITS
```

#### 4.3.2 编码（`NaniteEncode.cpp:1186-1229`）

```cpp
// 【等价重写】原码见 NaniteEncode.cpp:1186-1229；此处保留位运算语义与顺序，变量命名为可读版
// 目标：编码后的 uint 与原 float 同序（单调），从而可在簇内直接 min/max
const uint32 SignBitPosition = 5 + 14;                       // 19
uint32 u = BitCast<uint32>(Value);
uint32 absu = u & 0x7FFFFFFF;

uint32 Result;
if (absu < 0x3F800000)                                       // |v| < 1.0
{
    // [0,1) 走 denormal：等价于 14-bit 定点，精度均匀
    Result = (uint32)((double)abs(Value) * (1 << 14) + 0.5); // round-to-nearest
}
else
{
    // normal：把 IEEE 的 23-bit 尾数截到 14 bit（带 round-to-nearest 偏置），并限幅
    Result = min((absu - 0x3F000000 + (1 << (23 - 14 - 1))) >> (23 - 14),
                 (1u << 19) - 1u);
}
const uint32 SignMask = (1u << 19) - (u >> 31);              // 正：0x80000-0=0x80000；负：0x80000-1
Result ^= SignMask;                                          // 负值取反 ⇒ 全码空间按 uint 单调
```

**单调性证明（直觉版）**：`|v|<1` 时 `Result = round(v*2^14)` 随 `v` 单调；`|v|>=1` 时 `0x3F000000` 是 `0.5f` 的位模式，`(bits-0x3F000000)>>9` 恰好是按指数+尾数高位排序的整数，也单调。符号位反向（正 1 / 负 0）使**负数整体落在低半区、正数落在高半区**，且同一量级的负值越负码越小。于是"uint 比较 = float 比较"。

#### 4.3.3 解码（`NaniteEncode.cpp:1150-1161`，GPU 侧 `NaniteAttributeDecode.ush:142-160`）

```hlsl
// 【等价重写】GPU 侧原码见 NaniteAttributeDecode.ush:142-160
float DecodeUVFloat(uint Encoded, uint NumMantissaBits)
{
    const uint Mask = BitFieldMaskU32(5 + NumMantissaBits, 0);
    const bool bNeg = (Encoded <= Mask);
    const uint EM   = (bNeg ? ~Encoded : Encoded) & Mask;
    float Result = asfloat(0x3F000000u + (EM << (23 - NumMantissaBits)));
    Result = min(Result * 2.0f - 1.0f, Result);   // e==0 的 denormal 从 [0.5,1) 拉伸到 [0,1)
    return bNeg ? -Result : Result;
}
```

- `0x3F000000 = 0.5f` 是基址：`EM=0` 时得到 `0.5`，指数域为 0 的码落在 `[0.5,1)`，`min(2r-1, r)` 只对这一段生效，把它压成 `[0,1)`；`EM` 增大时指数域 ≥1，`2r-1 > r`，`min` 取 `r`。
- 严格 round-to-nearest 由 `VerifyUVFloatEncoding`（`NaniteEncode.cpp:1163-1184`）断言：**相邻码点不会比当前码点更接近原值**。这条自检应作为 Maho 的单测（`DO_GUARD_SLOW` 下才跑，可固化到调试构建）。

#### 4.3.4 簇内范围压缩（把 40 bit/UV 降到几 bit）

```cpp
// NaniteEncode.cpp:1540-1567
for (vert) { EncodedU = EncodeUVFloat(UV.x, 14); UVMin = min(UVMin, EncodedU); UVMax = max(...); }
UVInfo.Min       = UVMin;                                  // 27-bit 整数基准
UVInfo.NumBits.X = FMath::CeilLogTwo(UVMax.x - UVMin.x + 1u);
UVInfo.NumBits.Y = FMath::CeilLogTwo(UVMax.y - UVMin.y + 1u);
Info.BitsPerAttribute += NumBits.X + NumBits.Y;
```

写入时 `Encoded -= Min` 并 `check(Encoded < (1u << NumBits))`（`1811-1843`）。**没有这一步，20 bit 只能省 2 倍；有了它，一个 UV 通道常常只剩 2~6 bit。**

#### 4.3.5 为什么 UNORM16 不行（对 Maho 的直接警告）

| 需求 | UNORM16 | 20-bit 浮点 |
|---|---|---|
| UV ∈ [0,1] | 16 bit 均匀，够用 | 14 bit 均匀（略差） |
| UV ∈ [0,1000]（平铺） | **截断/失去精度**（1/65535 × 1000 粒度 = 0.015） | 相对精度 `2^-14 ≈ 6e-5`，绝对误差 0.06 @1000 |
| UV ∈ [-3.7, 0]（镜像/负值） | **无法表达** | 符号位 + 单调码，可表达 |
| 簇内 `min/max` 压缩 | 可以做，但先截断 | 可以做，且不丢大范围 |
| 与 float 同序 | 否（分段） | **是** |

Maho 现状：位置是 `UNORM16`（`IGPUDriven.h:139-150`，注释明确"FP16 被否是因为 20 m 网格上会丢厘米"）。这个选择对**位置**是合理的（每网格 AABB 内 0.3 mm）。但**UV 不能照抄这个思路**：UV 的范围由美术/程序化决定，不是"网格 AABB 内"。若 NanoMesh 已有 UV 流，必须按 UE 的 20-bit 浮点或至少 `float16 + 每簇范围` 处理。

### 4.4 NormalCone 背面剔除

#### 4.4.1 先说实话：UE 5.6 没有簇级 NormalCone 剔除

- 背面剔除是**逐三角形**的：`NaniteRasterizer.ush:25-52` 用 `DetXY >= 0` 判 `bBackFace`，`bBackFaceCull` 时直接判无效。
- cone 只出现在**位移包围盒扩张**：`NaniteSplit.usf:22-37` 的 `DisplaceBounds(ConeCenter, ConeCos, ...)`，用 `A(±)B = A·B ∓ √(1-A²)·√(1-B²)` 把位移量按锥角投影到三个轴上。
- 因此"Maho 的 NM-10 是 UE 没有的增量"，不是移植。但它可以（也应该）复用 UE 的 cone 代数。

#### 4.4.2 判据（可证明保守）

设簇内所有三角形法线落在一个以单位向量 `A` 为轴、半角 `α` 的锥内（`α ∈ [0, π/2]`），相机到簇的方向 `v̂` 从簇指向眼睛。令 `β = angle(A, v̂)`。

- 锥内任一法线 `n` 与 `v̂` 的最大夹角是 `max(0, β - α)`（当 `β ≥ α`）。
- 全部背面 ⇔ `max_n dot(n, v̂) < 0` ⇔ `cos(β - α) < 0` ⇔ `β - α > 90°` ⇔ `β > 90° + α`。
- 即 **`dot(A, v̂) < -sin(α)`** 时整簇背面，可剔除。

```hlsl
// Maho 可直接用的形式（等价于上式的点积化）
float ConeSin = sqrt(max(0.0, 1.0 - ConeCos * ConeCos));   // sin(α)，ConeCos = cos(α)
if (dot(ConeAxis, normalize(Eye - ClusterCenter)) < -ConeSin) discard;  // 或 cull
```

#### 4.4.3 两条安全条件（缺一就会闪）

1. **锥必须保守**：`α` 必须是簇内**所有**三角形法线的最大偏角。构建期若有简化/合并，锥要重新求（按面积或按最坏角）。宁大勿小。
2. **相机在包围球外**：若 `|Eye - C| <= R`，`v̂` 在簇内不同顶点上方向不同，单方向判据不再成立——**直接跳过该剔除**。这条与 Maho 现有 `SpherePassesFrustum` 对 `Radius<=0` 的处理哲学一致（退化包围体关闭剔除，`NanoMeshHierarchy.h:709-725`）。

#### 4.4.4 与 LOD/流式的交互

- 背面剔除**只能省光栅**，不能省"可见簇"计数；若把被剔除的簇计入 `VisibleClusters`，会浪费可见簇预算。建议单独计数（Maho 已有 `BackFaceCulledClusters`，`IGPUDriven.h:596, 604`）。
- 与双面材质互斥：`TwoSided` 材质的簇必须跳过 cone 剔除（Maho 的 bucket 里已有 `TwoSided`，`IGPUDriven.h:579-583`）。

### 4.5 QueueState 的原子并发推进（含"为什么永远不会死锁"）

#### 4.5.1 协议

```text
生产者（InstanceCull / NodeCull 的每个 lane）:
  slot = WaveInterlockedAddScalar_(NodeWriteOffset, 1)     // wave 聚合，每 wave 一次原子
  if (slot < MaxNodes) StoreCandidateNode(slot, record)
  if (GroupIndex == 0) InterlockedAdd(NodeCount, GroupNumCandidateNodes)   // 先加

消费者（NodeCull 的一个 group）:
  batchStart = InterlockedAdd(NodeReadOffset, 16)          // 每次领 16 个节点
  if (batchStart >= MaxNodes) { 永久放弃节点; }
  ready = firstbitlow(~NodeReadyMask)                       // 只消费连续就绪前缀
  处理后: NodeCount -= BatchSize                            // 后减
```

#### 4.5.2 三条终止性论证

| 断言 | 论证 |
|---|---|
| **不会提前退出** | `NodeCount` 在子节点写入**之前**加、在批处理**之后**减 ⇒ 任何时刻 `NodeCount ≥` 真实未完成数 ⇒ `NodeCount==0` 必然意味着树已走完。 |
| **不会无限循环** | 三个出口都是**单调**的：`NodeReadOffset` 只增（且 `>= MaxNodes` 后永久放弃）、`ClusterBatchReadOffset` 只增（且 `>= MaxClusterBatches` 后 break）、`bProcessNodes` 只从 true 变 false。没有"等别人写"的循环。 |
| **不会死等** | 生产者从不等待：抢不到槽位就丢弃（`if (slot < Max)`）。消费者也从不等待：没就绪就换簇批。**整条链上没有任何 `while (未就绪) {}`** —— 这是它能在 Vulkan 上跑的根因。 |

#### 4.5.3 对 Maho 的裁决

UE 的持久线程路径把"跨工作组的生产者/消费者"压进一个 dispatch，依赖 `globallycoherent` + 调度器前进性。**Maho 不应照搬**（§5.1）。可照搬的是**协议本身**：

- 双计数器（`WriteOffset` 抢槽 + `Count` 未完成数）在**单工作组内**完全成立，不需要跨组可见性；
- 双缓冲间接参数（§4.6.6）在任何路径都需要；
- "先加后减"的顺序与 `DeviceMemoryBarrier` 的位置必须原样保留。

### 4.6 其他高价值算法（挑最值得抄的）

#### 4.6.1 八面体法线编码 + 精确邻码点搜索（`NaniteEncode.cpp:455-593`）

```cpp
// 编码（:455-468）：L1 归一 → 折叠到 z>=0 半球 → 量化
AbsN = abs(N); N /= (AbsN.x + AbsN.y + AbsN.z);
if (N.z < 0) { N.x = (N.x >= 0) ? 1-abs(N.y) : abs(N.y)-1;  N.y = (N.y >= 0) ? 1-abs(N.x) : abs(N.x)-1; }
// 量化（:470-480）：Scale = 0.5*(2^b-1); Bias = 0.5*(2^b-1)+0.5;  clamp(int(c*Scale+Bias), 0, max)
// 解码（:482-493）：fx = x*2/max-1; fz = 1-|fx|-|fy|; t = clamp(-fz,0,1); fx += sign(fx)?-t:t;
// 打包（:576-593）：(Y << bits) | X
```

`OctahedronEncodePrecise`（`:539-574`）在量化后**穷举 4 个邻居码点**，取代价 `Error = |1 - dot(RN, N)|` 最小者。这是"最接近码点"而非"最近舍入"，在法线精度上肉眼可见。Maho 若已有 SNORM16 八面体（`IGPUDriven.h:152-157`），可把 15-bit 精确搜索作为可选高质量档。

#### 4.6.2 `ShortestWrap`：N-bit 环形最短增量（`NaniteEncode.cpp:1610-1625`）

```cpp
uint32 ShortestWrap(uint32 Value, uint32 NumBits) {
    return (Value << (32 - NumBits)) >> (32 - NumBits);   // 依赖算术右移做符号扩展
}
```

用于切线角度/法线/UV 的增量编码：保证 delta 总落在 `[-2^(N-1), 2^(N-1)-1]`。**N=0 必须特判**（否则移位 UB）。

#### 4.6.3 ZigZag + 三字节平面流（`NaniteEncode.cpp:1845-1866`）

```cpp
auto WriteZigZagDelta = [&](int32 Delta, uint32 NumBytes) {
    uint32 V = EncodeZigZag(Delta);
    if (NumBytes >= 3) HighByteStream.Add((V >> 16) & 0xFF);
    if (NumBytes >= 2) MidByteStream .Add((V >>  8) & 0xFF);
    if (NumBytes >= 1) LowByteStream .Add( V        & 0xFF);
};
```

把"逐顶点的 3 字节交错"改成"三条平面流"，解压时可以 `uint3` 一次取 3 个分量、SIMD 友好。Maho 的 `NanoMeshCodec.h` 若还是 AoS 交错，这是最划算的一次重排。

#### 4.6.4 HZB：`firstbithigh` 选 mip + 4×4 min（`NaniteHZBCull.ush:40-69, 135-201`）

```hlsl
uint MipLevelForRect(uint4 Rect, ...) { return firstbithigh(max(Rect.z - Rect.x, Rect.w - Rect.y)); }
// 注释解释：GCN 上 firstbithigh 是全速率指令，log2 不是
float MinDepth = GatherLODRed(HZB, ..., 4);          // 4×4 footprint 取最小（最远）
return Rect.Depth >= MinDepth;                        // reverse-Z：深度更大 = 更近
```

**reverse-Z 下"更远"= 更小的深度值**，所以取 `min`；写成 `max` 会把遮挡物后面的一切判为可见（overdraw）或反过来（漏画）。Maho 的 `Hzb.h` + `OccludedByPyramid` 已是同一套，注意保持 `ceil` 编码近深度（`GPUDrivenShaders.h:974-977` 的 NM-14 注释）。

#### 4.6.5 全局裁剪面：`bNeedsClipping` 的副作用（`NaniteCullingCommon.ush:200-231` `[★]`）

```hlsl
const float4 PlaneLocal = mul(LocalToTranslatedWorld, View.TranslatedGlobalClipPlane); // 世界裁剪面 → 局部空间（UE 原注释：multiply by inverse transpose）
const float3 ScaledExtents = LocalBoxExtent * NonUniformScale.xyz;
const float ExtentAlongPlaneN = dot(abs(ScaledExtents * PlaneLocal.xyz), 1.0f);
const float CenterDist = dot(PlaneLocal, float4(LocalBoxCenter, 1.0f));
if (CenterDist < -ExtentAlongPlaneN) bIsVisible = false;        // 完全在外
else if (CenterDist < ExtentAlongPlaneN) bNeedsClipping = true;  // 跨越 ⇒ 必须走 HW 光栅
```

**关键副作用**：`bNeedsClipping` 会强制该簇走 HW 光栅（`NaniteClusterCulling.usf:775`），因为 SW 光栅不做近平面裁剪。Maho 的 SW 光栅若也不裁剪，必须复刻这条"跨越即 HW"的规则，否则近平面处出现破面。

#### 4.6.6 双缓冲间接参数（`NaniteCullRaster.cpp:4185, 4272-4291` `[★]`）

```cpp
// 注释原文：Ping-pong between two sets of indirect args to get around that indirect args resource state is read-only.
NodeCullArgs0/1 = CreateIndirectDesc((NANITE_MAX_CLUSTER_HIERARCHY_DEPTH + 1) * NANITE_NODE_CULLING_ARG_COUNT);
for (NodeLevel ...) AddPass(..., (NodeLevel&1)?Args1:Args0, (NodeLevel&1)?Args0:Args1, ...);
```

每层 8 dword（5 有效 + 3 padding，为满足 `PLATFORM_DISPATCH_INDIRECT_ARGUMENT_BOUNDARY_SIZE`）。**Vulkan 上同样成立**：间接参数缓冲被 `vkCmdDispatchIndirect` 读时不能同时被 compute 写，必须两份轮换或加执行依赖。

#### 4.6.7 批计数（64 簇/批）与"以批为粒度"的调度（`NaniteCulling.ush:188-221`）

比逐簇间接派发便宜一个量级：光栅侧按批取 64 个簇，批内用 `gl_LocalInvocationIndex` 展开。Maho 的 64 线程组天然对齐，直接可用。

---

## 五、工业避坑与边界条件

### 5.1 Vulkan / 非 forward-progress：为什么必须放弃"等 Persistent Loop"

**UE 自己的证据**：

```cpp
// NaniteCullRaster.cpp:334-340  [★]
TEXT("Perform node and cluster culling in one combined kernel using persistent threads.")
TEXT("It doesn't scale threads with GPU size and relies on scheduler behavior, so it is not recommended for non-fixed hardware platforms."),
0  // ← 默认关闭
```

**为什么在 Vulkan 上是真风险**：

1. Vulkan 规范**不保证**多个 workgroup 之间能同时驻留（`VK_KHR_...` 没有 forward-progress 保证）。持久线程内核的活性依赖"所有组最终都会被调度"，而硬件可能先把 1440 个组塞满、其余排队——如果先驻留的组在**等**后面组写入的队列项，就是死锁。
2. UE 用 `GRHIPersistentThreadGroupCount` 这个**硬编码猜测值**（Vulkan/D3D12/D3D11 = 1440，Metal = 1024）来"恰好填满"GPU。换一张卡就失配：组太少 ⇒ 占用率低；组太多 ⇒ 后面的组永远不被调度，而前面的组在等它们。
3. 死锁的表现是 **TDR / device lost**，在驱动里不可调试，只能靠"别这么写"避免。

**两条安全替代（都已在工业中验证）**：

#### 方案 A：有界多级 BFS（UE 默认路径，推荐）

```text
for (Level = 0; Level < MaxLevels; ++Level)          // MaxLevels <= 14，硬界
    DispatchIndirect(NodeCullArgs[Level & 1]);        // 每组 16 节点 × 4 child
Dispatch(ClusterCull);                                // 一次
```

- **活性显然**：每个 dispatch 内部没有跨组依赖，组之间不等待。层与层之间只需要"执行顺序 + 内存可见性"：执行顺序由 `vkCmdDispatch` 的提交顺序保证，内存可见性由层间的 UAV barrier（D3D12 的 `UAVBarrier` / Vulkan 的 `VkBufferMemoryBarrier` 或 `vkCmdPipelineBarrier`）保证——**这正是 RDG 自动插入的那一个 barrier**。
- **代价**：14 次 dispatch 的固定开销（约十几微秒），换来零死锁风险与可预测性。
- **提前收敛**：某层 `NumGroups == 0` 时跳过后面的层（`NodeCount == 0` 或 `NodeWriteOffset == 0`）。

#### 方案 B：固定步数 Ping-Pong 队列（无跨组依赖的"伪持久"）

```text
for (Step = 0; Step < K; ++Step)                      // K 固定（如 32），不依赖运行时状态
    Dispatch(PingPong[Step & 1]);                     // 每步只读上一步的队列、写下一步的队列
// 若第 K 步仍有剩余：标记 overflow，保守兜底（把剩余子树/资产全部标为候选）
```

- 没有"等待"，只有"迭代"；K 用尽就**降级**而不是挂起。
- 适合 Maho 现有的"per-instance workgroup BFS"升级版：组内 BFS + 跨组步进。

#### 明确禁止

```text
❌ while (NodeCount > 0) { if (mySlot has work) process(); }        // 跨组自旋
❌ 依赖 "所有 workgroup 同时驻留" 的任何算法
❌ 用 GRHIPersistentThreadGroupCount 这类硬编码猜测值做占用率假设
```

### 5.2 队列上限与越界（六个具体检查点）

| # | 检查 | 位置 | 不做会怎样 |
|---|---|---|---|
| 1 | 实例推根节点前 `if (NodeOffset < MaxNodes)` | `NaniteInstanceCulling.usf:479` | 越界写坏 batch 段 |
| 2 | 子节点推入前 `if (CandidateNodesOffset < MaxNodes)` | `NaniteHierarchyTraversal.ush:120` | 同上 |
| 3 | 叶带推簇时 `EndIndex = min(off+Num, MaxCandidateClusters)` | `:149` | 越过 post 段起点 |
| 4 | 派发前 `min(ClusterWriteOffset, MaxCandidateClusters)` | `NaniteClusterCulling.usf:1029-1036` | 派发越界组，读垃圾 |
| 5 | 可见簇写前 `if (O < MaxVisibleClusters)` | `:639, 654` | 写穿到别的缓冲 |
| 6 | 批索引 `checkSlow(BatchIndex < GetMaxClusterBatches())` | `NaniteCulling.ush:190-202` | 批计数写到节点段 |

**调试期断言是值得的**：`checkSlow` 在 shipping 关闭、在 dev 打开，把"静默破坏"变成"立刻崩"。

### 5.3 屏栅与可见性：四个必须按顺序发生的事

1. 数据写完 → `DeviceMemoryBarrier` → 才报数（批计数/`NodeCount`）。
2. 报数 → 消费方读之前，要有执行依赖（RDG 的 pass 依赖 / Vulkan 的 barrier + event）。
3. `globallycoherent` 只解决**可见性**，不解决**顺序**；顺序靠 barrier。
4. 反向不成立：先报数再写数据 = 消费者读到半成品 ⇒ **随机缺块**（最难查的一类 bug）。

### 5.4 UV / 量化的边界条件

| 边界 | 规则 | 出处 |
|---|---|---|
| NaN / Inf | **上游必须先清洗**，编码器只 `check(IsFinite)` | `NaniteEncode.cpp:1165` |
| UV 通道位偏移 | 每通道 8 bit，总和必须 `< 256` | `NaniteEncode.cpp:919-927` |
| 位置量化位宽 | 每轴 `ceilLog2(range+1) <= 21`（`21*3=63 < 64`） | `NaniteDefinitions.h:169` |
| 全局精度回退 | 超范围时 `QuantizationScale *= 0.5; Precision--`，**最多 100 次**并 `check` | `NaniteEncode.cpp:1078` |
| 自动精度下限 | `AUTO_MIN_PRECISION = 4`（1/16 cm） | `NaniteEncode.cpp:1044-1045` |
| 精度可表示域 | `[-20, 43]`（6 bit + 偏置） | `NaniteDefinitions.h:166-167` |
| 切线空间塌陷 | `if (TangentX.SquaredLength() > 1e-8f)` 否则复用前一个 | `NaniteEncode.cpp:1936-1937` |
| 坐标上界 | `1e12`，注释"x³ 也能装进 float" | `NaniteDefinitions.h:157` |
| 簇三角形上限 | 128（决定 HW 384 顶点） | `NaniteDefinitions.h:23-30` |

### 5.5 包围体单调性与蒙皮

- **父子包围盒必须单调**（子 ⊂ 父），否则节点级拒绝会切掉本应可见的簇。UE 的蒙皮 hack 直接承认了这一点：

```hlsl
// NaniteClusterCulling.usf:186-202
// "Set the cluster bounds ... equal to the skinned instance local bounds ... This satisfies the constraint that all
//  clusters in a node hierarchy have bounds fully enclosed in the parent bounds (monotonic)."
Bounds.BoxExtent = InstanceData.LocalBoundsExtent;
Bounds.BoxCenter = InstanceData.LocalBoundsCenter;
// 注意：不动 Bounds.Sphere（不动球才不破坏 LOD 抽稀）
```

- **包围球与包围盒可以不一致**：球用于 LOD，盒用于裁剪面/VSM。改盒不改球是刻意为之（`:193-195`）。Maho 的 `NanoMeshHierarchy.h` 用同一个 `Bounds` 球做全部判定，若要接蒙皮/位移，必须把"球（LOD）"与"盒（裁剪）"拆开。
- **`MeshMinDeformScale` 必须父子一致**（`NaniteCullingCommon.ush:32-39`），`NodeMaxDeformScale` 可以逐节点——前者影响可见性判定，后者只影响 HW/SW 分类。

### 5.6 缓冲复用与清零契约

- 持久路径"只初始化一次"依赖消费者把记录**还原成哨兵**（`0xFFFFFFFF` 或 0）：`NaniteCullRaster.cpp:6346-6356` 注释 + `NaniteHierarchyTraversal.ush:309-313`、`:202-205`。漏清 ⇒ 下一帧读到上一帧的脏节点 ⇒ 随机重复/丢簇。
- 非持久路径必须每帧释放旧缓冲（`6361`），否则与持久模式切换时出现"上一帧的队列还在"。

### 5.7 平台与间接参数

| 坑 | 事实 | 对策 |
|---|---|---|
| 间接参数只读 | 部分 RHI 把 indirect args 视为只读资源 | 双缓冲 ping-pong（§4.6.6） |
| 参数对齐 | 每层 8 dword（5 有效 + 3 padding） | 照抄 `NANITE_NODE_CULLING_ARG_COUNT = 8` |
| `break` 不是 `return` | FXC 对持久内核的 `return` 报错 | 统一循环用 `break`（`NaniteHierarchyTraversal.ush:334, 345`） |
| HW 路径顶点数 | 固定 `128*3 = 384`/实例 | 改簇大小必须同步改 VS 分支（`NaniteDataDecode.ush:1097`） |
| VSM | HZB 带页掩码/接收者掩码，"缓存为静态"的几何不能用动态 HZB | 复刻 `bIsStaticGeometry` 判定（`NaniteCullingCommon.ush:120-131, 466-467`） |
| wave 假设 | 无 wave 平台退化为逐 lane 原子 | `COMPILER_SUPPORTS_WAVE_VOTE` 分支 |

### 5.8 性能与预算

- **超时预算时降精度，不丢帧**：`PixelsPerEdgeScaling` 把 `MaxPixelsPerEdge` 放大（`NaniteCullRaster.cpp:343-347`）。Maho 的 `LodErrorThreshold` 已有等价语义（`IGPUDriven.h:821-824`），可接同一条动态缩放。
- **大页矩形**：`LargePageRectThreshold = 128`，单簇跨过多页是 VSM 的性能陷阱指标，不是正确性问题。
- **两 pass 的收益**：主 pass 用上一帧 HZB 已经能剔掉大部分；post pass 只处理"上一帧被遮挡"的小列表（`OccludedInstances`），成本与"新露出的物体数"成正比。

### 5.9 症状 → 根因 → 对策 速查

| 症状 | 最可能根因 | 对策 |
|---|---|---|
| 物体**局部消失**（整块、边界锐利） | 节点队列满，整棵子树被丢 | 调大 `MaxNodes`；看 `PeakNodes` 日志 |
| **细碎空洞**（边缘簇缺失） | 候选簇队列裁剪 / 主 post 相向分配撞车 | 调大 `MaxCandidateClusters`；检查双端边界 |
| **黑楔形**（一半物体没了） | 父节点判"可剪"、子簇判"该画"（误差不一致） | 检查 `ParentMax = max(children)` 与 `MeshMinDeformScale` 父子一致 |
| **随机缺块**（每帧位置不同） | 数据写与报数之间缺 `DeviceMemoryBarrier` | 复刻 §5.3 顺序 |
| **偶发 TDR / device lost** | 跨组自旋 / 持久线程死锁 | 改有界 BFS（§5.1） |
| **近平面破面** | 跨越裁剪面的簇走了 SW 光栅 | `bNeedsClipping ⇒ HW`（§4.6.5） |
| **远距离闪烁** | 投影公式漏了近平面切球修正 | 用完整 `GetProjectedEdgeScales`（§4.1） |
| **UV 拉伸/接缝** | UNORM16 截断大范围 UV | 20-bit 浮点 + 每簇范围（§4.3） |
| **帧率随镜头俯仰抖动** | 可见簇数溢出被裁，或 HZB 用了错误 mip | 看 `PeakVisibleClusters`；检查 `firstbithigh` |
| **CI 哈希不稳定** | 依赖了 GPU 原子序 | 见 §6.7 的确定性分层 |

---

## 六、对 Maho 的精准落地裁剪建议

### 6.1 现状盘点（全部为 Maho 源码事实）

| 资产 | 现状 | 代码事实 |
|---|---|---|
| 层级 | **4-wide BVH，128 B 节点，BFS 展平，子节点连续** | `INanoMesh.h:630-680`；`offsets` 静态断言 `:969-980`；`NanoMeshHierarchy.h:29-36` 明确记录了对 UE 的三处偏离 |
| 节点表构建 | 离线 + 注册期双份（header-only、零链接） | `NanoMeshHierarchy.h:5-12`；`GetHierarchyNodeBytes` `:924-933` |
| 节点遍历 | **per-instance workgroup BFS**，512 项 groupshared 环 + 96 次迭代上限 + 溢出保守兜底 | `GPUDrivenShaders.h:3140-3152, 3216-3221, 3232-3257, 3326-3462` |
| 候选掩码 | `(实例 × 区间)` 位图，放进命令缓冲尾部，**上限 8 MiB** | `GPUDrivenModule.cpp:5653-5659`；`GPUDrivenInternal.h:616` |
| 实例表 | 112 B/实例，上限 `1<<21` | `IGPUDriven.h:134`；`GPUDrivenShaders.h:3159-3165` |
| 区间表 | 96 B/区间，上限 131072 | `IGPUDriven.h:129`；`GPUDrivenShaders.h:3167-3175` |
| NanoMesh 展开 | **一簇一区间、一簇一实例** | `IGPUDriven.h:511-537, 1220-1256`；`AppendNanoMeshInstances` |
| 簇剔除 | 平面路径：1 线程/实例，LOD cut + cone + HZB | `GPUDrivenShaders.h:864-998, 942-957` |
| 绘制 | 4 个 bucket，每 bucket 一次 `DrawIndexedIndirectCount` | `IGPUDriven.h:583-614`；`GPUDrivenModule.cpp:3175-3179, 6833` |
| 遮挡 | 单 HZB + 延迟队列（instance 级）phase 2 | `IGPUDriven.h:585-604`；`GPUDrivenShaders.h:959-998` |
| 页流式 | 根页常驻 + 流式页，`Range.Range.w & 2` 表示缺页 | `GPUDrivenShaders.h:900-905`；`IGPUDriven.h:1277-1300` |

**一句话总结现状**：Maho 已经有"正确的节点层"和"正确的绘制层"，但中间夹着一次**CPU 侧的簇实例化**，以及一张**与实例数×区间数成正比的掩码**。这两者是同一个架构错误的两个面。

### 6.2 差距矩阵

| 能力 | UE 5.6 | Maho 现状 | 差距性质 |
|---|---|---|---|
| 实例语义 | 1 Object = 1 Instance（8 B 记录） | 1 Cluster = 1 Instance（112 B 记录） | **架构级** |
| 候选队列 | 节点 8/12 B、簇 8 B，容量独立 | 无队列；只有位掩码 | **缺失** |
| 节点遍历 | 层同步 BFS（14 层，跨实例全局队列） | per-instance workgroup BFS（组内队列） | 形态不同，各有取舍 |
| 簇剔除粒度 | 候选簇队列 → 1 线程/簇 | 1 线程/实例（= 1 簇） | 等价，但输入来源不同 |
| 可见簇输出 | 12 B 记录 + 双端分配 + SW/HW 计数 | 无（直接写 bucket 命令） | **缺失** |
| 节点记录 | 208 B / 4 child（DFS） | 128 B / node（BFS，子连续） | **Maho 更优** |
| 误差窗口 | 单边（`MaxParent`） | 单边（`ParentError`） | 一致 |
| 溢出策略 | 丢弃 + 钳制 + 峰值反馈 | 掩码超限 ⇒ 关闭层级；bucket 溢出 ⇒ 计数 + 报告 | 部分具备 |
| 确定性 | 集合级（原子序不定） | 掩码法天然无原子序 | Maho 更强，需保护 |

### 6.3 三个方案与裁决

| 方案 | 做法 | 优点 | 致命问题 | 裁决 |
|---|---|---|---|---|
| **A. 维持现状** | CPU 摊平 + 掩码门控 | 零改动 | 掩码 8 MiB 上限导致大场景**降级**（层级 + SW 光栅同时关闭）；2^21 实例上限；每帧 GB 级上传 | ❌ 只可作为小场景回退路径 |
| **B. 1 Object = 1 Instance + 有界层同步 BFS（UE 默认路径）** | 节点队列 → 候选簇队列 → 可见簇 → 簇级 MDI | 与 UE 同构、可预测、零死锁、内存与屏幕规模挂钩 | 需要重写绘制路径（簇级而非实例级）；需要新队列与计数 | ✅ **推荐** |
| **C. 持久线程单内核** | 照搬 UE 的 `PersistentThreadsCulling` | dispatch 次数最少 | Vulkan 无 forward-progress 保证；依赖调度器；UE 自己默认关闭 | ❌ 明确禁止 |

### 6.4 推荐方案 B 的五个里程碑

> **贯穿全部里程碑的验收红线**：① 与旧路径**逐像素一致**（回归场景 image diff = 0）；② 无新增 TDR/validation error；③ 溢出必须可观测（计数器 + 日志）；④ 关闭新路径时行为与今天完全一致（cvar 门控）。

**M1 数据面：把"簇实例"从 CPU 拿出来**

- 新增 `FNanoObjectDesc`（1 个对象 = 1 条实例记录）：`{ Model, Tint, BoundsCenter, BoundsRadius, MeshId(handle), Bucket, MaterialId, UserData }`，**保持 112 B 布局不变**（复用 `FGPUDrivenInstanceGpu`；`RangeIndex` 改为指向 **NanoMesh handle** 而非单个簇区间）。`MaxScale = max(length(Model[0].xyz), …)` 继续在着色器里现算（`GPUDrivenShaders.h:3320-3321`），不新增字段——若后续想省这 3 次 `length`，再复用 `Meta` 的未用分量，那是微优化、不要和本里程碑混做。
- 新增 `FCandidateNode`（8 B）：`{ InstanceId:21 | Flags:6 | 保留:5, ViewId:4 | NodeIndex:22 | 保留:6 }`（22 bit ⇒ 节点池上限 4M，与 §6.6 对齐）。
- 新增 `FCandidateCluster`（8 B）：`{ InstanceId:21 | ViewId:4 | Flags:7, AssetSlot:8 | ClusterIndex:24 }`（24 bit ⇒ 全局簇表上限 16M；若资产更多，改成 `AssetSlot:6 | ClusterIndex:26`）。
- 新增 `FVisibleCluster`（**16 B**，4 dword 对齐）：`{ InstanceId, ViewId, Flags, AssetSlot }`、`{ ClusterIndex }`、`{ RangeIndex }`、`{ PoolOffsetOrReserved }`。
- 移除 `(instance × range)` 掩码与 `MaskWords = instances * ranges` 的分配（`GPUDrivenModule.cpp:5653`），改为上面的队列 + 固定容量。
- **验收**：`AppendNanoMeshInstances` 在 NanoMesh 路径上不再被调用；实例数与对象数相等；`MeshRanges` 仍是 1 区间/簇（供光栅取池窗口），但不再参与剔除。

**M2 节点层：有界层同步 BFS（替代 per-instance workgroup 的容量悬崖）**

- 保留 NanoMesh 的 128 B 节点表（子节点连续 ⇒ 一次 `Load` 取 4 个 child 的球），但**遍历驱动改为跨实例的节点队列 + 每层一次 dispatch**：
  ```text
  for (Level = 0; Level < 14; ++Level)
      DispatchIndirect(NodeArgs[Level & 1], groups = ceil(min(NodeWriteOffset, MaxNodes)/16));
  ```
- 每组 16 节点 × 4 child，与 UE 的 `NANITE_MAX_BVH_NODES_PER_GROUP` 对齐；层内无跨组依赖。
- 溢出：`if (slot < MaxNodes)` 才写；否则**丢弃并计数**（UE 语义）。**不要**沿用"溢出就把整资产所有簇标为候选"——那是 per-instance BFS 的兜底，全局队列下会导致候选簇爆炸。
- **验收**：14 层内必然收敛（`NodeCount` 单调）；`PeakNodes` 与 `MaxNodes` 的比值在目标场景下 < 0.8；与 M1 前的可见集合一致。

**M3 簇层：候选簇 → 精确剔除 → 可见簇（双端）**

- `Dispatch(ceil(N/64))`，1 lane/候选簇；复用现有 `PassesClusterLodCut` / `GDPassesNormalCone` / `OccludedByPyramid`（`GPUDrivenShaders.h:942-998`），只把输入从"实例记录"换成"候选簇 + 实例表间接取"。
- 输出：SW 从 0 向上、HW 从 `Max-1` 向下；两个独立计数器（复用现有 `uCounts[0..3]` 的语义，新增 cluster 计数槽）。
- 收尾：`[numthreads(1,1,1)]` 的 `CalculateSafeRasterizerArgs` 做 SW/HW 互裁 + 写间接参数（照抄 UE）。
- **验收**：可见簇数 == 旧路径可见实例数（同一相机）；越界写 0 次（validation layer）。

**M4 绘制层：簇级 MDI（这是唯一"必须改 RHI 用法"的地方）**

三条可行路线，按推荐度排序：

1. **UE 同构（推荐）**：非索引、每实例固定 `N = 384` 顶点，VS 用 `gl_InstanceIndex` 查 `VisibleCluster` → 取该簇的索引位流 / 池窗口，解出顶点。一次 `vkCmdDrawIndirect`（`vertexCount = 384, instanceCount = N_visible`），**没有 index buffer 参与绘制**，但 VS 内部仍读索引流。
   - 优点：与 UE 完全同构，实例数 = 可见簇数，天然支持 SW/HW 双路。
   - 代价：Maho 的顶点池是"区间 + 索引"，需要新增"按簇取索引"的 BDA 读取路径。
2. **Multi-draw**：`vkCmdDrawIndexedMultiCountIndirect`（若设备/扩展可用）+ 每簇一个 `VkDrawIndexedIndirectCommand`（`firstIndex/indexCount/vertexOffset` 各自不同）。
   - 优点：保留索引绘制，几何最省。
   - 代价：依赖扩展；每簇一条命令 = 每帧 1M 条 × 20 B = 20 MB 命令流；驱动侧开销不确定。
3. **保留实例级 MDI + 每实例一次间接展开**（过渡方案）：GPU 侧把 `VisibleCluster` 展开成"绘制实例"，仍是 1 实例/簇，但**不再经过 CPU**。
   - 优点：改动最小，先解决 CPU 摊平。
   - 代价：展开后的记录仍在显存里，未根治；上限仍在。

**裁决**：M4 采用路线 1 作为目标形态，路线 3 作为 M1~M3 期间的过渡（保证每一步都能出图）。

**M5 两 pass 遮挡 + 多视图**

- 主 pass 用上一帧 HZB（Maho 已有 `PreviousHzbGraph`，`GPUDrivenModule.cpp:6472`），post pass 用当前帧；被遮挡的**对象**（不是簇）进 `OccludedObjects` 列表，post pass 从该列表重建根节点。
- 多视图：每视图独立队列（容量可共享），实例表只读共享。
- **验收**：遮挡开启/关闭的像素差 = 0（保守性）；`OccludedObjects` 计数与旧 `Deferred` 队列可对账。

### 6.5 直接复用 / 简化 / 禁止 三清单

**直接复用（照抄数值与结构）**

| 项 | 来源 | 落地 |
|---|---|---|
| 20-bit UV 浮点编解码 + 邻码点自检 | `NaniteEncode.cpp:1150-1229`、`NaniteAttributeDecode.ush:86-160` | NanoMesh 的 UV 流（若有） |
| `GetBits/SetBits` 位域原语 | `NaniteResources.h:78-90` | 所有 GPU 记录的打包/解包 |
| 误差传播 `ParentMax = max(child, simplify)` + 根/叶哨兵 | `ClusterDAG.cpp:929-947, 578-579` | NanoMeshBuilder 的 DAG（已有 `MaxParentError`，核对是否取 max） |
| 4-wide 节点表布局（128 B / 子连续） | 已是 Maho 现状 | 保持，补 `static_assert` 锁死偏移（已有，`INanoMesh.h:969-980`） |
| 8 dword/层间接参数 + ping-pong | `NaniteCullRaster.cpp:4185, 4272-4291` | M2 |
| 双端可见簇分配 + SW/HW 互裁 | `NaniteClusterCulling.usf:627-659, 905-952` | M3 |
| 溢出三档 + 峰值反馈 | `NaniteClusterCulling.usf:1029-1036, 1077-1091`、`NaniteFeedback.cpp:29-53` | M2/M3（新计数器槽） |
| 位预算 `static_assert` 模板 | `NaniteCullRaster.cpp:42-53` | M1 的三个新记录 |
| HZB `firstbithigh` + 4×4 min + reverse-Z | `NaniteHZBCull.ush:40-69, 135-201` | 已是 Maho 现状（`Hzb.h`），核对 ceil 编码 |
| `bNeedsClipping ⇒ HW` | `NaniteCullingCommon.ush:200-231` | 若 SW 光栅不做近平面裁剪 |
| 八面体精确邻码点搜索 | `NaniteEncode.cpp:539-574` | 法线高质量档（可选） |
| `ShortestWrap` + ZigZag 三流 | `NaniteEncode.cpp:1610-1625, 1845-1866` | NanoMeshCodec 重排 |

**简化（保留语义、去掉 UE 包袱）**

| UE 做法 | Maho 简化 | 理由 |
|---|---|---|
| 持久线程合并内核 | **不做**，只做有界 BFS | Vulkan 活性（§5.1） |
| 208 B / 4-child DFS 节点 | 128 B / node + BFS 连续子节点 | Maho 已是；对 GPU BFS 更友好 |
| `FFloat16` 误差对 | 保持 `uint32` 打包的 half（IEEE binary16），**不改宽度** | 52 dword 槽位与位预算都依赖 16 bit |
| RDG `SkipBarrier` | 显式 barrier / RDG 依赖 | 语义等价，Vulkan 上更直白 |
| 集群（Assembly / Voxel / Imposter） | 不做 | 本 build 就是死代码（`NANITE_*_SUPPORTED=0`） |
| 页/根页裁剪 `RemoveRootPagesFromRange` | 按 Maho 页表重写（根页常驻已在 `INanoMesh.h:682-696`） | 机制相同，索引不同 |
| 8 个视图全走 Nanite 队列 | 每视图独立队列 + 共享实例表 | 容量可控 |
| 逐 pass `MinLODError` 双边判据 | 只做单边（`MaxParent`） | UE 自己也没启用（`:304` TODO） |

**禁止（会直接破坏正确性或确定性）**

| 禁止 | 原因 |
|---|---|
| CPU 侧"一簇一实例"的全量展开 | §2.4：复杂度类错误 + 上限截断 |
| `(instance × range)` 掩码 | 与实例数×几何量成正比，8 MiB 上限使大场景**同时失去层级剔除与 SW 光栅** |
| 跨工作组自旋等待（`while (NodeCount)`） | Vulkan 无 forward-progress 保证 ⇒ TDR |
| 照搬 `GRHIPersistentThreadGroupCount` 硬编码 | 与真实 CU 数无关 |
| 在 UV 上用 UNORM16 | 大范围/负值截断（§4.3.5） |
| 在数据写入与计数之间省 `DeviceMemoryBarrier` | 读到半成品 ⇒ 随机缺块 |
| 用 `return` 退出持久内核 | FXC 报错（UE 用 `break`） |
| 让 GPU 原子序进入 CI 哈希 | 原子序不定；见 §6.7 |

### 6.6 容量预算（Maho 建议值）

以"10⁴ 对象 × 平均 2×10⁴ 簇、目标 4K/60、Vulkan 中端独显"为基线：

| 资源 | 记录大小 | 建议上限 | 显存 | 说明 |
|---|---:|---:|---:|---|
| 实例表 | 112 B | 262,144 | 28 MB | 对象数，不是簇数 |
| 层级节点（常驻资产） | 128 B | 4,000,000 | 512 MB | 按资产总量，流式页另计 |
| 候选节点队列 | 8 B | 1,048,576 | 8 MB | = `MaxNodes`，16 对齐 |
| 候选簇队列 | 8 B | 4,194,304 | 32 MB | = `MaxCandidateClusters`，64 对齐 |
| 可见簇 | 16 B | 1,048,576 | 16 MB | 双端分配（SW/HW） |
| 批计数 | 4 B | 65,536（每端） | 512 KB | = 候选簇/64 |
| QueueState | 52 B | 1 | 52 B | 13 dword |
| **合计（剔除相关）** | | | **≈ 57 MB** | 对比现状掩码 + 全展开的 GB 级 |

> 这组数字的意义不在绝对值，而在**它们与实例数解耦**：对象从 10⁴ 涨到 10⁵，剔除相关显存不变（只有实例表涨）。这正是 UE "1 Object = 1 Instance" 的经济学。

### 6.7 确定性与回滚

**确定性必须分层，否则会自相矛盾**：

| 层级 | 要求 | 达成方式 |
|---|---|---|
| L1 集合级（必须） | 同一输入 ⇒ 同一可见簇**集合**、同一像素 | 保守判据 + 固定容量；与旧路径 image diff = 0 |
| L2 计数级（必须） | 可见簇数、SW/HW 数、溢出计数可复现 | 计数器只做加法，语义与顺序无关 |
| L3 字节级（可选，CI） | GPU 缓冲逐字节一致 | **原子 append 做不到**；调试构建加一次确定性 scatter（按 `(InstanceId, ClusterRef)` 排序或按实例前缀和分配），仅在 CI 打开 |

- Maho 今天的掩码法**天然满足 L3**（位图与写入顺序无关）。迁移到队列后必须显式声明：**L3 不再自动成立**，CI 的 `memcmp` 断言要改为 L1/L2，或加调试期排序。这是本次改造最容易踩的"确定性回退"陷阱。
- 回滚：所有新路径由 cvar/配置门控（`bNanoMeshClusterQueue`），关闭后完全走旧路径；两套路径共享同一份 `VisibleClusters` 语义与验收用例，避免"只有新路径能出图"的锁定。

---

## 附录 A：一页纸移植清单（可直接当执行单的检查项）

```text
[数据结构]
[ ] 1. FPackedHierarchyNode 等价物 static_assert(sizeof == 208) 或 Maho 的 128 B 锁定
[ ] 2. 候选节点 8 B：InstanceId:21 | Flags:6 | (保留 5) ; ViewId:4 | NodeIndex:22 | (保留 6)
[ ] 3. 候选簇   8 B：InstanceId:21 | ViewId:4 | Flags:7 ; AssetSlot:8 | ClusterIndex:24
[ ] 4. 可见簇  16 B：InstanceId/ViewId/Flags/AssetSlot + ClusterIndex + RangeIndex + 保留
[ ] 5. QueueState 13 dword，PassState[2] 各 5 字段（照抄 NaniteHierarchyTraversalCommon.ush:7-20）
[ ] 6. 位预算 static_assert：Flags+View+Instance+Ref <= 64；每字段至少留 1 bit

[队列协议]
[ ] 7. 先加 NodeCount 再写子节点；批末再减
[ ] 8. 数据写 → DeviceMemoryBarrier → 报数（顺序不可交换）
[ ] 9. 写前 if (slot < Max)；派发前 min(counter, Max)
[ ] 10. 容量按 16 / 64 向下取整
[ ] 11. 溢出计数进 GPU 消息，CPU 侧 warning 提示调大

[调度]
[ ] 12. 层同步 BFS，MaxLevels <= 14，双层间接参数 ping-pong（每层 8 dword）
[ ] 13. 禁止跨组自旋；无 forward-progress 假设
[ ] 14. 单线程 1x1x1 收尾内核生成 draw/dispatch 参数
[ ] 15. SW 自底 / HW 自顶双端分配 + 互裁

[数学]
[ ] 16. GetProjectedEdgeScales 完整版（含近平面切球 + ortho 退化）
[ ] 17. 节点判据 <=  与簇判据 >  严格互补
[ ] 18. ParentMax = max(child, simplify)；根 1e10 / 叶 -1 / 顶层 1e30
[ ] 19. UV 20-bit 浮点（禁止 UNORM16）；邻码点自检进单测
[ ] 20. 球变换用 max3(scale) 放半径；cone 剔除在眼内时跳过

[验收]
[ ] 21. 与旧路径 image diff == 0（含近平面、遮挡、VSM、多视图）
[ ] 22. 0 越界写（validation layer）；0 TDR
[ ] 23. 确定性 L1/L2 通过；L3 若要求则加调试期排序
[ ] 24. 峰值/溢出计数在目标场景 < 0.8 上限
```

## 附录 B：与既有蒸馏报告的关系 & 术语

| 报告 | 关系 |
|---|---|
| `docs/ue_distill/UE56_WORLD_PARTITION_DISTILL.md` | 负责"什么时候加载什么"；本文负责"加载后如何剔除与绘制"。二者的交汇点是页驻留（`FNanoMeshPageDesc` / `FPageStreamingState`） |
| `docs/ue_distill/UE56_PHYSICS_ANIMATION_DISTILL.md` | 蒙皮/变形会破坏本文的包围体单调性（§5.5），需联合评审 |
| `docs/ue_distill/MAHO_FULL_MODULES_UE56_ALGORITHM_AUDIT.md` | 模块级算法审计；本文是其 Nanite 子域的深度展开 |

| 术语 | 本文含义 |
|---|---|
| Instance | GPUScene 里的一条实例记录（1 个可绘制对象） |
| Node | 4-wide BVH 的一个节点，覆盖 4 个 child 球 |
| Leaf band | 叶节点，覆盖一段连续的簇（`NumChildren` 个） |
| Candidate node / cluster | 队列中的待处理记录，自描述（含 InstanceId/ViewId） |
| Visible cluster | 通过精确 cut 的簇，等待光栅 |
| Batch | 64 个簇的调度单位（= 一个线程组） |
| Bounded BFS | 层数有上界、每层一次 dispatch 的遍历 |
| Persistent loop | 单 dispatch 内跨组自旋的遍历（本报告明确禁用） |

---

> **落盘结论**：Nanite 的可移植内核不是"某个 shader"，而是四条契约——① 实例记录 O(1) 且自描述；② 剔除单位是"节点/簇的存活工作"，不是"实例×几何"；③ 队列溢出必须可观测、可钳制、可降级；④ LOD 判据在节点与簇之间严格互补。Maho 已具备 ③ 的计数骨架、④ 的互补判据、① 的自描述记录与更优的节点布局；缺的是把 ② 从 CPU 摊平改成 GPU 队列，并把 ① 从"一簇一实例"收敛为"一对象一记录"。按 §6.4 的五个里程碑推进，可在不牺牲确定性与零死锁的前提下，把剔除成本从"场景规模"降到"屏幕规模"。

