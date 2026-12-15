# 固定步内按实际距离推进动画

对照本地 UE 5.6 源码，下列位置均相对 Engine。

| 文件和符号 | 观察 |
| --- | --- |
| Source/Runtime/Engine/Private/Components/CharacterMovementComponent.cpp，PhysWalking，5612、5732–5747 行 | 移动请求交给 MoveAlongFloor。仍处于地面模式且非瞬移、非根运动接管时，用更新后位置减旧位置还原实际速度，未移动时结束本次迭代。 |
| Plugins/Animation/AnimationLocomotionLibrary/Source/Runtime/Private/AnimDistanceMatchingLibrary.cpp，GetTimeAfterDistanceTraveled，82–147 行 | 以动画当前时刻为起点，累加距离曲线的增量，达到目标时在段内插值，支持循环，对零跨度和不充分的曲线有诊断。 |
| 同文件，AdvanceTimeByDistanceMatching，153–196 行 | 输入为已行进距离。正时间、正距离时才前进，转换为播放速率后可按项目选择裁剪，再设置显式时刻。 |
| Source/Runtime/Engine/Private/Animation/AnimSequenceBase.cpp，GetAnimNotifiesFromDeltaPositions 及其调用方，393–423、431–479 行 | 跨循环分窗。正向点事件的时刻必须严格大于前时刻且不晚于新时刻。停留不重复发点事件。 |

适用边界是控制驱动的移动。若由根动画驱动位置，沿用[根运动窗口](ANIMATION_ROOT_MOTION.md)，不能在同个区间再次按结果反向改变已经消费的根位移。距离可作为动画轴，等距离采样素材用常数比例即可精确定位，非均匀曲线需要预先重参数化或单独的距离求逆。通知区间可复用[物体播放](OBJECT_PLAYBACK.md)的有序点事件，循环缝在 Maho 统一使用零相位。
