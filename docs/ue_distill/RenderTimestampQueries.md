# Vulkan 长图时间戳的分池、归属和完成

只读核对 UE 5.6.1 CL 44394996。以下 UE 路径相对 Engine/Source/Runtime/，V 表示 VulkanRHI/Private/，C 表示 RenderCore/Private/，R 表示 RHI/Private/。Maho 路径和行号指本轮修改前的工作树。本文区分 UE 的实际行为和当前渲染管线所需约束。

## UE 的计量对象

- C/RenderGraphBuilder.cpp:3309–3343 的 PushPassScopes、PopPassScopes 按作用域在各管线的 GPUFirstPass 和 GPULastPass 成对开闭。CPU 作用域有自己的起止。3362–3462 的 ExecutePass 在选择 GPU 掩码和管线后依次执行序言、主体和尾声。在非立即模式中，作用域会包括相关屏障。一个作用域可以跨多遍，作用域名也可以重复。
- V/VulkanRHI.cpp:1283、1330–1339、1351–1362 的 RHIBeginBreadcrumbGPU 和 RHIEndBreadcrumbGPU 在新分析器分支把事件放入命令缓冲的事件流。查询池保存指向具体事件时间戳的地址，开始写 TOP_OF_PIPE，结束写 BOTTOM_OF_PIPE。相邻遍的时间区间可能重叠，包含流水线中其他工作造成的等待。V/VulkanQuery.cpp:20–28、331–347 的普通绝对时间查询另有阶段选择，两种采样口径应分别理解。
- R/GPUProfiler.cpp:1546–1621 的 FTimestampStream 合并重叠的忙区间，跨管线求并。2124–2186 用事件节点、队列与活动统计栈处理嵌套，避免同一统计量重复累加。单遍起止差适合在相同边界下做对照，直接相加会重复计算重叠时间。它也无法单独证明某个着色器指令的独占成本。
- V/VulkanDevice.cpp:426–441 查询图形队列族的 timestampValidBits 并核异步计算队列。V/VulkanRHI.cpp:846 结合平台支持和 timestampPeriod 判定时间戳能力。V/VulkanQuery.cpp:241–246 的绝对时间查询换算为微秒。V/VulkanSubmission.cpp:646–695 新分析器另做设备与 CPU 时钟校准。只比较同一队列上的间隔时，可直接使用设备 tick 差和每 tick 的纳秒数。

## 一个提交可拥有多个池

1. V/VulkanQuery.cpp:30–66 定义每池容量、空闲回收延迟和原生句柄生命周期。默认 128 个查询是**单池**粒度。V/VulkanQuery.h:74–100 以 CurrentQueryCount 和 MaxQueries 判断满池，每格另存查询引用或结果地址。
2. V/VulkanQuery.cpp:369–385 的 GetCurrentTimestampQueryPool 访问当前 FVulkanPayload 的时间戳池数组。数组为空或尾池已满时，向设备取得新池，准备命令缓冲，重置新池，追加到该提交的数组后返回尾池。68–103 的 ReserveQuery 递增池内索引并关联结果，Reset 清使用量和引用，按能力选择主机重置或录制 vkCmdResetQueryPool。重置一次只作用于对应池，不应覆盖本次已有数据。事件归属不依赖所有时间戳位于一个池。
3. V/VulkanQuery.cpp:151–191 的 AcquireTimingQueryPool 在设备锁内优先取空闲池，缺少时分配。ReleaseQueryPool 将池归还按类型组织的空闲列表。RemoveStaleQueryPools 只处理空闲池，使用中的池仍由提交持有。V/VulkanRHI.cpp:1145 触发回收。V/VulkanDevice.cpp:1464–1471 清除设备剩余空闲池。
4. V/VulkanQuery.cpp:252–314 在单次查询或批次上绑定同步点，不能用命令录制完成推断设备完成。193–233 的析构断言和 RHIGetRenderQueryResult 检查查询是否实际使用以及同步点是否完成，非等待调用在未就绪时返回失败。

## 设备完成与结果分发

