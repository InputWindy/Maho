# UE 5.6 的跟随请求、移动完成与复制读点

只读核对 5.6.1 CL 44394996。路径相对 `Engine/Source/Runtime/`。下表只追踪一个角色的值从哪里来，以及从何时起可以把它视为结果。

| 位置 | 读写顺序 |
| --- | --- |
| `AIModule/Private/Navigation/PathFollowingComponent.cpp:678–689,977–1042,1109–1159` | Tick 先更新路径段。只有仍在移动才进入 FollowPathSegment，从实际足点和当前目标生成运动请求。阻塞可以终止请求。 |
| `Engine/Private/Components/CharacterMovementComponent.cpp:3861–3948,5612,2997–3006` | RequestDirectMove 可保存请求速度，具体运动模式再解释。区间结束时保存已处理的请求、清除标志，执行移动更新并在作用域结束后通知外部。 |
| `Engine/Private/ActorReplication.cpp:422–469,502–517,181–246` | GatherCurrentMovement 在物理分支可读取物理状态和对应帧。未挂接的普通根分支读取当前变换与速度。收端分别处理物理与普通复制。 |

结合[通道授权](CONTROL_AUTHORITY.md)、[图与请求](AI_NAVIGATION.md)、[距离时钟](LOCOMOTION_STEP.md)和[快照读点](POSE_REPLICATION.md)，Maho 需要保留请求和已实现运动两个值。一个请求通过授权，只能说明允许求解。实际位姿可用于后继决策和显示同步的最早时刻由 Maho 的世界提交协议决定。距离时钟和插值属于两个方向的数据流。发送方由实际结果计算时钟，接收方只能在可比较的样本间估计显示值。
