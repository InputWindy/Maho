# UE 5.6 大世界分区 / LWC / DataLayer·HLOD 工业蒸馏

> **定位**：面向 Maho Engine（C++20、右手 +Y Up / -Z Forward、Reverse-Z、列主序 `FMat4`、RHI Bindless + BDA、`R32G32_UInt` VisBuffer、全链路 CPU 无头确定性）的 Wave A 落盘参考。服务两份下游产物：`<repo-root>/docs/WORLD_PARTITION_ARCHITECTURE.md`（架构契约冻结）与后续 `Plugins/WorldPartition` + `GameWorld` 实现单。
>
> **证据基线**：只读侦察 4 个 UE 5.6 子树——① `RuntimeSpatialHash` / `RuntimeHashSet`；② Cell 流送状态机与 `WorldPartitionStreamingPolicy`；③ `DataLayer` 与 `HLOD`；④ LWC（Large World Coordinates）与相机相对渲染。共实际打开 40 个 UE 文件（`Engine/Source` 与 `Engine/Shaders`），所有结论均附相对路径与实测行号。
>
> **路径脱敏约定**：UE 源码统一写作 `Engine/Source/...`、`Engine/Shaders/...`；Maho 统一写作 `<repo-root>/...`。本文不含任何盘符、用户名、主机名、组织名、内部项目代号或仓库路径。
>
> **采样说明**：本报告基于 UE 5.6 源码语料整理，部分扩展逻辑（如卸载迟滞带、部分运行期调试开关）可能因具体发行版或定制扩展而异。凡涉及可选扩展行为处，本文以「**扩展行为**」标注并给出通用默认语义，移植到 Maho 时均需独立评估并按 Maho 契约落盘。
>
> **证据等级**：
> - `[已核验]`：实际读过源码并记录行号；
> - `[推导]`：由已核验原语组合出的工程模板，不是 UE 原文；
> - `[语料外]`：实现位于本次未读取的模块（如 `Engine/Source/Runtime/Renderer` 的具体 Pass、`Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionLevelStreamingPolicy.cpp` 之外的 ULevelStreaming 完整调度），只给契约，不编造实现。

---

## 〇、结论速览

1. **UE 的「混合粒度」不是一种文件格式，而是「一张网格 + 多分辨率层级」**：同一世界被切成 `CellSize << Level` 的多层正方形网格，各层覆盖**同一个**世界 AABB，且满足不变式 `CellSize_L × GridSize_L = CellSize_0 × GridSize_0`（层 L 上格边长为 `CellSize<<L`，格数为 `GridSize>>L`）。大物体自然落到高层、小物体落到 0 层。Maho 的"三级混合粒度"应当**照抄这条层级数学**，而不是发明三套互不相干的网格。`[已核验]` `Engine/Source/Runtime/Engine/Private/WorldPartition/RuntimeSpatialHash/RuntimeSpatialHashGridHelper.cpp:42-96`
2. **格坐标量化的唯一正确公式是 `floor((Pos - Origin) / CellSize + GridSize * 0.5)`**——`Origin` 是网格**中心**而非左下角，`+0.5*GridSize` 是把中心对齐偏移折进公式。写错这一项会在负坐标象限产生整格错位。`[已核验]` 同上 `:97-105`、`:79-90`
3. **LWC 与分区网格的交汇点是一个显式断言**：`IsValidCoords()` 用 `int64` 算线性索引 `Y*GridSize+X` 并 `ensureMsgf(Index >= 0, "World Partition reached the current limit of large world coordinates.")`。也就是说 UE 把"格坐标索引溢出"当作大世界的第一道精度防线。`[已核验]` 同上 `:45-56`
4. **范围查询是"逐层独立求交"**：`GetCells(Sources, …)` 对每个 StreamingSource 的每个 shape，遍历**所有**网格层各做一次球/球扇求交；某一层有没有格子取决于烘焙时谁被放进了那一层，而不是查询时做 LOD 选择。这意味着**流送粒度是烘焙期决策**，运行期只做几何求交 + 状态映射。`[已核验]` `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeSpatialHash.cpp:381-459`
5. **优先级是一个纯标量积，不是启发式**：`SortingPriority = clamp(d²/radius², 0, 1) × (cosθ*0.5+0.5)`，其中 `cosθ` 在源点已落在 cell 内容 AABB 内时被硬置为 `-1`（→ 视角因子 0，最高优先级）。排序键序列固定为「源优先级 → 层级降序 → cell 自定义优先级 → 空间排序优先级」。`[已核验]` `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeCellData.cpp:59-136`
6. **"分帧激活预算"在 UE 里是一个整数闸门，不是时间片**：`wp.Runtime.MaxLoadingStreamingCells`（默认 **4**）限制**每帧新发起的 cell 加载/激活个数**；时间维度则由 `wp.Runtime.UpdateStreamingStateTimeLimit`（默认 **0 = 关闭**）控制是否走增量更新路径，且只在多 world partition 时才启用。`[已核验]` `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionSubsystem.cpp:208-217`、`:1329-1341`、`:1373-1417`
7. **阻断是四级枚举而非布尔**：`Good / Slow / Critical / Immediate`，判据是 `sqrt(最小距离)/源半径` 与 `0.25`（Critical）和 `0.25×2`（Slow）比较；只有 `Critical` 及以上且 `bBlockOnSlowStreaming` 才置 `World->bRequestedBlockOnAsyncLoading` 形成"卡住等流送"。`[已核验]` `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeHash.cpp:28-50`、`:254-297`；`WorldPartitionStreamingPolicy.cpp:888-944`
8. **DataLayer 的有效状态是"父链取 min"**：`effective = min(自身 target state, 沿途所有 runtime 祖先的 target state)`，子层递归重算；cell 的期望状态再叠加 `ExternalDataLayer` 上限与 `And/Or` 逻辑运算符。这套语义比"层叠开关"精确得多，且天然支持"关掉整个区域层自动连带关掉其所有子层"。`[已核验]` `Engine/Source/Runtime/Engine/Private/WorldPartition/DataLayer/WorldDataLayers.cpp:425-475`；`Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeHash.cpp:829-881`
9. **HLOD 的"可见性交接"不是距离淡入淡出，而是"源 cell 显示 ⇒ HLOD 隐藏"的成对取反 + warmup 闸门**：`OnCellShown` 把所有 `LoadedHLODs` 设为不可见，`OnCellHidden` 设回可见；`CanMakeVisible` / `CanMakeInvisible` 在 HLOD 资产预热未完成时**双向**阻塞可见性切换，形成"宁可多等几帧也不闪"的工业默认。`[已核验]` `Engine/Source/Runtime/Engine/Private/WorldPartition/HLOD/HLODRuntimeSubsystem.cpp:535-583`、`:801-847`
10. **LWC 的物理常量与精度界是可查的硬数字**：渲染 tile 大小 `UE_LWC_RENDER_TILE_SIZE = 2097152.0 = 2^21`，允许的最大相对偏移 `2^20`；由此 f32 在 tile 内只剩 **3 位小数精度**（`24-21`），f64 剩 **32 位**（`53-21`）。所有 tile/offset 拆分/合并都建立在 `DFFastTwoSum` / `DFTwoProduct`（FMA 版或 Dekker 4097 拆分版）之上，不是普通加减。`[已核验]` `Engine/Source/Runtime/Core/Public/Misc/LargeWorldRenderPosition.h:14`；`Engine/Source/Runtime/Core/Private/Misc/LargeWorldRenderPosition.cpp:10-137`；`Engine/Source/Runtime/Engine/Private/ShaderCompiler/ShaderCompiler.cpp:4121-4127`

---

## 一、源码入口索引

### 1.1 四个子树在整条管线中的位置

```text
                 ┌──────────────────────────────────────────────────────────┐
  编辑/烘焙期     │ 生成期：世界 AABB + Grid 规格 ──► 多层网格 ──► 归格       │
                 │ (GridHelper: 层数/格数/格边长的闭式构造)                  │
                 └───────────────────────────┬──────────────────────────────┘
                                             │ 每格 → 若干 Cell（按 DataLayer 分块）
                                             ▼
                 ┌──────────────────────────────────────────────────────────┐
  运行期每帧     │ ① StreamingSource 形状化（加载半径 → 球/球扇，2D 投影）   │
  流送决策       │ ② 逐层求交 → 候选 Cell                                    │
                 │ ③ 候选 ∩ DataLayer 有效状态 → 期望状态 Unloaded/Loaded/…  │
                 │ ④ TargetState 与 CurrentState 差集 → ToLoad/ToActivate/…  │
                 │ ⑤ 优先级排序 → 预算闸门（MaxLoadingStreamingCells）        │
                 │ ⑥ 状态机推进（Load/Activate/Deactivate/Unload）           │
                 │ ⑦ 迟滞带拦截卸载（可选扩展）                              │
                 └───────────────────────────┬──────────────────────────────┘
                                             │ 可见性事件
                                             ▼
                 ┌──────────────────────────────────────────────────────────┐
  交接期         │ HLOD 子系统：源 cell 可见 ⇒ HLOD 隐藏 / 反之显示          │
                 │ warmup 闸门双向阻塞（Nanite / VT 预热 N 帧）              │
                 └───────────────────────────┬──────────────────────────────┘
                                             ▼
                 ┌──────────────────────────────────────────────────────────┐
  GPU            │ LWC：绝对 double → Tile+Offset → TranslatedWorld f32      │
                 │ 每帧以相机/视图原点重定基准（rebasing）                    │
                 └──────────────────────────────────────────────────────────┘
```

### 1.2 文件索引（UE 相对路径）

