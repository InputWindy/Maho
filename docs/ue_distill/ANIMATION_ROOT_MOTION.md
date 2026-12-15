# 刚性轨道、区间提取与求解边界

UE 5.6.1，CL 44394996。路径相对 Engine/Source/Runtime。先见[数学模型与反例](../ANIMATION_RIGID_TRACKS.md)。下列仅核对行为，坐标和四元数乘法顺序以本引擎数学库为准。

- Core/Private/Math/UnrealMath.cpp:1226–1255，TQuat::Slerp_NotNormalized 用点积符号选短弧，绝对点积低于 0.9999 时用正弦权重，否则线性组合。Core/Public/Math/Quat.h:660–662 的 Slerp 再归一化，1238–1250 的 RotateVector 用两次叉乘作用到向量。等价的刚体相对平移先相减再逆转，旋转为起点共轭左乘终点，见 Core/Private/Math/Transform.cpp:169–199 的 GetRelativeTransform。
- Engine/Private/Animation/AnimSequence.cpp:1548–1588，UAnimSequence::ExtractRootMotion 依据符号推进到边界，允许循环时扣除实际推进量再从另一端继续，零步长不积累。1590–1632 的 ExtractRootMotionFromRange 在同一上下文提取两个根键，处理缩放和参考姿势，转换到组件空间后求相对变换。1823–1842 的提取路径还会按配置重设姿势根。Engine/Classes/Animation/AnimationAsset.h:768–779 的 Accumulate 按段复合。UE 的变换乘法和本引擎列向量的书写次序不同，不能照搬运算符顺序。
- Engine/Private/Components/SkeletalMeshComponent.cpp:4228–4254，ConvertLocalRootMotionToWorld 计入网格与角色偏移，从当前姿态得到期望世界增量。Engine/Private/Components/CharacterMovementComponent.cpp:2863–2870,2951–2967，移动组件将平移换算为速度、施加约束，另行处理旋转。2115–2128 的下落策略保留竖直速度。是否接受动画竖向位移属于移动策略，采样层须保留三轴。
- [Lynch 与 Park，Modern Robotics §3.3.1](https://modernrobotics.northwestern.edu/nu-gm-book-resource/3-3-1-homogeneous-transformation-matrices/) 的刚体群逆元与结合律给出了整圈复合可用平方求幂的依据。对恒定循环轨道可把 UE 的逐段积累化为首尾片段与整圈幂，跳跃时间的成本随圈数位数增长。遇到圈内事件、变速策略变化或碰撞子步仍须由外层分窗，不能把总位移当作沿途轨迹。
- [Khronos 动画插值规范 §5.8.1–2，附录 C.3–4](https://registry.khronos.org/glTF/specs/2.0/glTF-2.0.html#appendix-c-animation-sampler-interpolation-modes) 要求时间有序并给出平移线性插值、四元数短弧与零角极限。这里只采用数学约定，不让运行时依赖资产文件格式。
