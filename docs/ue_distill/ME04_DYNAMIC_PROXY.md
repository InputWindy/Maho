# ME-04　动态代理增删与共享形状回收

Maho 基线 `25feb9e` · 本机 UE 5.6.1 CL 44394996 只读核对 · [现有协议](../ME04_SCENE_PROXY.md)

## 动态集合

UE 路径相对 `Engine/Source/Runtime/`。下表的 Chaos 头文件在 `Experimental/Chaos/Public/Chaos/`，实现文件在 `Experimental/Chaos/Private/Chaos/`。

| 机制 | 实现位置与关键约束 |
|---|---|
| 动态二叉树 | `AABBTree.h:1454–1538,1543–1739,1741–1798` 的 `TAABBTree::FindBestSibling` 按合并表面积加祖先增量比较候选，以下界剪枝。`InsertLeaf` 可填入未满叶，或接入新父节点并沿途旋转降成本。`RemoveLeafNode` 重算非空叶，空叶则提升兄弟、回算祖先、归还节点，单叶根可变空。 |
| 静态树叠加增量树 | `AABBTree.h:1800–1865,1935–2049,2913–2919,3046–3060` 的 `RemoveElement`、`UpdateElement`、`QueryImp` 通过 `PayloadToInfo` 定位。叶盒仍容纳新盒时更新叶内真实边界。静态叶容不下时先移除旧项，可转入 `DirtyElementTree`。两棵树共用访问器和查询状态，提前终止向上传递。`2118–2122` 超量重建的条件限定在无增量树的静态路径。 |
| 稳定索引与单路径插入 | `Renderer/Private/DynamicBVH.h:388–402,455–490,576–723,726–780,899–967` 的 `FDynamicBVH::SetFirstChild` 修复叶反查或子节点父链。`FindBestInsertion_Greedy` 沿中心曼哈顿距离最近的子盒下降，按累计成本择层。`Insert` 上行旋转，`Extract` 用末子项填洞、合并独子。`AllocNode`、`FreeNode` 复用空闲链。节点位置可变，外部索引可保持不变。 |
| 分块整理与分桶重建 | `Renderer/Private/SceneCulling/SceneCulling.cpp:1167–1214,1303–1332,1458–1478,1525–1564,1812–1820` 的 `GetOrAddTempCell` 按位表归并同格修改。`FTempCell::FinalizeChunks` 分别处理动静块，块偏移变化使两类边界都失效。`PBDRigidsEvolution.cpp:81–118,329–330,374–468` 的 `CreateEmptyCollection`、`FChaosAccelerationStructureTask::UpdateStructure` 可按动静和查询用途分桶，跳过未变桶的重建，仍可能分片复制。 |
| 稀疏提交 | `PBDRigidsEvolution.h:495,547–562,848–863` 的 `DirtyParticle` 按唯一索引归并，删除取消待处理移动并记录异步移除。`PBDRigidsEvolution.cpp:548–621` 的 `ApplyParticlePendingData` 删除缓存行时先更新尾行反查。`Renderer/Private/DynamicBVH.h:28–60` 的 `FTrackDirty` 用位表去重，遍历脏列表时仅清对应位。 |

## 资源身份与寿命

- **槽与版本。** `MassEntity/Public/MassEntityHandle.h:17–46` 用索引和序列号判等。`MassEntity/Private/MassEntityManagerStorage.cpp:96–100,112–123,165–184,225–229` 的 `FSingleThreadedEntityStorage` 从空闲表取槽并发新序列，释放核对序列再清零归还。仅检查非空不能验证当前归属。
- **持有与借用。** `ImplicitFwd.h:33,48`、`ImplicitObject.h:110`、`ShapeInstance.h:196–220,1013–1016` 中 `FPerShapeData` 持有引用计数指针，`GetGeometry` 返回借用指针。`Core/Public/Templates/RefCounting.h:460–526` 的 `TRefCountPtr` 复制增计数、析构减计数、换绑先增后减。`RefCountedObject.h:37–114` 的 `FChaosRefCountedObject::Release` 在提交时减计数，瞬态对象归零自删，持久对象由外部销毁。借用不会延长寿命。
- **最后使用者。** `PBDRigidsEvolution.cpp:687–708,1018–1030` 的 `FlushAsyncAccelerationQueue` 向两份结构应用待办后才排队归还索引。`PBDRigidsEvolutionGBF.cpp:489–501` 的 `AdvanceOneTimeStepImpl` 按任务并发上限在首个子步释放。该延迟依赖求解器调度假设，多个独立目录的消费进度可能相差任意步数。

## 对 ME-04 的约束与成本

以下是基于源码的推论。Maho 路径相对 `Plugins/World/GameWorld/Public/GameWorld/`。

1. `SceneProxy.h:449–512` 的增量提交先预验所有用途。增删时以完整实体代际查旧声明，对比部件、用途和槽，旧项撤出与新项进入须在同一独占阶段可见。按 GUID 编排的命中序号若改变，须同步对应代理与精查键。任何失败都保留旧目录、资源引用和游标。日志丢段仍需从现态重建。
2. `SceneProxyTypes.h:17–33,86–103,125–166` 的代号区分库，网格键依赖追加位置。复用槽须同时区分库、槽和版本，网格缓存键同步换版，耗尽不得回绕。明确创建者、集合对形状、各目录已发布版本的持有关系。可平凡复制的 ECS 声明若只借用句柄，所有者须覆盖禁用、待发布和失败重试期。回收必须等最后持有者释放且借用读段结束，不能只看最新目录的活动代理数。
3. 设树高为 h，选兄弟访问 V 个节点，叶容量固定。忽略分配与反查成本，Chaos 插入耗时 O(V+h)，候选队列占 O(V)，删除 O(h)。固定分支的单路径插入 O(h)。两者都无对数高度保证。静态树和增量树查询成本按两者实访节点及候选相加，重叠极端时可达全量。
4. 用 `SimulationSpatialTree.h:60–117,123–134` 的中位划分重建含 B 项的单块，平均 O(B log(B+1))，新树 O(B)，另计上层维护、目录映射及新旧块并存。若逐块查询，还需计入所有块入口。计数调整每条引用 O(1)，释放含 K 个绑定的集合需处理 K 条边。空闲槽元数据随峰值增长，几何与局部树需按仍被持有的版本和后端副本分别统计。
