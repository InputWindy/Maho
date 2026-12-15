# 刚体触发、受控运动与关节

## 模型、反例和不变量

- 固定步长 h > 0。运动学体的下一目标为绝对姿态 (x′, q′)。直线段 v = (x′ − x) / h。旋转由单位姿态的相对旋转决定。有限的两个坐标相减再除以小步长仍可能溢出。运动学体只受目标驱动，通过接触向动态体传递冲量。用瞬移替代轨迹会失去推力。一次输入只驱动一个区间，下一步没有目标时应停止。
- 非阻挡传感器只观测重叠，不向物体施加法向或摩擦冲量。记固定采样点的重叠集合为 Sₙ，进入为 Sₙ ∖ Sₙ₋₁，退出为 Sₙ₋₁ ∖ Sₙ。连续停留没有新事实。按单形状刚体寿命键识别，不能以跨步地址或单独的业务编号识别。删除不是几何分离，也必须让持有者清除旧成员。同一坐标的替代者可再次进入。只做离散检测时，穿过整个触发区的快速运动可能无一采样命中。
- 刚体有六个相对自由度。铰链锁定两锚点相对平移以及除了轴向外的两维旋转。滑轨只保留沿轴的平移。用局部刚性关节帧 A、B 表达，世界帧为 T₀A 和 T₁B，选择局部 X 为关节轴。静止世界端直接提供世界帧。受限平移和相对旋转应落在解算误差内，不能靠末尾投影覆盖求解器结果。
- 身份是场景、槽号、代际的组合。回收只改变退出者，不移动其他槽，溢出永久退役。任何已绑定关节必须先解除再释放其端点。命令批按槽严格递增，先检查完整批次，再进行任何模拟写入。跨场景、旧代际、重复键和容量失败不能导致部分施力或部分发布。结构操作只在求解与上一步借用全部完成后执行。

## UE 5.6.1 CL 44394996

路径相对 `Engine/Source/Runtime/Engine/Private/`。UE 后端执行 Chaos，以下借鉴提交时机与寿命约定。

- `Components/PrimitiveComponent.cpp:3927–3952,3996–4017` 的 BeginComponentOverlap 与 EndComponentOverlap 维护双向成员关系，区分主体与对方的通知。4367–4450 对已有重叠和新重叠做比较。4515–4524 在清除时复制旧表，避免在遍历时因移除而失效。1912–1922 在注销组件时清理旧关系。只用当前帧命中列表会遗漏退出。
- `PhysicsEngine/BodyInstance.cpp:2744–2755,2765–2788` 的 SetBodyTransform 检查变换，在写授权中区分模拟中的运动学非传送目标与直接改全局姿态。3067–3073 经物理接口释放演员并检查句柄失效。
- `PhysicsEngine/ConstraintInstance.cpp:518–545` 取两端参考帧，按端点比例换算局部偏移，检查有效性后交给 CreateConstraint。676–689 的 TermConstraint 在写授权中对有效实例调用 ReleaseConstraint。位置和轴必须按各自本地帧解释。

## NVIDIA PhysX 固定版本

以 [5.9.1 源码](https://github.com/NVIDIA-Omniverse/PhysX/tree/4f5f47733d72bc0966af6b1e469eb76acbae7d69/physx) 为准。路径相对 `physx/`。另核对 [Rigid Body Collision](https://nvidia-omniverse.github.io/PhysX/physx/5.6.1/docs/RigidBodyCollision.html)、[Rigid Body Dynamics](https://nvidia-omniverse.github.io/PhysX/physx/5.6.1/docs/RigidBodyDynamics.html) 和 [Joints](https://nvidia-omniverse.github.io/PhysX/physx/5.6.1/docs/Joints.html) 的触发过滤、唤醒和参考帧说明。

- `include/PxShape.h:65–84` 禁止同时设置模拟形状和触发形状，不报告两个触发器之间的事件。`include/PxFiltering.h:67,91,246,546–549` 的 eTRIGGER_DEFAULT 只做离散检测并报告进入与退出。静态与静态始终不成对，静态与运动学、运动学与运动学在有触发器时允许检测。只对明确支持的对象类别承诺采样，不将姿态末端解释为瞬时连续检测。
- `include/PxRigidDynamic.h:64–87,127–128` 的 setKinematicTarget 需要演员已经入场，重复设置会覆盖，未续目标的停步与休眠有时间差。`source/simulationcontroller/src/ScKinematics.cpp:22–76,171–196,395–425` 以目标减当前位置乘倒步长得到推送速度，四元数乘当前共轭后取短弧，更新姿态，再使目标失效。没有目标时清零驱动速度。
- `include/PxScene.h:375–391` 指出移除会从场景卸掉相连约束，默认唤醒相接触的物体。`include/PxSimulationEventCallback.h:300–301,329,749–750,769–785` 规定删除后通知里的对象指针可能失效。`source/simulationcontroller/src/ScScene.cpp:1893–1895,1989–2029` 在派发前查删除标志。已删除成员退出以注销事实为准，回调先判标志，不得通过复用地址找新物体。
- `include/extensions/PxJoint.h:83,305` 允许一端为空表示世界，关节有独立释放入口。`include/extensions/PxRevoluteJoint.h:55–59` 和 `PxPrismaticJoint.h:51–54` 都以局部 X 定轴。`source/physxextensions/src/ExtRevoluteJoint.cpp:246–251` 和 `ExtPrismaticJoint.cpp:133–138` 校验端点不同、至少一端可动、参考变换有效。沿用 SDK 约束求解和缺省同关节双方关闭碰撞的约定。
