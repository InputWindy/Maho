# RenderNaniteDagBuild_UE56_DISTILL

> 任务：蒸馏 UE 5.6 Nanite DAG 构建（ClusterDAG / Cluster / GraphPartitioner / MeshSimplifier / Quadric）工业实现，用于对照 Maho 离线 Nanite DAG root cut 欠收敛问题。
>
> 语料：仅只读 `Engine/Source/Developer/NaniteBuilder`、`Engine/Source/Developer/MeshSimplifier`、`Engine/Source/Developer/NaniteUtilities` 与 `Engine/Source/Runtime/Core` 中与 DAG 直接相关的文件。下列 `Engine/...` 均为 UE 5.6 语料内的相对路径；Maho 文件路径为仓库相对路径。本报告未修改任何 UE 或 Maho 源码。

---

## 1. 工业实践总览与模块入口索引

### 1.1 模块职责

| 模块 | 关键文件 | 职责 |
|---|---|---|
| Nanite 构建入口 | `Engine/Source/Developer/NaniteBuilder/Private/NaniteBuilder.cpp:427-580` | 配置 `FClusterDAG::FSettings`、逐 mesh 调 `AddMesh` 和 `ReduceMesh`、输出最大 Mip、可选 trim 与 fallback |
| 叶簇（cluster）构建 | `Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:13-200` | 三角面 -> 位置边邻接 -> 连通岛 -> 空间 locality 图 -> 图分区 -> `FCluster` 叶节点 |
| DAG 逐层归约 | `Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:205-586` | 当前 cut 上建立簇间共享边图，按 8..32 分组，组内合并/简化/切分父簇，直到单 root |
| 组内合并与切分 | `Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:267-430, 432-620, 622-669` | 合并子簇、锁跨组位置、`FMeshSimplifier` 简化、重建 `ExternalEdges`、组内分区成父簇 |
| 图分区器 | `Engine/Source/Developer/NaniteBuilder/Private/GraphPartitioner.cpp` / `.h` | CSR 图、Morton 空间 locality 链接、METIS 递归二分（`PartitionStrict`） |
| 网格简化器 | `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp` / `.h` | 以“位置对”为单位的边折叠优先队列、wedge 属性、锁、误差与目标终止 |
| 属性二次误差 | `Engine/Source/Developer/MeshSimplifier/Private/Quadric.cpp` / `.h` | Hoppe 1999/2000 属性感知 quadric、边二次型、4x4 体积约束、属性最优解 |
| 三角面拓扑工具 | `Engine/Source/Developer/NaniteUtilities/Public/TriangleUtil.h:166-253` | `FEdgeHash`（按位置哈希有向边）、`FAdjacency`（Direct 快路径 + Extended 多重邻接） |
| 包围球 | `Engine/Source/Runtime/Core/Private/Math/Sphere.cpp:12-131` | Ritter 最小包围球（点集/球集），用于 `SphereBounds` / `LODBounds` 合并 |

调用链（含行号）：

1. `FBuilderModule::Build` → `BuildIntermediateResources`：`Engine/Source/Developer/NaniteBuilder/Private/NaniteBuilder.cpp:704-740`，内部调用 `BuildIntermediateResources`（`:427-580`）。
2. `BuildIntermediateResources` 预写 DAG 参数（`MaxEdgeLengthFactor / NumRays / VoxelLevel / bPreserveArea / bLerpUVs / ...`）：`NaniteBuilder.cpp:448-457`。
3. 逐 mesh 调 `Resources.ClusterDAG.AddMesh(...)`：`NaniteBuilder.cpp:472-486`。
4. 逐 mesh 调 `Resources.ClusterDAG.ReduceMesh(ClusterStart, NumClusters, MeshIndex)`：`NaniteBuilder.cpp:504-531`。
5. 可选 Trim：`Resources.ClusterDAG.FindCut(...)`：`NaniteBuilder.cpp:548-577`。
6. Fallback 粗网格：`BuildCoarseRepresentation` 使用 `FindCut` + `FCluster::Simplify`：`NaniteBuilder.cpp:260-388`。
7. 编码阶段将 `Groups / Clusters / LODError / LODBounds` 写入 Nanite 资源：`Engine/Source/Developer/NaniteBuilder/Private/NaniteEncode.cpp:892-907, 943-982, 3292-3343`。

### 1.2 硬常量与派生量（源码事实）

| 常量/公式 | 值 | 出处 |
|---|---|---|
| 簇三角形硬上限 `FCluster::ClusterSize` | 128 | `Engine/Source/Developer/NaniteBuilder/Private/Cluster.h:153` |
| DAG 分组下界 `MinGroupSize` | 8 | `Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:202` |
| DAG 分组上界 `MaxGroupSize` | 32 | `ClusterDAG.cpp:203` |
| 叶簇图分区区间 | `[ClusterSize-4, ClusterSize] = [124, 128]` | `ClusterDAG.cpp:125` |
| 父簇切分图分区区间 | `[MaxClusterSize-4, MaxClusterSize] = [124, 128]` | `ClusterDAG.cpp:727` |
| 单组合并后目标三角形上限 | `TargetClusterSize = MaxClusterSize - 2 = 126` | `ClusterDAG.cpp:798` |
| 简化目标三角形数 | `TargetNumTris = NumParents * TargetClusterSize`（正常路径 `NumParents*126`） | `ClusterDAG.cpp:801` |
| 组最大父簇数 | `MaxParents = ceil(NumGroupElements / (MaxClusterSize*2))`（正常 = `ceil(T/256)`） | `ClusterDAG.cpp:290, 504, 529` |
| 叶簇/父簇分区共享边权重 | `4 * 65 = 260` | `ClusterDAG.cpp:153, 660` |
| locality 边权重 | 1 | `ClusterDAG.cpp:157, 480, 664` |
| DAG 层簇间共享边权重 | `NumSharedEdges * (bSiblings ? 1 : 16) + 4` | `ClusterDAG.cpp:472-478` |
| 简化器默认 `EdgeWeight` | 8.0 | `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.h:89`；Nanite 覆盖为 2.0（`Cluster.cpp:562`） |
| 顶点度数软约束 | `DegreeLimit = 24`，`DegreePenalty = 0.5` | `MeshSimplify.h:70-71` |
| 锁定位置罚项 `LockPenalty` | `1e8` | `MeshSimplify.h:72` |
| 反演罚项 `InversionPenalty` | `100.0` | `MeshSimplify.h:73` |
| `MaxEdgeLengthFactor` | 来自 `FMeshNaniteSettings` | `NaniteBuilder.cpp:449` |
| 位置归一化目标尺度 | `DesiredSize = 0.25`（仅指数位缩放） | `Cluster.cpp:466-476` |
| 属性权重（正常/切线/颜色） | 法线 1；切线 0.0625；颜色 0.0625 | `Cluster.cpp:488-510` |
| UV 权重 | `1 / (128 * TriangleUVSize)`（`bLerpUVs` 时） | `Cluster.cpp:512-524` |
| 蒙皮权重 | 0（强制复制最近端点，不插值） | `Cluster.cpp:526-535` |

### 1.3 六个核心问题的简短结论（正文见第 2~5 章）

1. **终止条件**：外层 `while(true)` 每轮要求 `LevelClusters.Num() >= 2`，单簇且 `NumTris>0` 即 root 退出；单簇零三角但 material/brick 数 >32/64 时允许 `MaxClusterSize=32/64` 再归约，最终仍走单组路径。见 `ClusterDAG.cpp:230-303`。
2. **分组大小**：DAG 层由 `FGraphPartitioner(LevelClusters.Num(), 8, 32)` 分区；当剩余簇数 `<=32` 时不再分区，所有剩余簇一次性进单组（`ClusterDAG.cpp:280-304, 445`）。叶簇使用 `[124,128]` 图分区（`ClusterDAG.cpp:125`）。
3. **简化失败/未减半**：UE 没有“stall 组”概念。简化器通过尾部“删除三角形”回退强制达到 `TargetNumTris`（源码注释称 randomly removing，实际从 `TriIndex=0` 顺序删除，`MeshSimplify.cpp:1032-1056`）；组内 `ReduceGroup` 在拆分父簇数超过预算时，将 `TargetClusterSize -= 2` 并**从原始子簇重新合并再简化**，直到 `SplitCluster` 成功（`ClusterDAG.cpp:906-926`，注释见 `:923`）。每次 `ReduceGroup` 必须至少产生一个父簇，由 `check(LevelOffset < NumClusters)` 断言（`:298, :540`）。
4. **不连通岛**：UE 不要求父簇连通。位置 locality links 专门连接“不同连通岛、同 material group”的元素（`GraphPartitioner.h:158-223`）；组内合并后 `FCluster::Split` 再用同一套图分区将碎片分到不超过 `NumParents` 个父簇（`Cluster.cpp:622-669`）；使能 `bIsDisjoint` 的孤立面/边塌缩被显式允许，误差按面积计（`MeshSimplify.cpp:540-550`）。因此不存在“PackIslands 式拒合并”。
5. **锁边**：锁的是**跨簇共享边的两个端点位置**，不是边上的点；`LockPosition` 按位置相等锁住该位置上的所有 corner/属性 wedge（`Cluster.cpp:543-558`、`MeshSimplify.cpp:59-66`）。合并进同一 group 后，子簇间边变为内部边，合并簇重建 `ExternalEdges` 时被清零（`Cluster.cpp:376-426`），下一次组内简化即解锁。
6. **简化器不 stall 的原因**：`FMeshSimplifier` 不依赖流形性做硬拒绝，非流形用 degree 罚项、开边界/属性缝用边二次型线约束、孤立分量按面积代价直接消元（`MeshSimplify.cpp:117-181, 289-290, 540-550`）；即使边折叠耗尽队列，仍可删三角形直到目标（`MeshSimplify.cpp:1032-1056`）。误差传播是 `Max(ChildMaxLODError, SimplifyError)`（`ClusterDAG.cpp:909-937`），不是相加。

