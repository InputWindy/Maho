# UE 5.6.1 源码蒸馏　可复用调度、就绪工作与完成等待

只读核对 `Engine/Build/Build.version:2–5`，5.6.1 CL 44394996。以下路径相对 `Engine/Source/Runtime/`。这是源码证据，未运行 UE，不能据此推算本机吞吐。

## 结构准备与重复执行

- `MovieScene/Private/EntitySystem/MovieSceneEntitySystemGraphs.cpp:525–579` 的 `FMovieSceneEntitySystemGraph::ReconstructTaskSchedule` 在自定义调度开启时更新缓存、登记持久任务、传播依赖、结束构造并记录序号。`ScheduleTasks:581–595` 以 `HasStructureChangedSince` 检查结构，必要时重建，随后调用 `ExecuteTasks`。这是一条明确的预构造复用路径。
- `MovieScene/Private/EntitySystem/MovieSceneTaskScheduler.cpp:328–338` 的 `FEntitySystemScheduler::AddPrerequisite` 对后继边去重。同一上游经多项数据连到同一下游只增加一次入度。`EndConstruction:776–808` 清除构造期临时表，初始化等待数、子任务剩余数和零入度集合。`ExecuteTasks:515–578` 检查上次执行已结束，从初始集合启动。`CompleteTask:634–668` 复位计数，遍历当前任务的直接后继，完成最后一个子任务时通知父任务。
- `MovieScene/Private/Tests/MovieSceneCustomSchedulerTests.cpp:19,109,164,196–209` 的 `FMovieSceneCustomSchedulerTest::RunTest` 一次构造，多次改变输入因子、打乱任务存储顺序、执行并断言结果。它检验重复使用和意外顺序依赖。

对 Runtime 的边界是同一准备结果可以对应多个并发提交。上例在同一组可变计数上串行重复执行。若允许并发，需共享只读的拓扑、起点和后继表，每次提交独占剩余入度、绑定、失败状态、票据及中间存储。缓存命中不能按任务数判断。改变端口、参数、后端资格或代际、预算、操作修订等，可能改变合法方案。复用结构不等于复用计算结果，也不能跳过实际输入的大小和所有权检查。

## 就绪传播、任务粒度和公平性

- 同一 `MovieSceneTaskScheduler.cpp:642–662,676–731` 的 `CompleteTask` 和 `PrerequisiteCompleted` 对等待计数递减，旧值为 1 才解除最后依赖。普通可内联后继只暂存一个索引，遍历兄弟后再运行它。强制内联路径会关闭下一层普通后继内联，指定线程任务入队并通知。这些选择减少派发且让兄弟先获得调度机会，不能证明跨图公平。
- `Core/Public/Async/ParallelFor.h:84–100,136–177,314–358,363–393` 的 `GetNumberOfThreadTasks` 和 `ParallelForInternal` 按最小批量、可用工作者和上下文决定并行程度。单执行者直接循环，均匀负载合并迭代，批次以原子递增认领。后台优先级工作可在批次边界因时间片耗尽而重新调度。批大小、让出阈值与调用线程参与规则依赖具体负载。
- `Core/Public/Async/Fundamental/LocalQueue.h:236–271` 的 `Dequeue` 逐优先级先看本地再看溢出队列，`DequeueSteal` 使用缓存起点尝试窃取。`Core/Private/Async/Fundamental/Scheduler.cpp:635–669,715–755` 的 `FScheduler::TryExecuteTaskFrom` 可直接执行续接，`WorkerLoop` 依次尝试指定线程的本地队列、本工作者队列和窃取。不同来源之间没有通用的最大等候轮数保证。

对 Runtime 可检查两种退化。长链每退休一个节点都从头扫描，会把线性的边更新变成二次工作。单槽内若总从同一条宽图取任务，第二条已接纳的短图可能等到整条宽图结束。应分别记录访问的候选数、一次可用名额下各图的获得次序、全部完成耗时及短图尾延迟。用受控后端稳定返回忙、旁路可执行、最后恢复接纳，检查忙任务不会阻挡无关工作或在单次推进中无限重试。不能把 UE 的内联规则搬到要求驱动线程准备、异步完成、独立取消的动作上。

## 完成可见性与避免漏唤醒

- `Core/Public/Async/ParallelFor.h:363–377,426–466` 的 `ParallelForInternal` 使用获取并释放语义递减剩余批数以发布写入。最后完成者若是工作线程则通知事件。调用者参加处理，未最后完成才等待。分派完成、数据对调用者可见、调度器内部对象寿命有各自边界。
- `Core/Private/Tasks/TaskPrivate.cpp:226–264` 的 `FTaskBase::WaitImpl` 先尝试协助执行，有限次检查后获得等待令牌，再检查完成条件，才进入带剩余时限的等待。被唤醒后重新判断状态。`Core/Private/Async/Fundamental/Scheduler.cpp:645–660,741–754` 的工作者先登记等待，再查工作队列，仍无工作才提交等待。发现工作后取消等待，必要时补偿已经消费的唤醒。
- `MovieScene/Private/EntitySystem/MovieSceneTaskScheduler.cpp:586–631,664–669,734–741` 的 `ExecuteTasks`、`CompleteTask` 和 `OnAllTasksFinished` 区分剩余数归零与完成通知已发出，避免提前回收事件。此处负数哨兵及短暂自旋是其同步实现的细节。

对 Runtime 应区分驱动线程推进、CPU 完成通知、只能轮询的设备以及关停排空。等待前后的谓词必须覆盖所有能解除等待的状态。若设备无通知源，无期限只等 CPU 事件会停住设备后继。验证时让最后一个任务分别在注册等待之前、注册与睡眠之间及睡眠后完成，核对无漏唤醒、回调只交付一次、输出可读、所有权在真正完成前未释放。并行比较应分开报告准备、重复提交、推进和排空，固定图形状、输入、线程数和容量，分列冷启动、热态中位数及尾延迟。
