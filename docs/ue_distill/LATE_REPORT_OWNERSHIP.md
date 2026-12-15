# 迟到的报告还能改变谁的下一笔申请？

## 先把同号同位的两段历史分开

步 1，甲在平台 7 的位置 1 向右试走，受阻。报告到步 4 才交付。第一段历史中，同一次请求仍在等待。第二段历史中，甲先换乘平台 8，再登上同号同位的新平台 7。把平台换乘分别改成甲重生、取消请求后再次发往同一终点，也能构造出表面回到原状的 A → B → A。

若问题是“这笔仍有效的请求，上一次相关尝试是否受阻”，第一段历史可以改道，第二段应先核对报告是否仍属于当前请求和支撑环境。若问题是“步 1 的那次执行发生了什么”，两段历史中都应能查到原尝试。再令甲离开后返回**同一寿命**的平台 7，平台身份也无法证明中间没有解除搭乘。是否允许沿用证据取决于问题是否要求连续搭乘。

## UE 5.6.1 源码核对

版本见 `Engine/Build/Build.version:2–5`，CL 44394996。以下路径相对 `Engine/Source/Runtime/`，`N/` 指 `NavigationSystem/`，`A/` 指 `AIModule/`。只走读源码，未运行 UE。异步寻路、移动完成与感知各有交付路径。

### 异步查询取消覆盖哪个阶段

- `N/Private/NavigationData.cpp:118–136` 与 `N/Public/NavigationData.h:1139–1160` 的 FAsyncPathFindingQuery 保存查询号和完成委托，GetUniqueID 递增静态无符号 32 位计数。`N/Private/NavigationSystem.cpp:1916–1958` 的 UNavigationSystemV1::FindPathAsync 在找不到有效导航数据时返回无效号。有效查询进入待发数组，AbortAsyncFindPathRequest 仅在这个数组里按号移除。
- 同文件 `1586,1766–1782,1969–2004,2015–2052` 的 Tick 先移出已完成批，再派发待发批并清空待发数组。PerformAsyncQueries 按值收到批次。导航数据无法固定时将该条记为错误。批次暂停请求在处理一条后才检查，剩余项可重新排队，已处理项进入完成数组。DispatchAsyncQueriesResults 对仍绑定的委托交付查询号、结果和路径。这里没有再次按单条取消请求过滤完成批。

因此在结果已经进入完成批后调用该取消函数，不能证明回调不会到达。即使回调仍可执行，结果是否适合当前目标仍须由接收者判定。

### 移动完成时，原请求号和当前请求号可能不同

1. `A/Private/Tasks/AITask_MoveTo.cpp:140–170` 的 UAITask_MoveTo::PerformMove 清理旧观察者后调用控制器。成功发起时记住移动号并订阅完成委托，已在目标处则直接调用完成处理。`A/Private/AIController.cpp:732–775,880–891` 的 MoveTo 经 FindPathForMoveRequest 调用 **FindPathSync**，再把有效路径交给跟随器。这里的移动号与上面的异步查询号独立。
2. `A/Private/Navigation/PathFollowingComponent.cpp:124,378–400,428–432,605–620` 的 RequestMove 在恢复同一暂停路径之外可先终止原请求，再由 StoreRequestId 取新号。调用 OnPathUpdated 后复核移动号。OnPathFinished 保存原号，重置后广播，再把保存的号写入完成消息。回调可发起新移动，读当前号不能还原原号。`A/Classes/Navigation/PathFollowingComponent.h:669–671,739–740` 的发号器递增静态 32 位计数。不能从该操作推出跨会话永不重复。
3. `A/Private/Tasks/AITask_MoveTo.cpp:224–251,264–313` 的 OnDestroy 清理观察者和定时器，满足条件才以保存的号请求中止。OnRequestFinished 先按号精确比较，活动任务收到不匹配号只记警告。即使号相同，同时带用户中止与新请求标志且没有强制脚本标志时也会忽略。
4. `A/Private/BrainComponent.cpp:50–68,165–174,277–293,304–307` 的另一条路径经 Send、HandleMessage 入队，TickComponent 派给当时登记的观察者。FAIMessageObserver::OnMessage 先比消息名，只有开启编号过滤才查 IsEquivalent。`A/Classes/AITypes.h:402–431`、`A/Private/AITypes.cpp:156–159` 显示双方有效时任一方为通配号 0 就可匹配，CurrentRequest 也取此值。通配订阅者若把每个完成消息都归给正在运行的任务，就可能误用上一笔结果。

### 感知来源在哪一刻失效

以下源文件相对 `A/Private/Perception/`。用听觉核对真正进入延迟队列的路径。[触觉](CONTACT_DECISION_FEEDBACK.md)在 `AISense_Touch.cpp:92–122` 直接向监听者登记刺激。

- **入组件前失效。** `AISense_Hearing.cpp:123–165` 的 Update 登记延迟刺激。`A/Classes/Perception/AIPerceptionSystem.h:59–67` 保存监听号与来源弱引用。`AIPerceptionSystem.cpp:225–236,480–530` 的 DeliverDelayedStimuli 只处理交付时刻严格早于当前时间的队首区间，监听号失效或不在表中就跳过并移除。来源用弱引用 Get 传给监听者。若此时已为空，经 `AIPerceptionTypes.cpp:100–110` 和 `A/Classes/Perception/AIPerceptionComponent.h:239–251` 构造的来源键已无法表示原对象。
- **入组件后失效。** `AIPerceptionComponent.cpp:476–528,545–553,579–600,620–624` 的 ProcessStimuli 按来源键查记录。没有旧记录且来源已无法解析，成功刺激也被跳过。已有记录且需要更新时，解析失败会安排删除，不广播要求有效对象的 OnTargetPerceptionUpdated。已绑定的 OnTargetPerceptionInfoUpdated 仍可收到信息，其中 TargetId 取来源键的哈希。
- `CoreUObject/Public/UObject/ObjectKey.h:29–41,53–60,126–135,190–197,282–293` 的本地分支用索引和序列号比较对象键，哈希则压为 32 位。不能把哈希当作完整寿命证明。即使原对象仍有效，上述刺激也未自动关联特定移动申请。

## 可证伪预期

沿用[第三轮](../PLATFORM_SUPPORT_AND_FEEDBACK.md)的迟到报告与[历史核对](PLATFORM_HISTORY_IDENTITY.md)。先确认采样步属于有效历史，再按读者需要过滤归属，最后在合格且已交付的记录中选择最新采样。以下均为待验规则。

- 固定时刻、位置和方向，每次只替换主体寿命、执行实例、搭乘关系或相关障碍寿命。若规定证据限于原尝试，失配的首差应在进入当前记忆前。未匹配不能伪造一次通畅。另改一个与尝试无关的对象，原报告仍应有效。
- 同批交付一条较早且合格的报告和一条较新但来自被撤销尝试的报告。交换回调顺序，均应保留合格者。先挑最新再过滤会丢失证据。对已经记入旧任务的报告，另在交接后检查旧记忆是否仍被错误读取。
- 保留原主体与请求，跨两次有明确传递范围的交接。若规则允许携带某项知识，逐次核查两处传递依据。删除中间一次许可，即使末端编号和位置相同也不能恢复资格。转交搭乘关系不能自行推导出转交旧路线的通行证据。
- 把采样步移到后来被权威改写的区间。内部接触报告随有效历史重新生成，已失效预测不得继续影响申请。只改交付时间且原采样依赖仍有效时，保留在途报告。原执行的审计记录、当前决策记忆和已经对外确认的效果分别核对。