| 文件 | 关键行号 | 内容 / 入口 | 复用关注 |
|---|---:|---|---|
| `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionRuntimeSpatialHash.h` | 25-26, 71-88, 96-122, 132-229, 237-287, 318-476 | `FGridCellCoord = FInt64Vector3`、`FGridCellCoord2 = FInt64Vector2`；`FSpatialHashStreamingGridLayerCell`（同格多 Cell 分块）；`FSpatialHashStreamingGridLevel`（`LayerCells` + `LayerCellsMapping: TMap<int64,int32>`）；`FSpatialHashStreamingGrid`（`Origin/CellSize/LoadingRange/bBlockOnSlowStreaming/GridLevels/WorldBounds/GridIndex/Settings`）；`FSpatialHashRuntimeGrid`（编辑期网格规格，默认 `CellSize=12800`、`LoadingRange=25600`）；`:192` 可选扩展 `IntersectsWithSourcesAtRange` | 网格/层/格三级数据布局；`int64` 坐标 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/RuntimeSpatialHash/RuntimeSpatialHashGridHelper.h` | 26-265, 267-394, 396-478 | `FSquare2DGridHelper::FGrid2D`（`IsValidCoords/GetCellBounds/GetCellCoords/GetCellIndex/GetNumIntersectingCells/ForEachIntersectingCells`）；`FGridLevel`（`FGridCell` + `CellsMapping: TMap<int64,int64>`）；`GetCellGlobalCoords`（减 `GridSize>>1` 得全局坐标） | **直接移植**：格坐标量化、格索引、球/球扇栅格化 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/RuntimeSpatialHash/RuntimeSpatialHashGridHelper.cpp` | 12-36, 42-96, 98-143, 152-277, 281-307 | 层构造闭式解 `:48-92`；`ForEachIntersectingCells` 逐层展开 `:109-143`；`GetPartitionedActors` 归格策略 `:165-277`；球扇求交 `:281-307`；CVar `wp.Runtime.RuntimeSpatialHash{UseAlignedGridLevels, SnapNonAlignedGridLevelsToLowerLevels, PlaceSmallActorsUsingLocation, PlacePartitionActorsUsingLocation}` `:12-34` | 网格层数/层格数公式；归格（按包围盒 vs 按中心） |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionRuntimeHash.h` | 35-49, 41-49, 153-186, 188-368 | `GSlowStreamingRatio/GBlockOnSlowStreamingRatio` 等外部变量；`EWorldPartitionStreamingPerformance` `:41-48`；`FWorldPartitionQueryCache`（cell→最小平方距缓存）；`FWorldPartitionStreamingContext`（DataLayer 有效状态 + epoch）；`FStreamingSourceCells::AddCell` 接口 `:247-262`；可选扩展 `IsCellWithinSourcesHysteresisBand` `:271-279`、`GetUnloadHysteresisRatio` `:301-305` | 上下文对象与查询缓存设计；迟滞扩展点 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeHash.cpp` | 28-50, 52-66, 249-297, 633-669, 829-881 | 流送性能判据常量 `:28-50`；迟滞 CVar 默认 0 `:60-65`；`GetStreamingPerformanceForCell`（分级阈值）`:254-297`；聚合取最差 `:638-669`；`ResolveDataLayerRuntimeState`（**DataLayer→cell 状态解析**）`:829-881` | **直接移植**：状态解析 + 性能分级 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeSpatialHash.cpp` | 117-130, 181-199, 302-379, 381-536, 764-811, 813-849, 1318-1321, 1579-1617, 1619-1645 | `GetGridHelper` 懒构建 + 4 条 `check` 一致性断言；`GetLoadingRange`（含低内存覆盖）；`GetCells(QuerySource)`；`GetCells(Sources)` **主查询**；迟滞带 `IntersectsWithSourcesAtRange`；非空间加载 cell；`GetCellCoordString`；`GetCellNameString`；`GetCellGuid`（MD5 链） | 主查询循环、Z 剔除、非对齐层父级回填、确定性身份 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionStreamingSource.h` | 10-91, 94-153, 155-211, 216-233, 329-338, 343-526 | `FSphericalSector`（Center/Radius/Axis/Angle，`IsSphere`、`CalcBounds`、`IntersectsBox`）；`FStreamingSourceShape`（`bUseGridLoadingRange` / `LoadingRangeScale` / `Radius` / `bIsSector` / `SectorAngle` / 局部 Location+Rotation）；`FStreamingSourceShapeHelper::ForEachShape`；`IsSourceAffectingGrid`（Include/Exclude + TargetGrids）；`EStreamingSourceTargetState{Loaded,Activated}`；`EStreamingSourcePriority{Highest=0,High=64,Normal=128,Low=192,Lowest=255}`；源结构体字段（含 Velocity、TargetBehavior、TargetGrids、bForce2D、QuantizedLocation） | **直接移植**：源形状代数与优先级枚举 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionStreamingSource.cpp` | 10-21, 116-174 | `LocationQuantization` 默认 **400**、`RotationQuantization` 默认 **10**；量化哈希（2D/3D）用 `FloorToInt(Quantized/Loc)` 分桶 | 源变更检测量化（避免每帧重算） |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionStreamingPolicy.h` | 25-46, 48-72, 74-90, 92-276 | `FActivatedCells`（含 `PendingAddToWorldCells`）；`FWorldPartitionUpdateStreamingTargetState`（7 字段：ToLoad/ToActivate/ToDeactivate/ToUnload + Performance + bBlockOnSlowStreaming + bUpdateServerEpoch）；`FWorldPartitionUpdateStreamingCurrentState`；策略主接口；`FUpdateStreamingStateParams` 成员全表 `:171-197` | **契约模板**：Target/Current 双态差分 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionStreamingPolicy.cpp` | 42-83, 115-146, 148-160, 284-401, 403-733, 735-785, 792-852, 888-944, 1001-1080 | CVar 组（`BlockOnSlowStreaming=1`、`UpdateStreaming.EnableOptimization=1`、`ForceUpdateFrameCount=0`、`UpdateStreaming.EnableAsyncUpdate=0`）；源更新 + 哈希优化；阻塞判定；`UpdateStreamingState` 主流程；`UpdateStreamingStateInternal`（差集/激活压过加载/卸载决策/迟滞守卫）；GT 后处理；异步任务；性能→阻塞；状态推进（Load/Activate/Unload 及**预算消耗点**） | **直接移植**：状态机主流程骨架 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionRuntimeCell.h` | 207-216, 239, 261-325, 402-411 | `EWorldPartitionRuntimeCellState{Unloaded,Loaded,Activated}` + `static_assert` 保证可比大小；`Load/Unload/CanUnload/Activate/Deactivate/GetCurrentState` 纯虚；`GetCellEffectiveWantedState(Context)`；`GetBlockOnSlowLoading`；`bIsAlwaysLoaded` | 三态 cell 契约（比流送层七态更稳） |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeCell.cpp` | 162-194 | `GetCellEffectiveWantedState`：无 DataLayer ⇒ 恒 `Activated`；有 ⇒ 按 `Context` epoch 缓存解析 | DataLayer→cell 缓存策略 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeLevelStreamingCell.cpp` | 31-48, 681-750, 757-792 | `GetCurrentState` 把 7 态流送状态**折叠**为三态：`LoadedVisible→Activated`、`>=LoadedNotVisible→Loaded`、否则 `Unloaded`（always-loaded 特判 Activated）；`Load/Activate/Unload/Deactivate` 转发；`CanUnload` 在 GameWorld 下禁止卸载 always-loaded；`OnCellShown/Hidden` 向上冒泡 | 三态 ↔ 七态映射表 |
| `Engine/Source/Runtime/Engine/Classes/Engine/LevelStreaming.h` | 109-119, 122-124 | `ELevelStreamingState{Removed,Unloaded,FailedToLoad,Loading,LoadedNotVisible,MakingVisible,LoadedVisible,MakingInvisible}`；`ELevelStreamingTargetState{Unloaded,Loaded,Visible}` | 底层真实状态机枚举 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeCellData.cpp` | 8-21, 41-51, 59-102, 104-136 | 优先级缓存字段全表；`ResetStreamingSourceInfo`；`AppendStreamingSourceInfo`（**排序优先级公式**）；排序键序列注释 + `SortCompare` | **直接移植**：优先级与排序键 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionSubsystem.cpp` | 61-228, 1240-1270, 1320-1417, 1419-1450 | 全部 `wp.Runtime.*` 调试/调参 CVar；`GMaxLoadingStreamingCells=4` `:208`；`GUpdateStreamingStateTimeLimit=0` `:214`；增量更新判定 `:1329-1341`；排序 + 预算 + 激活先于加载 `:1365-1417`；pending 重排 `:1419-1450` | **直接移植**：预算与排序落地点 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/RuntimeHashSet/StaticSpatialIndex.h` | 12-160, 162-291, 396-721, 723-832 | 2D/3D 双 profile；`FastSphereAABBIntersection` `:33-37`；`FastConeAABBIntersection`（3D 圆锥 + 2D 扇形，含 4096 行级分支代数）`:63-159`；`TStaticSpatialIndex` 元素数组 + 可选排序；`TRTreeImpl<Profile, 16, 64>`（16 子节点 / 64 叶元素）；`FLeafType` 用 `StartIndex+NumElements` 连续区间；`TNodeSorterMorton`（`FMath::MortonCode2/3`）、`TNodeSorterHilbert`（LUT `0x361e9cb4` / `0x8fe65831`） | **直接移植**：cell 级 R-tree 索引与空间排序 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/RuntimeHashSet/RuntimePartitionLHGrid.h` | 17-69 | `URuntimePartitionLHGrid`：`CellSize=25600`、`Origin`、`bIs2D`；HLOD 分区由 `InitHLODRuntimePartitionFrom` 派生 | 新一代 HashSet 分区规格 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/DataLayer/DataLayerInstance.h` | 24-39, 52-62, 167-225 | `EDataLayerRuntimeState{Unloaded,Loaded,Activated}`（含可选 `Invalid` 哨兵值）；`GetDataLayerRuntimeStateName`；`GetType()→EDataLayerType`；`IsRuntime/IsVisible/IsEffectiveVisible`；`GetInitialRuntimeState`（含 override）；`GetParent/GetChildren` | 层状态枚举与祖先链 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/DataLayer/DataLayerType.h` | 7-15 | `EDataLayerType{Runtime, Editor, Unknown}` | 层类型最小枚举 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/DataLayer/WorldDataLayers.h` | 50-78, 180-194, 249-272, 365-383 | `FWorldDataLayersEffectiveStates`（replicated/local 两组 active/loaded 集合 + `UpdateEpoch` + 惰性合并缓存）；`SetDataLayerRuntimeState/GetDataLayerEffectiveRuntimeStateByName`；`ESetDataLayerRuntimeStateError`；`DataLayersStateEpoch`；访问器结构体 | **直接移植**：有效状态集合 + epoch 缓存 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/DataLayer/WorldDataLayers.cpp` | 249-360, 404-475, 1724-1824 | `SetDataLayerRuntimeState`（递归子层）；`ResolveEffectiveRuntimeState`（**父链取 min** + epoch 递增 + 子层递归）；`FWorldDataLayersEffectiveStates` 全部实现（含互斥 `check`） | **直接移植**：层状态传播语义 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/DataLayer/DataLayerManager.cpp` | 110-140, 285-410, 534-535 | 控制台命令；`SetDataLayerInstanceRuntimeState`；`IsAnyDataLayerInEffectiveRuntimeState` / `IsAllDataLayerInEffectiveRuntimeState`（And/Or 的落地实现，含 Activated 隐含 Loaded） | And/Or 语义实现 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/HLOD/HLODLayer.h` | 29-37, 52-68, 85-120 | `EHLODLayerType{Instancing, MeshMerge, MeshSimplify, MeshApproximate, Custom}`；`GetCellSize/GetLoadingRange/GetParentLayer/IsSpatiallyLoaded`（非空间加载 ⇒ cellSize 0、range WORLD_MAX、无父层）；字段全表 | HLOD 层规格与 HLOD-of-HLOD 链 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/HLOD/HLODLayer.cpp` | 234-242 | 运行时网格命名 `HLOD{Lod}_{CellSize/100}m_{LoadingRange/100}m` | HLOD 网格命名规范 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/HLOD/HLODActor.h` | 24-50, 71-72, 127-163 | `AWorldPartitionHLOD`：`GetLODLevel`、`SetVisibility`、`GetSourceCellGuid`、`IsStandalone`、`DoesRequireWarmup`；编辑期 `MinVisibleDistance`/`HLODBounds`/`HLODHash`；运行期 `LODLevel`、`SourceCellGuid` | 源 cell ↔ HLOD 绑定键 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/HLOD/HLODRuntimeSubsystem.h` | 21-34, 56-71, 121-206 | 注册/注销 HLOD 对象；`OnCellShown/OnCellHidden`；`CanMakeVisible/CanMakeInvisible`；`IsHLODEnabled`；`FCellData{bIsCellVisible, LoadedHLODs}`；warmup 状态机字段 | **交接契约**原型 |
| `Engine/Source/Runtime/Engine/Private/WorldPartition/HLOD/HLODRuntimeSubsystem.cpp` | 32-64, 535-583, 693-735, 737-799, 801-847 | warmup CVar 组（`WarmupEnabled/WarmupVT/WarmupNanite/WarmupNumFrames/...`）；`OnCellShown` 隐藏 HLOD / `OnCellHidden` 显示 HLOD；`PrepareToWarmup`（倒计帧）；`ShouldPerformWarmup(ForCell)`；`CanMakeVisible/CanMakeInvisible` | 交接时序与预热闸门 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/ErrorHandling/WorldPartitionStreamingGenerationErrorHandler.h` | 16-131 | 生成期校验器全接口：非法网格、非法引用、引用跨网格/跨 DataLayer、DataLayer 过滤器不匹配、世界引用空间加载体、DataLayer 资产冲突、层级类型不匹配、LevelInstance 循环引用、Actor 需重存、非法 HLOD 层 | **MahoWorldLint 检查项蓝本** |
| `Engine/Source/Runtime/Core/Public/Misc/LargeWorldRenderPosition.h` | 14, 23-47, 49-158 | `UE_LWC_RENDER_TILE_SIZE = 2097152.0`；`MakeTile = floor(v/TILE+0.5)`；`GetTileOffset = Tile*TILE`；`GetAbsolute = Tile*TILE+Offset`；`TLargeWorldRenderPosition{Tile,Offset}` | **直接移植**：CPU 侧 tile/offset 标量 |
| `Engine/Source/Runtime/Core/Private/Misc/LargeWorldRenderPosition.cpp` | 10-22, 25-39, 41-107, 109-137 | `UE_LWC_RENDER_TILE_SIZE_MIN = 262144`（历史备选值，注释保留）；`UE_LWC_RENDER_MAX_OFFSET = 2097152*0.5`；`GetTileFor` = `floor(P/TILE + 0.5)` 逐分量；`MakeToRelativeWorldMatrixDouble = ToWorld * Translation(-Origin)`；`MakeClampedToRelativeWorldMatrixDouble`（相对原点 clamp 到 ±2^20）；**精度推导注释**（f32 3 位小数 / f64 32 位）与 `Validate` 容差 `1/8`、`1/2^32` | **直接移植**：相对世界矩阵与精度断言 |
| `Engine/Source/Runtime/Engine/Private/ShaderCompiler/ShaderCompiler.cpp` | 4121-4127 | 把 `TileSize` 及其 `SQRT/RSQRT/RCP/FMOD_PI/FMOD_2PI` 注入 shader 宏 `UE_LWC_RENDER_TILE_SIZE*` | Maho 需在 GLSL 预处理器做等价注入 |
| `Engine/Shaders/Private/LargeWorldCoordinates.ush` | 7-89, 91-99, 171-213, 247-263, 297-314, 381-390, 433-441, 516-558, 580-637 | `FLWC{Scalar,Vector2,Vector3,Vector4}` = `{Tile, Offset}`；`FLWCMatrix{M, Tile}`（乘后加 tile）/`FLWCInverseMatrix{M, Tile}`（乘前加 tile）；`LWCGetTileOffset`；`LWCToFloat = Tile*TILE + Offset`；`LWCMultiply(float3, FLWCMatrix)`（显式 FMA 展开避免深度/基础 pass z-fighting）；`LWCMultiply(FLWCVector3, FLWCInverseMatrix)`（先 `LWCToFloat(Tile+Inv.Tile, Offset)` 再乘矩阵）；`LWCGetOrigin/LWCSetOrigin`；`LWCMakeRelativeToTile`（**重定基准**）；`DFToTileOffset`（含误差补偿）；`DFFastToTileOffset`（非归一化快路径）；`DFFromTileOffset`（`DFFastTwoSum`） | **直接移植**：GPU 侧 tile/offset 代数 |
| `Engine/Shaders/Private/LWCOperations.ush` | 5-26, 28-41, 43-58, 60-82, 93, 109, 181 | `LWCNormalizeTile`（`floor(Tile + (Offset*RCP + 0.5))`）；`LWCSqrtUnscaled = sqrt(Offset*RCP + Tile)`；比较算子先折成「tile 差 × TILE vs offset 差」；`LWCDdx = ddx(Tile)*TILE + ddx(Offset)`；`LWCEqualsNear` 阈值式 | 精度安全的比较/开方/导数 |
| `Engine/Shaders/Private/DoubleFloat.ush` | 36-71, 197, 248-250, 286-297, 536-547, 573-... | DF 类型声明与 `DFDemote`；`DFHackToFloat = DFDemote`；`DFFastToTranslatedWorld`；`DFMultiplyLHSAndFastTwoSum(Lhs, Factor, Rhs)`（`S = fma(Lhs,Factor,Rhs); E = Rhs - fma(-Lhs,Factor,S)`，**MaterialTemplate 用它把 LWC 绝对世界位置还原为相机相对**）；`DFHashPCG` | **直接移植**：DF 变换与哈希 |
| `Engine/Shaders/Private/DoubleFloatOperations.ush` | 44-79, 82-191, 250-283, 373-395, 660-664 | `DFTwoSum`（6 步 Knuth）；`DFFastTwoSum`（3 步，前提 `|a|>=|b|` 或有一为 0）；`DFAdd/DFSubtract` 多重载；`DFTwoProduct`（FMA 版 `E = fma(L,R,-P)`）；`DFTwoProductNoFMA`（`Constant = 4097 = 2^(t-t/2)+1` Dekker 拆分）；`DFDivide`（Newton 迭代 + 误差项）；`DFSqrt`（`P1 = fma(-Sh,Sh,High)`） | **直接移植**：全部误差补偿原语 |
| `Engine/Source/Runtime/Core/Public/Math/DoubleFloat.h` | 15-36, 74-114, 116-... | CPU 侧 `FDFScalar/2/3/4`：`High = (float)In; Low = (float)(In - High)`；`GetDouble() = (double)High + (double)Low`；`FDFVector3` 布局 `FVector3f High, Low` | **直接移植**：与 GPU 对齐的 CPU DF 类型 |
| `Engine/Source/Runtime/Core/Public/Misc/LargeWorldCoordinates.h` | 6-36 | `UE_DECLARE_LWC_TYPE` 宏族（每类型生成 `F##T##f` / `F##T##d` / 默认 typedef）；`UE_REAL_TO_FLOAT` / `_CLAMPED` / `_CLAMPED_MAX` 三个**可搜索窄化宏**（用于审计所有 double→float 收窄点） | **直接移植**：窄化收窄点的可审计约定 |
| `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionSettings.h` | 23-60 | `bNewMapsEnableWorldPartition` / `bNewMapsEnableWorldPartitionStreaming` 等项目级开关 | 仅参考（Maho 不需要） |