---

## 2. 核心架构、DAG 烘焙管线阶段与数据流图

### 2.1 两阶段：叶簇构建 + DAG 归约

```text
输入三角面（每个 mesh 一个 Range）
      │
      ▼
[AddMesh]  ClusterDAG.cpp:13-200
  1. FEdgeHash 并行建位置边哈希                          :41-45
  2. 每 corner 查对边, 非流形(AdjCount>1)先记 -2          :47-63
  3. 顺序遍历: 非流形多邻接排序后 Link, DisjointSet 合并   :67-94
  4. BuildLocalityLinks(DisjointSet, VertexBounds, MaterialIndexes) :138
  5. CSR 图: 共享边 260, locality 1                       :142-158
  6. PartitionStrict -> Ranges（每簇 124..128 三角）      :163
  7. 并行构造 FCluster, EdgeLength 取负标记叶簇           :175-196
      │
      ▼
[ReduceMesh] ClusterDAG.cpp:205-586
  while(true):
    LevelClusters = 上一轮生成的簇（首轮为叶簇）           :237
    统计 NumExternalEdges / LODError / Bounds              :240-255
    if N < 2:
        NumTris>0 -> break（root 形成）                    :260-265
        else numBricks>64 -> MaxClusterSize=64; >32 -> 32  :266-273
        else break
    if N <= MaxGroupSize(32):
        单组处理 N 个簇，MaxParents=ceil(T/(MaxClusterSize*2)) :280-304
        ReduceGroup(...); continue
    ── N > 32：重建 cut 上簇间图 ──
    1. 收集全部 ExternalEdges，按端点位置哈希              :306-356
    2. 反方向匹配计数 AdjacentClusters（多对边全部计入）    :360-420
       并按 GUID 排序保证确定性                           :414-419
    3. DisjointSet 按簇间共享边合并连通分量                :427-443
    4. BuildLocalityLinks(DisjointSet, TotalBounds)       :445-452
    5. 图: NumSharedEdges*(同 parent group?1:16)+4, loc=1  :461-482
    6. PartitionStrict(8..32) -> Ranges                    :490
    7. MaxParents 总和，按 Range 并行 ReduceGroup          :494-533
    8. 父簇按 GUID 排序，固定层顺序                        :545-561
      │
      ▼
  单簇 root -> 追加 FClusterGroup（LODError 上限 1e10）     :572-585
```

### 2.2 `ReduceMesh` 主循环伪代码（逐行对应）

```cpp
// Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:205-586
uint32 LevelOffset = ClusterRangeStart;
TAtomic<uint32> NumClusters(Clusters.Num());
bool bFirstLevel = true;
while (true)
{
    // :237-238 当前层：首轮是传入的 ClusterRangeNum 个叶子，之后是上一轮新增的父簇
    TArrayView<FCluster> LevelClusters(&Clusters[LevelOffset], ...);

    // :246-255 统计 ExternalEdges 总数、LODError min/max/avg、累加 TotalBounds
    // :259-278 决定 MaxClusterSize 与退出条件
    //   N < 2 && NumTris > 0 -> break;
    //   N < 2 && 零三角 -> 按 MaterialIndexes.Num() (voxel brick 数) 升到 32/64 再归约，否则 break
    if (LevelClusters.Num() <= MaxGroupSize)
    {
        // :280-304 最后 1 组：所有 N 个簇合并，MaxParents = ceil(T/(MaxClusterSize*2))
        ReduceGroup(..., MaxClusterSize, MaxParents, GroupIndex, MeshIndex);
        continue;
    }
    // :306-420 cut 上 ExternalEdge 哈希 + 反方向匹配 -> AdjacentClusters（共享边条数）
    // :427-443 共享边连通分量 -> FDisjointSet
    // :445-452 BuildLocalityLinks(不同连通分量之间)
    // :459-482 权重图
    // :490 PartitionStrict(8..32)
    // :494-533 逐 Range ReduceGroup；LevelOffset 指向新父簇起点
    // :543 Clusters.SetNum(NumClusters, NoShrinking)
    // :545-561 新父簇按 GUID 排序
}
// :572-585 root group
```

### 2.3 单组 `ReduceGroup` 与 `SplitCluster`

```text
ReduceGroup(Children[N], MaxClusterSize=128, NumParents=ceil(T/256))  :750-947
  1. 统计 bAnyTriangles/bAllTriangles；收集子簇 LODBounds/SphereBounds   :754-781
  2. ParentLODBounds = Union(children.LODBounds)                         :783
     ParentBounds    = Union(children.SphereBounds)                      :784
  3. if bAllTriangles:
       TargetNumTris = NumParents * (MaxClusterSize - 2)                 :798-801
       Merged = FCluster(DAG, Children)        // 拼接所有子簇三角面       :809
       SimplifyError = Merged.Simplify(DAG, TargetNumTris)               :810
  4. 若未走 voxel 路径:
       while(1):
         if SplitCluster(...) 成功 -> break                              :906-915
         TargetClusterSize -= 2                                          :917
         if TargetClusterSize <= MaxClusterSize/2 -> break               :918-919
         Merged = FCluster(DAG, Children)     // 丢弃旧简化结果，重新开始  :923-924
         SimplifyError = Merged.Simplify(DAG, NumParents*TargetClusterSize) :925
  5. 每个父簇统一:
       LODBounds = ParentLODBounds; LODError = max(childrenMax, SimplifyError);
       GeneratingGroupIndex = GroupIndex                                  :929-937
  6. Group 元数据: Bounds/LODBounds/MinLODError/MaxParentLODError/MipLevel :939-946

SplitCluster(Merged, MaxClusterSize, NumParents, ...)  :710-748
  a. Merged.MaterialIndexes.Num() <= MaxClusterSize -> 1 个父簇，成功    :713-721
  b. else if NumParents > 1:
        Adjacency = Merged.BuildAdjacency()                               :726
        FGraphPartitioner(MaterialIndexes.Num(), 124, 128)                :727
        PartitionFunc = Merged.Split                                       :911
        if Ranges.Num() <= NumParents:
            生成 Ranges.Num() 个父簇，成功                                :730-743
  c. 否则 false，回到 ReduceGroup 降 TargetClusterSize 重新简化            :745-747
```

### 2.4 层级/终止的数学保证

- 每层正常组 `N_g` 个子簇总三角形 `T_g`。`NumParents_g = ceil(T_g / (2*128)) = ceil(T_g/256)`（`ClusterDAG.cpp:290, 504, 529`）。单个子簇最多 128 三角（`Cluster.h:153`），故 `T_g <= 128*N_g`，于是 `NumParents_g <= ceil(N_g/2) < N_g`（`N_g >= 2`）。`SplitCluster` 保证输出父簇数 `<= NumParents_g`（`ClusterDAG.cpp:713-743`）。这给出每轮 cut 规模至少减半，DAG 必然 O(log N) 层收敛到单 root。
- 单簇但零三角的 voxel 路径按 “组元素数” 而非三角形数计算 `NumParents`（`ClusterDAG.cpp:285-290`），由 `FCluster` voxel split 中每个 brick 记一个 `MaterialIndexes` 元素保证（`Cluster.cpp:238-260`）。
- 单簇且 `NumTris>0` 直接退出（`ClusterDAG.cpp:260-265`），root group 以 `MaxParentLODError = 1e10`、`MinLODError = -1` 封顶（`ClusterDAG.cpp:572-585`）。

### 2.5 `FindCut`：root/trim 的另一半（误差驱动 cut）

- `FindCut` 从 root 起，以 `-LODError` 为负键建立 `FBinaryHeap<float>`（最大误差在堆顶），迭代展开 `GeneratingGroupIndex` 对应组的 children（`ClusterDAG.cpp:955-967, 1009-1023`）。
- 终止/阈值逻辑：`bHitTarget = CurNumTris > TargetNumTris || MinError < TargetError`；`TargetOvershoot` 先超调再回退（`:984-995`）；若 `bHitTarget && Cluster.LODError < MinError` 则停（`:994-995`）；`Cluster.MipLevel==0` 或 `GeneratingGroupIndex==MAX_uint32` 也停（`:979-982`）。
- 单调性依赖 `ChildCluster.LODError <= MinError` 的 `check`（`:1018-1019`），即父误差不小于子误差。
- Trim 用途：`NaniteBuilder.cpp:548-577` 将未访问组标记 `bTrimmed`，并将保留簇的 `EdgeLength` 取负、`GeneratingGroupIndex` 置 `MAX_uint32`（`:563-571`）。Fallback 用途：`BuildCoarseRepresentation`（`NaniteBuilder.cpp:260-388`）。

---

## 3. 关键数据结构、内存布局与并发同步设计

### 3.1 `FCluster`（`Cluster.h:80-207`）

| 字段 | 类型 | 作用/来源 |
|---|---|---|
| `VertexFormat` | `FVertexFormat`（`Cluster.h:23-58`） | 顶点属性布局；`GetVertSize()` 返回 float 数 |
| `NumVerts / NumTris` | `uint32` | 当前存活的顶点/三角数 |
| `Verts` | `TArray<float>` | 交错 AoS：每顶点 `(3+NumAttributes)` 个 float |
| `Indexes` | `TArray<uint32>` | 3 角/三角 |
| `MaterialIndexes` | `TArray<int32>` | 每三角一个 material；简化期间高 8 位（bit24+UVIndex）临时编码 UV 镜像边（`Cluster.cpp:459-462, 613-617`） |
| `ExternalEdges` | `TArray<int8>` | 每 corner(=有向边) 跨簇邻接计数；只在 `!=0` 时语义为外部边（`Cluster.cpp:138-151`，类型见 `Cluster.h:168`） |
| `NumExternalEdges` | `uint32` | 非零 corner 数量，非唯一边数 |
| `AdjacentClusters` | `TMap<uint32,uint32>` | DAG 层簇间共享边计数（`ClusterDAG.cpp:402, 431-443`） |
| `Bounds` | `FBounds3f` | AABB |
| `GUID` | `uint64` | 确定性排序键；叶簇 `(Begin<<32)\|End`（`Cluster.cpp:65`），父簇 Murmur 组合（`:181, 314`） |
| `MipLevel` | `uint32` | 父簇 `max(child.MipLevel+1)`（`Cluster.cpp:309-310`） |
| `EdgeLength / LODError / SurfaceArea` | `float` | 边长为负表示叶簇（`ClusterDAG.cpp:193-194`）；`LODError` 为误差半径；`SurfaceArea` 面积 |
| `SphereBounds / LODBounds` | `FSphere3f` | 几何球 / LOD 包围球（`Cluster.cpp:924-925`） |
| `GroupIndex / GeneratingGroupIndex` | `uint32` | 所属组 / 生成它的组（用于 `FindCut`） |

