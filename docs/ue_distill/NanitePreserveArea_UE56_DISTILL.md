# UE 5.6 NaniteBuilder `PreserveArea` 与 DAG 误差累积策略蒸馏报告

- 课题：`bPreserveArea` / `PreserveArea` / `MeshSimplify` / `NaniteBuilder` / `ClusterDAG`
- UE 5.6 只读语料：
  - `Engine/Source`
  - `Engine/Plugins`
  - `Engine/Shaders`
- 本次实际细读范围（均为只读）：`Engine/Source/Developer/NaniteBuilder/Private/`、`Engine/Source/Developer/MeshSimplifier/Private/`、`Engine/Source/Developer/NaniteUtilities/Public/`、`Engine/Source/Runtime/Engine/Classes/Engine/EngineTypes.h`、`Engine/Source/Runtime/Engine/Private/EngineTypes.cpp`、`Engine/Source/Developer/MeshBuilder/Private/StaticMeshBuilder.cpp`。
- 引用约定：下文路径均为相对 `Engine/Source` 的只读路径，行号来自本次实际读取的 UE 5.6 文件。
- 目标工程只读参考：`Plugins/Rendering/GeometryBuilder/Public/GeometryBuilder/GeometrySimplifyReduction.h`、`GeometryHierarchyValidation.h`、`GeometrySimplifyTypes.h`、`GeometryHierarchyTypes.h`、`GeometryHierarchyBuild.h`。

---

## 0. 先给五个事实校正（避免按旧版 UE 记忆落地）

1. **`bPreserveArea` 不是 `FMeshSimplifier` 的成员，也没有传给 `FMeshSimplifier`。**
   `FMeshSimplifier` 的类声明里只有 `bLimitErrorToSurfaceArea` 与 `PreserveSurfaceArea()` 方法；`bPreserveArea` 只存在于 `Nanite::FClusterDAG::FSettings` 和上层 `FMeshNaniteSettings`（`Developer/MeshSimplifier/Private/MeshSimplify.h:45-108`、`Developer/NaniteBuilder/Private/ClusterDAG.h:70-82`、`Runtime/Engine/Classes/Engine/EngineTypes.h:3027-3029`）。开启后由调用方在简化结束后显式调用 `Simplifier.PreserveSurfaceArea()`（非体素分支），或在 DAG 层改走体素路径（体素分支）。

2. **`bPreserveArea` 本身不修改 Quadric、EdgeWeight 或 `Simplify` 的终止条件。**
   全量检索 `Engine/Source` 中 `bPreserveArea` 的全部出现点（精确到行）：`NaniteBuilder.cpp:453`（设置传入）、`ClusterDAG.h:76`（Settings 字段）、`ClusterDAG.cpp:217,795`（体素分支）、`Cluster.cpp:577`（调用 `PreserveSurfaceArea`）、`StaticMeshBuilder.cpp:284`（Assembly part 继承）、`EngineTypes.h:3029,3130,3152`（声明/默认构造/相等比较）、`EngineTypes.cpp:176,202`（位域序列化/DDC 开关）、`NaniteLayout.h:788`（默认属性行）。`FCluster::Simplify` 中 Quadric 权重、`SetEdgeWeight(2.0f)`、`SetMaxEdgeLengthFactor`、`Simplify(...)` 的目标/限制参数均无 `bPreserveArea` 条件分支（`Developer/NaniteBuilder/Private/Cluster.cpp:539-567`）。`bPreserveArea` 生效的只有：**简化后处理**或**更高层的体素重建**。

3. **不存在名为 `LostArea` 的源码符号。**
   损失面积由 `FPerMaterialDeltas::SurfaceArea` 按材质累计，字段名就是 `SurfaceArea`，`FPerMaterialDeltas` 定义见 `Developer/MeshSimplifier/Private/MeshSimplify.h:102-108`。`LostArea` 只是对“负的累计面积增量”的语义描述，不是 UE 符号。

4. **UE 5.6 的 `PreserveArea` 有两条编译期路径，且默认体素开关宏在本语料库源码中未见定义。**
   - `#if !NANITE_VOXEL_DATA` 时：`FCluster::Simplify` 调用 `Simplifier.PreserveSurfaceArea()`（`Cluster.cpp:576-579`）。
   - `#if NANITE_VOXEL_DATA` 时：`bPreserveArea` 触发 `FRayTracingScene` + 体素化重建（`ClusterDAG.cpp:216-221,793-796,814-899`），父级不再调用 `PreserveSurfaceArea()`；`Cluster.cpp:576` 的预处理在宏为真时直接编译掉。
   - 在本语料库 `Engine/Source` 的 `*.h / *.cpp / *.inl / *.cs` 中检索 `NANITE_VOXEL_DATA`，只找到使用点（`Cluster.cpp`、`ClusterDAG.cpp`、`NaniteBuilder.cpp`、`NaniteLayout.h`、`NaniteCullRaster.cpp`），**未见定义**。因此该宏由构建配置注入；本报告同时精确记录两个分支，落地时必须以目标版本的实际构建宏为准。不要把其中一条当成无条件事实。

5. **父节点 LOD 误差是 `max`，不是线性累加。**
   `ParentMaxLODError = max(ChildMaxLODError, SimplifyError)`（`Developer/NaniteBuilder/Private/ClusterDAG.cpp:929`），随后赋给每个父簇 `Clusters[Parent].LODError`（同文件 `:932-937`）和组字段（`:939-946`）。这与 Maho 当前验证公式 `Node.Error = max(children.Error) + Local`（`GeometryHierarchyValidation.h:441-443,515`）语义不同，见第 4 节。

---

## 1. 模块入口索引：`bPreserveArea` 的传递与生效

### 1.1 设置定义、UI、序列化、Assembly 继承

| 层 | 事实 | 证据 |
|---|---|---|
| 资产设置 | `FMeshNaniteSettings::bPreserveArea`，注释为“Whether to try and maintain the same surface area at all distances. Useful for foliage that thins out otherwise.”（默认 `false`）。 | `Runtime/Engine/Classes/Engine/EngineTypes.h:3027-3029,3128-3136` |
| DDC 序列化 | 仅当 `bPreserveArea` 为真时，额外写入 `PreserveAreaVersion = 79812` 及 `NumRays`、`VoxelLevel`、`RayBackUp`、`bSeparable`、`bVoxelNDF`、`bVoxelOpacity`；用于 DDC key 区分。 | `Runtime/Engine/Private/EngineTypes.cpp:202-213` |
| 编辑器 UI | `NANITE_ADD_DEFAULT_ROW( bPreserveArea )`，受 Nanite Enabled 控制。 | `Developer/NaniteUtilities/Public/NaniteLayout.h:788-789` |
| Assembly part 继承 | 当 `bIsAssemblyPart` 时，`OutContext.Settings.bPreserveArea = ParentContext->Settings.bPreserveArea`，与 `bExplicitTangents` 一并继承；父级设置覆盖 part 自身设置。 | `Developer/MeshBuilder/Private/StaticMeshBuilder.cpp:279-286` |
| 初始化 Builder 上下文 | `OutContext.Settings = StaticMesh->NaniteSettings;` 后调用 `Nanite::CorrectFallbackSettings(...)`。 | `Developer/MeshBuilder/Private/StaticMeshBuilder.cpp:276-277` |

### 1.2 NaniteBuilder → FClusterDAG

```text
FMeshNaniteSettings::bPreserveArea
        │  NaniteBuilder.cpp:448-457
        ▼
FClusterDAG::FSettings::bPreserveArea
        ├─ 非体素编译分支：FCluster::Simplify 结束后
        │      DAG.Settings.bPreserveArea → FMeshSimplifier::PreserveSurfaceArea()
        │      Cluster.cpp:572-579
        └─ 体素编译分支：ReduceMesh / ReduceGroup
               ClusterDAG.cpp:216-221, 793-796, 814-899
```

- `BuildIntermediateResources` 统一写入 DAG 配置：
  `DAGSettings.MaxEdgeLengthFactor = Settings.MaxEdgeLengthFactor`、`NumRays`、`VoxelLevel`、`RayBackUp`、`bPreserveArea`、`bLerpUVs`、`bSeparable`、`bVoxelNDF`、`bVoxelOpacity`，见 `Developer/NaniteBuilder/Private/NaniteBuilder.cpp:447-457`。
- `FClusterDAG::FSettings` 字段定义见 `Developer/NaniteBuilder/Private/ClusterDAG.h:70-82`。
- `bPreserveArea` 在 DAG 内核中的全部直接读取点：
  - `Developer/NaniteBuilder/Private/ClusterDAG.cpp:217`：仅 `#if NANITE_VOXEL_DATA`，创建一个 `FRayTracingScene` 供体素化射线求交。
  - `Developer/NaniteBuilder/Private/ClusterDAG.cpp:795`：`bVoxels = !bAllTriangles || Settings.bPreserveArea;`
  - `Developer/NaniteBuilder/Private/Cluster.cpp:577`：`else if( DAG.Settings.bPreserveArea ) Simplifier.PreserveSurfaceArea();`
- `FMeshSimplifier` 不会读取该字段；在 `MeshSimplify.h` 和 `MeshSimplify.cpp` 中全文搜索不到 `bPreserveArea`。

### 1.3 调用链上的优先级细节

- `FCluster::Simplify` 先处理射线追踪 fallback 的 `FoliageOverOcclusionBias`：
  ```cpp
  if (RayTracingFallbackBuildSettings && RayTracingFallbackBuildSettings->FoliageOverOcclusionBias > 0.0f)
      Simplifier.ShrinkTriGroupWithMostSurfaceAreaLoss(RayTracingFallbackBuildSettings->FoliageOverOcclusionBias);
  #if !NANITE_VOXEL_DATA
  else if (DAG.Settings.bPreserveArea)
      Simplifier.PreserveSurfaceArea();
  #endif
  ```
  即：**ray tracing fallback 的叶片收缩优先级高于 `bPreserveArea`**；当 `FoliageOverOcclusionBias > 0` 时 `PreserveSurfaceArea` 不会执行。见 `Developer/NaniteBuilder/Private/Cluster.cpp:572-579`。