---

## 二、子树 1：RuntimeSpatialHash / RuntimeHashSet

### 2.1 网格层级构造的闭式解 `[已核验]`

`FSquare2DGridHelper` 构造（`RuntimeSpatialHashGridHelper.cpp:42-96`）：

```text
输入: WorldBounds(FBox, double), Origin(FVector, double), CellSize(int64), bUseAlignedGridLevels

GridSize = 1; GridLevelCount = 1
if WorldBounds.IsValid:
    DistMin      = |WorldBounds.Min - Origin| (只取 XY)
    DistMax      = |WorldBounds.Max - Origin| (只取 XY)
    MaxExtent    = max(DistMin.maxcomp, DistMax.maxcomp)          // :53-55
    if MaxExtent > 0:
        GridSize = 2 * ceil(MaxExtent / CellSize)                // :59
        if !IsPowerOfTwo(GridSize):                              // :60-63
            GridSize = 2^ceil(log2(GridSize))
        GridSize = max(GridSize, 1)                              // :64
        GridLevelCount = FloorLog2_64(GridSize) + 1              // :65

check(GridSize && IsPowerOfTwo(GridSize))                        // :69-70

CurrentCellSize = CellSize; CurrentGridSize = GridSize
for Level in [0, GridLevelCount):
    LevelGridSize = (bUseAlignedGridLevels || Level == Top) ? CurrentGridSize
                                                             : CurrentGridSize + 1   // :85
    Levels.Emplace(Origin, CurrentCellSize, LevelGridSize, Level)                     // :88
    CurrentCellSize <<= 1                                                            // :90
    CurrentGridSize >>= 1                                                            // :91

GetAlwaysLoadedCell()   // = Levels.Last().GetCell(0,0)                               // :94-95
```

**四条硬性推论**：

1. **不变式**：对任意 `L`，`CellSize_L × GridSize_L = CellSize × GridSize = const`。因此每一层覆盖的 AABB 完全相同，只是分辨率不同。这是「同一世界多分辨率」的全部秘密。
2. **层数**：`GridLevelCount = log2(GridSize) + 1`。`GridSize` 是 2 的幂，因此**层数严格等于"能覆盖世界的 2 的幂格数"的位数**。100 km、256 m 格 ⇒ `GridSize = 2*ceil(100000/256) = 782 → 1024`，层数 `11`。
3. **顶层**：`GridSize >> (LevelCount-1) = 1`，即顶层**恒为单格**，`GetAlwaysLoadedCell()` 就是这一格。所以「常加载区」在数据结构上是顶层那唯一一格，不是特例分支。
4. **`bUseAlignedGridLevels = false`**（`:79-86`）：除顶层外把 `GridSize` 加 1（奇数），故意破坏上下层格边对齐，避免"大物体按包围盒归格时同时压住 4 个子格"产生的碎块放大。这是给**归格（烘焙）算法**的减压手段，运行期查询完全不需要知道这个开关——查询只依赖 `CellSize_L` 和 `GridSize_L`。

### 2.2 CellCoord 量化与索引 `[已核验]`

```text
// helper.h:97-105 —— 位置 → 格坐标
Coords.X = floor((Pos.X - Origin.X) / CellSize + GridSize * 0.5)
Coords.Y = floor((Pos.Y - Origin.Y) / CellSize + GridSize * 0.5)
valid    = 0 <= Coords.X < GridSize  &&  0 <= Coords.Y < GridSize
           && (Coords.Y * GridSize + Coords.X) >= 0        // :45-56

// helper.h:79-90 —— 格坐标 → 格 AABB（Origin 是中心！）
Min = (Origin - GridSize*CellSize*0.5) + (Coords.X*CellSize, Coords.Y*CellSize)
Max = Min + CellSize

// helper.h:138-161 —— 格坐标 → 线性索引
Index = Coords.Y * GridSize + Coords.X        // 行主序，Y 为行
Pos   → 同上 floor 公式后再取 Index

// helper.h:63-72 —— 线性索引 → 格坐标
Coords = (Index % GridSize, Index / GridSize)
```

**三个坑**：

- `Origin` 是网格**中心**。`- GridSize*CellSize*0.5` 出现在 `GetCellBounds` 而不是 `GetCellCoords`，两者必须配对使用；只抄其中一个会在负半轴整体错一格。
- `+ 0.5*GridSize` 是把"中心对齐"折进 floor 的必要项，等价于先平移到角落再 floor。
- 全局坐标（用于文件名/GUID）需要减 `GridSize>>1`（`helper.h:432-447` `GetCellGlobalCoords`），把 `[0, GridSize)` 映射到 `[-GridSize/2, +GridSize/2)`，这样跨世界平移时坐标不会突变。

### 2.3 StreamingSource 形状化 `[已核验]`

`FStreamingSourceShapeHelper::ForEachShape`（`WorldPartitionStreamingSource.h:181-210`）：

