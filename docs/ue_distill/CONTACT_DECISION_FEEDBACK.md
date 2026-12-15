# 随台受阻后，哪一步能改道

## 先固定选择器能读到的事实

沿用[移动平台实验](../PLATFORM_REPLAY_EXPERIMENT.md)先申请、后移动的次序。两个世界的平台方向报告、授权和初始记忆相同。第 1 步甲站在世界坐标 0，平台右移 2 格。甲没有自主位移，一边在 1 格处受墙阻挡，另一边畅通。选择器看不到墙和实时位置，只在收到本次随台受阻的肯定报告后从原路改走备选路。没有收到报告只表示尚无这条证据。

手算第一处分歧。第 1 步两边申请相同，随台终点先分成 1 和 2。若移动结束就通知，下一次选择在第 2 步分叉。若规定第 3 步开始才交付，第 2 步仍应同路。若允许接触后在第 1 步内再选一次，须把这次新决定与已经结算的申请分开记。若选择器也读自身位置，两边的可见历史可能早已不同，仅对齐方向报告就不够了。

## UE 的实际通知路径

只读核对 UE 5.6.1，CL 44394996，见 `Engine/Build/Build.version:2–5`。以下路径相对 `Engine/Source/Runtime/`，`C/` 代表 `Engine/Private/Components/`，`A/` 代表 `AIModule/Private/`。下文简称的角色移动文件是 `C/CharacterMovementComponent.cpp`，跟随文件是 `A/Navigation/PathFollowingComponent.cpp`。范围为默认角色移动、路径跟随与可选触觉感知，未运行 UE。

### 命中、目标到达和停滞

| 读点 | 调用与限制 |
| --- | --- |
| 基座没能把角色带到预定位置 | 角色移动文件 `2392–2425,2579–2586,2621–2624` 的 MaybeUpdateBasedMovement、UpdateBasedMovement 与 OnUnableToFollowBaseMove。模拟基座可推迟到物理之后更新，模式 2 还会在此提前更新。扫掠后比较实际位置与期望位置，偏差非近零才调用该钩子。默认函数体为空，此处没有直接请求改道。 |
| 自主行走遇阻 | 同文件 `5430–5453,5473–5503,7592–7606` 的 MoveAlongFloor 在尝试上阶失败等分支调用 HandleImpact，之后还可滑动。HandleImpact 通知角色和已绑定的跟随代理。两个默认钩子 MoveBlockedBy 和 OnMoveBlockedBy 均为空，见 `Engine/Classes/GameFramework/Character.h:862`、`Engine/Classes/AI/Navigation/PathFollowingAgentInterface.h:34`。跟随文件 `692–706` 负责绑定代理。另一路 `Engine/Private/CharacterMovementComponentAsync.cpp:3094–3123` 的异步 HandleImpact 中这两处调用都在注释内。 |
| 组件扫掠的独立通知 | `C/PrimitiveComponent.cpp:3058,3346–3359,3396–3404` 的 MoveComponentImpl 和 DispatchBlockingHit 检查阻挡、初始穿入派发选项与组件有效性，允许直接派发或暂存。`C/SceneComponent.cpp:1218–1247,1281–1304` 的 EndScopedMovementUpdate 在最外层处理普通延迟通知，重新检查组件存活和阻挡响应，分组更新还可推迟。`Engine/Private/Actor.cpp:3475–3505` 的 InternalDispatchBlockingHit 先调用 NotifyHit，仍能通知时才广播 OnActorHit。空的随台钩子不能排除这条路径。 |
| 跟随器收到命中 | 跟随文件 `1495–1527,675–689,977–1037` 的 UpdateMovementComponent 订阅 Pawn 的 OnActorHit。OnActorBump 只在路径指针及目标有效、命中对方正是目标时置位。UpdatePathSegment 在仍有移动权限且正在移动等条件下据此走成功分支。普通墙不满足该条件。路径失效且没有等待重查时可提前中止。 |

**真正触发 Blocked 的量。** 跟随文件 `138–144,1082–1110,1555–1628` 的 UpdatePathSegment 在仍为同一移动请求且允许更新时检查新样本。UpdateBlockDetection 默认开启，要求游戏时间严格超过上一次采样时间加 0.5 秒，移动接口有效且样本数为正。IsBlocked 默认等 10 个样本齐备，全部到均值的距离不超过 10 个引擎单位才成立。参数可改。它既可能在没有碰撞时成立，也可能在碰撞后一直不成立。