- `BuildCoarseRepresentation` 对 fallback 粗网格也走 `FCluster::Simplify(...)`，并传入 `RayTracingFallbackBuildSettings`；因此该处同样受上述优先级与编译宏影响。见 `Developer/NaniteBuilder/Private/NaniteBuilder.cpp:260-292`。
- 对普通 Nanite DAG 父簇生成，`Merged.Simplify( *this, TargetNumTris )` 传入的 fallback 参数为默认 `nullptr`（`Cluster.cpp:103` 的默认参数；调用见 `ClusterDAG.cpp:810`）。所以正常构建中 `bPreserveArea` 会进入 `PreserveSurfaceArea`（非体素分支）。

---

## 2. 核心算法与精确数学逻辑

### 2.1 基础：面积字段、开边界边检测、边约束（先读这一段再看补偿）

#### 2.1.1 二次型的 `a` 就是面积（或面积加权长度）

- 三角形二次型 `FQuadric(p0,p1,p2)`：`n = p02 ^ p01`，`Length = sqrt(n|n)`，`area = 0.5 * Length`；启用 `WEIGHT_BY_AREA` 时，矩阵项、线性项、`d2` 全部乘以 `area`，最后 `a = area`。见 `Developer/MeshSimplifier/Private/Quadric.cpp:41-96`（特别是 `:48-51,77-92`）。
- 属性二次型 `FQuadricAttr` 同样以 `area = 0.5 * sqrt(n|n)` 加权，最终 `a = area`。见 `Developer/MeshSimplifier/Private/Quadric.cpp:185-338`（面积计算 `:203-204`，权重应用与 `a = area` `:315-338`）。
- 因此 `GetTriQuadric(TriIndex).a` 在 `PerMaterialDeltas`、`PreserveSurfaceArea` 与 `bLimitErrorToSurfaceArea` 中就是该三角形的面积。`GetTriQuadric` 的存储布局见 `Developer/MeshSimplifier/Private/MeshSimplify.h:191-195`。
- 边二次型 `FEdgeQuadric` 的 `a = Weight * Length`，但它的 `n` 是边的单位方向，矩阵为 `a * (I - nn^T)`；这是“点到边所在直线距离平方 × Weight × 边长”的约束，**不是**边界面积。见 `Developer/MeshSimplifier/Private/Quadric.cpp:13-39`；加入位置二次型见 `FQuadric::Add(const FEdgeQuadric&, const FVector3f&)` 同文件 `:300-320`。

#### 2.1.2 开边界（Open Boundary）检测：位置哈希 + 反向边匹配

`FMeshSimplifier::CalcEdgeQuadric`（`Developer/MeshSimplifier/Private/MeshSimplify.cpp:117-181`）对每条三角形有向边：

1. 先按 `VertIndex0/VertIndex1` 查找“方向相反且顶点相同、**MaterialIndex 相同**”的邻接边（`:144-160`）。
   - 找到则 `EdgeQuadricsValid[EdgeIndex] = false`，不生成边约束（`LocallyManifold`）
   - 注释中的 ASCII 图明确说明方向相反的匹配关系（`:134-143`）。
2. 如果找不到，再用**位置**匹配（忽略顶点索引、允许属性缝，但要求 `Position0/Position1` 相等）：
   - 若存在同位置反向边，说明是属性不连续/UV 缝，`Weight *= 0.5f`（`:162-176`）。
   - 否则认为没有几何对边，生成 `FEdgeQuadric( Position0, Position1, Weight )`，并置 `EdgeQuadricsValid = true`（`:178-180`）。
3. 这里“打开边界/非流形边”的判定是**局部拓扑判断**：没有方向相反且共享两个位置的半边，就被当作边界边。真正的几何开边界（mesh 外轮廓）会对所有相关三角形生成 `EdgeQuadric`；非流形边（两个以上邻面）也会多次生成/重复计权，不经特殊合并。函数没有单独的 `bOpenBoundary` 标志。

**惩罚但不锁定**：
- `FCluster::Simplify` 在构造 Simplifier 后设置 `Simplifier.SetEdgeWeight(2.0f)`（`Developer/NaniteBuilder/Private/Cluster.cpp:562`），`SetMaxEdgeLengthFactor(DAG.Settings.MaxEdgeLengthFactor)`（`:563`）。
- `FMeshSimplifier` 自身默认 `EdgeWeight = 8.0f`（`Developer/MeshSimplifier/Private/MeshSimplify.h:89`）。Nanite 显式改为 2.0，因此 Nanite 的开边界权重不是默认 8。
- 在 `EvaluateMerge` 中，只有与本次折叠位置相关的边，且 `CornerFlags` 含 `MergeMask` 时，边约束才被累加到 `EdgeQuadric`（`MeshSimplify.cpp:349-381`；过滤条件 `:360-377`），然后 `EdgeQuadric` 被加入 `FQuadricAttrOptimizer`（`:381`），其误差最后以 `EdgeError = EdgeQuadric.Evaluate(NewPositionRebase)` 加到总误差（`:472-473,538`）。
- 也就是说：**开边界边 = 边二次型惩罚（可折叠但代价高）+ UV/属性缝边权重减半；没有任何“开边界顶点锁定”**。真正会将顶点锁定的是另一类边，见下节。

#### 2.1.3 真正锁定的是 cluster 外部边（ExternalEdges），不是网格开边界

- `FCluster` 构造时，遍历每个三角形的三条边，通过 `Adjacency` 统计邻面三角形是否落在本 cluster 的 `[Begin, End)` 之外：
  ```cpp
  int32 EdgeIndex = TriIndex * 3 + k;
  int32 AdjCount = 0;
  Adjacency.ForAll( EdgeIndex, [&]( uint32 EdgeIndex, uint32 AdjIndex ) {
      uint32 AdjTri = SortedTo[ AdjIndex / 3 ];
      if( AdjTri < Begin || AdjTri >= End ) AdjCount++;
  });
  ExternalEdges.Add( (int8)AdjCount );
  ```
  见 `Developer/NaniteBuilder/Private/Cluster.cpp:136-151`。`NumExternalEdges` 统计非零项。
- 在 `FCluster::Simplify` 中，对所有 `ExternalEdges[EdgeIndex] != 0` 的边：
  ```cpp
  Simplifier.LockPosition( Position0 );
  Simplifier.LockPosition( Position1 );
  LockedEdges.Add( MakeTuple( Position0, Position1 ), ExternalEdges[ EdgeIndex ] );
  ```
  见 `Cluster.cpp:541-558`。
- `FMeshSimplifier::LockPosition` 通过位置哈希找到该位置的所有 corner，置 `LockedVertMask`（`Developer/MeshSimplifier/Private/MeshSimplify.cpp:59-66`，flag 定义在 `MeshSimplify.h:132-138`）。
- 在 `EvaluateMerge` 中：
  - 任一位置被锁时，新位置被强制到锁定的端点（`bLocked0 && !bLocked1` → `Position0`；`bLocked1 && !bLocked0` → `Position1`；两者都锁则加 `LockPenalty = 1e8f`），见 `MeshSimplify.cpp:284-285,399-418`。
  - 如果两个端点都锁，`Penalty += LockPenalty`（`MeshSimplify.cpp:401-402`）。
  - 吸附后仍然写回 `LockedVertMask`（`MeshSimplify.cpp:604-606`）。
- 集合 `LockedVertMask` 还会传播：若某次折叠任一端被锁，新顶点继续锁（`MeshSimplify.cpp:604-606`）。
- **结论**：Nanite 对“cluster 与邻居共享的边”（DAG 构建中的分块边界）做锁点；对“源网格真正的开边界”不做锁点，只施加边二次型惩罚。对叶片这类单面片/开放面片，其外轮廓一般落在 cluster 内部，因而不被锁，容易被简化削去；这正是 `PreserveSurfaceArea` 要补偿的候选来源。

#### 2.1.4 开边界/孤立片的误差保护：`bLimitErrorToSurfaceArea` 与 `bIsDisjoint`

- `FMeshSimplifier` 默认 `bLimitErrorToSurfaceArea = true`（`Developer/MeshSimplifier/Private/MeshSimplify.h:92`）。Nanite 调用链**没有**调用 `SetLimitErrorToSurfaceArea(false)`；全源码只有 `QuadricMeshReduction.cpp:330` 显式关闭（`Developer/MeshSimplifier/Private/QuadricMeshReduction.cpp:325-335`）。因此 Nanite 中该保护默认开启。
- 每个 wedge 误差在累加前被面积钳制：
  ```cpp
  if( bLimitErrorToSurfaceArea )
      WedgeError = FMath::Min( WedgeError, WedgeQuadric.a );
  ```
  `Developer/MeshSimplifier/Private/MeshSimplify.cpp:522-523`。`WedgeQuadric.a` 是该 wedge 覆盖三角形的面积和（`SurfaceArea += WedgeQuadric.a` 在 `:535`）。
- 总误差再钳制到受影响面积：
  ```cpp
  if( bLimitErrorToSurfaceArea )
  {
      Error = FMath::Min( Error, SurfaceArea );
      if( bIsDisjoint )
          Error = SurfaceArea;
  }
  ```
  `MeshSimplify.cpp:542-550`。
- `bIsDisjoint` 判定：
  ```cpp
  bool bIsDisjoint = AdjTris.Num() == 1 || ( AdjTris.Num() == 2 && VertDegree == 4 );
  ```
  `MeshSimplify.cpp:540`。即折叠会消掉一个或两个孤立/仅以顶点相邻的三角形时，**该次折叠的误差直接等于这些三角形面积之和**，不允许以 0 代价吞掉孤立微三角形/叶片。
- `MaxEdgeLengthFactor > 0` 时，误差还会被最大边长项进一步 `max` 抬升（`MeshSimplify.cpp:552-570`）；Nanite 通过 `MaxEdgeLengthFactor` 传入（`Cluster.cpp:562-563`）。该步骤在面积钳制之后执行。
- `Error += EdgeError` 发生在面积钳制前（`MeshSimplify.cpp:538`），因此总面积钳制也会覆盖边约束误差。
- 相关但不参与 `PreserveSurfaceArea` 的字段：`PerMaterialDeltas[].NumDisjoint` 只在 `:669` 累减写入，模块内没有读取点；它不驱动任何补偿。