```text
Transform = (bProjectIn2D ? FRotator(0, InRotation.Yaw, 0) : InRotation) + InLocation

if Shapes.IsEmpty():
    if (DefaultRadius + ExtraRadius) > 0:
        LocalShape = FSphericalSector(0, DefaultRadius + ExtraRadius)   // 全向球
        emit LocalShape.TransformBy(Transform)
else:
    for Shape in Shapes:
        ShapeRadius = (Shape.bUseGridLoadingRange ? GridLoadingRange * Shape.LoadingRangeScale
                                                  : Shape.Radius) + ExtraRadius
        ShapeAngle  = Shape.bIsSector ? min(Shape.SectorAngle + ExtraAngle, 360) : 360
        ShapeRotation = bProjectIn2D ? FRotator(0, Shape.Rotation.Yaw, 0) : Shape.Rotation
        ShapeAxis     = ShapeRotation.IsNearlyZero() ? Forward : ShapeRotation.Vector()
        LocalShape = FSphericalSector(bProjectIn2D ? (Loc.X, Loc.Y, 0) : Loc,
                                      ShapeRadius, ShapeAxis, ShapeAngle)
        if LocalShape.IsValid(): emit LocalShape.TransformBy(Transform)
```

要点：
- **默认半径就是网格的 `LoadingRange`**（`ForEachShape(GridLoadingRange, GridLoadingRange, …)`，`:490-496`），所以"加载范围"在运行时**不进入几何**，而是直接被当成球半径。这解释了为什么调 `LoadingRange` 会立刻改变可见 cell 集合。
- `bProjectIn2D = true` 时只保留 yaw：`FSphericalSector` 的中心与形状局部位置都被压到 `Z=0`。UE 的 WorldPartition 是 **2.5D 网格**（XY 分层、Z 只用于剔除），这对 Maho 的山地/室内叠层场景是**必须重新评估的设计点**（见 §7.4）。
- `ExtraRadius / ExtraAngle` 是服务器流送专用（`:520-554`，`FSetStreamingSourceExtraRadius` 仅 friend 给子系统），客户端恒 0。
- `bForce2D`、`TargetBehavior{Include,Exclude}` + `TargetGrids` 决定该源是否影响某网格（`:166-179`）。

### 2.4 范围查询主循环 `[已核验]`

```text
// SpatialHash.cpp:381-459
AllActivatedCells : TMap<FGridCellCoord, TArray<FStreamingSourceInfo>>
GridLoadingRange  = GetLoadingRange()
Helper            = GetGridHelper()

for Source in Sources:
  Source.ForEachShape(GridLoadingRange, GridName, /*bProjectIn2D*/true, shape =>
    Helper.ForEachIntersectingCells(shape, Coords =>            // 遍历所有层！
      ForEachRuntimeCell(Coords, Cell =>
        bIncludeCell = true
        if bEnableZCulling:                                     // :418-422
            bIncludeCell = Inclusive(Cell.ContentBounds.Min.Z, Max.Z)
                             .Overlaps(Inclusive(shape.Center.Z - shape.Radius,
                                                 shape.Center.Z + shape.Radius))
        if bIncludeCell:
          switch Cell.GetCellEffectiveWantedState(Context):      // :426-449
            case Loaded:
                OutLoadCells.AddCell(Cell, Source, shape, Context)
            case Activated:
                switch Source.TargetState:
                  case Loaded:    OutLoadCells.AddCell(...)
                  case Activated: OutActivateCells.AddCell(...)
                                  bAddedActivatedCell = !UseAlignedLevels && SnapNonAligned
            case Unloaded:  break
      )
  )
  if bAddedActivatedCell: AllActivatedCells.FindOrAdd(Coords).Add(Info)

GetNonSpatiallyLoadedCells(...)                                  // :461

if !UseAlignedGridLevels && SnapNonAlignedGridLevelsToLowerLevels:   // :463-535
    // 迭代把「已激活子格」的父层格也拉进激活集合，直到顶层之下
    do { bFound = FindIntersectingParents(AllActivatedCells, TestCells, IntersectingCells) }
    while (bFound)
```

**`ForEachIntersectingCells` 逐层展开**（`RuntimeSpatialHashGridHelper.cpp:109-119`）：

```text
for Level in [InStartLevel, Levels.Num()):
    NumCells += Levels[Level].ForEachIntersectingCells(InBox, Coord2 =>
                    InOperation(FGridCellCoord(Coord2.X, Coord2.Y, Level)))
```

球的栅格化**不是**画圆，而是「先取球的 AABB 覆盖的格，再对每格用"格 AABB 到球心的最近点距离² < r²"过滤」（`helper.h:228-253`）：

```text
Delta = SphereCenter - Clamp(SphereCenter, CellBounds.Min, CellBounds.Max)
accept if dot(Delta, Delta) < r²
```

球扇（sector）= 先用外接球过滤，再对候选格做 `shape.IntersectsBox(cellBounds2D)`（`RuntimeSpatialHashGridHelper.cpp:289-307`）。这是**保守正确**的两级过滤：先宽后窄，且宽的那级是严格外接。

### 2.5 卸载迟滞带（**可选扩展**）`[已核验]`

- CVar `wp.Runtime.UnloadHysteresisRatio`，默认 **0 = 关闭**（`WorldPartitionRuntimeHash.cpp:60-65`），语义为「激活形状向外扩张 `ratio × Grid LoadingRange` 的带」。
- 带宽下界被**绑定到源位置量化步长**：`ExtraRange = max(clamp(ratio,0,1) * GridLoadingRange, LocationQuantization)`（`WorldPartitionRuntimeSpatialHash.cpp:782`）。
- 该下界的工程理由写在源码注释里 `:774-779`：源位置量化后**单次更新最多跳 `LocationQuantization` 距离**，若带宽小于该步长则源可能"整段跳过"迟滞带，迟滞形同失效。
- 注意：注释里写的示例是 `LocationQuantization = 800`，但该 CVar 的**实际默认值是 400**（`WorldPartitionStreamingSource.cpp:10`）。移植时必须读 CVar 实际值，不能照抄注释里的数字。`[已核验]`
- 该查询只在**客户端 + 主线程 + 存在 runtime hash + ratio>0** 时启用（`WorldPartitionStreamingPolicy.cpp:650-656`），异步更新路径下自动关闭（因为 hash 内部有惰性构建的可变容器，非线程安全 `:644-648`）。**这条注释是本任务最有价值的并发教训之一**。

### 2.6 优先级与排序键 `[已核验]`

`AppendStreamingSourceInfo`（`WorldPartitionRuntimeCellData.cpp:59-102`）：

```text
CellToSource        = ShapeCenter - ContentBounds.ClosestPointTo(ShapeCenter)
d2                  = |CellToSource|²
n                   = (d2 ≈ 0) ? 0 : CellToSource * InvSqrt(d2)
SourceAxis          = bUseVelocityContribution ? normalize(ShapeAxis + Velocity) : ShapeAxis
cosθ                = ContentBounds.IsInsideOrOn(ShapeCenter) ? -1 : dot(SourceAxis, n)
cosRatio            = cosθ * 0.5 + 0.5                       // ∈ [0,1]

CachedMinSourcePriority = min(Source.Priority)               // uint8，越小越优先

// 阻塞型源（仅当 bBlockOnSlowLoading && Source.bBlockOnSlowLoading）
CachedMinSquareDistanceToBlockingSource = min(d2)
CachedMinBlockOnSlowStreamingRatio      = min(sqrt(minD2_blocking) / ShapeRadius)

// 非阻塞
CachedMinSquareDistanceToSource = min(d2)
CachedMinSlowStreamingRatio     = min(sqrt(minD2) / ShapeRadius)

distanceRatio  = clamp(ContentBounds.ComputeSquaredDistanceToPoint(ShapeCenter) / Radius², 0, 1)
SortingPriority = distanceRatio * cosRatio                    // 越小越优先
CachedMinSpatialSortingPriority = min(SortingPriority)
```

排序键（`WorldPartitionRuntimeCellData.cpp:104-136`，注释即规范）：

```text
1) CachedMinSourcePriority   升序    （最高优先级的源先决策）
2) HierarchicalLevel         降序    （高层/远景 HLOD 先于细节层）
3) Priority（cell 自定义）    升序
4) CachedMinSpatialSortingPriority 升序（近且正对镜头者先）
返回 clamp(result, -1, 1)
```

两个值得抄的细节：
- `cosθ = -1` 当源点落在 cell 内容 AABB 内——这保证"玩家就在这个 cell 里"永远排最前，不需要额外特判。
- `cosRatio = cos*0.5+0.5` 把 `[-1,1]` 映到 `[0,1]`，与 `distanceRatio ∈ [0,1]` 同量纲后**相乘**（而非加权求和），因此不需要调参权重；近但背对镜头的 cell 会被自然降权，但不会因距离极近而被永久饿死（乘积上界 1，距离项趋 0 时仍能压过远处项）。

### 2.7 Cell 确定性身份 `[已核验]`

```text
// SpatialHash.cpp:1318-1321
GetCellCoordString(Coord) = "L{Z}_X{X}_Y{Y}"

// :1579-1617
CellName = "{WorldShortName}_{GridName}_{CoordString}"
           + (DataLayerID.Hash ? "_DL{hash:X}" : "")
           + (ContentBundleID.IsValid() ? "_CB{compact}" : "")

// :1619-1645 —— 两段 MD5
Guid1 = MD5( lowercase(GridName), CellGlobalCoord, DataLayerIDHash(u32), ContentBundleIDHash(u32) )
Guid  = MD5( Guid1, CellSize )
```

这个"两段哈希 + 后段掺入 `CellSize`"的设计值得直接抄：**改格子大小时，同名同坐标的 cell 的 GUID 会自动全部变化**，天然防止"改了网格规格却复用了旧产物"的脏缓存。Maho 的 `.mcell` 身份应当同样把「网格规格指纹」掺进哈希。

### 2.8 RuntimeHashSet 的静态空间索引 `[已核验]`

新一代 `RuntimeHashSet`（`RuntimePartition` / `RuntimePartitionLHGrid` / `RuntimePartitionLevelStreaming` / `RuntimePartitionPersistent`）用 `TStaticSpatialIndex` 取代"按层哈希"：

- **两种实现**：`TListImpl`（线性扫，`GetBoxes(0, Stride)` 指针步进，`StaticSpatialIndex.h:320-394`）与 `TRTreeImpl<Profile, MaxNumElementsPerNode=16, MaxNumElementsPerLeaf=64>`（`:396-721`）。
- **叶子是连续区间**：`FLeafType{StartIndex, NumElements}`（`:538-575`），`Add()` 里 `check((StartIndex+NumElements)==InIndex)` 强制"同叶元素在原数组里连续"——这就是为什么建树前必须先按空间曲线排序。
- **排序器**：`TNodeSorterMinX`、`TNodeSorterMorton<Profile,BucketSize>`（`FMath::MortonCode2/3`，`:755-790`）、`TNodeSorterHilbert<Profile,BucketSize>`（`:808-829`，LUT 驱动、`HilbertOrder = 1 + CeilLogTwo(NumBuckets)`）。
- **快速相交原语**：
  - `FastSphereAABBIntersection`：`(Clamp(Center, Min, Max) - Center).SizeSquared() <= r²`（`:33-37`）。
  - `FastConeAABBIntersection`：3D 走"球先过 + 轴向投影 + 双锥判定"（`:65-92`）；2D 走 4 角向量的 cross/dot 符号分组判定（`:95-155`），`Angle > 180°` 时改用补角 LUT。这是**视锥/扇形加载**可直接复用的工业实现。

### 2.9 归格策略（烘焙期）`[已核验]`

`GetPartitionedActors`（`RuntimeSpatialHashGridHelper.cpp:165-277`）：