**顶点内存布局**（`Cluster.h:39-42` 与 `MeshSimplify.h:176-189`）：

```text
float Verts[ NumVerts * VertSize ]
VertSize = 6 + (bHasTangents ? 4 : 0) + (bHasColors ? 4 : 0)
           + NumTexCoords * 2 + NumBoneInfluences * 2          // 单位: float
[ Position(3) | Normal(3) | TangentX(3) | TangentYSign(1) | Color(4)
  | UV[0..N-1](2each) | BoneIndex/Weight pairs(2each) ]
```

`NumAttributes = VertSize - 3`（`Cluster.cpp:484`）。`FMeshSimplifier` 的 `GetPosition` / `GetAttributes` 用 `(3+NumAttributes)` 步长反解同一块内存（`MeshSimplify.h:176-189`），因此简化器**原地**改写 `FCluster::Verts`、`Indexes`、`MaterialIndexes`。

### 3.2 `FClusterGroup`（`ClusterDAG.h:20-34`）

- `Bounds` / `LODBounds`：组包围球（尤其 `LODBounds` 会被编码进层次节点，`NaniteEncode.cpp:3292-3343`）。
- `MinLODError` / `MaxParentLODError`：`MinLODError = min(children, 叶簇记 -1)`（`ClusterDAG.cpp:775`），`MaxParentLODError = max(child max, SimplifyError)`（`:929, :941-942`）。
- `MipLevel` = `Children[0].MipLevel`（`:943`）；`MeshIndex`、`AssemblyPartIndex`、`bTrimmed`、`PageIndexStart/Num`、`Children`。
- `FSettings`：`NumRays`（1..1024，若 >1 向上取 16 倍数，`NaniteBuilder.cpp:450, 459-460`）、`VoxelLevel`、`RayBackUp`、`MaxEdgeLengthFactor`、`bPreserveArea`、`bLerpUVs`、`bSeparable`、`bVoxelNDF`、`bVoxelOpacity`（`ClusterDAG.h:70-82`）。

### 3.3 `FGraphPartitioner`（`GraphPartitioner.h:11-64`）

```text
FGraphData (CSR):
  Adjacency[]        // 目标元素（已换算为当前 partition 的 Indexes 索引）
  AdjacencyCost[]    // 每条边权重: 共享边 260/(16N+4)，locality 1
  AdjacencyOffset[]  // Num+1 前缀偏移
FGraphPartitioner:
  Ranges[]           // 每个 partition 的 [Begin, End]
  Indexes[]          // 重排后的元素顺序（跨 partition 连续）
  SortedTo[]         // 元素 -> Indexes 位置
  NumElements, MinPartitionSize, MaxPartitionSize
  LocalityLinks      // TMultiMap<uint32,uint32>（空间近邻，双向唯一）
  PartitionIDs[]     // 与 Indexes 对齐的临时 partition 号
  SwappedWith[]      // 二分交换记录
```

注意 `Ranges` 注释写明 **inclusive**（`GraphPartitioner.h:24-31`），但实际使用按 `[Begin, End)`（构造函数和 `For i=Range.Begin; i<Range.End`，`ClusterDAG.cpp:495-505, 520-522`）；`GraphPartitioner.cpp:93, 117, 134-136, 238-239` 也按半开区间赋值。阅读时以半开区间为准。

### 3.4 并发与同步

- `ReduceMesh` 顶层用 `TAtomic<uint32> NumClusters` 预分配并原子领取父簇槽位；`SplitCluster` 中 `ParentEnd = (NumClusters += NumParents)`、`ParentStart = ParentEnd - NumParents`（`ClusterDAG.cpp:715-716, 733-734`），随后并写入不重叠的 `Clusters[ParentStart..ParentEnd)`。因此并发的 `ReduceGroup` 之间不需要锁。
- 组级并行：`ParallelFor("Nanite.BuildDAG.PF", Partitioner.Ranges.Num(), 1, ...)`（`ClusterDAG.cpp:512-533`），每组仅写自己的 `ParentStart..ParentEnd` 与该组 `Groups[GroupIndex]`。`LevelOffset` 在新父簇区域起始处，`Clusters.AddDefaulted(MaxParents)` 在并行前按保守上界预留（`:494-509`）。
- 叶簇构建：`ParallelFor` 构建 edge hash 与查询邻接（`ClusterDAG.cpp:41-63`）、并行写 `Clusters[BaseCluster+Index]`（`:180-196`），尾部 `SetNum` 收缩（`:301, 543`）。
- 取消：`UE::Tasks::FCancellationTokenScope::GetCurrentCancellationToken()` 在每轮与并行任务内检查（`ClusterDAG.cpp:229-235, 325-328, 351-354, 422-425, 454-457, 515-518, 535-538`）；取消直接 `return`（中间态不保证一致，构建被放弃）。
- METIS 分成两层：`Partition`（整图 `METIS_PartGraphKway`，用于 `Graph->Num <= MaxPartitionSize` 的小图，`:34-124`）与 `PartitionStrict`（递归 `METIS_PartGraphRecursive` 二分直到每区 ≤ MaxPartitionSize，`:297-352`）。`PartitionStrict` 在线程模式下使用 `TLocalWorkQueue<FGraphData>`，子图 >256 才分派 worker（`:307-331`）。
- 确定性：
  - `BuildLocalityLinks` 使用 `RadixSort32` 对 Morton 键稳定排序（`GraphPartitioner.h:104-112`），并交换/回填 `SortedTo`。
  - `PartitionStrict(bThreaded=true)` 完成后 `Ranges.Sort()` 强制确定顺序（`GraphPartitioner.cpp:339-343`）。
  - `ReduceMesh` 中对每条边的同对边“不能 break，否则三边非确定性连接”注释与全量匹配（`ClusterDAG.cpp:404-405`）；`AdjacentClusters.KeySort` 按 GUID（`:414-419`）；新父簇按 GUID 排序（`:545-561`）。
  - 叶簇构建中非流形边（邻接数 >1）排序后 `Adjacency.Link`（`ClusterDAG.cpp:71-85`）。
  - 父簇 GUID = `Murmur64({GUID, child GUID...})`（`Cluster.cpp:314`），叶簇 GUID = `(Begin<<32)|End`（`:65`），DAG 中父簇 GUID 可全序排序。

---

## 4. 可复用复杂数学工具与算法清单

> 复用级别：`direct-port`（可逐行等价移植）；`adapt-interface`（保持数学与不变量，替换数据结构/接口）；`reference-only`（仅借架构思路或不引入依赖）。

### 4.1 空间 locality links（Morton + 连通岛感知）

- 文件/行：`Engine/Source/Developer/NaniteBuilder/Private/GraphPartitioner.h:82-226`
- 核心流程：
  1. 对每个元素中心做 AABB 归一化（除 `max(Bounds.Max-Bounds.Min)`），各轴 ×1023 取整后 Morton 交织（`:91-102`）。
  2. `RadixSort32` 按 Morton 码排序（`:104-112`），得到 Morton 序列上的相邻关系。
  3. 用 `FDisjointSet` 的 `Find(Indexes[i])` 求连通岛 ID，并做 run-length 压缩（`:118-152`）。
  4. 仅对 run 长度 `<128` 的岛元素生成链接（`:158-160`），说明大岛不需要 locality 帮助。
  5. 每个元素向 Morton 序列两侧各最多扫描 16 步，遇到同岛或不同 group 时利用 run 端点跳过（`:176-198`）；取距离平方最近的 5 个（`:166-174, 202-210`）；双向 `AddUnique`（`:215-222`）。
- 复用级别：`direct-port`（Maho 已有 Morton3D 编码 `GeometryHierarchyBuild.h:30-39`，可复用其“不同连通分量才建 locality 亲和”的语义）。
- 剥离建议：不需要 `TMultiMap`；直接输出受限邻接表（≤5 条/元素）供分组代价函数使用。**关键语义**：locality 只在“不同 island”间建链接，绝不能把空间近邻写成几何邻接；UE 也把它作为图分区权重 1 的额外边，而非拓扑边（`ClusterDAG.cpp:157, 480`）。

### 4.2 递归二分图分区（METIS）

- 文件/行：`Engine/Source/Developer/NaniteBuilder/Private/GraphPartitioner.cpp:126-352`
- 算法：若图节点数 `<= MaxPartitionSize`，直接加入一个 Range（`:138-142`）；否则 `METIS_PartGraphRecursive` 二分为 `NumParts=2`，目标权重 `[ceil(N/2)/N, 1-...]`（`:144-156`）；`METIS_OPTION_UFACTOR = bLoose ? 200 : 1`，`bLoose = TargetNumPartitions>=128 || MaxPartitionSize/MinPartitionSize>1`（`:161-165`）。
- 节点数保护：`Graph->Num` 二分后 `Num[0],Num[1] > 0` 的 `check`（`:232-233`）；子图构造时重映射邻接并只保留子图内边（`:255-279`）；线程模式用 `TLocalWorkQueue` 分派子图（`:307-331`），尾部 `Ranges.Sort()`（`:339-343`）。
- `Partition`（小图 k-way）设置 `METIS_OPTION_UFACTOR=200`，`NumParts = ceil(Graph->Num/((Min+Max)/2))`（`:34-70`），`ElementCount` 统计分区大小后重排 `Indexes`（`:81-112`）。
- 复用级别：`reference-only`（Maho 明确不引入外部图分区器，`GeometryHierarchyBuild.h:20-22`）。可借用其“strict 二分 + 目标区大小 + 确定性排序”契约，用 Maho 的 frontier/seed 生长实现等价分区预算。

