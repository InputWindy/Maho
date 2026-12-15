# Mass 同一处理器的列写入与结构变更何时可见

只读核对 UE 5.6.1 CL 44394996（`Engine/Build/Build.version:1–5`）。选取启用复制网格处理器、并行运行且任务成功派发的 PostPhysics 阶段。以下 M 代表 `Engine/Source/Runtime/MassEntity/`，R 代表 `Engine/Plugins/Runtime/MassGameplay/Source/MassReplication/`。结论来自源码走读，未运行 UE。

**同一个处理器可以先改实体列和外部网格，再排入改变成员资格的命令。** 即使后继任务严格等待这个处理器结束，也可能读到新位置和旧标签。任务完成、结构生效和观察者回调有各自的条件。

## 1　沿一条真实写入路径观察

`R/Private/MassReplicationGridProcessor.cpp:14–52` 的 `UMassReplicationGridProcessor` 选择 PostPhysics，注册三条查询。加入查询只读变换和可选半径，读写网格位置片段和复制子系统，排除 OffLOD 与已经带有网格标签的实体。更新查询要求网格标签，移出查询要求 OffLOD 与网格标签同时存在。

取一个变换有效、具备位置片段、未带这两种标签的实体。沿 `Execute`（同文件 54–125）依次看它。

| 时点 | 网格与位置列 | 网格标签 |
|---|---|---|
| 加入查询执行到第 74 行 | 调用网格 Add 并把返回值直接写进 CellLoc | 无 |
| 第 76 行调用 Defer().AddTag 后 | 两处写入已经发生 | 加标签命令已入缓冲 |
| 第 80 行开始更新查询 | 这次新加入的实体不再执行 Move | 查询仍要求已有标签，当前不匹配 |
| 阶段末成功执行这笔结构命令后 | 实体迁至新原型 | 有，随后按新组成匹配 |

移出路径同样在 119–122 行立即从网格移除并清空位置，随后才延迟移除标签。位置列来自 `M/Public/MassExecutionContext.h:431–446` 的视图。外部网格另有访问声明，`R/Public/MassReplicationSubsystem.h:342–350` 明确允许离开游戏线程，但没有声明写入线程安全。

## 2　前置任务如何形成

1. `M/Private/MassProcessor.cpp:328–335` 的 `ExportRequirements` 汇总所属查询。`M/Private/MassEntityQuery.cpp:683–686` 和 `M/Private/MassRequirements.cpp:19–36,59–63,279–285` 把只读与可写访问分别归入读集和写集，同时导出子系统要求。ReadWrite 进入写集，不能从这个位判断处理器需要哪一次发布的值。
2. `M/Private/MassProcessorDependencySolver.cpp:565–579,589–695,1002–1025` 的 `CreateNodes`、`BuildDependencies` 与 `GatherSubsystemInformation` 分开处理显式顺序和资源。ExecuteBefore 转成对方的 ExecuteAfter，并处理组关系。声明可安全并发写的子系统会从资源冲突追踪中剔除。
3. 同文件 `PerformSolverStep`（412–463）只考虑待解前置依赖已清空的节点，优先选当前能避开资源冲突者，也可选已有冲突的候选并补边。`SubmitNode` 与 `HandleElementType`（236–282、328–348）让读者依赖已记录的冲突写者，让写者依赖已记录的冲突读写者并更新记录。片段依赖还检查有效原型集合重叠，子系统冲突不按原型过滤。
4. `M/Private/MassProcessingPhaseManager.cpp:192–223` 解析依赖后为并行路径构图。`M/Private/MassProcessor.cpp:534–561,412–444,496–499` 将依赖名换成先前节点下标，派发时传入前置完成事件，最后汇合。

**反例。** 只读变换的网格处理器和写变换的移动处理器访问重叠原型。若显式指定移动先执行，网格按移动后位置更新。反过来指定网格先执行，它读到移动前位置。两种顺序的资源读写声明完全相同，均可避免并发冲突。未声明先后时，不能仅凭读写集合推断谁该先执行。指定先后也不会自动保留两份历史值。

## 3　为什么查询结束还没有标签

- `M/Private/MassProcessingPhaseManager.cpp:77–99` 的 `ExecuteTick` 进入 `TriggerParallelTasks`。`M/Public/MassProcessingContext.h:94–125` 的 `GetExecutionContext` 设置命令缓冲，并关闭查询自动刷新。上下文拷贝沿用该设置（`M/Private/MassExecutionContext.cpp:22–29`、`M/Public/MassExecutionContext.h:138`）。
- `M/Private/MassProcessor.cpp:52–56,71–96,114–116,268–287,356–371` 中处理器任务的默认路径换用独立命令缓冲，调用处理器，再把缓冲移并到共享缓冲。`M/Private/MassEntityQuery.cpp:42–60,232–250` 在查询作用域结束时确实调用 `FlushDeferred`，但 `M/Private/MassExecutionContext.cpp:44–50` 还要检查刷新开关。此处只清理借用视图，不执行刚才的加标签命令。单独创建的上下文默认开关不同，见 `M/Public/MassExecutionContext.h:141`。
- `M/Private/MassExecutor.cpp:130–176` 的 `FMassExecutorDoneTask` 等待组合处理器的完成事件，必要时合并管理器中的命令，开启刷新并调用 `FlushDeferred`，再调用完成通知。`M/Private/MassEntityManager.cpp:1893–1960` 的 `FlushCommands` 要求游戏线程且当前未处于实体处理期间。刷新时切换缓冲，观察者产生的命令可触发下一轮。该函数单次至多循环五轮，超限记错，不能由完成通知推出任意连锁工作都已穷尽。
- `M/Public/MassCommandBuffer.h:101–106` 与 `M/Public/MassCommands.h:269–276,287–298` 显示 AddTag 使用批命令，执行时构造实体集合并折叠重复目标。`M/Private/MassCommandBuffer.cpp:109–135,147–189` 按操作组稳定排序，观察锁还会影响回调时机。`M/Private/MassEntityManager.cpp:1500–1548` 的 `BatchChangeTagsForEntities` 在迁移前报告移除，在切换原型后报告加入。通知细节见[实体结构变化与通知边界](ME03_ECS_PUBLICATION.md)。

因此，带标签成员资格、位置列当前值、请求加入的次数是三个不同的观察量。批量结构变更可以折叠同一目标，无法从最终标签还原申请次数或逐笔业务顺序。
