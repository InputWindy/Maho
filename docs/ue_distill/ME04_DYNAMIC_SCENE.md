# ME-04　动态场景的固定步汇合与恢复

UE 5.6.1 CL 44394996 源码核对，Maho 基线 `131982c`。沿用[流送与生命周期](ME03_WORLD_LIFECYCLE.md)、[世界坐标](ME03_WORLD_SPACE.md)、[结构通知](ME03_ECS_PUBLICATION.md)和[动态代理](ME04_DYNAMIC_PROXY.md)的术语。以下成本从代码推导，未运行 UE。

## UE 的阶段边界

- **步进与流送。** `Engine/Source/Runtime/Experimental/Chaos/Private/Chaos/Framework/PhysicsSolverBase.cpp:429–455` 的 `AdvanceAndDispatch_External` 在固定步模式下按累计时间取整步、留余量，零输入另行冲刷。`Engine/Source/Runtime/Engine/Private/LevelTick.cpp:1267,1392–1399,1511–1539,1615–1645` 的 `UWorld::Tick` 先尝试换原点，物理中段允许任务并行，在后续更新组前按条件更新流送。两者的时钟和同步范围不同。
- **异步结果。** `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionStreamingPolicy.cpp:289–312,722–780` 的 `OnStreamingStateUpdated` 从当前状态副本启动目标计算，部分引用仍受同步约束。下轮等待后再过滤已激活、已加载项。`Engine/Source/Runtime/Engine/Private/LevelStreaming.cpp:1784–1800,1888–1910` 的 `AsyncLevelLoadComplete` 区分已加载未显示、取消回到未加载和加载失败。
- **实体和部件。** `Engine/Source/Runtime/Engine/Private/Components/ActorComponent.cpp:2369–2410` 的 `ExecuteRegisterEvents` 先注册，再按条件建渲染状态，物理创建可推迟。注销逆序撤销。`Engine/Source/Runtime/MassEntity/Private/MassEntityManager.cpp:799–815,1724–1745` 在销毁前通知，迁移时先报告移除，换原型后报告加入。`Engine/Source/Runtime/MassEntity/Private/MassObserverManager.cpp:371–397` 可缓冲通知，回调执行时旧行可能已消失。
- **换原点。** `Engine/Source/Runtime/Engine/Private/World.cpp:7743–7787,7824–7837` 的 `SetNewWorldOrigin` 对相同原点直接成功，可见性切换未完则拒绝移动。已有相对值加上旧原点减新原点，隐藏关卡到激活时再处理。`Engine/Source/Runtime/Renderer/Private/RendererScene.cpp:4351–4388` 的 `FScene::ApplyWorldOffset` 在渲染线程先更新图元，再平移变换和边界。
- **撤出与回收。** 同文件 `FScene::Update`（5174、5209–5239、6427–6446）将同帧新增又删除的图元从可见差集中消去，仍列入销毁列表并延后释放命中代理引用。`Engine/Source/Runtime/Experimental/Chaos/Private/Chaos/PBDRigidsEvolution.cpp:687–708,1018–1030` 的 `FlushAsyncAccelerationQueue` 更新内外两份加速结构后才排队归还索引，实际归还在 `ReleasePendingIndices`。

## 对 Maho 的推论

`Projects/DefaultGame/App/MahoGamePlayer/Private/Main.cpp:2963–3007` 已按步执行脚本、世界任务、等待、ECS 发布和时钟确认。建议在写者汇合后独占处理下表。各模块只能确认自己的阶段。若上游已提交，保留目标步与已完成阶段，禁止重放该步脚本或把半成品开放给场景读者。以下头文件相对 `Plugins/World/GameWorld/Public/GameWorld/`。

| 阶段 | 可见性与恢复 |
|---|---|
| 流送 | `WorldStreaming3d.h:119–126,286–319,336–425,727–749` 按票据收件。`Pending` 保留原步，读者占用需先解除，源失败取消计划后须重发。只有 `Committed` 改变驻留。后续失败时从这批变更继续，下一次成功提交会使借用列表失效。跨期使用载荷需持有 `Acquire` 结果。 |
| 对象与坐标 | `WorldObjects.h:122–153,343–376` 按完整实体代际核对部件。销毁前保留旧归属，父项消失时子项保持世界姿态。逐部件销毁中途失败没有整组回滚保证。先预验全组与容量。用 `Plugins/World/WorldPartition/Public/WorldPartition/WorldSpace.h:202–217` 的 `TryWorldRelative` 从绝对位置按目标原点统一换算，超界或往返误差超限时拒绝整批。绝对格键保持不变，新原点和新代理须配套读取。 |
| ECS 与目录 | `Plugins/World/ECS/Private/ChangeJournal.h:65–76,94–120` 只确认日志上界。序列耗尽须停止并报告。`SceneProxy.h:166–195,375–402,520–555` 以当前组件展开五类代理，成功才推进目录游标。日志缺段从现态重建。目录失败时保留旧目录和对应原点，修复写入后重新发布 ECS，再重试目录。不能据此推断 ECS 或驻留已回滚。 |
| 资源 | `SceneProxyTypes.h:292–317` 要求借用结束后独占回收。若已发布的其他目录落后，保留候选，待其追平或销毁再试。回收推迟与场景发布失败分开记录，禁用组件仍持有集合。 |

## 时间与空间

- 流送提交中，旧驻留 R 项、计划 P 项、变更 C 项，扫描及排序耗时 O(R+P+C log(C+1))，列表占 O(R+P+C)。另计收件、逐变更查表、分区更新及仍被读者持有的字节。N 个部件的换算与全量暂存均为 O(N)，另计层级和索引维护。
- ECS 日志确认耗时和额外空间均为 O(1)。解析 L 条记录展开 D 个实体条目时，收集、排序去重耗时 O(L+D log(D+1))，暂存 O(D)。[目录更新](../ME04_CATALOG_UPDATE.md)另计组内重排、树维护及网格构建。重建峰值包含新旧两份目录。
- [资源回收](../ME04_PROXY_RESOURCES.md)无候选时 O(1)。已有最新绑定计数时检查 A 个目录、K 个候选并解除 B 条绑定，耗时 O(A+K+B)，链表复用槽内空间。落后时另计日志追踪或全量重建。