### 4.3 外部边哈希与簇间共享边计数

- 文件/行：`Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:306-420`；基础哈希见 `Engine/Source/Developer/NaniteUtilities/Public/TriangleUtil.h:166-211`
- 做法：对有向边 `(Position0, Position1)` 取 `HashPosition` 后 `Murmur32({Hash0,Hash1})`，入哈希表（`:330-347`）；再按反向边哈希 `(Hash1,Hash0)` 查找，位置逐分量相等才计数（`:371-409`）。多个匹配都计入（`:404-405` 注释），最后按 GUID 排序键（`:414-419`）。`Adjacency` 由 `FAdjacency::Direct`（唯一对边快路径）与 `Extended`（非流形多邻接 multimap）组成（`TriangleUtil.h:214-253`）。
- 复用级别：`direct-port`。
- 剥离建议：DAG 层不需要重建 `FAdjacency`，只需 `ExternalEdges` 与 `AdjacentClusters`；Maho 可按 `PositionId` 对（规范化 min/max）计数，避免浮点哈希。

### 4.4 指数位无损缩放（位置数值预处理）

- 文件/行：`Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:466-482, 606-611`
- 公式：
  ```text
  TriangleSize = sqrt(SurfaceArea / NumTris)
  CurrentSize  = max(TriangleSize, THRESH_POINTS_ARE_SAME)
  DesiredSize  = 0.25
  Exponent     = clamp(exp(DesiredSize) - exp(CurrentSize), -126, 127)
  FloatScale   = 指数位(Exponent + 127)  // 只改 float 指数，不损失尾数
  PositionScale = FloatScale.FloatValue  // ≈ DesiredSize / CurrentSize
  所有位置 *= PositionScale; TargetError *= PositionScale;
  ```
  简化结束后 `GetPosition(i) *= 1/PositionScale`（`:606-611`），返回误差 `sqrt(MaxErrorSqr) * InvScale`（`:619`）。
- 复用级别：`direct-port`（Maho `GeometrySimplifyReduction.h:174-176` 已用 binary64 `ldexp` 实现同类思路）。
- 剥离建议：保留“只缩放指数位”的做法，用 `std::frexp/ldexp` 或直接位操作；不要用除法近似导致几何误差。

### 4.5 Hoppe 属性感知二次误差（核心数学）

- 文件/行：`Engine/Source/Developer/MeshSimplifier/Private/Quadric.cpp:185-342`、`Quadric.h:326-352`
- 三角二次型（位置）：
  ```text
  p01 = p1-p0; p02 = p2-p0; n = p02 × p01; area = 0.5*|n|
  n̂ = n/|n|; dist = -(n̂·p0)
  C  = n̂ n̂ᵀ ;  dn = dist*n̂ ; d2 = dist²
  各项再乘以 area; a = area
  ```
  （`Quadric.cpp:41-96`；属性版在 `:185-342`）
- 属性扩展：对每个属性 `i`，求梯度 `g_i` 使
  ```text
  (p1-p0)·g_i = w_i*(a1_i-a0_i)
  (p2-p0)·g_i = w_i*(a2_i-a0_i)
  n̂·g_i      = 0
  ```
  用 3x3 LU 求解并做一次 Newton 迭代精化（`Quadric.cpp:236-296`）；`d_i = w_i*a0_i - g_i·p0`（`:298-301`）；二次型各项加上 `g_i g_iᵀ`、`d_i g_i`、`d_i²` 后整体乘 `area`（`:303-338`）。
- 求值：`Q(v) = vᵀAv + 2bᵀv + d2`，负值/非有限值钳到 0（`Quadric.cpp:137-182, 509-596`）。
- 属性最优解：`s_i = ((p·g_i)+d_i)/a`，`attr_i = s_i / weight_i`；`Q -= ((p·g_i)+d_i)*s_i`（`Quadric.cpp:598-690`）。
- 优化器：
  - 消去属性后的 3x3：`M = C - (1/a) B Bᵀ`，`b = (1/a)Bd - dn`（`Quadric.cpp:694-788`）；
  - 体积约束：追加一行一列 `(nv, dv)` 的 4x4 Lagrange 系统（`Quadric.cpp:791-915`）；
  - 线性约束：沿 `p0 + t(p1-p0)` 求 `t = (m01·(b-m0))/(m01·m01)`，体积约束时解 2x2 系统，最终 `t=clamp(t,0,1)`（`Quadric.cpp:917-1080`）。
- 边二次型（开放边界/属性缝的线约束）：
  ```text
  n = normalize(p1-p0); a = Weight*|p1-p0|
  nxx = a - a*nx² ; ... ; nxy = -a*nx*ny ; ...
  ```
  （`Quadric.cpp:13-39`）；带面法线版本 `n = (p1-p0) × FaceNormal` 归一化（`Quadric.h:185-213`）。
  `FQuadric::Add(FEdgeQuadric, Point)` 把线约束并入点二次型（`Quadric.h:300-320`）。
- 复用级别：`direct-port`（Maho 现有 `FQuadric` 已是同一血统，见 `GeometrySimplifyReduction.h:481-498, 670-680`）。
- 剥离建议：保持 `QScalar=double`（`Quadric.h:159`）；保留 `WEIGHT_BY_AREA=1`（`Quadric.h:17`）与 `VOLUME_CONSTRAINT=1`（`:18`）；`LUPFactorize/LUPSolveIterate` 需保留二次求解路径，避免伪逆性能开销。

### 4.6 合并代价：wedge 分解 + 罚项 + 有效性

- 文件/行：`Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:183-701`
- wedge 语义：合并两个位置时，收集两位置上的全部 corner（`ForAllCorners` 位置相等，`MeshSimplify.h:210-221`），为每个相邻三角分配 `WedgeDisjointSet` 分量；**共享同一个顶点索引（同一 wedge）的三角合并 quadric**，不同顶点索引（属性缝/硬边）保持独立 wedge（`MeshSimplify.cpp:194-255, 292-341`）。每个 wedge 的 quadric 以 `Position0 - 顶点位置` 为原点做 rebase（`:315-333`）。
- 位置选择：
  - 只有一端锁定：新位置 = 被锁端（`:405-418`）；两端都锁：加 `LockPenalty`，但仍进入优化分支（`:401-403, 419-437`）。
  - 未锁：`OptimizeVolume` → 失败则 `Optimize` → `OptimizeLinear` → 失败取中点（`:421-458`）。
  - `IsValidPosition`：到邻域 AABB 的平方距离必须 ≤ `(BoundsMax-BoundsMin).SizeSquared()*4`（`:383-389`）；否则拒绝。对每个相邻三角做 `TriWillInvert`（`:390-394`）。
- `TriWillInvert` 判据（阈值 0，无 epsilon）：
  ```text
  d21 = p2-p1; d01 = p0-p1; dp1 = NewPosition-p1
  n0 = d01 × d21; n1 = dp1 × d21
  反转条件: n0·n1 < 0
  ```
  （`MeshSimplify.cpp:779-810`）
- 罚项：`VertDegree > 24` 时 `Penalty += 0.5*(VertDegree-24)`（`:289-290`）；两锁 `+1e8`（`:401-403`）；`!IsValidPosition` 时 `+100`（`:456-458`）。
- 误差钳制：
  - 每个 wedge：`WedgeError = min(WedgeError, WedgeQuadric.a)`（`:522-523`）；
  - 总误差：`Error = min(Error, SurfaceArea)`；若 `bIsDisjoint`（`AdjTris.Num()==1` 或 `AdjTris.Num()==2 && VertDegree==4`）则直接 `Error = SurfaceArea`（`:540-550`）；
  - `MaxEdgeLengthFactor > 0` 时 `Error = max(Error, (NewPosition-p1)²/factor², (NewPosition-p2)²/factor²)`（`:552-570`）。
- 属性处理：
  - 两锁状态不同或存在零权重属性：属性直接复制自较近端点（`:476-498`），保持 UV/法线缝不跨楔插值；
  - 否则用 `CalcAttributesAndEvaluate` 求解属性，然后调用 `CorrectAttributes` 归一化法线/切线、钳制颜色（`:500-520`，回调见 `Cluster.cpp:14-42`）。
- 结果写入：在 `bMoveVerts=true` 路径下，被移动顶点的位置与 wedge 属性全部更新；任一原端点被锁则新顶点也置 `LockedVertMask`（`MeshSimplify.cpp:572-609`）；同步更新 `Pairs` 端点位置，重算受影响边二次型（`:611-698`）。
- 复用级别：`adapt-interface`（核心数学可直接移植；Maho 当前用 `FSpoke` 星结构严格拒绝非流形，建议保留其拓扑不变量，仅复用 wedge/quadric/罚项公式）。
- 剥离建议：`ForAllCorners` 的位置哈希与 Maho 的 `PositionId` 映射二选一；若用 Maho 现有 `PositionId`，可去掉浮点哈希，但需保持“同位置不同属性全部参与合并”的语义。

### 4.7 简化终止与“保证达到目标”的顺序删除回退