#### 2.1.5 退化/重复面清理（与微岛删除相关）

- `FixUpTri` 会：
  - 若 `CornerFlags` 有 `RemoveTriMask`，删除；
  - 退化检测 `p0 == p1 || p1 == p2 || p2 == p0` 时删除；
  - `RemoveDuplicateVerts`、`IsDuplicateTri`；
  - 否则重新计算该三角形二次型。
  见 `Developer/MeshSimplifier/Private/MeshSimplify.cpp:833-866`。
- `RemoveTri` 只标记 `TriRemoved`、减少 `RemainingNumTris`、清理 corner 哈希与索引；**不更新 `PerMaterialDeltas`**（`MeshSimplify.cpp:812-831`）。
- `EvaluateMerge` 只有在 `bMoveVerts == true` 时才更新面积 deltas（`MeshSimplify.cpp:572-679`）；初始为每个 pair 计算误差时传 `false`（`:977-983`），真正折叠时传 `true`（`:1004`）。因此 `PerMaterialDeltas` 只反映**实际提交的边折叠**，不反映仅做评估的候选。

#### 2.1.6 与 PreserveArea 并列的“最受损微岛收缩”：`ShrinkTriGroupWithMostSurfaceAreaLoss`

Ray tracing fallback 使用另一机制，不是面积扩张：

- 选出 `PerMaterialDeltas[MaterialIndex].SurfaceArea` 最负（损失最多）的材质（`MeshSimplify.cpp:1061-1072`）。
- 用 `CornerHash` 按位置反向边 BFS 找该材质的所有连通岛屿，累计每个顶点的平均岛心；跨多个岛共享的顶点标记 `MAX_uint32` 排除；带 `LockedVertMask` 的顶点排除（`MeshSimplify.cpp:1077-1170`）。
- 对非排除顶点执行 `Position = FMath::Lerp(Position, IslandCenter, ShrinkAmount)`（`MeshSimplify.cpp:1172-1184`）。这是“向岛心收缩”以降低 ray-tracing proxy 对叶片的过度遮挡，不是保持投影面积。
- 调用点优先级见 `Cluster.cpp:572-575`。它不更新 `LODError`、不更新 `PerMaterialDeltas`、不改拓扑。

### 2.2 “丢失面积”如何累计（实际变量是 `PerMaterialDeltas[].SurfaceArea`）

在 `EvaluateMerge` 的 `bMoveVerts` 分支中，对 `AdjTris` 中每个受影响三角形：

```cpp
int32 MaterialIndex = MaterialIndexes[ TriIndex ] & 0xffffff;
if( !PerMaterialDeltas.IsValidIndex( MaterialIndex ) )
    PerMaterialDeltas.SetNumZeroed( MaterialIndex + 1 );

auto& Delta = PerMaterialDeltas[ MaterialIndex ];

Delta.SurfaceArea -= GetTriQuadric( TriIndex ).a;
Delta.NumTris--;
Delta.NumDisjoint -= bIsDisjoint ? 1 : 0;

FixUpTri( TriIndex );

if( !TriRemoved[ TriIndex ] )
{
    Delta.SurfaceArea += GetTriQuadric( TriIndex ).a;
    Delta.NumTris++;
}
```

见 `Developer/MeshSimplifier/Private/MeshSimplify.cpp:659-678`。

- 对每个材质：`Delta.SurfaceArea` 是**净面积变化**：
  - 折叠前减去受影响三角形的旧面积（`:667`）；
  - `FixUpTri` 后若三角形仍存在，加回新面积（`:673-677`）；
  - 若被 `RemoveTri` 删除则不回加（`:812-831`）。
- 材质索引用 `& 0xffffff` 去掉高位，因为 Nanite 在 `Cluster.cpp:461` 用高位 `UVIndex + 24` 暂存 UV 镜像标志，简化结束才在 `Cluster.cpp:613-617` 清除这些位。
- 该累计**只在实际边折叠提交时发生**；孤立三角形折叠因 `bIsDisjoint` 的误差规则被单独标出，但最终面积损失仍通过上述 `Delta.SurfaceArea` 记录。
- **没有**按三角形保存 `LostArea`；**没有**在每轮折叠后立刻补偿；**没有**累计“被 fallback 删除的三角形面积”。后者见 2.2.1。
- `PerMaterialDeltas` 不随材质清空；一个 `FMeshSimplifier` 实例的生命周期内持续累计。

#### 2.2.1 `Simplify` 队列耗尽后的随机/顺序删除：不进入面积账本

- `FMeshSimplifier::Simplify` 主循环结束后，如果还没达到目标，会反复调用 `RemoveTri(TriIndex)` 直接删三角形（`MeshSimplify.cpp:1032-1056`）：
  ```cpp
  while( TriRemoved[ TriIndex ] ) TriIndex++;
  RemoveTri( TriIndex );
  ```
  目标检查仍在 `:1037-1049`。
- `RemoveTri` 不更新 `PerMaterialDeltas`（见 `:812-831`）。所以 UE 5.6 的 `PreserveSurfaceArea` 只补偿边折叠造成的面积损失；**不补偿该 fallback 删面造成的面积损失**。如果要将 Maho 的面积保护做成“最终父网格面积守恒”，就必须明确这一差异，不能直接照抄 UE 的 deltas 语义。Maho 当前 fallback 也不是随机删面，而是跳过同 section 最小面积面（见第 4 节）。

### 2.3 `PreserveSurfaceArea()` 的精确补偿算法

函数：`Developer/MeshSimplifier/Private/MeshSimplify.cpp:1187-1320`。

#### 2.3.1 触发条件与全局预算

1. 只在 `PerMaterialDeltas` 中找**最负**的 `SurfaceArea`：
   ```cpp
   int32 DilateMaterialIndex = INDEX_NONE;
   float DilateSurfaceArea = 0.0f;
   for( int32 MaterialIndex = 0; MaterialIndex < PerMaterialDeltas.Num(); ++MaterialIndex )
   {
       if( PerMaterialDeltas[ MaterialIndex ].SurfaceArea < DilateSurfaceArea )
       {
           DilateMaterialIndex = MaterialIndex;
           DilateSurfaceArea = PerMaterialDeltas[ MaterialIndex ].SurfaceArea;
       }
   }
   if( DilateMaterialIndex == INDEX_NONE )
       return;
   ```
   见 `MeshSimplify.cpp:1187-1201`。`DilateSurfaceArea` 是负数（损失量）；只有至少一个材质净损失为负才继续。
2. 统计选定材质的剩余总面积 `ThisArea`、所有剩余三角形总面积 `TotalArea`、开放边界 `Perimeter`，并累计边界法线（`MeshSimplify.cpp:1203-1292`）。`TotalArea` 与 `NumFaces` 在函数后续未参与判定（源码如此），实际阈值用 `ThisArea`。
3. 防爆阈值：
   ```cpp
   // If the scale is too big don't do it. Losing some area is better than suddenly getting a few gigantic leaves.
   if( -DilateSurfaceArea > 4.0f * ThisArea )
       return;
   ```
   见 `MeshSimplify.cpp:1294-1296`。损失超过所选材质剩余面积的 4 倍时整体放弃补偿；这是全局预算保护，不是逐顶点位移限制。
4. 名义位移距离：
   ```cpp
   // Does not accurately factor in corners.
   float DilateDistance = -DilateSurfaceArea / Perimeter;
   ```
   见 `MeshSimplify.cpp:1298-1299`。即用“损失面积 / 开放边界总周长”作为一阶近似位移量；源码注释明确承认没有精确考虑角点（角部面积贡献）。`Perimeter == 0` 时这里没有显式除零保护；若选定材质没有开放边，`Perimeter` 为 0，实际依赖浮点行为，这是一个可移植时必须补的边界条件（见第 4 节）。

#### 2.3.2 开放边界边的遍历与法线累计

对选定 `DilateMaterialIndex` 的每个剩余三角形（先跳过 `TriRemoved`）：

```cpp
for( uint32 TriIndex = 0; TriIndex < NumTris; TriIndex++ )
{
    if( TriRemoved[ TriIndex ] ) continue;

    float SurfaceArea = GetTriQuadric( TriIndex ).a;
    TotalArea += SurfaceArea;

    if( ( MaterialIndexes[ TriIndex ] & 0xffffff ) != DilateMaterialIndex )
        continue;

    ThisArea += SurfaceArea;
    NumFaces++;

    for( uint32 CornerIndex = 0; CornerIndex < 3; CornerIndex++ )
    {
        uint32 EdgeIndex = TriIndex * 3 + CornerIndex;
        if( EdgeQuadricsValid[ EdgeIndex ] )
        {
            // 再按位置查找反向边 ...
```

见 `MeshSimplify.cpp:1213-1231`。

- 外层只处理 `EdgeQuadricsValid[EdgeIndex]`。该标志由 `CalcEdgeQuadric` 维护；它表示该 corner 对应的边不是“同材质、反向、同顶点索引”的流形边（见 2.1.2）。这是一种**快速预筛选**；若边曾经是属性缝/非流形边，这里可能为真。
- 之后仍做一次**按位置的**反向边查找：
  ```cpp
  uint32 Hash = HashPosition( Position1 );
  for( Corner = CornerHash.First( Hash ); CornerHash.IsValid( Corner ); Corner = CornerHash.Next( Corner ) )
  {
      uint32 OtherVertIndex0 = Indexes[ Corner ];
      uint32 OtherVertIndex1 = Indexes[ Cycle3( Corner ) ];
      if( Position0 == GetPosition( OtherVertIndex1 ) &&
          Position1 == GetPosition( OtherVertIndex0 ) )
          break;
  }
  if( !CornerHash.IsValid( Corner ) )
  {
      NumEdges++;
      ...
  }
  ```
  见 `MeshSimplify.cpp:1248-1262`。**注意这次查找不比较材质索引**；因此同位置但不同材质的边界边会被视为有反向边而不计入周长。这与 `CalcEdgeQuadric` 第一次查找的“同材质”条件不同。
