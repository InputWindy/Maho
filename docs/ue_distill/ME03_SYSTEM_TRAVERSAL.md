# ME-03 · Mass 的块遍历与任务粒度

核对 UE 5.6.1，CL 44394996。路径相对 UE 的 `Engine/`。以下为源码分析，不含运行耗时和机器码测量。

## 调用线程内的计算

- `Source/Runtime/MassEntity/Private/MassEntityQuery.cpp:232–318` 的 `FMassEntityQuery::ForEachEntityChunk` 在有片段要求时更新原型缓存，按指定范围或匹配原型调用执行函数。`Source/Runtime/MassEntity/Private/MassArchetypeData.cpp:527–562` 的 `FMassArchetypeData::ExecuteFunction` 在全块路径跳过空块，检查块条件后绑定实体列，调用一次块函数。
- `Plugins/Runtime/MassGameplay/Source/MassMovement/Private/MassMovementProcessors.cpp:60–115` 的 `UMassApplyMovementProcessor` 声明在施力阶段之后执行，登记速度、变换可写和期望运动只读。它用同步查询，每块取三份视图，循环按行更新速度和位置。同步仅描述查询在调用线程执行，处理器本身可受外层调度。
- `Plugins/AI/MassAI/Source/MassNavigation/Private/MassNavigationProcessors.cpp:165–194` 的 `UMassNavigationObstacleGridProcessor` 还声明对导航子系统的写访问。共享网格移动操作缺少线程安全保证。仅凭组件列互不重叠，无法判断整个循环可并行。

## 数据范围与工作批次

`Source/Runtime/MassEntity/Private/MassEntityQuery.cpp:338–351,369–439,459–489` 的 `ParallelForEachEntityChunk` 对分组查询改用同步遍历。并行路径先按实体范围收集 `FChunkJob`，再用 `ParallelFor` 或带任务上下文的版本执行。开启并行命令时，结束后合并各上下文的缓冲。收集 J 个范围需要 O(J) 项额外存储，另计匹配和命令开销。

`Source/Runtime/Core/Public/Async/ParallelFor.h:84–99,136–177,344–361` 的 `GetNumberOfThreadTasks` 和 `ParallelForInternal` 根据工作线程、迭代数和最小批量选择执行规模。单执行者直接循环，常规并行可把多个索引放入一个批次。`AutoBalance` 映射到 `Unbalanced`，此路径保留每批一个索引。工作线程可以连续领取多个批次，范围数、批次数与线程数须分别统计。

## 对 Maho 的含义

块决定列视图的边界，调度器可以把多个视图交给同一任务。选批量时分别测量查询和列绑定、任务提交和等待、块内循环。上面的源码只展示列访问与任务组织。连续组件数组仍可含结构体字段，不能据此推断编译器已在多实体之间生成 SIMD 指令。应检查目标构建的循环汇编、尾部处理与标量结果，并在相同输入下测量整步耗时。
