# ME-04　CPU 场景代理与派生查询目录

2026-12-15 · Maho 基线 `7df64b8` · 本机 UE 5.6.1 CL 44394996 只读核对

## UE 的数据流与适用范围

下表以 `Engine/Source/Runtime/` 为根，未列目录的组件实现位于 `Engine/Private/Components/`。

| 关注点 | 源码定位与观察 |
| --- | --- |
| 共享形状与实例 | `Engine/Classes/PhysicsEngine/BodySetup.h:118–138,244–246` 的 `UBodySetup` 在多个实例间共享聚合几何，也存放实例默认值。同目录 `BodyInstance.h:365–372,684–700` 的 `FBodyInstance` 保存逐形状过滤覆盖、物理句柄和所有者。共享几何并不要求共享响应策略。 |
| 共享失效 | `Engine/Classes/Components/ShapeComponent.h:78–92` 的 `PrepareSharedBodySetup` 可借用原型。`BoxComponent.cpp:28–45,77–106,122–125` 的 `SetBoxExtent` 同时刷新边界和形状，尺寸不符时撤销共享。`ShapeComponent.cpp:230–255` 的 `CreateShapeBodySetupIfNeeded` 创建独立对象并重新绑定。UE 允许私有对象继续修改，Maho 可用不可变版本和显式换绑表达该隔离性。 |
| 一个所有者的多个边界 | `Engine/Private/Actor.cpp:2200–2214` 的 `GetComponentsBoundingBox` 先按注册和碰撞条件选组件，再取并集。`UBoxComponent::CalcBounds` 变换自己的局部盒。`SceneComponent.cpp:1651–1675` 的 `UpdateBounds` 也可沿用父盒或只算一次，不能假设组件缓存精确描述查询形状。 |
| 变化与生存期 | `SceneComponent.cpp:934–972` 的 `PropagateTransformUpdate` 可延迟执行，变换生效时先更新边界，再通知已注册组件。`PrimitiveComponent.cpp:866–913,1021–1043,1100–1121` 由 `OnCreatePhysicsState` 初始化，`OnUpdateTransform` 按状态与标记转发位姿和缩放，`OnDestroyPhysicsState` 终止实例。仅监听位姿会漏掉尺寸变化。 |
| 发布与查询 | `PhysicsCore/Private/ChaosScene.cpp:195–233,280–309` 的 `FChaosScene` 可在注册时立即插入，更新时从物理几何局部盒和刚体位姿计算世界盒，在写保护下更新或移除句柄。`PhysicsCore/Private/SQAccelerator.cpp:52–71,84–90` 的 `FChaosSQAccelerator` 接受空间结构，射线访问器携带过滤和结果缓冲。查询无需遍历组件。 |
| 共享数据和结构通知 | `MassEntity/Public/MassEntityManager.h:666–670,746–752` 的 `GetOrCreateConstSharedFragment` 按结构值计算散列并查找共享项。`MassEntity/Private/MassObserverManager.cpp:280–334,355–398` 的 `OnCompositionChanged` 筛选增删的片段和标签，锁内可合并通知，移除回调可能晚于数据消失。它不提供任意字段的历史值。 |

最接近派生目录的先例在 `Engine/Plugins/AI/MassAI/Source/MassNavigation/Private/`。`MassNavigationObstacleTrait.cpp:7–13` 要求变换和半径，添加网格位置片段。`MassNavigationProcessors.cpp:165–239,253–265,273–299` 的 `UMassNavigationObstacleGridProcessor` 以位置和半径生成导航专用平面盒，分批加入、移动和移出子系统网格，移除观察器处理片段退出。其更新遍历匹配块，网格移动要求串行。这个二维例子只证明按用途派生的可行性，未解决三维多代理身份或稀疏更新。

## Maho 可复用的边界

下列路径相对 `Plugins/World/`，空间查询文件相对 `GameWorld/Public/GameWorld/`。Catalog 指从当前组件与形状版本重建的查询目录。

1. **按用途读列，按代理寻址。** `ECS/Public/ECS/IECS.h:44–73` 规定 16 KiB 块、最多 32 个类型及可平凡复制的组件。`ECS/Private/ArchetypeStorage.cpp:498–524` 对签名去重。同一实体可挂不同用途的独立组件，同一用途的多个部位可由组件引用不可变条目集合。每个代理保留稳定局部标识、局部位姿和过滤。按各自几何与生效变换算盒，仅对同一用途按需聚合，移除极值项须能缩小并集。通道仅过滤候选，宽相盒不能替代旋转实体的精查。
2. **区分所有者、部件和代理。** `SimulationSpatialTypes.h:27–38,104–150` 的索引键为 GUID 加部件号，网格键另含内容修订、参数和算法版本。投影到同一索引的所有代理须保证键唯一且可回查所有者和用途。现有 `WorldMigration.h:315–323` 配合 `SimulationSpatial.h:251–273` 要求迁移对象的形状恰好逐部件对应直接盒，不能将其他用途的代理混入该集合。
3. **消费变化后再确认。** 复用 `ECS/Public/ECS/IECS.h:273–294` 与同目录 `EntityPublication.h:15–69`。写者结束后发布，按序读两段日志，列写意图解析当前块，同时处理结构记录。用完整代际句柄查旧代理键，依据存活行重算，处理移除、销毁和槽复用。`EntityActiveSet.h:315–342` 跳过销毁，单用活跃集合会漏删。外部形状换版、相对原点或驻留变化需另外失效。遇 `Rebuild` 从稳定现态重建，发布失败保留旧目录和游标，成功才推进到 `Upper`。
4. **复用查询后端。** `SimulationSpatial.h:18–54,226–245,282–302,326–442` 已有局部网格树、实例盒和稳定版本枚举。已有键移动或卸载走 `Publish`，同源升版走 `ReplaceMesh`，新增键或换绑走 `BuildScene`。多步变化要整体预验或暂存新版本后一次切换。`SimulationShapeQueries.h:65–136` 按能力解析后端，执行时校验世界与修订。若多个目录共用世界和修订，应另校验目录身份，避免计划串用。组件不保存后端指针或树节点。

## 时间与空间账

以下为源码推算。P 为索引槽数（含卸载），D 为本批变更键数，G 为单个索引内唯一网格总面数。

- 索引占 O(P + G)，每个网格在该索引内仅持有一份面和局部树。按用途复制整棵索引会重复这些数据。外置条目让组件列定宽，代价是间接读取及 O(P) 的代理映射。重建时还需计入新旧版本并存。
- `SimulationSpatial.h:114–132,326–401` 对每个变更键先查验、再查找写入，另排序 D 个槽去重。结合 `SimulationSpatialTree.h:60–90,123–137` 的中位划分和每叶至多 4 项，开销为 O(D log(P+1) + D log(D+1))，临时槽 O(D)。共享祖先会重复回算。另计日志条数、脏列覆盖行数和每个受影响实体展开的代理数。
- `ReplaceMesh` 在新局部树建好后扫描全部实例两遍，含卸载项，仅对已加载引用回算上层树。反向引用表可减少扫描，需支付常驻空间和换绑维护成本。验收宜分别记录空批、单体多代理移动、共享资源换版及日志覆盖重建的耗时、分配与峰值字节，并用全量重建对照增量结果。
