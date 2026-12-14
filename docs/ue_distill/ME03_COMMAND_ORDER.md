# ME-03 · 命令归并与层级提交

核对 UE 5.6.1，CL 44394996。以下 UE 路径相对 `Engine/Source/Runtime/`。本文记录源码语义与可复现的失败条件，未测性能。

## 命令写入权和回放次序

- `MassEntity/Public/MassCommandBuffer.h:19–39` 的 `COMMAND_PUSHING_CHECK` 在检查有效的构建里核对调用线程与缓冲所有者，并排除回放中写入。不同操作实例可分别累积多条命令。`MassEntity/Private/MassCommandBuffer.cpp:77–92,229–243` 的构造器记录创建线程，`MoveAppend` 对目标加锁，移入来源的命令列表并清空来源计数。仅锁定追加目标无法让来源的多线程写入安全。
- `MassEntity/Private/MassEntityQuery.cpp:440–475` 的 `ParallelForEachEntityChunk` 在允许并行命令时为任务上下文按需创建缓冲，等并行区域返回，再按上下文数组顺序追加。任务分配会影响哪些命令同处一组。该过程未按业务来源身份排序。
- `MassEntity/Private/MassCommandBuffer.cpp:94–135,147–191,210–218` 的 `FMassCommandBuffer::Flush` 合并自有及追加列表的索引，按操作组稳定排序。创建、添加、组成变更、设置依次排在移除与销毁之前。若启用观察锁，会在涉及移除的操作组前释放锁。稳定性只在组内相对于输入索引成立，无法据此保证不同线程计划的覆盖结果相同，也没有整批回滚保证。

Maho 的 `Plugins/World/ECS/Private/ECSModule.cpp:158–190` 按槽号、槽内序号执行并清空缓冲。`Engine/Core/Public/Core/Task/WorkerPool.h:53–70` 将所有池外线程映射到同一末槽。保留槽序接口时，需在其上游给可冲突的命令确定逻辑顺序。交换两条覆盖的录制线程、分批方式或完成先后，应得到相同结果。还要独立验证同槽写入冲突、池不匹配与槽不足，不能靠排序补救数据竞争。

## 层级改挂的失败边界

`Engine/Private/Components/SceneComponent.cpp:2277–2350` 的 `USceneComponent::AttachToComponent` 在常规改挂前识别相同挂接，排除自挂、环、父组件拒绝和不兼容的移动性。第 2389、2404–2439 行表明某些模拟物理情形可在解除挂接后返回失败。第 2445–2472 行设置父链接并修改子列表，随后第 2479–2495 行在启用 NaN 诊断时仍可能因变换无效返回失败。第 2576–2578 行通知父组件并更新世界变换。这些分支说明预验有价值，也说明不能从返回值推出所有先前状态均未改变。

Maho 的 `Plugins/World/GameWorld/Public/GameWorld/WorldObjects.h` 已在 `SetRootPoses` 中先展开子树再提交。对改挂与字段编辑也应先预验目标链、各部件代际和变换列，用候选局部值按父先子后计算受影响的世界值。失败测试可移除孙节点变换，比较旧父和新父的子列表、局部值、各部件世界值及列写戳。若一次改挂仅影响目标子树，其他兄弟无需重算。层级提交依赖独占的结构稳定区间，不能由此推断任意命令流也具有事务性。
