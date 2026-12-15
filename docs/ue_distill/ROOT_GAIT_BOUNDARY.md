# 同步位置、通知与位移各由谁决定

UE 5.6.1，CL 44394996。只读安装源码，未运行 UE。下表相对 `Engine/Source/Runtime/Engine/Private/`。另见[根提取](ANIMATION_ROOT_MOTION.md)和[距离匹配](LOCOMOTION_STEP.md)。

| 路径和符号 | 观察与限制 |
| --- | --- |
| Animation/AnimSequence.cpp，GetMarkerSyncPositionFromMarkerIndicies 4163–4212，GetCurrentTimeFromMarkers 4215–4240 | 调整循环两侧的时刻，求相邻标记之间所占比例，在另一段对应区间插值。相同全片进度不能保证相同脚相。要先知道是哪对标记 |
| 同文件，AdvanceMarkerPhaseAsLeader 3368–3385、3421–3429 | 该正向分支严格越过下一同步点才写入 MarkersPassed。恰到可仅将距下一点的时间减至零 |
| Animation/AnimSequenceBase.cpp，GetAnimNotifiesFromDeltaPositions 471–494 | 正向要求开始不晚于新区间末、结束晚于旧时刻。对瞬时点即左开右闭。状态通知可在零增量时仍活跃。不能用上一行的通过名单替代业务点事件 |
| Animation/AnimSync.cpp，FAnimSync::TickAssetPlayerInstances 222–255、339–354 与 Animation/AnimNotifyQueue.cpp，AddAnimNotifiesToDest 52–67 | 标记末位无效可以续找领者。RootMotionFromEverything 下跟随者也能贡献根运动。通知另查领者或允许跟随者触发、权重、概率和过滤。仅选出同步领者不能证明谁持有移动许可或保证效果恰好一次 |
| Components/CharacterMovementComponent.cpp，PerformMovement 2862–2875、2932、2976–2985，PhysWalking 5612、5733–5747 | 根量转世界后生成受约束速度，进入物理。地面移动对有动画根的情形不直接用实际位移反写速度。诊断可比较实际与提取差，已用的根参数清除。在此链未见把差值存为下一笔位移。不能据此断言速度清零或其它运动来源无历史 |

另看 `Engine/Plugins/Animation/AnimationLocomotionLibrary/Source/Runtime/Private/AnimDistanceMatchingLibrary.cpp` 的 AdvanceTimeByDistanceMatching 153–196。正时间、正行程时从显式时刻查距离曲线，处理回绕、可选限速，再更新求值时间。行程由调用方提供。它无法判断随台、受阻或切换前位移应占多少。

Epic 的[同步组](https://dev.epicgames.com/documentation/en-us/unreal-engine/animation-sync-groups-in-unreal-engine)说明使用共同标记，[动画通知](https://dev.epicgames.com/documentation/en-us/unreal-engine/animation-notifies-in-unreal-engine)说明跟随者选项，[距离推进](https://dev.epicgames.com/documentation/en-us/unreal-engine/BlueprintAPI/DistanceMatching/AdvanceTimebyDistanceMatching)区分角色实走距离和素材根曲线。在线说明用于核对概念，版本细节以上述本地分支为准。

本树 [RootMotionWorldTests.cpp](../../Tests/Private/RootMotionWorldTests.cpp) 168–181 从确认姿态和游标提取窗口，碰撞决定实际中心，成功候选已推进片段时刻。[LocomotionStep.h](../../Plugins/World/GameWorld/Public/GameWorld/LocomotionStep.h) 36–87 要求连续步号，按净距离加余数推进播放。两条路径分别有测试。若在一个世界步中途切换，需明确分段与最终提交的拥有者。同一步号连续调用两次距离入口会被拒绝。现有证据不含跨素材的自动接管、标记映射或业务撤销。