- V/VulkanQueue.cpp:376–436 的 ProcessInterruptQueue 从待完成队列头检查时间线信号量或围栏。零超时时读取进度或围栏状态，只有达成目标才调用 CompletePayload 并出队。V/VulkanSubmission.cpp:421–436 逐队列执行这种轮询。
- V/VulkanSubmission.cpp:573–643 的 CompletePayload 按提交逐池取 CurrentQueryCount 项，通过 VK_QUERY_RESULT_64_BIT 和 VK_QUERY_RESULT_WITH_AVAILABILITY_BIT 同时读数值与可用位。639–707 只将可用项送入关联的结果地址，检查失败，清引用后归还池。742–782 将事件流并入原队列的计时记录，按帧边界切换记录，最后派发同步点。
- UE 这里虽然未带 WAIT_BIT，但 605–637 在完成线程对异常未就绪情况仍有休眠重试。该循环不适合移植到 Maho 常规帧。UE 的池创建走结果检查宏，设备崩溃也有专门处理，不能据此推断本树可以静默忽略分配、查询或提交失败。

## Maho 当前链路与移植边界

下文 P 为 Plugins/Rendering/，A 为 Projects/DefaultGame/App/MahoGamePlayer/Private/。

- P/RHI/Private/VulkanTypes.h:36–44 和 VulkanRHIModule.cpp:758–837 为每个环槽创建固定单池。P/Render/Private/RDGBuilder.cpp:247–253、973–1019、1079–1115 按图内添加顺序成对编号，在首遍重置，越过首 64 遍便不再写时间戳。P/RHI/Private/VulkanCommandList.cpp:1289–1338 的范围检查、重置、写入与高水位同样以单池为单位。只扩大单池会让同一问题在更长的图中重现。
- Maho 各遍可并行录制，P/Render/Private/RenderModule.cpp:1482–1521 按图顺序提交句柄。时间戳地址应在并行使用前确定，确保池引用稳定，按提交顺序在每池首写前、渲染范围外重置。不能按录制线程先后推断提交次序。可把逻辑查询索引拆成池序号与池内偏移。宽位检查遍数翻倍、尾端和返回长度，保留真实使用量，明确报告资源不足或索引溢出。扩容失败不能破坏其他环槽、抹去前次提交结果或将部分计时声明为完整。
- P/RHI/Private/VulkanRHIModule.cpp:1921–1939 只有队列接受提交后才赋予设备代次、环槽和非零 epoch。P/Render/Private/RDGBuilder.cpp:371–388、478–508 只为已提交轮次保留遍名并记录原帧号。拒交的录制没有可读取的设备查询，重录必须重新重置，不能沿用拒交高水位。已获非零回执的提交仍须按该票据退役，即使后续呈现失败。
- P/RHI/Private/VulkanRHIModule.cpp:865–933、1840–1878 在再准入时才抓取结果，PollFrameEpochs 只推进完成。P/Render/Private/RenderModule.cpp:1345–1392、1597–1612 异步发布前一轮，A/SceneInspection.h:154–216 只在提交后读取最新计时，结束时 Drain 等待反馈却不再准入。最后一圈可能漏计，最新值也不能代替某张票据的结果。应让已完成票据在槽复用前取得独立快照，诊断端在正常排空时能收齐尾帧，既不插入空提交也不为计时增加 GPU 等待。轮询与再准入应共享完成判定，防止同一票据重复发布或晚到旧读覆盖新提交。对重用、拒交、设备重建与退出分别检查所有池的所有权。
- P/Render/Private/RDGBuilder.cpp:1147–1205 用零值和大小比较排除无效查询。精确统计须单独保留可用位，处理有效的零 tick、相等 tick 和有效位宽内的回绕。已支持的位宽 b 上，短于一次回绕的时间差为无符号差取模 2 的 b 次方，64 位用无符号自然回绕，禁止移位 64。位宽零或周期无效表示不可计时。超过完整回绕周期的间隔无法凭两个端点唯一恢复。缺项、读取失败和真实零时长应分别记录，失败路径应隔离过期结果。
- A/ViewCullingInspection.h:45–61 按原始相机分配稳定视图编号。P/GpuScene/Private/DirectLighting.cpp:295–350 从同视图深度取身份，DirectPasses.h:133–135 为每视图记录同名 Shadow.Trace。DepthPasses.h:180–190、315 的归并及归约还会在同一视图内重名。验收需要将原帧、设备代次、提交票据、槽、遍序号和视图范围一起保留。全图共享工作单列。重排相机、变更遍数或重复名字都不能改变已完成采样的归属。

验收应覆盖单池边界前后、多池尾部、长短图交替、异步轮询与末帧排空、非满尾池、未提交后重录、同名多视图和旧票据失效。比较实际已提交遍序与每对端点，单列未采样、未就绪、失败、占用和分配峰值。复核开启计时后的提交开销、同步验证、池释放和图像结果，禁止把无样本当零耗时。