- 对确认的开放边界边计算：
  ```cpp
  const FVector3f& p0 = GetPosition( Indexes[ TriIndex * 3 + 0 ] );
  const FVector3f& p1 = GetPosition( Indexes[ TriIndex * 3 + 1 ] );
  const FVector3f& p2 = GetPosition( Indexes[ TriIndex * 3 + 2 ] );

  FVector3f Edge = Position1 - Position0;
  FVector3f FaceNormal = ( p2 - p0 ) ^ ( p1 - p0 );
  FVector3f EdgeNormal = FaceNormal ^ Edge;
  EdgeNormal.Normalize();

  float EdgeLength = Edge.Length();
  Perimeter += EdgeLength;
  EdgeNormal *= EdgeLength;

  auto AddEdgeNormal = [&]( uint32 VertIndex )
  {
      EdgeNormals[ VertIndex ] += FVector4f( EdgeNormal, EdgeLength );
  };

  bool bLocked0 = CornerFlags[ EdgeIndex ]       & LockedVertMask;
  bool bLocked1 = CornerFlags[ Cycle3( EdgeIndex ) ] & LockedVertMask;

  if( !bLocked0 ) ForAllVerts( Position0, AddEdgeNormal );
  if( !bLocked1 ) ForAllVerts( Position1, AddEdgeNormal );
  ```
  见 `MeshSimplify.cpp:1264-1288`。

精确公式/方向：

- `Edge = P1 - P0`（有向边）。
- `FaceNormal = (P2 - P0) × (P1 - P0)`（源码绕序如此；与 `FQuadric` 使用的 `p02 ^ p01` 一致）。
- `EdgeNormal = normalize( FaceNormal × Edge )`：位于三角形面内、垂直于该边；其指向由三角形绕序决定。若绕序与 UE 正面约定一致，则该向量从面内指向外侧。**源码没有显式检查“向外”方向**，完全依赖输入绕序。
- 每条边界边对每个**未锁定**端点贡献 `(unit EdgeNormal * EdgeLength, weight = EdgeLength)`；通过 `ForAllVerts` 写入所有同位置顶点副本。也就是说：这本质上是“边法线的边长加权和”。
- `EdgeNormals` 是 `TArray<FVector4f>`，XYZ 为加权法线和，W 为权重和（`EdgeNormals.AddZeroed(NumVerts)` 在 `:1203-1204`）。
- **不做顶点法线/切线投影**：`Facenormal` 来自几何，随后只用三角形面法线与边叉积；不读取顶点 Normal/Tangent 属性，也不调用 `CorrectAttributes`。
- 锁定顶点不参与累计。锁点来源见 2.1.3，以及 `LockPosition` 的 `LockedVertMask`。

#### 2.3.3 顶点位移：外扩方向、步长、随机尺度、退化保护

```cpp
FRandomStream Random( NumEdges );

for( uint32 VertIndex = 0; VertIndex < NumVerts; VertIndex++ )
{
    FVector3f EdgeNormal = EdgeNormals[ VertIndex ];
    float Weight = EdgeNormals[ VertIndex ].W;
    if( Weight > 1e-6f )
    {
        //Scale * Perimeter / NumEdges = Weight * 0.5f;
        //float Scale = 2.0f * Perimeter / ( NumEdges * Weight );
        float Scale = Random.GetFraction() * 0.5f + 0.75f;
        EdgeNormal /= Weight;
        float LengthSqr = EdgeNormal.SizeSquared();
        if( LengthSqr > 0.1f )
        {
            GetPosition( VertIndex ) += EdgeNormal * ( Scale * DilateDistance / LengthSqr );
        }
    }
}
```

见 `MeshSimplify.cpp:1301-1319`。

精确语义：

- 阈值 `Weight > 1e-6f`：没有开放边界贡献（或贡献总长为极小）的顶点不动。
- `EdgeNormal /= Weight`：恢复为边长加权的单位法线平均。
- `LengthSqr = |平均法线|²`；若边界两侧贡献相反导致平均法线接近 0（`<= 0.1f`），跳过，防止病态方向。
- 随机因子 `Scale = Random.GetFraction() * 0.5f + 0.75f`，取值 `[0.75, 1.25)`；`FRandomStream` 以当前开放边界边数 `NumEdges` 播种（`MeshSimplify.cpp:1301`）。
- 实际位移向量：
  ```
  Δp = (n̄ / |n̄|²) * (Scale * DilateDistance)
     = n̄ * (Scale * (-ΔA / Perimeter) / |n̄|²)
  ```
  其中 `ΔA = PerMaterialDeltas[m].SurfaceArea`（负数），`n̄ = (Σ w_e * unitEdgeNormal_e) / (Σ w_e)`，`w_e = |e|`。除以 `|n̄|²` 是一种投影/归一修正：当多个边界法线同向时 `|n̄|² ≈ 1`，位移接近 `Scale * DilateDistance`；当法线被平均削弱时，按平方长度反向增大，使面积贡献尽量落到名义值。
- **没有逐顶点最大位移 clamp**；唯一上限是 2.3.1 中的全局 `4*ThisArea` 阈值。
- **没有后验防自交/防翻面/防退化三角检查**：
  - 没有在位移后调用 `TriWillInvert`、`IsValidPosition`、`RemoveDuplicateVerts` 或任何面积/法线复核；
  - 没有检查新位置是否与另一顶点重合；
  - 不更新 `EdgeQuadricsValid`、不重算 `EdgeQuadric`；
  - 不修正新位置的 Normal/Tangent 属性（位置移动，属性保持），因此可能出现几何与顶点法线/切线不一致。
  - 上列均可在 `MeshSimplify.cpp:1187-1320` 全文核对；这是 UE 5.6 这一后处理启发式的已知局限。
- 锁定顶点不移动，但**非锁定顶点可能被移动到锁定边/其他面附近**，源码也没有检测。
- 由于 `PreserveSurfaceArea` 在 `FCluster::Simplify` 中是在 `Simplifier.Simplify(...)` 返回后、`Compact()` 前调用（`Cluster.cpp:565-581`），该位移**不参与**：
  - `FMeshSimplifier` 的 QEM 误差 / 折叠代价；
  - `FMeshSimplifier::Simplify` 返回的 `MaxErrorSqr`；
  - `FCluster::Simplify` 返回的 `SimplifyError`（`Cluster.cpp:619`）。
  它只改变最终顶点坐标；`Cluster.cpp:606-611` 随后把缩放还原并把新位置累计进 `Bounds`，但 `LODError` 不变。对 DAG LOD 度量而言，这是一项“未被 LODError 覆盖”的几何改变，落地时必须明确是否接受。

#### 2.3.4 丢失面积补偿的触发时序总结

```text
EvaluateMerge(bMoveVerts=false)       // 仅评估, 不改 PerMaterialDeltas
EvaluateMerge(bMoveVerts=true)        // 每次实际边折叠: 更新 PerMaterialDeltas[m].SurfaceArea
... 重复直到 Simplify 终止 ...
ISimplifier.Simplify 返回 MaxErrorSqr
FCluster::Simplify:
    if RT foliage bias > 0: ShrinkTriGroup...
    else if bPreserveArea (non-voxel): PreserveSurfaceArea()
        ├─ 选净损失最大的材质
        ├─ 遍历该材质剩余面/开放边 → Perimeter, EdgeNormals
        ├─ 若 -ΔA > 4*ThisArea: 放弃
        ├─ DilateDistance = -ΔA / Perimeter
        └─ 对未锁定边界顶点按法线加权位移
    Compact()
```

- 触发是**一次性的**（每次 `FCluster::Simplify` 调用末尾），不是每次折叠增量补偿。
- 只补偿**净损失为负**的材质中损失最大的一个；其他材质、以及同材质的净增益都不会被“回收/再分配”。
- 不补偿 fallback 直接删面（2.2.1）及 `RemoveTri` 造成的任何删除；如果同一 `FCluster::Simplify` 中 fallback 删除了大量三角形，`PerMaterialDeltas` 只记录了折叠部分。

### 2.4 `bPreserveArea` 开启时对 Quadric / EdgeWeight / Simplify 终止条件的影响

**精确结论：没有影响（非体素分支），只是在 Simplifier 外多调用一个后处理。**

| 项目 | 证据/结论 |
|---|---|
| Quadric 构造、属性权重、体积约束 | `Cluster.cpp:484-537` 只依据 `VertexFormat`/UV 面积构造权重；无 `bPreserveArea` 判断。`Simplify` 初始化三角形/边二次型 `MeshSimplify.cpp:961-983`，无 `bPreserveArea`。 |
| EdgeWeight | `Cluster.cpp:562` 固定 `SetEdgeWeight(2.0f)`；与 `DAG.Settings.bPreserveArea` 无关。仅 ray tracing fallback 的 `FoliageOverOcclusionBias` 走另一分支。 |
| 开边界惩罚 | 始终由 `CalcEdgeQuadric` 执行；权重不因 `bPreserveArea` 改。 |
| 误差面积钳制 | `bLimitErrorToSurfaceArea` 默认 `true`（`MeshSimplify.h:92`），Nanite 不关闭；所以 `Error=min(Error,SurfaceArea)` 和 `bIsDisjoint` 始终生效，与 `bPreserveArea` 无关。 |
| Simplify 终止 | `MeshSimplify.cpp:987-1030` 的不变量/公式不含 `bPreserveArea`。目标参数来自 `Cluster.cpp:565-567`：`TargetNumVerts=NumVerts`, `TargetNumTris`, `TargetError=FMath::Square(TargetError)`, `LimitNumVerts=0`, `LimitNumTris=LimitNumTris`, `LimitError=MAX_flt`。 |
| 唯一变化 | `FCluster::Simplify` 结束后按条件调用 `Simplifier.PreserveSurfaceArea()`（非体素分支）；在体素分支则 `ReduceGroup` 跳过/替换父子生成路径。 |
| LODError | `PreserveSurfaceArea` 不改变 `SimplifyError`/`LODError`；体素分支的 `SimplifyError` 来自 `VoxelSize`（见 2.5、2.6）。 |