```text
if bPlaceSmallActorsUsingLocation && Area(bounds2D) <= CellSize²:
    按包围盒中心归格                                     // :192-195
else if bPlacePartitionActorsUsingLocation && 全部 actor 都是 PartitionActor:
    Level = clamp(ceil(log2(MaxLen(bounds) / CellSize)), 0, LevelCount-1)
    按中心归该层格                                       // :215-217, :238-241
else:
    从 Level = ceil(log2(maxExtent / CellSize)) 起向上找
    第一个「包围盒只压住 1 个格」的层                     // :246-264
    找不到 ⇒ 落到 GetAlwaysLoadedCell()                  // :268-271
```

「向上找第一个能完整包住包围盒的层」是这套混合粒度的核心归格算法：**大物体自动升层**，不需要人工指定"这个建筑属于 1024 m 层"。

---

## 三、子树 2：Cell 流送状态机与 StreamingPolicy

### 3.1 双状态机与折叠映射 `[已核验]`

UE 有两套状态：

| 层 | 枚举 | 语义 |
|---|---|---|
| 业务层（Cell） | `EWorldPartitionRuntimeCellState{Unloaded, Loaded, Activated}` | 有/无、可见/不可见 |
| 引擎层（Level） | `ELevelStreamingState{Removed, Unloaded, FailedToLoad, Loading, LoadedNotVisible, MakingVisible, LoadedVisible, MakingInvisible}` | 真实异步加载与可见性过渡 |

折叠规则（`WorldPartitionRuntimeLevelStreamingCell.cpp:31-48`）：

```text
LoadedVisible                  → Activated
>= LoadedNotVisible（含 MakingVisible/MakingInvisible/FailedToLoad? 否，按枚举序）
                               → Loaded
其余                           → Unloaded
AlwaysLoaded 特判              → Activated
```

关键：`>=` 是枚举序比较，`EWorldPartitionRuntimeCellState` 有 `static_assert` 保证 `Unloaded < Loaded < Activated` 可用于大小比较（`WorldPartitionRuntimeCell.h:239`）。**这个 static_assert 本身就是契约**：Maho 若照抄三态，也必须断言序关系，否则 `IsStreamingCompleted(QueryState)` 一类比较会静默出错。

### 3.2 每帧主流程 `[已核验]`

```text
UpdateStreamingState()                                     // :284-401
  ├─ 上一次是否完整处理完（ProcessedToLoad + ProcessedToActivate == target 总数） // :294
  ├─ 若上次是异步：等任务、取结果、用 CurrentState 过滤掉已完成的            // :300-331
  ├─ 服务器无活可干则早退                                                  // :346-354
  ├─ bCanOptimizeUpdate = RuntimeHash && CanStream && !ForceFrame
  │                       && UpdateOptim && 上次已完成
  │                       && !InBlockTill && 无 PendingAddToWorld          // :357-364
  ├─ UpdateStreamingSources(bCanOptimizeUpdate)                            // :367
  │     └─ 源哈希未变 ⇒ 只刷新 Velocity（O(n)，不重建源数组）              // :129-141
  ├─ NewHash = ComputeUpdateStreamingHash(); 相同则跳过                    // :374-382
  │     （异步模式下要求连续 2 帧无变化才真正跳过：AsyncShouldSkipUpdateCounter>=2）// :376-378
  └─ 同步：UpdateStreamingStateInternal(CurrentState → TargetState)
             + PostUpdateStreamingStateInternal_GameThread                 // :396-400
     异步：置 Pending，由 OnStreamingStateUpdated 派发                      // :388-394, :809-852
```

`UpdateStreamingStateInternal`（`:403-733`）的**逻辑顺序**（顺序本身是设计）：

```text
1. 源 → FrameLoadCells / FrameActivateCells                                // :424-449
   （服务器分支另有一套"不能卸载的 DataLayer cell 保持原态"逻辑）           // :451-527
2. 服务器等待客户端可见性（ShouldWaitForClientVisibility）                  // :531-547
3. 跳过关闭的 HLOD（ShouldSkipDisabledHLODCell）                            // :549-552
4. 性能劣化时跳过非阻塞 cell（ShouldSkipCellForPerformance）                // :554-558
5. **Activation 压过 Loading**：FrameLoadCells -= FrameActivateCells        // :560-567
6. 求 ToActivate：不在 CurrentState.Activated 且未被跳过者                  // :569-592
7. 求 ToLoad：不在 CurrentState.Loaded 者；服务器 deactivate 走另一支        // :594-632
8. 求 ToUnload：不在本帧 Frame* 集合中的 CurrentState 元素（含迟滞守卫）    // :634-711
9. 日志 + 调试优先级 + GetStreamingPerformance 汇总                          // :713-732
```

第 5 步「Activation 压过 Loading」是一条容易漏掉的正确性约束：一个 cell 同时出现在两个候选集里时，**必须只按更高的那个处理**，否则会先 `Load()` 再立刻 `Activate()`，产生一次无意义的加载。

### 3.3 状态推进与预算消耗点 `[已核验]`

`SetCellStateToLoaded`（`:1001-1031`）：

```text
if CurrentState.ActivatedCells.Contains(cell):
    cell.Deactivate(); ActivatedCells.Remove(cell); bLoadCell = true       // 降级路径，不消耗预算
else if WorldPartition.IsStreamingInEnabled():
    if InOutMaxCellsToLoad > 0:
        cell.Load(); bLoadCell = true
        if !cell.IsAlwaysLoaded(): --InOutMaxCellsToLoad                   // ← 预算消耗
if bLoadCell: LoadedCells.Add(cell); ++ProcessedToLoadCells
```

`SetCellStateToActivated`（`:1033-1064`）结构对称，且 `LoadedCells.Contains ⇒ 直接升级、不消耗预算`（已在内存里的东西升级为可见不算新增 IO）。

`SetCellsStateToUnloaded`（`:1066-1080`）逐 cell `CanUnload()` 后 `Unload()` 并从两个集合移除。

**预算的落地点在子系统而非策略**（`WorldPartitionSubsystem.cpp:1373-1417`）：

```text
MaxCellsToLoad = MAX_int32
if !bIsServer && !InBlockTill && GMaxLoadingStreamingCells > 0:            // 默认 4
    MaxCellsToLoad = GMaxLoadingStreamingCells
    for 每个正在/待加载的流送层: if !--MaxCellsToLoad: break                // 扣掉在途

Algo::Sort(ToActivateCells, SortCompare); Algo::Sort(ToLoadCells, SortCompare)  // :1368-1369
for cell in ToActivateCells: policy.SetCellStateToActivated(cell, MaxCellsToLoad)  // :1405-1408
for cell in ToLoadCells:     policy.SetCellStateToLoaded(cell, MaxCellsToLoad)     // :1413-1416
// 剩余未处理的进 PendingToLoad/Activate，重排后写回流送层优先级                  // :1419-1450
```

**注意"激活先于加载"的循环顺序**：先跑完整 `ToActivateCells` 再跑 `ToLoadCells`，两轮**共享同一个** `MaxCellsToLoad` 计数。所以一个"正在被激活的 cell"会挤占本帧的加载额度——这是有意的：可见性优先于预取。

### 3.4 时间预算与增量更新 `[已核验]`

- `wp.Runtime.UpdateStreamingStateTimeLimit` 默认 **0**（`WorldPartitionSubsystem.cpp:214`），即**默认不做时间片增量**。
- 开启后还需要满足：`WorldPartitionUpdateCount > 1`（存在多个 world partition）、`!IsHighPriorityLoading`、`bMatchStarted`、非 seamless travel、非 BlockTill（`:1329-1332`）。
- 增量路径下若本轮没跑完就直接 `return`（`:1338-1341`），下一帧继续。这是"多世界分区 + 大世界"专用优化，Maho 单世界场景**不需要**。

结论：UE 的"分帧"主力是**数量预算**（4 cell/帧）+ **加载器自身的异步分帧**（ULevelStreaming 的异步加载），而不是"每帧 X 毫秒"。Maho 若要真正的毫秒预算，需要自己造（见 `WORLD_PARTITION_ARCHITECTURE.md` §5.6）。

### 3.5 阻断分级 `[已核验]`

```text
// WorldPartitionRuntimeHash.cpp:254-297
blockingPerf =
    if !(cell.GetBlockOnSlowLoading() && cellData.bCachedWasRequestedByBlockingSource)    → Good
    else if minBlockRatio <= 0        → Immediate
    else if minBlockRatio < 0.25      → Critical        // GBlockOnSlowStreamingRatio
    else if minBlockRatio < 0.25 * 2  → Slow            // × GBlockOnSlowStreamingWarningFactor
    else                              → Good

nonBlockingPerf =
    if minSlowRatio <= 0        → Immediate
    else if minSlowRatio < 0.25 → Critical
    else if minSlowRatio < 0.5  → Slow
    else                        → Good

perf        = max(blockingPerf, nonBlockingPerf)
shouldBlock = blockingPerf >= Critical
```

其中 `minSlowRatio = sqrt(最小平方距离) / 源半径`（`WorldPartitionRuntimeCellData.cpp:91`），即「cell 到源的距离占加载半径的比例」。

聚合时取**最差**并允许提前返回（`WorldPartitionRuntimeHash.cpp:647-664`）：一旦出现 `Critical` 且需要阻塞，立刻返回，不再扫剩余 cell。

真正形成"卡住"的动作在策略里（`WorldPartitionStreamingPolicy.cpp:931-943`）：

```text
if CurrentStreamingPerformance >= Critical && bCurrentBlockOnSlowStreaming:
    if GBlockOnSlowStreaming && (!isServer || serverStreamingEnabled):
        World->bRequestedBlockOnAsyncLoading = true
        bCriticalPerformanceRequestedBlockTillOnWorld = true
```

注意 `GBlockOnSlowStreaming` 默认 **1**（`:42`）——**UE 默认会为了流送而卡帧**。Maho 的 3A 目标下，"卡帧"必须是显式可选策略而非默认，见架构文档 §6。

### 3.6 卸载决策与迟滞守卫链（**可选扩展**）`[已核验]`

`BuildCellsToUnload`（`:661-707`）对 `ActivatedCells ∪ LoadedCells` 中**不在本帧 Frame 集合**的 cell 逐条判定：

```text
bForceUnload          = !bCanStream || World->GetIsInBlockTillLevelStreamingCompleted()
bHysteresisActive     = !isServer && 主线程 && RuntimeHash
                        && clamp(GetUnloadHysteresisRatio(),0,1) > 0
bLogicallyDrivenUnload= (HasDataLayers && 有效状态 == Unloaded) || (HLOD 全局关闭 && IsHLOD)

if !bForceUnload && bHysteresisActive && !bLogicallyDrivenUnload
   && RuntimeHash->IsCellWithinSourcesHysteresisBand(cell, Sources):
        ++NumHysteresisRetained; continue          // 本帧保留
else if !bCanStream || !isServer || !ShouldWaitForClientVisibility(cell):
        ToUnloadCells.Add(cell)
```

守卫顺序的含义（源码注释 `:668-677` 已写明，值得抄进 Maho 的注释）：

1. **强制卸载优先**：世界拆除或 `BlockTill` 等待期间，迟滞**绝不能**延迟收敛；
2. **物理条件其次**（客户端/主线程/有 hash/ratio>0）；
3. **逻辑性卸载不可被空间带挽留**：DataLayer 明确切到 `Unloaded` 或 HLOD 被全局关闭，是**配置意图**，不是"跑远了"；
4. 最后才是空间带求交。

这条「配置意图 > 空间迟滞 > 默认卸载」的三级优先序是迟滞类功能最容易写错的地方。

### 3.7 服务器/客户端分裂（简述）`[已核验]`