这里的 GetFeetLocationBased 容易误读。`Engine/Classes/GameFramework/NavMovementComponent.h:104–117` 转给 `C/NavMovementComponent.cpp:26–29` 的 GetActorFeetLocationBased，默认用空基座构造 FBasedPosition。角色移动文件 `3908–3917` 的 GetActorFeetLocation 取胶囊中心沿重力方向偏移半高。`Engine/Private/BasedPosition.cpp:29–46,49–72` 在无基座时直接返回保存的位置。因此默认脚位样本可能包含平台搬运。若自定义移动接口给出带基座的位置，需要重新核实解引用的时刻。

另有主动中止。角色移动文件 `6589–6606` 的 PhysicsVolumeChanged 在进入水域且不能游泳时可调用 OnUnableToMove。跟随文件 `1920–1923,469–478` 转到 AbortMove，非空闲且请求匹配时以 Aborted 结束。这不是一般墙命中的处理路径。

### 谁收到结果，何时能使用

- **完成通知。** 跟随文件 `578–620` 的 OnPathFinished 在最终结束时保存请求号，重置后广播 OnRequestFinished，再发送 MoveFinished 消息。`A/AIController.cpp:40–48,966–975` 的默认控制器绑定 OnMoveCompleted，同步转播请求号与结果码。回调可提交新请求，观察者不能把当前请求当作刚结束的那一笔。
- **消息观察者。** `A/BrainComponent.cpp:50–68,165–174,277–307` 的 Send 找到 Brain 才调用 HandleMessage 入队。TickComponent 取本次开始时的条数，观察者按消息名和可选请求号过滤。派发期间新增的消息留到后续处理。`A/BehaviorTree/BehaviorTreeComponent.cpp:1719–1746` 可在调用父类前因未到更新时间而返回。同步广播与队列消费未必在同一决策之前完成。
- **触觉需有报告者。** 上述命中分支未调用 ReportTouchEvent。`A/Perception/AISense_Touch.cpp:15–30,92–143` 和 `AIModule/Classes/Perception/AIPerceptionSystem.h:93–102` 中，显式上报要求存在感知系统与对应感官实例。RegisterEvent 先存事件，RequestImmediateUpdate 只把待更新时间置零，见 `AIModule/Classes/Perception/AISense.h:84–96,131`。Update 时才从接收者或其控制器找监听者，检查双方、监听登记、感官启用和阵营过滤。未通过的事件随本批清空。触觉刺激携带对方与位置，不能从中直接读出哪一笔随台运动被截短。
- **感知与黑板。** `A/Perception/AIPerceptionSystem.cpp:160–235` 的 Tick 在非仅玩家更新时推进感官并处理新刺激。触觉直接登记刺激，无须经过延迟刺激队列。`A/Perception/AIPerceptionComponent.cpp:476–495,579–612,650–676` 的 RegisterStimulus 入队并设置过期年龄，ProcessStimuli 按更新条件通知。来源已失效时可缺少逐目标回调。AgeStimuli 在达到年龄界限并满足活动或通知条件、未过期且目标仍存活时登记过期刺激，见 `AIModule/Classes/Perception/AIPerceptionTypes.h:187–198`。默认 ActorsPerceptionUpdated 为空，见 `A/AIController.cpp:419–422`。需另行写黑板，才谈得上 `A/BehaviorTree/Decorators/BTDecorator_Blackboard.cpp:60–76` 对相应键变化请求条件中止，详见[感知与交接](AGENT_INFORMATION_AND_ROUTES.md)。

## 可证伪预期

1. 固定方向报告与资源裁决，只切换开头的交付时刻。分别记录随台截短、报告进入可见记忆、路线和申请。第 1 步申请改变，或延迟组第 2 步提前改道，都违反给定读序。若预测与权威对墙的接触不同，先声明反馈由重演重建还是由外部交付，再对照逐步运行的记忆与申请。
2. 保持跟随请求有效、目标足够远且允许更新，隔离其它结束条件。按默认参数取得十个等位脚部样本，与沿同轴依次相距 3 单位的十个样本比较。前者到均值距离为零，后者最远为 13.5。即使两组都没有自主进展，预期只有前者触发 Blocked。另将命中对象从墙换成目标，单查 OnActorBump 标志与下一次有效更新的结果。
3. 比较未显式报告触觉、已报告但阵营过滤、允许并成功处理三组。分别记录登记、刺激、回调、黑板写入和选择。保持项目监听逻辑关闭时，不能由触觉成功推导出黑板已变化。以上预期未作 UE 实机验证，也不代表 Maho 已有移动基座或反馈实现。