`FMeshSimplifier::Simplify` 的关键终止代码（供核对，与 `bPreserveArea` 无关）：

```cpp
while( PairHeap.Num() > 0 )
{
    if( PairHeap.GetKey( PairHeap.Top() ) > LimitError )
        break;

    // pop pair; 对 pair 重新执行 EvaluateMerge(..., true)
    float MergeError = EvaluateMerge( Pair.Position0, Pair.Position1, true );
    MaxError = FMath::Max( MaxError, MergeError );

    if( RemainingNumVerts <= TargetNumVerts &&
        RemainingNumTris  <= TargetNumTris &&
        MaxError          >= TargetError )
        break;

    if( RemainingNumVerts <= LimitNumVerts ||
        RemainingNumTris  <= LimitNumTris ||
        MaxError          >= LimitError )
        break;

    // ReevaluatePairs → PairHeap.Add
}
```

见 `MeshSimplify.cpp:987-1030`。随后 fallback 顺序删面直到目标或 limit（`:1032-1056`）。

### 2.5 UE 5.6 体素分支：`NANITE_VOXEL_DATA` 下的 PreserveArea 实现

当 `NANITE_VOXEL_DATA` 为真时，UE 5.6 的 `bPreserveArea` 不再依赖 `PreserveSurfaceArea`，而是将父簇转为体素/砖块表示。以下为精确流程。

#### 2.5.1 DAG 层开关

- `FClusterDAG::ReduceMesh`：
  ```cpp
  #if NANITE_VOXEL_DATA
  if( Settings.bPreserveArea )
  {
      RayTracingScene = MakeUnique< FRayTracingScene >( Clusters, ClusterRangeStart, ClusterRangeNum );
  }
  #endif
  ```
  `Developer/NaniteBuilder/Private/ClusterDAG.cpp:216-221`。该场景供后续 `Voxelize` 进行射线求交。
- `FClusterDAG::ReduceGroup`：
  ```cpp
  bool bAllTriangles = true;
  ...
  bool bVoxels = false;
  #if NANITE_VOXEL_DATA
  FCluster& FirstCluster = Clusters[ Children[0] ];
  bVoxels = !bAllTriangles || Settings.bPreserveArea;
  #endif
  ```
  `ClusterDAG.cpp:754-756,792-796`。只要 `bPreserveArea` 为真，父簇生成走体素路径。
- 若 `bAllTriangles` 且体素开关未启用（或 `VoxelLevel == 0` / `VoxelLevel > FirstCluster.MipLevel + 1`），仍有可能先执行普通合并+简化：
  ```cpp
  if( bAllTriangles )
  {
      uint32 TargetNumTris = NumParents * TargetClusterSize;
  #if NANITE_VOXEL_DATA
      if( !bVoxels || Settings.VoxelLevel == 0 ||
          Settings.VoxelLevel > FirstCluster.MipLevel + 1 )
  #endif
      {
          Merged = FCluster( *this, Children );
          SimplifyError = Merged.Simplify( *this, TargetNumTris );
      }
  }
  ```
  `ClusterDAG.cpp:798-812`。因此体素路径不是所有层强制生效：`VoxelLevel` 控制何时开始；在仍走三角简化的层，由于 `Cluster.cpp:576` 的 `#if !NANITE_VOXEL_DATA`，也不会执行 `PreserveSurfaceArea`。

#### 2.5.2 体素尺寸/数量目标

`ClusterDAG.cpp:814-899` 的体素块：

```cpp
if( bVoxels )
{
    uint32 TotalVerts = 0;
    float SurfaceArea = 0.0f;
    for( uint32 Child : Children )
    {
        TotalVerts  += Clusters[ Child ].NumVerts;
        SurfaceArea += Clusters[ Child ].SurfaceArea;
    }

    int32 TargetNumBricks = NumParents * MaxClusterSize;
    uint32 TargetNumVoxels = ( TotalVerts * 3 ) / 4;

    float VoxelSize = FMath::Sqrt( SurfaceArea / TargetNumVoxels );
    VoxelSize *= 0.75f;

    VoxelSize = FMath::Max( VoxelSize, ChildMaxLODError );

    float EstimatedVoxelSize = VoxelSize;   // 仅调试/保留变量

    while( VoxelSize < SimplifyError )
    {
        FCluster Voxelized;
        Voxelized.Voxelize( *this, *RayTracingScene, Children, VoxelSize );

        if( Voxelized.NumVerts        < TargetNumVoxels &&
            Voxelized.Bricks.Num()    < TargetNumBricks )
        {
            bool bSplitSuccess = SplitCluster< FBVHCluster >( Voxelized, ... );
            ...
            check( bSplitSuccess );
            break;
        }
        VoxelSize *= 1.1f;
    }

    if( VoxelSize < SimplifyError )
        SimplifyError = VoxelSize;
    else
        bVoxels = false;
}
```

精确行号：`TargetNumVoxels` / `VoxelSize` 在 `:825-832`；循环与 `1.1f` 在 `:844-893`；`SimplifyError = VoxelSize` / `bVoxels = false` 在 `:895-898`。

- `VoxelSize` 初值：`sqrt(SurfaceArea / ((3/4)*TotalVerts)) * 0.75`，再用 `max(..., ChildMaxLODError)` 抬到不低于旧误差。
- `SimplifyError` 在 `:790` 初始化为 `MAX_flt`。体素成功时最终取 `VoxelSize`；若失败则回落到普通三角简化（`:902-927`），并在失败后重新计算 `SimplifyError`（`:923-925`）。
- 该路径不计算 `PerMaterialDeltas`，也不调用 `PreserveSurfaceArea`；`bPreserveArea` 在 UE 5.6 体素构建中的直接效果是“保持父簇的表面覆盖体积/采样密度”，而不是对保留顶点做面积外扩。

#### 2.5.3 `FCluster::Voxelize`：表面体素化与射线覆盖率

`Developer/NaniteBuilder/Private/Cluster.cpp:1290-1737`（`FCluster::Voxelize`）：

- 先合并子簇的 `Bounds`、`SurfaceArea`、`VertexFormat`，父 `MipLevel = max(child.MipLevel+1)`，`LODError = max(child.LODError)`，`EdgeLength = max(child.EdgeLength)`（`:1295-1313`）。
- 候选体素：
  - 对子三角形调用 `VoxelizeTri26` 生成表面体素集合（`:1327-1345`）；
  - 若子簇已经是 bricks，按 `Child.LODError * 0.5 / VoxelSize` 扩展体素范围，并传播 `ExtraVoxels`（`:1367-1436`）。
  - `VoxelizeTri26` 定义在 `Developer/NaniteUtilities/Public/Rasterizer.h:377`；`VoxelizeTri6` 同文件 `:335`。
- 对每个候选体素：
  - 中心 `VoxelCenter = (Voxel + 0.5) * VoxelSize`（`Cluster.cpp:1452-1454`）；
  - `NumRays > 1` 时批量生成 16 条射线，用 `FRayTracingScene::Intersect16` 求交（`:1468-1510`）；`NumRays==1` 时单射线 + `TestCrosshair`（`:1560-1585`）；
  - 只保留 `HitCount > 0` 的体素（`:1588-1642`）；命中采样 `HitCluster` 的材质、属性、法线；
  - 记录覆盖率 `Coverage = HitCount / RayCount` 进入 `CoverageHeap`，后续按覆盖率裁剪（`NumRays > 1 && !bVoxelOpacity`）；
  - 用 27 邻域把裁剪体素的覆盖率按 `1 - (1-a)(1-b)` 传播给邻居（`:1645-1685`）；
  - 丢弃的体素进入 `ExtraVoxels`，在更高层继续采样（`:1639-1641,1658-1659`）；
  - 若一个体素都没命中，源码用子树第一个顶点所在体素作为兜底（`:1712-1731`），注释标为 VOXELTODO。
- `VoxelsToBricks`（`:1739-1808+`）把每 4×4×4 体素压成 `FBrick`，记录 `VoxelMask` 与 `Position`；父簇以 bricks 而非三角形存储。
- 这套机制的本质是“体积覆盖/可见性采样”，所以能避免远景离散叶片在 LOD 中被削减到透明；但它改变簇的表示、依赖 `RayTracingScene` 与碰撞/射线 BVH，和纯三角网格简化是两套系统。

> 注意：不要把 `FMeshSimplifier::PreserveSurfaceArea` 与 Voxel path 混为一条路径；在 UE 5.6 的体素构建中前者被 `#if !NANITE_VOXEL_DATA` 排除。Maho 当前是三角层级，若要“UE 5.6 同款 PreserveArea”需要先明确采用哪条路径。

### 2.6 `ClusterDAG` 父节点 `LODError` 的精确公式与传播

#### 2.6.1 叶簇与初始值

- `FCluster` 的 `LODError` 默认 `0.0f`、`SurfaceArea` 默认 `0.0f`、`EdgeLength` 默认 `0.0f`（`Developer/NaniteBuilder/Private/Cluster.h:191-193`）。
- `FCluster::Bound()` 只计算 `Bounds`、`SphereBounds`、`LODBounds`、`SurfaceArea`、`EdgeLength`，**不设置 `LODError`**（`Cluster.cpp:911-947`）。叶簇 `LODError` 默认为 0。
- 叶标记靠 `EdgeLength < 0`：`AddMesh` 里每个 base cluster 在构造后 `EdgeLength *= -1.0f`（`ClusterDAG.cpp:193-194`）；trim 路径再次取负（`NaniteBuilder.cpp:566-568`）。`ReduceGroup` 中 `bLeaf = Cluster.EdgeLength < 0.0f`，叶用于 `MinLODError` 的 `-1.0f`（`ClusterDAG.cpp:769-776`），不影响 `ChildMaxLODError` 的 max 计算（`LODError` 仍为 0）。

#### 2.6.2 子误差汇总与父误差

`ReduceGroup` 中的完整逻辑（`ClusterDAG.cpp:754-782, 929-946`）：