- 服务器默认**不流送**（`bIsServer && !serverStreamingEnabled` ⇒ 走 `ForEachStreamingCells` 全量、并按 DataLayer 有效状态逐个 `AddServerFrameCell`，`:504-514`）。
- `bCanServerDeactivateOrUnloadCell` 由 `wp.Runtime.ServerDisallowStreamingOutDataLayers` 名单决定（`:56-61`、`:460-463`）：名单内的 DataLayer cell 在服务器上**只升不降**。
- `ShouldWaitForClientVisibility`（`:531-547`）用 `ServerClientsVisibleLevelNames` 挡服务器 `Deactivate`，避免服务器先卸载导致客户端可见性回退。

Maho 单机 3A 切片阶段**不需要**这一整支；但 `Plugin/WorldPartition` 的第 3 层必须留出"权威端/观察端"的抽象位（见架构 §2.2），否则将来加联机会撕接口。

---

## 四、子树 3：DataLayer 与 HLOD

### 4.1 DataLayer 三态与"父链取 min" `[已核验]`

`EDataLayerRuntimeState{Unloaded, Loaded, Activated}`（`DataLayerInstance.h:24-39`），语义由注释钉死：`Loaded = 已加载但不可见`、`Activated = 已加载且可见`。

有效状态解析（`WorldDataLayers.cpp:425-475`）：

```text
NewEffective = GetDataLayerRuntimeStateByName(self)          // 自身 target state

Parent = self.GetParent()
while Parent && NewEffective != Unloaded:                    // :436
    if Parent.IsRuntime():                                   // :438
        NewEffective = min(NewEffective, GetDataLayerRuntimeStateByName(Parent))
    Parent = Parent.GetParent()

if EffectiveStates.Set(name, NewEffective) → changed:        // :447
    ++DataLayersStateEpoch                                   // :457
    OnDataLayerRuntimeStateChanged(...)                      // :466
    for Child in self.Children: ResolveEffectiveRuntimeState(Child)   // :469-473
```

**三条可复用语义**：

1. **`min` 而非 `max`/覆盖**：父层是"天花板"，关掉父层必然连带关掉所有子层；子层永远不可能比父层更"可见"。这比"层叠开关各自独立"安全得多，因为策划永远无法通过单独打开子层来"绕过"一个关掉的区域。
2. **`while NewEffective != Unloaded`** 的短路：一旦已经 `Unloaded`，继续向上没必要——`min` 不会再变。
3. **变更传播是"先算自己、再递归子层"**，且 `Set` 返回 `changed` 才递归——避免无变化时的指数级重复遍历。

### 4.2 Cell 期望状态 = DataLayer 解析 + External 上限 + And/Or `[已核验]`

`GetCellEffectiveWantedState`（`WorldPartitionRuntimeCell.cpp:162-194`）：

```text
if 可选排除条件触发 → Unloaded                               // 可选结构性排除钩子
if !HasDataLayers() → Activated                             // 无层 = 永远激活
else:
    if cachedEpoch != Context.GetResolvingDataLayersRuntimeStateEpoch():
        cached = Context.ResolveDataLayerRuntimeState(DataLayers)
        cachedEpoch = ...
return cached
```

`ResolveDataLayerRuntimeState`（`WorldPartitionRuntimeHash.cpp:829-881`）：

```text
if layers.IsEmpty(): return Activated

MaxState = ExternalDataLayerName.IsNone() ? Activated
                                          : EffectiveStates.Get(ExternalDataLayerName)   // 上限

if MaxState > Unloaded:
    NonExternal = layers.GetNonExternalDataLayers()
    if NonExternal.IsEmpty():  Result = MaxState
    else switch operator:
        Or:  if Any(NonExternal, Activated) → MaxState
             elif Any(NonExternal, Loaded)  → Loaded
        And: if All(NonExternal, Activated) → MaxState
             elif All(NonExternal, Loaded)  → Loaded
return Result
```

四个必须精确复刻的点：
- **外部层是天花板**：`MaxState` 从外部层解析而来；外部层 `Unloaded` 时整格 `Unloaded`（直接跳过内层判定）。
- **`And` 用 `All`，`Or` 用 `Any`**，但 `Loaded` 的判定都隐含"`Activated` 也算 `Loaded`"（`DataLayerManager.cpp:390-410` 的 `IsAllDataLayerInEffectiveRuntimeState` 在 `Loaded` 分支里同时检查 active 与 loaded 集合）。
- **非外部层为空**时直接返回上限，不是 `Activated`。
- **无层恒 `Activated`**：这是"常加载"语义的实现方式，而不是给 cell 打 `bIsAlwaysLoaded` 标记（后者只影响卸载与预算）。

### 4.3 有效状态集合与 epoch 缓存 `[已核验]`

`FWorldDataLayersEffectiveStates`（`WorldDataLayers.h:50-78`，实现 `WorldDataLayers.cpp:1724-1824`）用**四个集合**而非单一 map：

```text
ReplicatedEffectiveActiveDataLayerNames / ReplicatedEffectiveLoadedDataLayerNames
LocalEffectiveActiveDataLayerNames      / LocalEffectiveLoadedDataLayerNames
UpdateEpoch
mutable AllEffective{Active,Loaded}DataLayerNames + 各自的 Epoch
```

- 查询 `GetDataLayerEffectiveRuntimeStateByName` 按 `Active→Activated / Loaded→Loaded / 否则 Unloaded` 顺序查四个集合，并带 `check(同层不可能同时在 active 和 loaded 集合)`（`:1783-1798`）。
- `GetAllEffective*Names()` 惰性合并两组集合并用 `UpdateEpoch` 做失效（`:1805-1824`），即"读多写少"场景下单次合并在 epoch 变化前一直复用。
- `Replicated` vs `Local` 的分组是为了网络复制（客户端本地层不参与复制）。

Maho 单机场景可直接简化为「单一 active 集合 + 单一 loaded 集合 + epoch」，但**保留 `Epoch` 失效机制**，因为它是"每帧 N 万 cell 查询不爆炸"的关键。

### 4.4 HLOD 分层规格 `[已核验]`

```text
EHLODLayerType{Instancing, MeshMerge, MeshSimplify, MeshApproximate, Custom}   // HLODLayer.h:29-37

每层可配: bIsSpatiallyLoaded / CellSize / LoadingRange / ParentLayer / HLODActorClass / HLODModifierClass
派生规则(:59-64):
    GetCellSize()     = bIsSpatiallyLoaded ? CellSize : 0
    GetLoadingRange() = bIsSpatiallyLoaded ? LoadingRange : WORLD_MAX
    GetParentLayer()  = bIsSpatiallyLoaded ? ParentLayer : nullptr

运行时网格名(:HLODLayer.cpp:234-237):
    "HLOD{LodLevel}_{CellSize/100}m_{LoadingRange/100}m"
```

**HLOD 的关键设计是"HLOD 自己也是一个 HLOD 层"**：`ParentLayer` 让 L1 的产物能被聚合成 L2，形成链式金字塔；`bIsSpatiallyLoaded=false` 则让某层 HLOD 常驻（等价于 cellSize 0 + 无限加载范围 + 无父层）。Maho 的三级网格可以直接映射为「HLOD0 → HLOD1 → HLOD2」的同构结构。

### 4.5 可见性交接机制 `[已核验]`

数据结构（`HLODRuntimeSubsystem.h:125-129`）：

```text
FCellData {
    bool  bIsCellVisible = false;
    TArray<IWorldPartitionHLODObject*> LoadedHLODs;   // 「该 cell 自己的 HLOD 表示」
}
CellsData : TMap<FGuid /*CellGuid*/, FCellData>
```

交接动作（`HLODRuntimeSubsystem.cpp:535-583`）：

```text
OnCellShown(cell):
    CellData.bIsCellVisible = true
    for HLOD in CellData.LoadedHLODs: HLOD.SetVisibility(false)      // 源内容出现 ⇒ HLOD 退场

OnCellHidden(cell):
    CellData.bIsCellVisible = false
    for HLOD in CellData.LoadedHLODs:
        HLOD.SetVisibility(WorldPartitionHLODEnabled)                // 源内容消失 ⇒ HLOD 登场
        RemoveHLODObjectFromWarmup(HLOD)
```

warmup 闸门（`:693-735`、`:801-847`）：

```text
PrepareToWarmup(cell, hlod) → 返回 "是否仍需预热":
    若 hlod.DoesRequireWarmup():
        首次请求或上一帧未请求: Workspace.WarmupCallsUntilReady = WarmupNumFrames
                                 WarmupBounds = cell.ContentBounds（含实例变换）
        否则: WarmupCallsUntilReady--
        返回 WarmupCallsUntilReady != 0

CanMakeVisible(cell):   // 防止 HLOD 未预热就出现"假可见"
    若 !ShouldPerformWarmupForCell: return true
    若 cell.GetIsHLOD() && cell.GetLevel():
        for HLOD in cell: bCanMakeVisible &= !PrepareToWarmup(cell, HLOD)
    return bCanMakeVisible

CanMakeInvisible(cell): // 防止源 cell 在 HLOD 就绪前退场造成空洞
    若 !ShouldPerformWarmupForCell: return true
    for HLOD in CellData.LoadedHLODs: bCanMakeInvisible &= !PrepareToWarmup(cell, HLOD)
    return bCanMakeInvisible
```

**这是本子树最有价值的工业经验**：HLOD 切换的失败模式不是"HLOD 显不显示"，而是**双向的可见性空洞**——
- HLOD 未预热就 `CanMakeVisible` → 玩家看到空低模/黑块；
- 源 cell 在 HLOD 就绪前 `CanMakeInvisible` → 画面出现"这一块没了"的洞。

UE 的解法是把**两个方向都做成"返回 false 即本帧拒绝切换"**的查询，由上层流送循环延后一帧重试。Maho 必须照抄这个"双向拒绝"结构，而不是只做"加载完成才显示"的单向门。

---

## 五、子树 4：LWC 与相对相机渲染

### 5.1 三个坐标域 `[已核验]`

| 域 | 类型 | 精度 | 谁在用 |
|---|---|---|---|
| **绝对世界** | `double` / `FVector`（LWC 默认 double） | f64 ~15-16 位十进制 | 持久化文件、ECS 世界坐标、网格归格、空间索引 |
| **Tile + Offset（LWC）** | `{Tile: f32, Offset: f32}` | tile 内 f32 有效位 | GPU shader 内部运算、材质世界位置 |
| **相对世界（TranslatedWorld）** | `f32` 三元组，相对「视图原点」 | 全 f32 有效位 | GPU 顶点/像素着色、物理窄相、RHI 缓冲 |

`UE_LWC_RENDER_TILE_SIZE = 2097152.0 = 2^21`（`LargeWorldRenderPosition.h:14`）。

### 5.2 精度界的闭式推导 `[已核验]`

源码注释（`LargeWorldRenderPosition.cpp:109-137`）给了完整推导，直接抄：

```text
TILE_SIZE = 2097152 = (1 << 21)
  ⇒ Offset < (1 << 21)
  f32 有 23+1 位尾数 ⇒ 剩 3 位给小数   (24 - 21)
  f64 有 52+1 位尾数 ⇒ 剩 32 位给小数  (53 - 21)
```

`Validate()` 的容差就是这两条：

```text
TLargeWorldRenderScalar<float>::Validate  → FractionBitCount = 3,  Tolerance = 1/8
TLargeWorldRenderScalar<double>::Validate → FractionBitCount = 32, Tolerance = 1/2^32
```

即：**f32 相对坐标的有效分辨率是 1/8 单位**（世界单位），f64 是 `2^-32`。若 Maho 以 cm 为单位，f32 相对坐标在 tile 内可达 0.125 cm —— 与 UE 一致的量级。**这意味着"tile 内 f32 精度不足"不是 bug，而是被显式接受并在 `Validate` 中断言的工程折衷**。