- 文件/行：`Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:943-1059`
- 入口条件：`check(TargetNumVerts < NumVerts || TargetNumTris < NumTris || TargetError > 0)`、`TargetNumVerts >= LimitNumVerts`、`TargetNumTris >= LimitNumTris`、`TargetError <= LimitError`（`:947-950`）。
- 参数边界：UE 5.6 的 `FMeshSimplifier::Simplify` **没有 `MaxFeatureCost` 参数**；控制面只有 `TargetNumVerts / TargetNumTris / TargetError / LimitNumVerts / LimitNumTris / LimitError`（`MeshSimplify.h:59-61`），另有构造期 `DegreeLimit / DegreePenalty / LockPenalty / InversionPenalty`（`:70-73`）。
- Nanite 调用：`Simplify(NumVerts, TargetNumTris, TargetError², 0, 0, MAX_flt)`，其中 `TargetError=0`（`Cluster.cpp:565-567`），即只以三角形数为目标。
- 主循环（`:987-1030`）：
  ```text
  while PairHeap not empty:
      if heap-top key > LimitError: break
      pop pair; EvaluateMerge(Position0,Position1,true); MaxError = max(MaxError, error)
      if RemainingNumVerts <= TargetNumVerts &&
         RemainingNumTris  <= TargetNumTris  &&
         MaxError         >= TargetError: break
      if RemainingNumVerts <= LimitNumVerts ||
         RemainingNumTris  <= LimitNumTris ||
         MaxError          >= LimitError: break
      reevaluate ReevaluatePairs...
  ```
- 回退（`:1032-1056`）：队列耗尽后，从 `TriIndex=0` 起顺序删除尚未删除的三角形，直到满足目标或触达 limit。Nanite 的 `LimitNumTris=0`、`LimitError=MAX_flt`，因此目标一定可达（只要还有三角形），这条回退是 UE 不会因“边折叠无法继续”而 stall 的最终保障。
- 返回：`MaxError`（最大单次合并误差，`FCluster::Simplify` 平方根与缩放后返回，`Cluster.cpp:619`）。
- 复用级别：`direct-port`（但 Maho 迁移需处理 witness/来源契约，见第 6 章）。
- 剥离建议：保留“主队列 + 顺序删除回退”的双阶段；回退阶段必须按确定性索引顺序删，不能随机（尽管 UE 的 `FRandomStream` 只用于 `PreserveSurfaceArea`，不在删除回退里）。

### 4.8 LOD 误差与 LOD 包围球聚合

- 文件/行：`Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:760-785, 929-947`；球构造指向 `Engine/Source/Runtime/Core/Private/Math/Sphere.cpp:12-131`
- 公式（**精确**）：
  ```text
  ChildMinLODError = min over children( leaf ? -1 : LODError.child )      // ClusterDAG.cpp:775
  ChildMaxLODError = max over children( LODError.child )                  // :776
  ParentLODBounds  = SmallestSphere( { child.LODBounds } )                 // :783
  ParentBounds     = SmallestSphere( { child.SphereBounds } )              // :784
  ParentMaxLODError = max( ChildMaxLODError, SimplifyError )               // :929
  每个 parent.LODBounds = ParentLODBounds; parent.LODError = ParentMaxLODError // :932-937
  group.MinLODError = ChildMinLODError; group.MaxParentLODError = ParentMaxLODError // :941-942
  ```
  注意：UE 5.6 **不是** `Max(ChildError) + LocalError`，而是 `max`。`SimplifyError` 是该组从原始子网格重建时简化器返回的最大合并误差（`Cluster.cpp:432-620`），不是增量。
- `TSphere(Pointer, Count)` 使用 Ritter 算法：
  - 点集：取 AABB 三轴中跨度最大轴的两端点构造初始球，再遍历所有点，对球外点按 `t = 0.5 + 0.5*(W/Dist)` 插值中心并扩张半径（`Sphere.cpp:12-67`）。
  - 球集：取 AABB 最远球对初始并，逐个 `+=` 扩张（`Sphere.cpp:80-131`）。
- 复用级别：`direct-port`。
- 剥离建议：若 Maho 既有格式/验证器要求 `Error = Max(ChildError) + LocalError`（`GeometryHierarchyValidation.h:440, 485`），需明确取舍：UE 语义更小（不随层级线性膨胀），Maho 当前更保守；更换会影响格式语义与测试，建议单独立项评估，不作为收敛修复的必需项。

### 4.9 `FBinaryHeap` 误差驱动 cut

- 文件/行：`Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:949-1061`
- 以 `-LODError` 做最小堆（负号取最大），从 root 展开生成组；`MinError` 单调下降（`:994-1001`）；`VisitedGroups` 防止重复展开（`:1003-1007`）；`SelectedGroupsMask` 输出访问组集合（`:1055-1058`）。
- 复用级别：`reference-only`（Maho 当前 root cut 选择使用自己的页结构，可参考其 `TargetNumTris + TargetError + overshoot` 组合语义与单调性断言）。
- 剥离建议：如果 Maho 后续做 fallback 粗网格，可直接移植 `FindCut` 的“误差优先、超调、单调下界”机制，但需先统一 LODError 语义。

### 4.10 顶点属性清洗

- 文件/行：`Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:14-42`
- 规则：法线归一化；切线去除法线分量后归一化；`TangentYSign` 强制 ±1；颜色 `GetClamped()`（`:23-41`）。
- 复用级别：`direct-port`。
- 剥离建议：在简化后、编码前固定调用；Maho 的 `GeometrySimplifyReduction.h:633-635, 653` 已有正交化/校正，语义可对齐。

---

## 5. 工业避坑与边界条件

### 5.1 不连通孤岛

**UE 的做法（三层保障）：**

1. **建图时连接不同岛**：`AddMesh` 先用共享边建立 `FDisjointSet`（`ClusterDAG.cpp:65-94`），再把 `DisjointSet` 传给 `BuildLocalityLinks`（`:138`）。`BuildLocalityLinks` 在 Morton 序上只跳过“同岛”元素，给不同岛、同 `GroupIndexes[MaterialIndex]` 的元素加双向 locality 链接（`GraphPartitioner.h:158-223`）。DAG 层同理：`DisjointSet` 按簇间共享边合并（`ClusterDAG.cpp:427-443`），`BuildLocalityLinks(DisjointSet, TotalBounds, 空GroupIndexes)` 连接不同连通分量（`:445-452`）。
2. **分组不要求连通**：`FGraphPartitioner` 图的半边是共享边 260、另半边是 locality 1（叶/切分）或 `shared*(同属上一代?1:16)+4`（DAG 层），`PartitionStrict` 直接对整图 METIS 分区，不要求每区连通（`ClusterDAG.cpp:142-158, 459-482`；`GraphPartitioner.cpp:297-352`）。
3. **简化器允许孤立面被删除**：`EvaluateMerge` 对所有相邻三角收集，若 `AdjTris.Num()==1` 或 `AdjTris.Num()==2 && VertDegree==4`，`bIsDisjoint=true`，误差直接记为这些三角的面积，合并后 `FixUpTri` 删除退化三角（`MeshSimplify.cpp:540-550, 833-866`）。加上队列耗尽的顺序删除回退（`:1032-1056`），单个/成对孤岛不会被无限拒绝。
4. **切分父簇不拒岛**：`SplitCluster` 只要 `Partitioner.Ranges.Num() <= NumParents` 就接受（`ClusterDAG.cpp:730-743`）；`FCluster::Split` 对整组合并网格的三角面做同一个图分区（`Cluster.cpp:622-669`），locality 让不同岛进入同一父簇成为可能。

**为什么不会出现 Maho 的“PackIslands 拒绝合并导致父簇不减”：** UE 没有 `PackIslands` 式面积/容量硬拒绝；父簇数由三角形预算 `ceil(T/256)` 统一决定（`ClusterDAG.cpp:290, 504, 529`），组内必须返回 `<= NumParents` 个父簇；若第一次切分数超预算，才降 `TargetClusterSize` 重新简化（`:906-926`）。父簇数严格小于子簇数（见 5.7 证明），所以不会卡死。

### 5.2 跨组边界锁

- **锁什么**：`ReduceGroup` 用 `FCluster(DAG, Children)` 合并子簇后，得到相对于“本组合并网格”的 `ExternalEdges`（`Cluster.cpp:267-430`）；`Simplify` 遍历 `ExternalEdges`，对每条非零边调用 `Simplifier.LockPosition(Position0/P1)`（`Cluster.cpp:543-558`）。`LockPosition` 按**位置相等**锁住所有 corner（`MeshSimplify.cpp:59-66`），所以连带该位置上的所有 UV/切线/法线 wedge 一起锁。
- **锁的粒度**：是**共享边的两个端点位置**，不是边上的点；也不锁整个边/面。`ExternalEdges` 以 corner 为单位存“跨簇邻接三角数”（`Cluster.cpp:138-151`）。
- **父簇内部边如何解锁**：合并后 `FCluster(DAG,Children)` 把所有子簇的 `ExternalEdges` 拼接，然后依据合并后的 `Indexes` 与 `BuildAdjacency()` 结果，对每条边扣除落在同一子簇实例范围内的邻接计数（`Cluster.cpp:376-426`）。因此原来两个子簇之间的共享边变成计数 0，组内简化时不被锁；注释也承认“内部边在简化后可能移动到与另一簇匹配但计数未反映”的已知近似（`:419-422`）。
- **下一轮边界怎么重建**：父簇由 `FCluster(Merged, Range)` 构造，其 `ExternalEdges` 从 `SrcCluster.ExternalEdges` 出发，再把与切分范围外相邻的边加回（`Cluster.cpp:220-232`）。因此新父簇只锁新边界。
- **旧边界如何被打散**：
  - 每层重新构图，DAG 层对上一代兄弟簇的共享边权重只有 1，而跨上一代 group 的共享边权重是 16 倍（`ClusterDAG.cpp:472-478`）。METIS 最小化割边代价，因而**更倾向于切断上一代兄弟之间的边**，把原来同组的簇分开、把原来异组的簇合在一起；旧边界所在的两个簇不再必然同组，其端点位置在新组内合并后解锁。
  - 总包围盒/Morton 排序每层重算（`ClusterDAG.cpp:447-452`），分组空间顺序随层变化。
  - 没有显式“分组偏移”参数；确定性来自 GUID 排序与 METIS 参数。
