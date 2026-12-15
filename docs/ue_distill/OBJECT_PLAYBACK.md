# 非角色轨道播放、混合与瞬时通知

[数学模型与反例](../OBJECT_PLAYBACK.md)。UE 5.6.1，CL 44394996。下列路径相对 Engine/Source/Runtime/Engine/Private/Animation。

- AnimSingleNodeInstance.cpp:255–282,344–346，UAnimSingleNodeInstance 的 PlayAnim、StopAnim、SetPlaying、SetReverse 分开设置播放开关、循环、速率和位置。停止推进无需重置时间。
- AnimationRuntime.cpp:1528–1564，FAnimationRuntime::AdvanceTime 将正负步幅作用到当前时间，越界时按配置停在端点，或求余并订正负值。UE 允许正好等于总长，本轮循环表示用下一圈的零相位，必须统一姿态与事件的接缝归属。
- AnimSequenceBase.cpp:314–318,384–429，UAnimSequenceBase::SortNotifies 与 GetAnimNotifies 按序保存标记、在边界分窗，重复通知受循环遍历上限约束。431–479 的 GetAnimNotifiesFromDeltaPositions 对瞬时通知正向排除前一时刻、包含当前时刻，倒向同样排除出发点。本轮不处理持续通知。逻辑事实要求完整交付，不能照搬遍历上限，应预先计数并在空间不足时整体拒绝。同刻次序另由业务键定义。
- AnimationRuntime.cpp:509–525，FAnimationRuntime::BlendTwoPosesTogether 用互补权重混合并归一旋转。这里取两路权重相加为一的约束，旋转采用[已核对的最短弧插值](ANIMATION_ROOT_MOTION.md)，复用 RigidAnimation.h。以刚体绝对姿态驱动运动学目标，不能再从相同轨道提取根位移。
- [W3C Web Animations §4.8.4 与 §5](https://www.w3.org/TR/web-animations-1/#calculating-the-current-iteration) 将迭代编号、迭代内进度与最终属性求值区分。这支持从时钟直接计算目标，跳跃时间时须另行交付经过的事件。旋转插值依据 [Khronos 附录 C.4](https://registry.khronos.org/glTF/specs/2.0/glTF-2.0.html#appendix-c-animation-sampler-interpolation-modes)。