另外两个上限：
- `UE_LWC_RENDER_MAX_OFFSET = 2097152*0.5 = 2^20`（`:22`）：相对偏移的允许上限，超出即 `ensure(false)`（`:41-54` `CheckMatrixInTileOffsetRange`）。
- `UE_LWC_RENDER_TILE_SIZE_MIN = 262144`（`:10`）：历史备选值，源码保留了 `1048576`/`2097152` 的注释行（`:15-17`），说明这个常量是**可调参数而非硬编码**。Maho 若选择不同 tile（如 2^20），必须在 shader 与 CPU 两侧同步改，且 `.mcell` 头部要记录该值。

### 5.3 转换公式全表 `[已核验]`

**CPU 侧**（`LargeWorldRenderPosition.h/.cpp`）：

```text
MakeTile(v)        = floor(v / TILE + 0.5)                      // 逐分量，:30-32 / :25-39
TileOffset         = Tile * TILE                                 // :66
Absolute           = Tile * TILE + Offset                        // :67
构造 from double   : Tile = MakeTile(v); Offset = (f32)(v - Tile*TILE)   // :79-81

MakeToRelativeWorldMatrixDouble(Origin, ToWorld) = ToWorld * Translation(-Origin)   // :69-72
MakeFromRelativeWorldMatrixDouble(Origin, FromWorld) = Translation(Origin) * FromWorld  // :81-84
MakeClampedToRelativeWorldMatrixDouble(Origin, ToWorld):
    Rel = ToWorld.origin - Origin
    Rel = clamp(Rel, -2^20, +2^20) 逐分量
    return ToWorld with origin = Rel                                     // :93-107
```

`ToWorld * Translation(-Origin)` 的**乘法顺序**是精度关键：右乘平移等价于「先把平移应用到点」，即在 double 域里做减法，再乘旋转/缩放。若写成 `Translation(-Origin) * ToWorld`，减法则发生在变换之后，等效于在 f32 域减，精度全丢。

**GPU 侧**（`LargeWorldCoordinates.ush`）：

```text
LWCGetTileOffset(V)      = V.Tile * TILE                                   // :94-99
LWCToFloat(V)            = V.Tile * TILE + V.Offset                        // :247-250
LWCToFloat(FLWCMatrix M) = M.M 且 M.M[3].xyz += M.Tile * TILE              // :252-257
LWCToFloat(FLWCInverseMatrix M) = Translation(M.Tile * TILE) * M.M          // :259-263

LWCMultiply(float3 P, FLWCMatrix M):
    Offset = (P.x*M[0].xyz + P.y*M[1].xyz + P.z*M[2].xyz) + M[3].xyz        // 显式展开，:300
    return { M.Tile, Offset }                                              // 结果仍是 LWC

LWCMultiply(FLWCVector3 P, FLWCInverseMatrix M):                            // :310-314
    Local = LWCToFloat( {P.Tile + M.Tile, P.Offset} )                      // ← 关键：先在 DF 域减
    return (Local.x*M[0].xyz + Local.y*M[1].xyz + Local.z*M[2].xyz) + M[3].xyz

LWCMakeRelativeToTile(V, NewTile) = { NewTile, LWCToFloat(V - {NewTile, 0}) }   // :433-436
LWCGetOrigin(M) = { M.Tile, M.M[3].xyz }                                    // :381-384
LWCSetOrigin(M, O) = { M.Tile = O.Tile; M.M[3].xyz = O.Offset }             // :386-390
```

**Tile/Offset 拆分与合并**（`:516-637`）：

```text
DFToTileOffset(DF):                        // 精确版：带误差补偿
    Tile   = round(High / TILE)
    Offset = ((Tile * -TILE) + High) + Low          // INVARIANT_FMA + INVARIANT_ADD
    return { Tile, Offset }

DFFastToTileOffset(DF):                    // 快路径：非归一化（|Tile| 可 > 1 的小数）
    Tile   = High * (1 / TILE)             // TILE 是 2 的幂 ⇒ 精确
    Offset = Low
    return { Tile, Offset }

DFFromTileOffset(LWC):
    return DFFastTwoSum(Tile * TILE, Offset)
```

源码注释 `:519-522` 明确了两条边界：
- CPU 的 `MakeTile` 用 `floor(v/TILE+0.5)`，与 GPU 的 `round` **不完全等价**，分歧场景只导致"从一个 tile 边缘滚到相邻 tile 边缘"，功能上无害；
- **大于 `2^(24+floor(log2(TILE-1)))` 的值无法正确转换**，因为假设 `Low < half tile`。这个值超出 `WORLD_MAX`，所以不构成实际问题——但 Maho 若允许超大世界坐标（例如天文尺度），必须重新论证这一条。

### 5.4 误差补偿原语 `[已核验]`

```text
// DoubleFloatOperations.ush:46-59 —— Knuth TwoSum，6 步，无前提
DFTwoSum(L, R):
    S = L + R; V = S - L; Q = S - V; Rr = L - Q; T = R - V; Y = Rr + T
    return {S, Y}

// :65-75 —— FastTwoSum，3 步，前提 |L| >= |R| 或其一为 0
DFFastTwoSum(L, R):
    S = L + R; T = S - L; E = R - T
    return {S, E}

// :269-280 —— TwoProduct，FMA 版
DFTwoProduct(L, R):
    P = L * R; E = fma(L, R, -P)
    return {P, E}

// :251-265 —— TwoProduct 无 FMA 版（Dekker split）
DFTwoProductNoFMA(L, R):
    C = 4097                        // = 2^(t - t/2) + 1，t = 尾数位数
    Px = L*C; Hx = (L - Px) + Px; Tx = L - Hx
    Py = R*C; Hy = (R - Py) + Py; Ty = R - Hy
    P = Hx*Hy; Q = Hx*Ty + Tx*Hy; Z = P + Q
    E = ((P - Z) + Q) + Tx*Ty
    return DFFastTwoSum(Z, E)
```

`DFMultiplyLHSAndFastTwoSum(Lhs, Factor, Rhs)`（`DoubleFloat.ush:542-547`）：

```text
S = fma(Lhs, Factor, Rhs)
E = Rhs - fma(-Lhs, Factor, S)
return {S, E}
```

这个函数是 `MaterialTemplate.ush:4576` 用来把 `AbsoluteWorldPosition.Tile * TILE + Offset` **无损还原**成 `FDFVector3` 的入口——即"shader 里拿到绝对世界位置的 DF 表示"的标准做法。

### 5.5 精度安全的算子改写 `[已核验]`

`LWCOperations.ush` 里有一批"看起来多余、实际必需"的改写：

```text
LWCNormalizeTile(V):                          // :5-9
    IntTile = floor(V.Tile + (V.Offset * RCP + 0.5))
    return { IntTile, (V.Tile - IntTile) * TILE + V.Offset }
// 用途：比较/求模之前必须归一化，否则同一位置有多种 (Tile,Offset) 表示

LWCSqrtUnscaled(V) = sqrt(V.Offset * RCP + V.Tile)      // :18
// 用途：先缩到 tile 量级再开方，避免 sqrt(1e9) 的精度损失
LWCSqrt(V) = LWCSqrtUnscaled(V) * TILE_SQRT              // :24

LWCDdx(V) = ddx(V.Tile) * TILE + ddx(V.Offset)          // :48
// 用途：直接 ddx(Offset) 会丢掉 tile 变化项，长距离下梯度完全错

比较算子: (L.Tile - R.Tile) * TILE  vs  R.Offset - L.Offset     // :29-34
// 用途：交叉相减避免两侧都做 tile*TILE 的乘加误差

LWCEqualsNear(L, R, Threshold):
    abs((L.Tile - R.Tile)*TILE + (L.Offset - R.Offset)) < Threshold    // :74
```

**`ddx/ddy` 那条最容易被漏**：任何在 shader 里对 LWC 量求导的地方（mip 选择、切线基、屏幕空间导数）都必须写成 `ddx(Tile)*TILE + ddx(Offset)`，否则远景梯度错误会表现为"远处贴图全糊/全锐"。

### 5.6 Shader 宏注入 `[已核验]`

`ShaderCompiler.cpp:4121-4127` 每编译一个 shader 就注入六个宏：

```text
UE_LWC_RENDER_TILE_SIZE        = TileSize
UE_LWC_RENDER_TILE_SIZE_SQRT   = sqrt(TileSize)
UE_LWC_RENDER_TILE_SIZE_RSQRT  = 1/sqrt(TileSize)
UE_LWC_RENDER_TILE_SIZE_RCP    = 1/TileSize
UE_LWC_RENDER_TILE_SIZE_FMOD_PI  = fmod(TileSize, PI)
UE_LWC_RENDER_TILE_SIZE_FMOD_2PI = fmod(TileSize, 2*PI)
```

Maho 用 GLSL 460，需要在预处理器/`#define` 注入层做等价实现，且**必须与 CPU 侧的 `FVec3d` tile 常量来自同一个单一真源**（否则一改就两边不同步）。

---

## 六、工业避坑清单（按"踩了会返工"排序）

| # | 坑 | UE 的处置 | Maho 必须做什么 |
|---:|---|---|---|
| 1 | 用 f32 存绝对世界坐标 | 全链路 `double`（LWC 默认），仅 GPU 用相对 f32 | 持久化/ECS/网格一律 `FVec3d`；禁止在组件层出现 `FVec3f` 绝对坐标 |
| 2 | tile 内 f32 精度不足被当 bug | 显式接受并在 `Validate()` 中断言容差 1/8 与 2^-32 | 把容差写成断言而非注释；CI 里跑数值往返测试 |
| 3 | 相对矩阵乘法顺序写反 | `ToWorld * Translation(-Origin)`（右乘） | 同序；并在单测里验证 `MakeFrom(MakeTo(x)) ≈ x` |
| 4 | LWC 量直接比较/求导 | `LWCNormalizeTile` 先归一；`ddx(Tile)*TILE + ddx(Offset)` | 所有比较/求导走封装函数，禁止裸算 |
| 5 | 格坐标量化漏 `+0.5*GridSize` | 公式内置 | 单测覆盖四个象限的边界点 |
| 6 | 格索引 `int64` 溢出无断言 | `ensureMsgf(Index>=0, "…limit of large world coordinates.")` | 同款断言，并在 `.mworld` 里记录 `gridLevelCount` 上限 |
| 7 | 调 `LoadingRange` 却不知它直接当球半径 | `ForEachShape(GridLoadingRange, …)` | 文档化"加载范围 = 形状半径"，避免再叠一层缩放 |
| 8 | 迟滞带窄于源移动步长 ⇒ 迟滞失效 | `max(ratio*range, LocationQuantization)` | 同款下界；下界取**实际 CVar 值**（默认 400，不是注释里的 800） |
| 9 | 迟滞让 `BlockTill` 等不到收敛 | 守卫链第一项 `bForceUnload` | 任何"挽留"机制必须先让位给"强制收敛" |
| 10 | DataLayer 子层能绕过父层 | 父链取 `min` | 同款；单测覆盖三层嵌套 |
| 11 | 外部层不能封顶 | `MaxEffectiveRuntimeState` 天花板 | 同款；`ExternalDataLayer` 解析在 And/Or 之前 |
| 12 | HLOD 交接造成双向空洞 | `CanMakeVisible` / `CanMakeInvisible` 双向拒绝 | 两个方向都做闸门，不是只做"加载完才显示" |
| 13 | 异步更新线程碰非线程安全的 hash 容器 | 迟滞在非 GT 线程**直接关闭** | 任何"惰性构建的可变容器 + 多线程读"的组合都要显式禁止或加锁 |
| 14 | 流送预算只做时间不做数量 | 默认 `MaxLoadingStreamingCells=4` **数量预算** | 数量预算 + 毫秒预算**双轨**；数量是硬闸门 |
| 15 | Activation 与 Loading 集合重叠 | `FrameLoadCells -= FrameActivateCells` | 同款差集；否则一帧内 load→activate 空转 |
| 16 | 服务器先卸载导致客户端可见性回退 | `ShouldWaitForClientVisibility` | 单机阶段留抽象位，不做实现 |
| 17 | 网格规格变更后复用旧产物 | GUID 二次哈希掺入 `CellSize` | `.mcell` 身份哈希必须掺入网格规格指纹 |
| 18 | 改了 tile 常量但只改一边 | 常量由 shader 宏注入，CPU/GPU 同源 | 单一真源 + 静态断言 + `.mcell` 头部记录 |
| 19 | 非对齐层让大物体碎成 4 块 | `GridSize + 1` 破坏对齐 + 父级回填 | 若抄此机制，归格与查询必须同时改，只改一边必错 |
| 20 | 用注释里的数字 | 注释 `800` vs 实际 `400` | 一律以 CVar/常量的**定义处**为准，注释只当意图说明 |