- **风险（源码事实）**：锁是**代价**不是硬判定。两端都锁的 pair 在候选键中加 `LockPenalty=1e8`（`MeshSimplify.cpp:401-403`），但 `bMoveVerts=true` 的提交路径不再加该罚项（`:680-683`），且 `LimitError=MAX_flt`（`Cluster.cpp:565-567`）。若简化器在达到目标前弹出了这些高代价 pair，理论上仍会合并两个锁定位置并把新顶点重新上锁（`:604-606`）。UE 依赖“目标通常在高代价 pair 之前达成”的顺序保证，而非逻辑拒绝。Maho 的硬拒绝更严格，但会加剧不收敛；若保留硬拒绝，必须在组预算上给出等价的必达回退。

### 5.3 开放边界（open boundary）

- `CalcEdgeQuadric`：若找不到方向相反、共享同一条位置边且 `MaterialIndex` 相同的三角（`:134-160`），则生成 `FEdgeQuadric`，权重 `EdgeWeight=2.0`（`Cluster.cpp:562`；`MeshSimplify.cpp:163-180`）。
- 若存在“位置相同但属性/材质不同”的反向边，权重再乘 0.5，避免属性缝被双重计数（`:162-176`）。
- 语义：开放边界顶点没有被锁定，可以移动；边二次型只是把新位置拉向原边所在直线（线距离惩罚），因此边界可沿边滑动、也可在三角误差允许下收缩，但保持边界线形状。没有“边界顶点禁止折叠”的规则。
- Maho 当前对 UV chart 轮廓采用 `Pinned` 硬拒绝（`GeometrySimplifyReduction.h:240-247`），比 UE 更严格；若删面/边界收缩导致不收敛，可考虑改为 UE 式线约束，但会改变 Maho 的边界不变量，需要契约评审。

### 5.4 UV 接缝、镜像 UV、硬法线

- **UV 接缝**：不同 UV 的顶点在输入中通常已有不同顶点索引；`EvaluateMerge` 的 wedge 以“顶点索引”区分（`MeshSimplify.cpp:194-255`），同一位置不同 UV 属于不同 wedge，分别累积 quadric。UV 权重为 `1/(128*TriangleUVSize)`（`Cluster.cpp:512-524`），在属性最优解中参与误差（`Quadric.cpp:598-690`）。**UV 缝没有强制锁定**：缝两侧的位置会在同一次位置合并中一起移动，但各自 wedge 分别恢复 UV/属性（`MeshSimplify.cpp:500-538, 592-602`）；缝边本身由线约束约束（`:162-180`）。因此 UV 缝顶点可以跨缝折叠，只要不违反线约束/属性误差/反演判据。
- **UV 镜像**：`FCluster::Simplify` 为每个三角的每个 UV 计算有向面积，`SignedArea >= 0` 置位 `1 << (UVIndex+24)`（`Cluster.cpp:456-462`）。镜像对会产生不同的 material 高位，从而在 `CalcEdgeQuadric` 中不满足“同 material 的反向边”条件，生成边二次型线约束，强制形成属性缝（`:162-179`）。注释明确说明这是为了“不靠加大 UV 权重来处理镜像”，因为加大权重会误伤正常网格（`Cluster.cpp:459-461`）。简化结束后清除这些位（`:613-617`）。
- **硬法线**：法线是普通属性，权重 `(1,1,1)`（`Cluster.cpp:488-491`），通过属性 quadric 参与误差；没有“法线翻转阈值”或“硬法线不可折叠”规则。不同法线的顶点索引形成不同 wedge；`CorrectAttributes` 最后归一化（`Cluster.cpp:14-42`）。**法线的唯一翻转判据是位置反演**（`TriWillInvert`，阈值 `0.0`，`MeshSimplify.cpp:779-810`），不是法线点积或 UV 面积符号。
- **UV/法线翻转检测**：UE `FMeshSimplifier` 只对**位置三角形**做 `TriWillInvert`（`MeshSimplify.cpp:779-810`，阈值 0），没有 UV 面积符号或法线点积的硬拒绝。UV 镜像靠 seam bit + 边约束，法线折叠靠二次型代价。与 Maho `Refresh` 的 `UvArea2`/法线翻转拒绝（`GeometrySimplifyReduction.h:228-246, 733-743`）相比，UE 更宽松，也是其不 stall 的原因之一。
- **多属性 wedge 合并**：`WedgeDisjointSet` 把“同一顶点索引”的相邻三角并为一个 wedge（`MeshSimplify.cpp:244-254`）；不同 wedge 的 quadric 分别优化，优化器再把它们求和（`:337-341`）。锁定状态不同时，属性不优化，直接从最近端点复制（`:476-498`），因而不会把一侧的 UV 标签错误传播到另一侧。

### 5.5 非流形边与退化面

- 输入邻接：`FEdgeHash` 对每条有向边只记一个匹配；`AdjCount > 1` 时置 `-2`，随后顺序遍历把所有匹配排序并 `Adjacency.Link`（`ClusterDAG.cpp:47-63, 68-86`）；`Link` 对第二个及以上邻接使用 `Extended` multimap（`TriangleUtil.h:224-237`）。`DisjointSet` 会对所有邻接对做 union（`ClusterDAG.cpp:88-93`）。
- 简化器对边：`CalcEdgeQuadric` 只判断“是否存在一个反向同 material 邻接”，存在即不生成约束；不区分非流形。对顶点：`EvaluateMerge` 统计 `VertDegree`（位置上的 corner 总数），超过 24 只加线性罚项（`MeshSimplify.cpp:203-210, 289-290`），不拒绝；wedge 分区由 `WedgeDisjointSet` 完成，非流形多扇面会形成多个 wedge 并各自累积 quadric（`:236-254, 303-341`）。
- 退化/重复三角：`Simplify` 开始对所有三角 `FixUpTri`（`:961-967`）：
  - 位置相等（`p0==p1 || p1==p2 || p2==p0`）判退化并删除（`:843-850`）；
  - 先合并完全相同的顶点（`RemoveDuplicateVerts`，`:912-941`）；
  - 相同索引顺序的重复三角删除（`IsDuplicateTri`，`:868-887`）；
  - 删除即 `RemoveTri` 从哈希与引用计数中移除（`:812-831`）。
  - 面积为 0 的 quadric 直接 `Zero`（`Quadric.cpp:203-210, 350-352`）。
- 唯一“硬拒绝”是：若一次折叠会移除所有剩余三角（`VertDegree == RemainingNumTris*2`），直接返回 0 且不移动（`MeshSimplify.cpp:269-282`）；但这是最后一次折叠，不是拓扑类别拒绝。整体上，UE 用“删除退化/重复 + 罚项 + 尾部删除回退”替代“非流形全禁用”。

### 5.6 多材质

- 材质以 `int32 MaterialIndexes` 每三角保存（`Cluster.h:162`，`Cluster.cpp:153, 235`）。简化时按三角保留、压缩时同步搬运（`MeshSimplify.cpp:661-677, 1389`）。
- 边约束区分材质：反向边必须 `MaterialIndex == MaterialIndexes[Corner/3]` 才视为流形配对（`MeshSimplify.cpp:151-159`）；跨材质边自动按属性缝处理，生成半权边约束（`:162-176`）。这是“材质边界不硬切、但不跨材质折叠同一条边”的机制。
- 材质数影响父簇预算仅通过 `MaterialIndexes.Num()` 计数（`ClusterDAG.cpp:287, 502, 527`）；对非 voxel 簇即三角形数。voxel 簇的 `MaterialIndexes` 每 brick 一项（`Cluster.cpp:238-260`），故该预算在 voxel 路径下是 brick 数。
- `FCluster::Split` 的 `BuildLocalityLinks` 传入 `MaterialIndexes` 作为 `GroupIndexes`（`Cluster.cpp:644`），因此空间 locality 只在同材质元素间建立；但共享边邻接仍然跨材质连接，METIS 分区本身不强制父簇单一材质。`FMaterialRange`（`Cluster.h:60-68`）与 fallback 的 `BuildMaterialRanges`（`Cluster.cpp`、`NaniteBuilder.cpp:341`）负责后续材质区间整理。

### 5.7 收敛保证（严格证明用到的源码前提）

1. 子簇三角数 ≤ 128（`Cluster.h:153`），组大小 `N_g`、总三角 `T_g`。
2. `NumParents_g = ceil(T_g/(2*128))`（`ClusterDAG.cpp:290, 504, 529`），因此 `NumParents_g <= ceil(N_g/2) < N_g`（`N_g>=2`）。
3. `ReduceGroup` 首路径：若简化后 `Merged.MaterialIndexes.Num() <= 128`，直接 1 个父簇（`ClusterDAG.cpp:713-721`）；否则若 `NumParents>1`，`FGraphPartitioner` 以 `[124,128]` 分区，`Ranges.Num() <= NumParents` 才接受，否则重试（`:722-745, 906-926`）。
4. 目标一定达到：`FMeshSimplifier::Simplify` 尾部顺序删除保证 `RemainingNumTris <= TargetNumTris`（`MeshSimplify.cpp:1032-1056`）；Nanite 调用 `LimitNumTris=0`、`LimitError=MAX_flt`（`Cluster.cpp:565-567`）。所以不存在“简化后仍超 128 且 queue 已空”的死局。
5. 若 `N_g <= 32`（最后一组），也会先 `ReduceGroup` 成 1 个（或 `ceil(T/256)` 个）父簇，再下一轮；只有 `N<2` 且 root 非空才退出（`ClusterDAG.cpp:260-304, 572-585`）。
6. 每层总 cut 大小严格下降，故有限层收敛；`MipLevel` 每层至少 +1（`Cluster.cpp:309-311`）也保证不会出现同层自环。

### 5.8 确定性与并发边界