```cpp
bool bAllTriangles = true;
float ChildMinLODError = MAX_flt;
float ChildMaxLODError = 0.0f;
for( uint32 Child : Children )
{
    FCluster& Cluster = Clusters[ Child ];
    bAllTriangles = bAllTriangles && Cluster.NumTris > 0;
    bool bLeaf = Cluster.EdgeLength < 0.0f;
    float LODError = Cluster.LODError;

    ChildMinLODError = FMath::Min( ChildMinLODError, bLeaf ? -1.0f : LODError );
    ChildMaxLODError = FMath::Max( ChildMaxLODError, LODError );
    ...
}

FCluster Merged;
float SimplifyError = MAX_flt;

// 三角简化分支
Merged = FCluster( *this, Children );
SimplifyError = Merged.Simplify( *this, TargetNumTris );

// 或体素分支
SimplifyError = VoxelSize;   // 成功时 (ClusterDAG.cpp:895-896)

float ParentMaxLODError = FMath::Max( ChildMaxLODError, SimplifyError );
for( uint32 Parent = ParentStart; Parent < ParentEnd; Parent++ )
{
    Clusters[ Parent ].LODBounds = ParentLODBounds;
    Clusters[ Parent ].LODError  = ParentMaxLODError;
    Clusters[ Parent ].GeneratingGroupIndex = GroupIndex;
}

Groups[ GroupIndex ].MinLODError      = ChildMinLODError;
Groups[ GroupIndex ].MaxParentLODError = ParentMaxLODError;
Groups[ GroupIndex ].MipLevel         = Clusters[ Children[0] ].MipLevel;
```

关键行号：

| 量 | 精确行 |
|---|---|
| `ChildMinLODError` / `ChildMaxLODError` 初始化 | `ClusterDAG.cpp:760-761` |
| 子簇 `LODError` 读取与 max | `ClusterDAG.cpp:769-776` |
| 普通合并构造 `FCluster(DAG, Children)` | `ClusterDAG.cpp:809`，构造内 `LODError = max(child.LODError)` 在 `Cluster.cpp:268-315`（`:311`） |
| 普通简化 `SimplifyError = Merged.Simplify(...)` | `ClusterDAG.cpp:810`，失败重试：`:924-925` |
| 体素 `SimplifyError` | `ClusterDAG.cpp:790`（初始 `MAX_flt`）、`:895-896` |
| **父误差公式** | **`ClusterDAG.cpp:929`** |
| 写入每个父簇 | `ClusterDAG.cpp:932-937`（`LODError` 在 `:935`） |
| 写入组 | `ClusterDAG.cpp:939-946`（`MaxParentLODError` 在 `:942`） |
| 根组显式封顶 | `ClusterDAG.cpp:572-585`：`MaxParentLODError = 1e10f`（`:578`），`MinLODError = -1.0f`（`:579`） |

因此，**父 LODError = `max(max_i(child_i.LODError), SimplifyError)`**，不是 `Σ`，也不是 `maxChild + SimplifyError`。`SimplifyError` 本身是**本次组内新生成父簇的局部误差**（三角路径为 `FCluster::Simplify` 的返回值，体素路径为最终 `VoxelSize`），而不是到原始高模的总误差；总误差通过叶子从下往上传播的 max 继承。

#### 2.6.3 三角路径 `SimplifyError` 的单位/缩放

- `FCluster::Simplify` 先把所有顶点按二的整数次幂缩放到 `TriangleSize ≈ 0.25`，只改浮点指数；`TargetError *= PositionScale`（`Cluster.cpp:466-482`）。位置尺度不变目标：
  ```cpp
  FFloat32 CurrentSize( FMath::Max( TriangleSize, THRESH_POINTS_ARE_SAME ) );
  FFloat32 DesiredSize( 0.25f );
  int32 Exponent = FMath::Clamp( (int)DesiredSize.Components.Exponent
      - (int)CurrentSize.Components.Exponent, -126, 127 );
  FloatScale.Components.Exponent = Exponent + 127;
  float PositionScale = FloatScale.FloatValue;
  ```
  `Cluster.cpp:466-476`；`TargetError *= PositionScale` 在 `:482`。
- 调用：
  ```cpp
  float MaxErrorSqr = Simplifier.Simplify(
      NumVerts, TargetNumTris, FMath::Square( TargetError ),
      0, LimitNumTris, MAX_flt );
  ```
  `Cluster.cpp:565-567`。
- 返回：
  ```cpp
  float InvScale = 1.0f / PositionScale;
  ...
  return FMath::Sqrt( MaxErrorSqr ) * InvScale;
  ```
  `Cluster.cpp:606-619`。`MaxErrorSqr` 命名来自 `Simplify` 的目标误差平方口径；`MaxError` 在 `FMeshSimplifier::Simplify` 内是 `max` 所有实际折叠的 `EvaluateMerge` 误差（`MeshSimplify.cpp:1004-1005`）。
- `FCluster::Simplify` 的早退：`if ((TargetNumTris >= NumTris && TargetError == 0.0f) || LimitNumTris >= NumTris) return 0.0f;`（`Cluster.cpp:434-437`）。父生成时 `TargetError` 默认 0、`LimitNumTris=0`，因此不会因 `LimitNumTris` 早退。
- 归一口径：`LODError` 最终是两个长度量纲量（缩放后的局部误差还原长度 + 子误差）的 max；`PositionScale` 仅用于数值精度，不改变物理单位。

#### 2.6.4 体素路径的 `SimplifyError`

- 在 `ReduceGroup` 中，`SimplifyError` 初始 `MAX_flt`（`:790`）。体素循环最终找到满足 `NumVerts < TargetNumVoxels && Bricks.Num() < TargetNumBricks` 的尺寸后，`SimplifyError = VoxelSize`（`:895-896`）。若体素未成功，回落三角简化，`SimplifyError` 被 `Merged.Simplify` 覆盖（`:924-925`）。
- 体素父误差因此 = `max(ChildMaxLODError, VoxelSize)`，见 `:929`；这与普通路径形式相同，只是 `SimplifyError` 的物理来源不同。
- `Voxelize` 自身把父 `LODError = max(child.LODError)`（`Cluster.cpp:1309`），但 `ReduceGroup` 随后会用 `ParentMaxLODError` 覆盖每个父簇（`ClusterDAG.cpp:935`）。
- 体素尺寸初值被 `max(VoxelSize, ChildMaxLODError)` 钳制（`ClusterDAG.cpp:832`），所以体素路径的 `SimplifyError` 一般不小于子 max；但父公式仍显式 `max`，保持单调性。

#### 2.6.5 后续使用（证明 max 语义的上下文）

- `FindCut` 将 `-LODError` 放入 `FBinaryHeap<float>`，以最大误差为堆顶（`ClusterDAG.cpp:955-967`）；下降时检查 `ChildCluster.LODError <= MinError`（`:1019`），依赖父误差不小于子误差的单调性。这与 max 累积直接配套。
- `NaniteEncode` 把 `LODError` 与 `EdgeLength` 以 `FFloat16` 打包写入 `LODErrorAndEdgeLength`（`NaniteEncode.cpp:907`）；组/节点 `MinLODErrors/MaxParentLODErrors` 以 `FFloat16` 编码（`:945-971,3303-3343`）。因此该误差最终参与运行时 LOD 选择，而不是仅供构建统计。

#### 2.6.6 与 Maho 当前验证公式的对照

- UE 5.6：`ParentMaxLODError = max(ChildMaxLODError, SimplifyError)`（`ClusterDAG.cpp:929`）。
- Maho 验证：`Prior` 为 children 的 `Node.Error` 最大值（`GeometryHierarchyValidation.h:438,443`），`Local` 为本次组内父面相对子面的最大角点位移（`Metrics` 内 `Distance` 计算，`:466,490`）；最终 `Node.Error = Up(Prior + Local)`（`:515`）。
- 两者不是同一个量：
  - UE 的 `SimplifyError` 是 QEM 最大**局部代价**（不是可证明的空间距离上界）；
  - Maho 的 `Local` 是 `Metrics` 通过 witness 对应计算出的**空间位移上界**，`Prior + Local` 是三角不等式意义下的保守路径上界。
- 因此不能把 Maho `Node.Error` 简单改成 `max` 就认为“对齐 UE”；那会削弱 Maho 自身上界证明。应保留加法保守界，若运行时需要 UE 式 LOD 选择，另设独立字段/语义，并在文档中标明。

---

## 3. 可复用数学/算法清单

