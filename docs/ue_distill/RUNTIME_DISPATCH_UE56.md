# UE 5.6 调度与观测边界

本轮只读复核 Engine/Build/Build.version 第 2–5 行，版本 5.6.1 CL 44394996。下列位置相对 Engine/Source/Runtime/Core/。未构建或运行 UE。

- Private/Async/Fundamental/Scheduler.cpp 第 493–570、635–669、715–755 行。FScheduler::LaunchInternal 根据入队来源决定通知。WorkerLoop 登记等待后再查队列，TryExecuteTaskFrom 取到工作会取消等待并按需补偿通知，可以直接执行续接任务。Public/Async/Fundamental/Scheduler.h 第 445–448 行的 WakeUpWorker 走 WaitingQueue.h 第 94–97 行的单次 Notify。Private/Async/Fundamental/WaitingQueue.cpp 第 496–575、628–656 行中，FWaitingQueue::NotifyInternal 能给预等待者记信号，Unpark 仅对实际进入等待态的节点触发事件。通知、等待返回、成功取到任务应分开观察。
- Public/Async/ParallelFor.h 第 84–101、136–177、314–377、397–441、454–466 行。GetNumberOfThreadTasks、ParallelForInternal 和 FParallelExecutor 根据工作量、最小批量与可用线程定宽，按剩余批次增派。执行者原子认领批次，以获取并释放语义递减剩余数，最后完成的工作者发事件。调用者参与本次循环。任意图节点有不同访问声明与取消边界，不能直接合并。Drain 也不能因此接管全局任务。
- Private/Async/TaskTrace.cpp 第 119–155、180–233 行。TaskTrace 的 Launched、Scheduled、Started、Finished、Completed 分别记录派发、调度、开始、结束与完成，以任务标识关联。Public/Async/ParallelFor.h 第 300–312、409–413、454–461 行区分工作者活动和调用者等待。驱动墙钟可按样本分段，工作线程累计时间与其重叠。

上述位置提供测量与设计依据。实际瓶颈依赖本地实现与负载，需另行验证。

## 构造时移交存储

下列位置相对 Engine/Source/Runtime/。MovieScene/Private/EntitySystem/MovieSceneTaskScheduler.cpp 第 178、239–260 行的 FEntitySystemScheduler::CreateForkedAllocationTask 先填好预锁数组，再原位创建子任务，用 MoveTemp 将 LockedComponentData 移交给它。第 47–66 行的 FScheduledTask 移动构造也移交后继集合与锁定数据。Core/Public/Containers/Array.h 第 955–963、824–869 行，TArray 的移动赋值通过 MoveOrCopy 在兼容时移交存储、长度和容量，再复位源。前提是构造方完成最后一次读取。若仍可回溯，原逻辑端口必须保留。