- 并行粒度：叶簇构建 `ParallelFor(..., 1024/4096)`（`ClusterDAG.cpp:41, 47, 180`），DAG 外部边 `ParallelFor(..., 32)`（`:320, 361`），组归约 `ParallelFor(..., 1)`（`:512`）。
- 非流形 `EdgeHash` 并发写入后需顺序排序再 `Link`，避免并发顺序影响邻接（`:68-85`）。
- 所有浮点网格计算在 `ParallelFor` 下每项只写自己的输出；共享 `TAtomic` 只用于计数分配。
- 图分区线程模式下 `TLocalWorkQueue` 有独立子图所有权（`GraphPartitioner.cpp:309-330`）；每个 `FGraphPartitioner` 实例在 `ReduceGroup` 内栈上构造（`ClusterDAG.cpp:727`），因此并行组互不共享 `Indexes/Ranges`。
- 不确定性来源提示：`AdjacentClusters` 在并行段内逐簇写（每个 `ClusterIndex` 只写自己的 map），但 `NumAdjacency` 是共享原子累加（`ClusterDAG.cpp:358, 412`）；`ExternalEdgeOffset` 也是原子分配，最终 `ExternalEdges` 顺序取决于并行调度，但后续按 GUID 排序键与图构造不依赖其顺序（`:344-346, 414-419`）。关键排序用 GUID，保证产物稳定。
- Trim 后 `EdgeLength` 取负（`NaniteBuilder.cpp:566-568`），与叶子标记（`ClusterDAG.cpp:193-194`）共用同一语义：`EdgeLength<0` 即视为叶子，`ReduceGroup` 的 `ChildMinLODError` 用其决定 -1（`:769-775`）。若后续再做层级构建，需保证该标记不会被误判。

### 5.9 其它边界

- `TargetNumTris` 并非总是“严格 2×”：
  - 组预算 `ceil(T/256)` 是**向上取整**，小 `T` 时可能只需 1 个父簇，目标 `126` 大于子总三角数；此时 `FCluster::Simplify` 开头 `TargetNumTris >= NumTris && TargetError==0` 直接返回 0（`Cluster.cpp:434-437`），不会减面，但 `SplitCluster` 会因 `Merged.MaterialIndexes.Num() <= 128` 直接合并为 1 个父簇（`ClusterDAG.cpp:713-721`）。簇数仍减少。
  - 例：8 个子簇共 300 三角，`NumParents=2`，目标 252；只减 16%，不满足 2×，但合法。
- `Simplify` 的 `TargetError` 只在 fallback/trim 路径非零传入（`NaniteBuilder.cpp:292`；同源的 `FindCut` 调用见 `:554`）；Nanite DAG 归约本身以三角形数为唯一目标（`Cluster.cpp:565-567`）。
- `FCluster::Simplify` 的 `MaterialIndexes` UV 镜像位仅用低 24 位保存真实 material（`Cluster.cpp:461, 616`）；若真实 material 索引 ≥2^24，编码语义会冲突，属需要上游保证的边界。
- `Bvh`/voxel 路径（`NANITE_VOXEL_DATA`）有独立 `Voxelize + SplitCluster<FBVHCluster>` 循环，按 1.1 倍增大 `VoxelSize`（`ClusterDAG.cpp:814-900`），与纯三角路径不同；本报告所有收敛结论对纯三角路径精确成立，voxel 路径依据同一 `SplitCluster`/`NumParents` 约束成立（`:852-890`）。
- `FGraphPartitioner::Partition` 的小图快路径与 `PartitionStrict` 的递归二分输出范围可能小于 `MinPartitionSize`（METIS 平衡加 `UFACTOR` 才控制），所以 `MinGroupSize=8` 不是硬下界，只是目标；`Ranges` 大小由 `MaxPartitionSize` 硬上界约束（`GraphPartitioner.cpp:138-142, 235-240`）。

---

## 6. 对 Maho `Plugins/Rendering/GeometryBuilder/` 的落地裁剪建议

> 现有契约（只读）：`GeometryHierarchyBuild.h`、`GeometrySimplifyReduction.h`、`GeometryHierarchyValidation.h`、`GeometrySimplifyTypes.h`。以下建议不改变 UE 只读事实，仅给出 Maho 侧落地取舍。

### 6.1 Maho 当前已经对齐 UE 的部分

| Maho 现状 | UE 对照 | 结论 |
|---|---|---|
| `KMaxChildren = 32`（`GeometryHierarchyValidation.h:20`） | `MaxGroupSize=32`（`ClusterDAG.cpp:203`） | 对齐 |
| `MaxTriangles=128 / MaxVertices=256 / MaxMaterials=64`（`GeometryTypes.h:14-18`） | 簇上限 128 三角（`Cluster.h:153`） | 对齐（Maho 另加顶点/材质上限） |
| `Locks` 由 `FOwnership` 对“所有跨 owner 共享位置”加锁（`GeometryHierarchyValidation.h:108-133`） | UE 只锁外部边端点（`Cluster.cpp:543-558`） | Maho 更严格，应保留；不可放宽 `SameBoundary` |
| `Refresh` 检查 UV 符号、法线翻转、非流形 link、边界 pin（`GeometrySimplifyReduction.h:189-260, 690-778`） | UE 只做位置反演检测 + 属性 quadric（`MeshSimplify.cpp:522-550, 779-810`） | Maho 更严格，会引入 stall；需要补必达回退 |
| `FitsBudget` 保证父簇数 ≤ 子簇数且面数至少 4/3 消耗（`GeometryHierarchyValidation.h:288-298`） | UE 用 `NumParents=ceil(T/256)` + `TargetNumTris=N*126`（`ClusterDAG.cpp:290, 798-801`） | 目标语义不同，是 root-cut 欠收敛关键 |
| `Error = Prior + Local`（`GeometryHierarchyValidation.h:440, 485`） | UE `max(ChildMaxLODError, SimplifyError)`（`ClusterDAG.cpp:929`） | Maho 更保守；修改需格式/测试联动 |

### 6.2 根因判断（对照源码）

Maho 的 `Generate` 只在以下情况下前进（`GeometryHierarchyBuild.h:325-391`）：

- `MakeGroups`（`:23-94`）生成组；
- `Reduce`（`:257-284`）：
  - `Total <= 1` 直接返回；
  - `Simplify` 失败（返回 false）→ 组失败；
  - 简化为空/超过原三角数 → 组失败；
  - 若 `Result.Mesh.Triangles.size() == Total`，只有 `Stats.Collapses == 0` 才返回 true，否则失败（`:278`）；
  - `FitsBudget(Total, Result.Mesh.Triangles.size(), Children.size(), 1)` 失败 → 直接返回 true 但 `Job.Output` 为空（`:279`）；
  - `PartitionParents` 后若 `FitsBudget(..., Job.Output.size())` 失败，`Output.clear()`（`:282`）。
- `Generate` 将 `Output.empty()` 的组视为 stall，保留其子簇在 cut 中（`:349-353`）。
- 整轮无任何组成功时，只允许 `Retry` 一次（`:375-380`）；若 Retry 后仍无成功，`break`，于是 `H.Roots` 仍是多个簇（`:389`）——**这就是 root cut 欠收敛**。

对照 UE：**UE 的每个组必然产生父簇，不存在“本轮无进展”分支**。其依据是：
- 目标由 `NumParents` 与 `126` 决定，且 `FMeshSimplifier` 尾部有删除回退（`MeshSimplify.cpp:1032-1056`）；
- 组父簇切分失败时只降目标重试，不会整组放弃（`ClusterDAG.cpp:906-926`）；
- 每层 `check(LevelOffset < NumClusters)` 断言必有父簇产生（`ClusterDAG.cpp:298, 540`）。

Maho 的 `FReducer` 没有“队列耗尽后仍达到目标”的回退：它只折叠到目标，遇到拓扑/锁/材质/属性硬拒绝就停（`GeometrySimplifyReduction.h:985-992`）。所以当一组里存在大量被 `Refresh`/`Link`/`Retract` 拒绝的簇（特别是非流形、UV 镜像、硬边、密集锁）时，`Simplify` 产出等于 `Total` 且 `Collapses==0`，组失败；若干组失败后，`Cut` 无法缩减。这不是“某一张图”的问题，而是**缺少与 UE 等价的必达语义**。

### 6.3 落地建议（按优先级）

#### P0：给 `FReducer` 增加 UE 式必达回退，且不破坏 witness 契约

直接移植 `MeshSimplify.cpp:987-1056` 的双阶段结构：
1. 主队列照常折叠到目标（Maho 已有 `Run` 循环，`GeometrySimplifyReduction.h:985-992`）。
2. 队列耗尽且未达目标时，按确定性面序删除不可再折叠的面。

但 Maho 的契约要求“每个输入面有一个保留下来的靶面”（`GeometrySimplifyTypes.h:18-24`），所以不能像 UE 那样裸删。建议二选一：

- **方案 A（推荐，契约升级）**：在 `FWitness` 中显式增加 `Deleted`/`CollapseTo` 语义，允许被删除的面通过“同 section 的一个幸存面 + 位置映射”保源；将 `GeometryPagesFormat` 版本号递增，并修改 `Metrics`（`GeometryHierarchyValidation.h:436-471`）对 deleted witness 的合法性判定：只要求 `SectionIndex` 相同、三角位置是幸存面的某个位置像或退化到单点。这个方案保留了 Maho “每源面可追溯”的目标，同时获得 UE 的必达性。
- **方案 B（不引契约变更）**：把必达回退限制在“删除后面仍可由现有 `Retract` 证明”的面；对确实无拓扑退化的非流形/镜像面，允许在**组预算内**直接合并为单个父簇（packing），不再要求减面。这需要放宽 `FitsBudget`（见 P1），且只能解决“簇数不收敛”，不能解决“父簇数不能超过容量”的容量问题。

无论 A/B，都需补单元测试：构造“大量独立面/非流形星/镜像 UV 接缝”的组，断言 `Reduce` 永远返回至少一个父簇且 `Output.size() < Children.size()`。