| # | 名称 | UE 精确位置 | 复用级别 | 依赖/说明 |
|---|---|---|---|---|
| 1 | 开边界/非流形边检测（同材质反向索引边 + 位置反向边、属性缝权重减半） | `Developer/MeshSimplifier/Private/MeshSimplify.cpp:117-181`；`Quadric.cpp:13-39` | **direct-port** | 纯位置哈希 + 半边概念。Maho 已有 `FSpoke::Open()/Seam` 与 `Constrain`，可将其判据精确统一。 |
| 2 | 边直线约束二次型 `a=Weight*Length`, `a(I-nnᵀ)` | `Developer/MeshSimplifier/Private/Quadric.cpp:13-39`；`Quadric.h:163-213`；`FQuadric::Add` `Quadric.cpp:300-320` | **direct-port** | 需要“点到直线”二次型。Maho `Constrain` 当前已用 `2*L` 权重，见 `GeometrySimplifyReduction.h:394-405`。 |
| 3 | `bLimitErrorToSurfaceArea`：per-wedge 按面积钳制、总误差按面积钳制 | `MeshSimplify.cpp:522-523,535,542-550` | **direct-port** | 仅需每三角形面积 `a`。注意 Nanite 默认启用，普通静态网格简化器会关闭（`QuadricMeshReduction.cpp:330`）。 |
| 4 | `bIsDisjoint` 孤立微三角形/叶片误差按面积计 | `MeshSimplify.cpp:540,548-549` | **direct-port** | 需要 `AdjTris.Num()` 与 `VertDegree` 的折叠邻域统计。Maho 已有拓扑/witness 拒绝机制，可直接加在候选误差层。 |
| 5 | 按材质/分区净面积增量累计 | `MeshSimplify.cpp:659-678`；字段 `MeshSimplify.h:102-108` | **direct-port** | 需要 `MaterialIndex`/section、三角面积。注意 UE 不记录 fallback 删面的面积；Maho 必须显式决定是否也补偿删除。 |
| 6 | `PreserveSurfaceArea` 开放边界法线平均 + 面积/周长位移 | `MeshSimplify.cpp:1187-1320` | **adapt-interface** | 数学核心可直接移植；依赖 `PerMaterialDeltas`、`EdgeQuadricsValid`、`CornerFlags::LockedVertMask`、`ForAllVerts`、`FRandomStream`。落地前必须补零周长、新位置碰撞、翻面/退化复核。 |
| 7 | 开放边界法线的边长加权、随机 Scale `[0.75,1.25)`、`|n̄|²` 修正 | `MeshSimplify.cpp:1275-1288,1301-1319` | **direct-port** | 建议保留数学；随机数改成确定性 seed/hash 以保证 Maho 可复现构建。 |
| 8 | 孤立岛向岛心收缩（ray tracing foliage bias） | `MeshSimplify.cpp:1061-1185` | **adapt-interface** | 需要按位置构建岛屿 BFS、共享顶点/锁点排除；与面积保护方向相反，只在需要降低 RT proxy 遮挡时使用。 |
| 9 | DAG 父误差 `max(childMax, SimplifyError)` | `ClusterDAG.cpp:760-776,929-946` | **direct-port** | 纯 max 组合；体素/三角两种 `SimplifyError` 来源不同。Maho 若做 UE 式选择可另建字段。 |
| 10 | 二的整数次幂位置缩放以保精度 | `Cluster.cpp:466-482`；Maho 已移植到 `GeometrySimplifyReduction.h:208-210` | **direct-port** | 只改浮点指数，不改尾数；缩放后目标误差同步缩放、返回时反缩放。 |
| 11 | 体素尺寸/数量目标：`TargetNumVoxels=(TotalVerts*3)/4`、`VoxelSize=sqrt(Area/Target)*0.75`、`max(ChildMaxLODError)`、`*=1.1` | `ClusterDAG.cpp:814-899` | **adapt-interface** | 依赖模型的目标顶点数、砖块上限、BVH/射线场景。可独立复用公式，但整体路径不建议直接搬。 |
| 12 | 表面体素化：三角体素候选 + 覆盖率射线 + NDF + coverage pruning + 4³ bricks | `Cluster.cpp:1290-1737,1739-1808+`；`Rasterizer.h:335,377` | **reference-only**（若 Maho 无 RT/BVH 构建器） | 需 `FRayTracingScene`、光线生成（Sobol/Owen scrambling）、属性插值、体素格式与运行时 brick 解码；整条路径成本高。 |
| 13 | 三角形/属性二次型 `a` 即面积、`WEIGHT_BY_AREA`、Hoppe 属性度量的 `g,d` 求解 | `Quadric.cpp:41-96,185-338`；`Quadric.h:8-20,326-352` | **direct-port**（Maho 已据此前蒸馏实现） | 面积字段需保持 double `QScalar`；Maho 已在 `FQuadric`/`FMetric` 中复用。 |
| 14 | 随机删三角形 fallback | `MeshSimplify.cpp:1032-1056` | **reference-only** | 与 Maho "禁止靠删面补指标"（`GeometryHierarchy.md:54`）冲突；不要直接移植。 |

---

## 4. 对 Maho `GeometryBuilder` 的落地裁剪建议

### 4.1 现状核对

- Maho 的消减器 `FReducer` 已经复用 UE 5.6 的：
  - 位置哈希/半边开边判定（`FSpoke::Open()`，`GeometrySimplifyReduction.h:32-39`；`Node.Open`，`:45,224-288`）；
  - 开边界全权线约束（`Constrain`，`:391-405`，与 UE `EdgeWeight=2.0` 对应）；
  - 与位置缩放（`Scale`，`:208-210`）、度罚项（`:795-797`）、QEM 优化与翻面拒绝（`:713-799`）；
  - 目标 fallback 不是 UE 的随机删面，而是“同 section 最小面积面”确定性跳过（`:1133-1170`），并且有 witness 以保证覆盖（`:950-1064`）。
- Maho **没有** `PreserveSurfaceArea`、**没有**按材质/分区的 `PerMaterialDeltas`、**没有**体素数据路径。当前 `GeometrySimplifyReduction.h` 全文没有面积补偿字段或函数。
- Maho 的误差公式 `Node.Error = max(child.Error) + Local`（`GeometryHierarchyValidation.h:515`）是保守空间上界，不是 UE 的 QEM `max` 语义。

### 4.2 `GeometrySimplifyReduction.h` 落地建议

**建议先做“可选后处理”，不改 QEM 主体、不影响现有默认行为。**

1. **新增显式开关与统计（不要偷开）**
   - 在 `FReducer`/`Run` 增加可选 `bPreserveArea`（默认 false）或单独入口；在 `FReduction::Stats`/新增结构里记录：每个 section 的 `AreaBefore`、`AreaAfter`、`OpenEdgeLength`、被跳过补偿的原因。
   - 理由：UE 该机制是启发式后处理（源码注释承认角点不精确，`MeshSimplify.cpp:1298`），不能伪装成 QEM 的一部分；默认关闭可保护现有确定性和测试。

2. **面积账本放在 `Commit`/`Initialize` 的显式位置**
   - 与 UE 对齐：初始 `SurfaceArea` 按 section 求；每次 `Commit` 对受影响面“旧面积减、新面积加”。但 Maho 的 `Commit` 内已经有 `Row.Vanishes()`、`F.Metric.Build` 和顶点恢复流程（`GeometrySimplifyReduction.h:902-948`），可以在此更新 per-section delta。
   - **必须明确 fallback 删除的处理**：UE `RemoveTri` 不更新面积账本（`MeshSimplify.cpp:812-831,1032-1056`）；Maho 的 fallback 是 `Skip` 最小面积面（`GeometrySimplifyReduction.h:1133-1170`）。建议只把**实际边折叠**计入 `LostArea`，不把 fallback `Skip` 计入（与 UE 一致），并在报告中说明“面积守恒是启发式，不是全覆盖保证”。若要求覆盖 fallback 删除，需要单独设计，否则会把“删除”伪装成“保面积”，违反 R0。

3. **后处理位置**
   - 放在 `FReducer::RunOnce` 完成折叠、`Export` 之前；或者放在 `Run` 最终 `Trial` 接受之后、写出前。后处理只移动非锁定位置，不改变拓扑/witness。
   - 移动后必须重新：
     - 计算每个受影响三角的面积、绕序/法线方向；
     - 检查与任何既有 `PositionId` 的碰撞（Maho 的 `FPositions`/`Positions` 要求同位置同 ID；新重合会破坏层级校验）；
     - 检查翻面/退化（可利用现有 `Normal`/`SignedUv` 检查）；
     - 重算包围盒与 `LocalError`，确保 `Metrics` 的证明仍成立。
   - 任一项失败时回滚该次补偿（保留未补偿结果），记录原因；不要像 UE 那样无后验保护。

4. **数学精确复用（建议直接移植的部分）**
   - 选“净损失最大 section”；
   - 开放边界边检测建议遵循 UE 的“同 section 视为材质”的口径，而不是单纯 `E.Open()`：`FSpoke::Open()` 是拓扑开边，可能包含 UV/属性拆分造成的非几何开边。UE 的 `PreserveSurfaceArea` 在 `EdgeQuadricsValid` 预筛后再按位置找反向边，且不比较材质；Maho 有 `E.Seam`/`SignedUv`，应当建立“几何开放边界”的独立判定，确保 UV 缝不被计入周长。
   - 边界法线：`FaceNormal × Edge` 然后归一化；按 `EdgeLength` 加权到所有未锁定位置顶点；
   - 损失量：`-ΔA`；周长：`Σ EdgeLength`；
   - `DilateDistance = -ΔA / Perimeter`；
   - 顶点位移：`n̄ / |n̄|² * (Scale * DilateDistance)`，`Scale ∈ [0.75,1.25)`；
   - 全局拒绝：`-ΔA > 4 * ThisArea`；
   - 锁定位置：严格跳过 Maho 的 `Locks`（`GeometryHierarchyValidation.h:108-133` 的 ownership 锁；`GeometryHierarchyBuild.h:484-485` 的 `SameBoundary` 证书依赖所有跨组边界不变）。

5. **精度与确定性**
   - Maho 已有 `Scale`（二的幂）与 `FVec`（binary64）路径（`GeometrySimplifyReduction.h:208-210,508,717-722`）。面积累计、法线累计、`DilateDistance` 用 double；最终写回 `float` 时再按现有 `Store` 语义舍入。
   - UE 用 `FRandomStream(NumEdges)` 的随机抖动；Maho 不应引入平台/顺序依赖的随机。建议用基于稳定输入（section、聚类/组 id、边界边数）的确定性 hash 映射到 `[0.75,1.25)`，或先以 `Scale=1` 实现，同时把抖动做成可开关的审计项。无论哪种，必须保证同一输入重复构建字节一致。

6. **必须补的边界保护（UE 原实现没有的）**
   - `Perimeter <= epsilon` 直接返回，避免 `DilateSurfaceArea / Perimeter` 除零/NaN（`MeshSimplify.cpp:1299` 没有显式保护）。
   - `DilateSurfaceArea`/`ThisArea`/`Perimeter` 非有限时拒绝。
   - `LengthSqr` 已有 `>0.1f` 阈值可沿用（`MeshSimplify.cpp:1314`）；但 Maho 还要检查位移后的三角形面积不消失、不翻转、不产生重复位置。
   - 位移后若任一受影响 `FNode` 的 `FSpoke` 拓扑/顶点位置映射不再满足 `Positions` 唯一性，必须回滚。
   - 不要将补偿用于 locked/section 边界/跨组共享位置；`SameBoundary` 的 exact certificate 不能被破坏（`GeometryHierarchyValidation.h:108-133,219-269`）。