---

## 七、可复用清单与复用级别

### 7.1 `direct-port`（可等价移植，零 UE 运行时依赖）

| 资产 | UE 出处 | 说明 |
|---|---|---|
| 网格层数/层格数闭式解 | `RuntimeSpatialHashGridHelper.cpp:42-96` | 纯整数/浮点算术，无依赖 |
| 格坐标量化 / 格索引 / 格 AABB | `RuntimeSpatialHashGridHelper.h:45-161` | 纯数学 |
| 球 / 球扇栅格化两级过滤 | 同上 `:228-253`、`.cpp:281-307` | 纯几何 |
| 排序优先级公式 | `WorldPartitionRuntimeCellData.cpp:59-136` | 纯数学 |
| 流送性能分级阈值 | `WorldPartitionRuntimeHash.cpp:254-297` | 纯比较 |
| DataLayer 父链 min + And/Or 解析 | `WorldDataLayers.cpp:425-475`、`WorldPartitionRuntimeHash.cpp:829-881` | 纯状态计算 |
| 静态空间索引（R-tree + Morton/Hilbert） | `StaticSpatialIndex.h:162-832` | 仅依赖 `TArray`/`TVariant`，易替换 |
| `FastSphereAABBIntersection` / `FastConeAABBIntersection` | 同上 `:33-159` | 纯数学 |
| LWC 三个转换 + 相对矩阵 | `LargeWorldRenderPosition.h/.cpp` | 纯数学 |
| DF/Tile-Offset 代数与误差补偿 | `LargeWorldCoordinates.ush`、`DoubleFloatOperations.ush`、`DoubleFloat.ush`、`LWCOperations.ush` | 纯算术，需从 HLSL 转 GLSL |
| Cell 身份两段 MD5 | `WorldPartitionRuntimeSpatialHash.cpp:1619-1645` | 纯哈希 |

### 7.2 `adapt-interface`（保留算法，剥离宿主类型）

| 资产 | 需要剥离的耦合 |
|---|---|
| `FSquare2DGridHelper` / `FSpatialHashStreamingGrid` | `UPROPERTY`/`TArray`/`FBox`/`FVector` → Maho 的 `FVec3d`/`FBox3d`/`std::vector` |
| `TStaticSpatialIndex` | `UObject` 引用收集、`TFunctionRef` → `std::function`/模板 lambda |
| `FWorldDataLayersEffectiveStates` | 网络复制、`AWorldDataLayers` actor 宿主 |
| `UWorldPartitionStreamingPolicy` 主流程 | `UObject`、`UE::Tasks` → Maho `FTaskSystem` |
| `AWorldPartitionHLOD` / `UWorldPartitionHLODRuntimeSubsystem` | `AActor`/`USceneComponent`、warmup 的 Nanite/VT 具体资产类型 |
| `TLargeWorldRenderScalar` | 无实质耦合，仅需替换 `FVector` 别名（基本可算 direct-port） |

### 7.3 `reference-only`（只学思路，不移植代码）

| 资产 | 理由 |
|---|---|
| `UWorldPartitionRuntimeHashSet` 的 `URuntimePartition*` 类族 | 与 `UObject` 资产化、外部流送对象注入强绑定；Maho 用一份 JSON 规格即可 |
| `FWorldPartitionStreamingDescriptor` / Cook Package Splitter | 深度绑定 UE 的包/DDC 体系，Maho 有自己的 `.mcell` 与 Cook |
| 服务器流送 / 客户端可见性协调 | 单机阶段不需要；只需保留抽象位 |
| `WorldPartitionStreamingSource` 的 `Shapes` 资产化字段 | Maho 可用更简单的"圆/扇/盒"三型参数化 |
| Cell 的 `ULevel`/`ULevelStreaming` 承载 | Maho 是 ECS 直生，无 level 概念 |

### 7.4 对 Maho 的关键裁剪判断

1. **只保留 2D 网格 + Z 区间剔除**（UE 现状）还是做 **3D 网格**？UE 的 `bEnableZCulling` 只是"cell 内容 Z 范围 vs 源 Z 范围求交"（`WorldPartitionRuntimeSpatialHash.cpp:418-422`）。对 Maho 的山地 + 多层建筑 + 洞穴场景，2.5D 会出现"同一 XY 的上下两层被同时加载"。建议：**保留 2D 网格作为主分区键（可直接复用全部数学），另加一层可选的 Z 分层子键**，而不是直接改 3D 网格（会破坏 `GridSize` 为 2 的幂这一整套闭式解）。
2. **`MaxLoadingStreamingCells = 4` 对 Maho 太小**：UE 的 4 是配合 `ULevelStreaming` 的异步加载粒度。Maho 的 cell 是 ECS 批量实例化，单 cell 内实体数可能上千，需要按"实体数 + 毫秒"双预算重新定（见架构 §5.6）。
3. **迟滞必须默认开启**：上游默认 0（关闭），需要显式开启。Maho 的 Agent 批量漫游/自动化跑图会产生大量高速移动源，不开迟滞必然抖动。建议默认 `ratio = 0.25`（与 UE 的 Critical 阈值同量级），下界取源量化步长。
4. **`bBlockOnSlowStreaming` 默认必须为 false**：UE 默认 1（会卡帧）。Maho 的 3A 目标下卡帧不可接受，应改为"降级显示 HLOD / 跳过非关键 cell"，把阻塞作为显式调试开关。
5. **HLOD 交接必须双向闸门**，且 Maho 的"warmup"应改为"资产闭包就绪"（复用 `IAssetService::RequestLoadAsync` 的完成回调），而不是 UE 的"帧数倒计时"。

---

## 八、附录：本轮实际读取的 UE 文件清单（40 个）

> 说明：标 `(部分)` 者为按行段精读而非全文通读，行号区间已在 §1.2 给出。

**子树 1（9）**
1. `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionRuntimeSpatialHash.h`
2. `Engine/Source/Runtime/Engine/Public/WorldPartition/RuntimeSpatialHash/RuntimeSpatialHashGridHelper.h`
3. `Engine/Source/Runtime/Engine/Private/WorldPartition/RuntimeSpatialHash/RuntimeSpatialHashGridHelper.cpp`
4. `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionRuntimeHash.h`
5. `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeHash.cpp` (部分)
6. `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeSpatialHash.cpp` (部分)
7. `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionStreamingSource.h` (部分)
8. `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionStreamingSource.cpp` (部分)
9. `Engine/Source/Runtime/Engine/Public/WorldPartition/RuntimeHashSet/StaticSpatialIndex.h`
10. `Engine/Source/Runtime/Engine/Public/WorldPartition/RuntimeHashSet/RuntimePartitionLHGrid.h`

**子树 2（8）**
11. `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionStreamingPolicy.h`
12. `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionStreamingPolicy.cpp` (部分)
13. `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionRuntimeCell.h` (部分)
14. `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeCell.cpp` (部分)
15. `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeLevelStreamingCell.cpp` (部分)
16. `Engine/Source/Runtime/Engine/Classes/Engine/LevelStreaming.h` (部分)
17. `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeCellData.cpp`
18. `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionSubsystem.cpp` (部分)

**子树 3（10）**
19. `Engine/Source/Runtime/Engine/Public/WorldPartition/DataLayer/DataLayer.h`
20. `Engine/Source/Runtime/Engine/Public/WorldPartition/DataLayer/DataLayerInstance.h` (部分)
21. `Engine/Source/Runtime/Engine/Public/WorldPartition/DataLayer/DataLayerType.h`
22. `Engine/Source/Runtime/Engine/Public/WorldPartition/DataLayer/WorldDataLayers.h` (部分)
23. `Engine/Source/Runtime/Engine/Private/WorldPartition/DataLayer/WorldDataLayers.cpp` (部分)
24. `Engine/Source/Runtime/Engine/Private/WorldPartition/DataLayer/DataLayerManager.cpp` (部分)
25. `Engine/Source/Runtime/Engine/Public/WorldPartition/HLOD/HLODLayer.h` (部分)
26. `Engine/Source/Runtime/Engine/Private/WorldPartition/HLOD/HLODLayer.cpp` (部分)
27. `Engine/Source/Runtime/Engine/Public/WorldPartition/HLOD/HLODActor.h`
28. `Engine/Source/Runtime/Engine/Public/WorldPartition/HLOD/HLODRuntimeSubsystem.h`
29. `Engine/Source/Runtime/Engine/Private/WorldPartition/HLOD/HLODRuntimeSubsystem.cpp` (部分)
30. `Engine/Source/Runtime/Engine/Public/WorldPartition/ErrorHandling/WorldPartitionStreamingGenerationErrorHandler.h`

**子树 4（10）**
31. `Engine/Source/Runtime/Core/Public/Misc/LargeWorldCoordinates.h`
32. `Engine/Source/Runtime/Core/Public/Misc/LargeWorldRenderPosition.h` (部分)
33. `Engine/Source/Runtime/Core/Private/Misc/LargeWorldRenderPosition.cpp`
34. `Engine/Source/Runtime/Core/Public/Math/DoubleFloat.h` (部分)
35. `Engine/Source/Runtime/Engine/Private/ShaderCompiler/ShaderCompiler.cpp` (部分)
36. `Engine/Shaders/Private/LargeWorldCoordinates.ush`
37. `Engine/Shaders/Private/LWCOperations.ush` (部分)
38. `Engine/Shaders/Private/DoubleFloat.ush` (部分)
39. `Engine/Shaders/Private/DoubleFloatOperations.ush` (部分)
40. `Engine/Source/Runtime/Engine/Public/WorldPartition/WorldPartitionSettings.h` (部分)

---

## 九、下游衔接

本报告的契约化结论已冻结进：`<repo-root>/docs/WORLD_PARTITION_ARCHITECTURE.md`

- 五层隔离与第 3 / 4 层接口切分 → 该文档 §2、§3
- `.mworld` / `.mentity` / `.mcluster` / `.mlayer` / `.mcell` Schema → 该文档 §4
- LWC 双精度 ↔ 相机相对 f32 转换协议 → 该文档 §5
- SpatialLease / Revision CAS / Per-Actor Transaction / MahoWorldLint → 该文档 §6、§7
- 分期验收 DoD → 该文档 §8