#### P0：按 UE 语义建立父簇预算，禁止“整组放弃”

- 采用 `NumParents = ceil(T / (2 * MaxTriangles))`（Maho 的 `MaxTriangles=128`，即 `ceil(T/256)`），而不是单纯的 `ceil(Children/2)`；`TargetTriangles = NumParents * (MaxTriangles - 2)` 或直接 `NumParents * 128`（UE 用 126，见 `ClusterDAG.cpp:798-801`；Maho 容量为 128，若保留 `-2` 裕量需在验证器统一）。
- 删除/重写 `Generate` 中“无成功则 `break`”的分支（`GeometryHierarchyBuild.h:375-380`）：UE 语义下无进展是硬错误，必须有回退，而不是留下多 root。可保留 `Retry` 仅用于质量（换分组方向），但 Retry 失败必须触发 P0 回退或返回失败，不能输出多 root。
- `FitsBudget`（`GeometryHierarchyValidation.h:288-298`）当前要求“父簇数 < 子簇数时最终面数 ≤ (Fine+Fine/2)/2 = 0.75 Fine”。UE 的 126 目标使 `Coarse ≈ 0.5*Fine`，Maho 的 0.75 比 UE 更宽松，但仍有上限；当简化只减了一部分时，UE 的 `SplitCluster` 接受实际结果（只要父簇数 ≤ NumParents），Maho 却会整组丢弃。建议：
  - 保持“父簇数 ≤ 子簇数”与“面数不增长”的硬不变量；
  - 将“面数必须消耗 ≥ 4/3”的不变量改为“每层父簇总数严格下降，且面数 ≤ Fine”，并在验证器中以 proof 形式记录 total stored faces 上界（若允许 face-preserving 合并，上界从 4× 变为 `O(Fine * log2 N)`，需专门测试）；
  - 或者保留 4/3 仅在 `Parents < Children` 且简化确实发生时检查，合并型 fallback 单独标记。

#### P1：把不连通岛 locality 显式纳入 `MakeGroups`

当前 `MakeGroups`（`GeometryHierarchyBuild.h:23-94`）用 `FSeedIndex` + frontier 生长；`Adj` 对非流形/普通边对才加入（`GeometryHierarchyValidation.h:189-193`），所以完全孤立的岛在 frontier 空时只能靠 `Seeds.Nearest` 被选中。UE 的 `BuildLocalityLinks` 明确为不同连通岛、同 material 建 5 邻域链接（`GraphPartitioner.h:158-223`）。建议：

- 在 `Topology` 之外维护“连通分量 + 同 section”标签；
- 用 Morton 排序（Maho 已有 `BinaryData::EncodeMorton3D`，`:37`）按 UE 的 run-length 跳过规则生成候选 near 集；
- 将这些 spatial affinity 用作 `MakeGroups` 的选择次序（类似 UE 的 weight 1），**不写入 `Adj`**，以免把空间近邻变成几何边、破坏 Maho 的 `Topology`/`SameBoundary` 不变量；
- 这样孤岛不会被遗漏到永远单独成组。

#### P1：加入“上一代兄弟折扣”，避免旧边界反复锁死

UE DAG 层对同属上一代组的共享边权重 `1`、异组 `16`（`ClusterDAG.cpp:472-478`）。Maho 的 `Weights` 只看当前 `Adj` 邻居计数（`GeometryHierarchyBuild.h:84-91`），没有“避免重复同组”的折扣，旧边界容易反复被分到两边，重新被 `FOwnership::Locks` 锁住。建议在 `MakeGroups` 的 key 中引入等价因子：
- 若 `H.Nodes[Child].GeneratingGroup`（或 `ConsumingGroup`）相同/相邻，降低其亲和；
- 反之提高跨旧组邻居的亲和；
- 这只是分组排序，不改变任何几何/锁判定。

#### P1：让 `PackIslands` 成为“预算必达”的兜底，而非面积拒绝

`PackIslands`（`GeometryHierarchyBuild.h:101-165`）当前：
- `Budget = (Children.size()+1)/2`（`:104`）；
- 若合并会使 AABB 平方增长超过 `Limit = MaxExtent2 * Children / Budget` 则拒绝（`:109, 133-137`）；
- 只在 `Remaining > Budget` 时尝试，找不到 near 就新开一个父簇（`:124, 145-150`）。

UE 没有任何“包围盒增长上限”拒绝（它只看三角形预算与容量）；`FCluster::Split` 的 locality 只影响分区代价，不阻止跨远岛合并。建议：
1. 面积约束降级为**同代价下的偏好**（先找 Growth 最小的；若所有候选都超面积，仍选择容量合法的最近候选），不能作为拒绝。
2. 在预算未达时增加**必然合并阶段**：按容量（`MaxTriangles/MaxVertices/MaxMaterials`）挑可合并的簇对，无视面积，直到父簇数 ≤ 预算；若容量全满，则说明 P0 回退未生效，返回硬错误而不是无限保持 root。
3. `Budget` 改为三角形容量预算 `ceil(T/(2*MaxTriangles))`（需与 P0 的 `FitsBudget`/格式校验统一），避免“32 个单三角孤岛只按 count 折半”这种比 UE 更保守、且与容量不挂钩的预算。

#### P2：锁与边界的保持

- 保留 Maho `FOwnership` 的“全部共享位置（含点接触）”锁（比 UE 更强），并保留 `SameBoundary` 精确证书；不要为了收敛把它改成 UE 的软罚。因为 Maho 没有 UE 的尾部删除回退时，放宽锁只会引入裂缝。
- 在分组阶段优先把**共享同一锁位置的两个簇**放入同组（同 seam 亲和权重高于普通邻接），这等价于 UE “同组内解锁”的机制，且不削弱证书。
- 对反复出现的边界，优先用 P1 的兄弟折扣 + 每轮 `Topology` 重建（Maho 已在 `:385` 重建）来打散；不要缓存上一轮的 `Adj`。

#### P2：LOD 误差语义决策

- UE 是 `LODError(parent) = max(child LODError, SimplifyError)`（`ClusterDAG.cpp:929`），不是加法；`LODBounds = Union(child.LODBounds)`（`:783`），`Bounds = Union(child.SphereBounds)`（`:784`）。
- Maho 当前 `Node.Error = Prior + Local`（`GeometryHierarchyValidation.h:440, 485`）。这与 UE 不同，且会随层级累加导致偏大的误差半径（可能影响 LOD 选择/流式阈值）。建议：
  - 若目标是“UE 对齐”，改为 `max`，同步改 `Metrics`、`Audit`（`GeometryHierarchyValidation.h:520-531`）与所有相关单测/格式注释；
  - 若 Maho 的误差定义本来就是“局部误差上界累加”，保持加法并在文档中明确差异。此项**与 root cut 欠收敛无因果关系**，不要把它当作收敛修复。

#### P2：其它裁剪点

- 不要引入 METIS：Maho 已有 `FSeedIndex`/frontier 分组；保留“分区大小上限 + 确定性排序”契约即可（对应 `GraphPartitioner.cpp:297-352` 的可观察行为）。
- `FReducer` 的 `MaxEdgeLengthFactor`：UE 通过 `SetMaxEdgeLengthFactor` 支持（`MeshSimplify.cpp:552-570`），Maho 当前没有；若 Maho 上层有最大边长约束，建议加入同样的误差放大项，避免长边折叠。
- `DegreeLimit/DegreePenalty`：UE 允许高度数顶点并用软罚（`MeshSimplify.h:70-71`）；Maho 的 `Link`/`Refresh` 硬拒绝非流形/多扇面（`GeometrySimplifyReduction.h:303-330`）。若保留硬拒绝，必须在 P0 回退中覆盖这些星；否则它们会成为永久 stall 源。
- `Simplify` 的 `TargetError/LimitError`：Maho 当前 `Run` 只有 `Target` 三角数（`GeometrySimplifyReduction.h:976-996`）。若后续需要 fallback 粗网格，可参考 `BuildCoarseRepresentation` 的 `FindCut + Simplify(TargetNumTris, TargetError, LimitNumTris)` 语法（`NaniteBuilder.cpp:260-388`）。
- 格式/校验器更新必须同步：`GeometryHierarchyValidation.h:288-298` 的 `FitsBudget`、`:421`、`GeometryPagesIndex.h:181` 的调用点、`GeometryPages.h:64` 的组约束。任何放宽都必须配单测与证明注释（R0/R15）。

### 6.4 结论

UE 5.6 的 DAG 不会 root-cut 欠收敛，不是某个参数调大调小的结果，而是三条互相支撑的机制：

1. **每层预算保证父簇数严格小于子簇数**（`NumParents=ceil(T/256)`，`SplitCluster` 只接受 `<= NumParents`，`ClusterDAG.cpp:290, 730-743`）；
2. **简化器保证达到目标**（尾部顺序删除回退，`MeshSimplify.cpp:1032-1056`；孤立面/边以面积误差直接消元，`:540-550`）；
3. **不连通岛被 locality 链接与组内切分自然并入**，没有任何“面积/连通性”拒绝（`GraphPartitioner.h:158-223`；`ClusterDAG.cpp:445-452, 480`；`Cluster.cpp:622-669`）。

Maho 当前 `FitsBudget` + `PackIslands` 面积上限 + `FReducer` 硬拒绝 + 单次 `Retry` 后 `break`，恰好缺失第 2 条必达语义，并在第 3 条上比 UE 更严格；因此重复出现“某组无父簇产出 → cut 不缩减 → root 多于 1”。建议先落 P0（必达回退 + 预算语义），再落 P1（岛 locality、兄弟折扣、PackIslands 兜底），最后做 P2（误差/lock 强度对齐）。这符合 R0“实现最终效果、不要临时兜底”的原则：用 UE 已验证的“目标必达”与“预算约束”替换“拒绝后停步”。