7. **误差字段**
   - 若 Maho 最终提供 `PreserveArea`，建议把后处理造成的 `Local` 位移计入 `Metrics` 的空间上界（现有 `Metrics` 会在构建时比较 witness 角点，若后处理在 `Export` 前并重算，会自然进入 `Node.Error`）。但注意 UE 的 `LODError` **不包含**该位移（`Cluster.cpp:577-619`）；Maho 若把 `Node.Error` 当保守空间上界，应包含；若把某字段当 UE 兼容 LOD 度量，应记录“未含 preserve 位移”。两种口径分开写文档，不要混用。
   - 这比 UE 更严格，属于 Maho 自身安全边界，不应为了“像 UE”而删掉。

### 4.3 `GeometryHierarchyValidation.h` 落地建议

1. **面积补偿的独立验证**
   - 在 `FReductionGroup`/`FNode` 增加可选的统计字段（建议 double）：`AreaBefore/AreaAfter`、`PreservedSections`、`PreserveRejected`。`Metrics` 目前只校验 witness/Contractions/Frames（`:403-517`）；若启用面积保护，应新增：
     - 每个 section 的父面总面积与子面总面积之差与构建统计一致（浮点容差使用 Maho 的 upper-bound 风格）；
     - 每个移动后顶点仍在原 cluster 的几何包围盒/邻域内（可用现有 `Lo/Hi` 扩展）；不能出现新重合；
     - 锁定位置集合 `Locks` 完全不动，`SameBoundary` 仍通过；
     - 翻转/退化面为 0（现有 `Fold`/`Usable` 逻辑可复用）。
   - 注意：`AreaBefore/AreaAfter` 只能作为**启用了 preserve 选项时**的构建策略检查，不能作为“任何简化都必须保面积”的全局硬约束——UE 本身不保证（`MeshSimplify.cpp:1294` 明确允许继续损失面积；没有后验校验）。

2. **误差公式：保留保守上限，不要直接改成 max**
   - 当前 `Node.Error = Up(Prior + Local)` 依赖 `Prior=max(children.Error)` 与 `Local=max 角点位移`（`GeometryHierarchyValidation.h:438-443,466,490,515`）。这是 Maho 的保守空间上界，和 UE 的 QEM `max(ChildMax, SimplifyError)` 不同口径。
   - 建议**不要**把 `:515` 改为 max。若要支持 UE 兼容的选择行为，在 `FNode` 新增独立字段（如 `LodMetricError`），用 UE 语义 `max(max child, localSimplifyMetric)` 计算，并明确它与 `Node.Error` 的区别；这样后续 LOD/选择器可以选口径，而验证器仍独立证明旧上界。
   - 现有 `docs/ue_distill/GeometryHierarchy.md:59,61` 和既有报告已明确“Maho 的加法保守界与 UE QEM 不同”；本次源码核对再次确认 UE 公式是 `max`（`ClusterDAG.cpp:929`）。不要因本报告而破坏既有证明。

3. **`SameBoundary` / `FContractions` 不可放宽**
   - 面积后处理移动的是位置，可能导致 witness 角点位置改变，但 Maho 的 `SameBoundary` 只对锁定位置/边做精确比较（`:219-269`），`FContractions` 校验位置映射（`:309-356`）。若补偿只动非锁定位置，应仍满足；但必须将新增的“移动后位置映射”纳入 `FPositions` 的唯一性检查（`:64-77,81-105`）。
   - 若补偿使某顶点与另一 `PositionId` 重合，`FPositions` 会拒绝/校验失败；应在构建期直接拒绝该补偿，而不是让层级安装失败。

4. **文档/回归**
   - 在 `GeometryHierarchy.md` 增加“面积补偿可选、默认关闭、heuristic、不影响拓扑证书”的说明与单测（开边 UV 缝、零周长、顶点被锁、极端损失、移动后翻转/碰撞、fallback 删除不应被补偿）。
   - 测试中同时断言：locked positions 不动；三角形数/witness/拓扑不变；面积统计与构建记录一致；`Node.Error` 不降低（若后处理增加位移，保守上界应不下降或按实际重算）。

### 4.4 明确不建议搬的 UE 路径

- **不建议把 `NANITE_VOXEL_DATA` 的体素/射线构建整条搬入 Maho。** 它依赖 `FRayTracingScene`、体素/Brick 运行时表示、属性插值、覆盖率/NDF、以及 `VoxelLevel`/`NumRays` 等设置；Maho 当前是 triangle cluster DAG（`FCluster` + `FReduction`）且无对应运行时体素解码。若真的要做“UE 5.6 同款 foliage preserve”，那是一次数据结构/运行时表示升级，不是局部简化器补丁。
- **不建议搬 UE 的随机删面 fallback**（`MeshSimplify.cpp:1032-1056`）。Maho 的 witness/`Skip` 删除策略已有既定不变量，R0 原则下不应为了对齐 UE 引入“无面积账本”的删除路径。
- **不建议搬 UE 的“无后验保护”** 到 Maho。Maho 的 `Refresh`、`Evaluate`、`SameBoundary`/`FPositions` 是比 UE `FMeshSimplifier` 更强的正确性边界；面积补偿必须服从这些边界，而不是反过来让校验器放宽。
- **不建议把 `FRandomStream` 种子/具体伪随机序列作为必须复现项**。UE 的 `Scale` 抖动是启发式去规律性；Maho 首要目标是确定性、可验证，优先 deterministic hash 或固定 `Scale=1`。

---

## 5. 证据索引（此次实际读取的主要符号与行号）

| 主题 | UE 证据 |
|---|---|
| 设置与默认值 | `Runtime/Engine/Classes/Engine/EngineTypes.h:3027-3029,3128-3136` |
| DDC 版本化 | `Runtime/Engine/Private/EngineTypes.cpp:202-213` |
| UI | `Developer/NaniteUtilities/Public/NaniteLayout.h:788-789` |
| Assembly 继承 | `Developer/MeshBuilder/Private/StaticMeshBuilder.cpp:279-286` |
| DAG 参数传递 | `Developer/NaniteBuilder/Private/NaniteBuilder.cpp:447-457` |
| `FSettings::bPreserveArea` | `Developer/NaniteBuilder/Private/ClusterDAG.h:70-82` |
| 非体素调用 `PreserveSurfaceArea` | `Developer/NaniteBuilder/Private/Cluster.cpp:572-579` |
| 体素场景/开关 | `Developer/NaniteBuilder/Private/ClusterDAG.cpp:216-221,754-756,792-812,814-899` |
| 体素化实现 | `Developer/NaniteBuilder/Private/Cluster.cpp:1290-1737,1739-1808+` |
| `CalcEdgeQuadric` 开边界检测 | `Developer/MeshSimplifier/Private/MeshSimplify.cpp:117-181` |
| 边二次型数学 | `Developer/MeshSimplifier/Private/Quadric.cpp:13-39`；`Quadric.h:163-213`；`Quadric.cpp:300-320` |
| 三角二次型 `a=面积` | `Developer/MeshSimplifier/Private/Quadric.cpp:41-96,185-338` |
| Cluster 外部边锁定 | `Developer/NaniteBuilder/Private/Cluster.cpp:136-151,541-558` |
| 锁点折叠约束 | `Developer/MeshSimplifier/Private/MeshSimplify.cpp:59-66,284-285,399-418,604-606` |
| 面积钳制 / 孤立片 | `Developer/MeshSimplifier/Private/MeshSimplify.cpp:522-523,540-550,552-570` |
| 面积增量账本 | `Developer/MeshSimplifier/Private/MeshSimplify.cpp:659-678` |
| fallback 删除不记账 | `Developer/MeshSimplifier/Private/MeshSimplify.cpp:812-831,1032-1056` |
| `PreserveSurfaceArea` 全算法 | `Developer/MeshSimplifier/Private/MeshSimplify.cpp:1187-1320` |
| 岛屿收缩 | `Developer/MeshSimplifier/Private/MeshSimplify.cpp:1061-1185` |
| `FCluster::Simplify` 缩放/误差 | `Developer/NaniteBuilder/Private/Cluster.cpp:432-619` |
| 父 LODError max 公式 | `Developer/NaniteBuilder/Private/ClusterDAG.cpp:760-776,929-946` |
| 根组封顶 | `Developer/NaniteBuilder/Private/ClusterDAG.cpp:572-585` |
| LOD 选择/单调性 | `Developer/NaniteBuilder/Private/ClusterDAG.cpp:949-1023` |
| LODError 编码 | `Developer/NaniteBuilder/Private/NaniteEncode.cpp:907,945-971,3303-3343` |
| Maho 现有实现 | `Plugins/Rendering/GeometryBuilder/Public/GeometryBuilder/GeometrySimplifyReduction.h:38,224-288,391-405,722-725,902-948,1133-1170` |
| Maho 误差/校验 | `Plugins/Rendering/GeometryBuilder/Public/GeometryBuilder/GeometryHierarchyValidation.h:219-269,438-443,466,490,515,554` |
| Maho 根构建调用 | `Plugins/Rendering/GeometryBuilder/Public/GeometryBuilder/GeometryHierarchyBuild.h:459-489` |

---

## 6. 一句话结论

- **非体素路径**：`bPreserveArea` 不进入 `FMeshSimplifier`，而是在 `FCluster::Simplify` 末尾调用 `PreserveSurfaceArea`：按材质聚合折叠净面积损失，选损失最大材质，以开放边界 `Perimeter` 为分母、`EdgeNormal = normalize((FaceNormal × Edge))` 的边长加权平均法线为方向，按 `Scale∈[0.75,1.25)` 和 `1/|n̄|²` 修正位移；损失超过剩余面积 4 倍则放弃。该实现只在折叠后生效，不改 QEM、EdgeWeight、终止条件，不参与 LODError，也没有自交/翻面/退化后验保护。
- **体素路径**（`NANITE_VOXEL_DATA`）：UE 5.6 的 `bPreserveArea` 实际选择的是表面体素化/射线覆盖重建，`SimplifyError` 取 `VoxelSize`，不是 `PreserveSurfaceArea` 的顶点外扩；不能把两条路径混为一谈。
- **DAG 误差**：`ParentMaxLODError = max(ChildMaxLODError, SimplifyError)`（`ClusterDAG.cpp:929`），不是线性累加；这条公式与 `FCluster` 构造时的子 max 初始化、体素尺寸的 `ChildMaxLODError` 下限共同保证误差单调性。
