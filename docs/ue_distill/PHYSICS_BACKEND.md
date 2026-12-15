# 刚体世界的步进、所有权与接触读点

## 模型与反例

在一个相对坐标系内用米、千克、秒和弧度，+Y 向上。单个均质刚体热状态为中心 x、单位姿态 q、质心速度 v、世界角速度 ω 及睡眠状态。静态体不积分。固定正步长 h，质心冲量 J 作用一次。无接触、无阻尼、未触发速度上限的动态体满足 v′ = v + gh + J/m。无重力时 x′ = x + h v′。同一冲量下质量翻倍，增速减半。自由刚体的惯性由质量和形状确定，旋转能不能用标量质量代替。接触引入法向非负冲量和摩擦约束，碰撞对双方的内部冲量等大反向，不由动画位移反推接触后速度。接触解算和惯量使用 SDK 的既有机制。

- 一笔输入重复两次、连续步用不同 h，都会改变轨迹。重复步号或一批中末笔失效，必须在任何 SDK 写入前拒绝。模拟成功但外层发布失败时重跑会重复施力。
- 睡眠体无新位姿并不等于不存在。只看移动体会漏掉最后一次休眠，按回调次数增减活跃数又可能重复计入。需要取活动体和睡眠通知的并集，再读最终状态。
- 接触通知可先于实际穿透。几何分离、逻辑身份销毁、接触事件结束的语义不同。交换 SDK 的参照顺序不能改变业务顺序。形状指针和插件内地址不能作为跨步或重载后的业务身份。
- 同一槽位重用于另一场景时，旧冲量不得命中新体。场景关闭前必须等所有模拟任务和回调结束。按最坏全相交，N 个物体的无向配对上界 N(N−1)/2。只按 N 预留并截尾会静默丢事实。

## UE 5.6.1 源码核实

核对 CL 44394996。路径相对 `Engine/Source/Runtime/`。UE 当前路径为 Chaos，以下证据用于区分接口、拥有者和提交顺序。

- `PhysicsCore/Public/PhysicsInterfaceDeclaresCore.h:51–92` 将形状、几何、材料、刚体代理、接口和场景映射到具体类型。这里有直接代理指针，跨可卸载 DLL 不能把这种类型暴露给调用者。
- `Engine/Private/PhysicsEngine/BodyInstance.cpp:1281–1317` 的 CreateActor_AssumesLocked 把初始位姿、重力、场景和静态标志封到创建参数，动态配置在创建后写入。同一文件 3495–3529、3546–3571 的 IsInstanceAwake、WakeInstance、PutInstanceToSleep 与线角速度区分读取和写入。3790–3807 的 AddImpulse 区分速度变化和实际冲量，要求在场景中的动态体。3071 通过统一接口释放。
- `PhysicsCore/Private/ChaosScene.cpp:363–387,500–512,545–572` 的 StartFrame 保存派发回执，EndFrame 确认完成后刷新查询结构，同步刚体，再交换事件缓冲并同步事件。派发成功不能视作世界发布成功。
- `Engine/Private/PhysicsEngine/Experimental/PhysScene_Chaos.cpp:1088–1121,2337–2387` 的 HandleCollisionEvents 按事件时间和注册集合筛选，OnSyncBodies 从代理取结果，排除非模拟位姿写者，记录待同步的变换。无位移也可能有唤醒事件。

## PhysX 一手资料

以下使用 NVIDIA 文档的行为说明，具体编译接口须再以所固定 SDK 的头文件为准。

- [Simulation](https://nvidia-omniverse.github.io/PhysX/physx/5.6.1/docs/Simulation.html) 规定 simulate 与 fetchResults 成对，阻塞提取返回后才可用本步结果，求解期间禁止增删或修改。回调只收集值，不能将中间状态交给业务层。
- [Rigid Body Dynamics](https://nvidia-omniverse.github.io/PhysX/physx/5.6.1/docs/RigidBodyDynamics.html) 说明质量、主惯量和质心，零质量或零惯量具有无限质量或轴锁定语义。Active Actors 需要显式启用。Sleep state change events 会合并多次过渡，新加入的物体也会通知。位置纠偏和末速度可能来自不同迭代，不能简单差分。TGS 多次更新子步，约束精度与迭代数、岛划分相关。
- [Advanced Collision Detection](https://nvidia-omniverse.github.io/PhysX/physx/5.6.1/docs/AdvancedCollisionDetection.html) 区分 contactOffset 与 restOffset。配对事实描述 SDK 判定的接触，不能承诺两表面间距恰为零。CPU 离散步长也不保证高速穿越薄体时连续检测。

## 固定版本复核

核实 [PhysX 5.9.1](https://github.com/NVIDIA-Omniverse/PhysX/tree/4f5f47733d72bc0966af6b1e469eb76acbae7d69/physx)。以下路径相对该版本的 `physx/`。

- `include/PxScene.h:485–503,987,1064` 与 `include/PxSceneDesc.h:92,225–239` 核对活动表、步进、结果提取、构造时增强确定性的适用条件。`include/PxFiltering.h:59,97,241` 的两次接触转换通知需要与解算和离散检测同时启用。`include/PxSimulationEventCallback.h:810–820` 规定除 onAdvance 外在用户线程派发，不得在回调中写 SDK 状态。
- `include/extensions/PxMassProperties.h:64–80` 的单个均质实心球和轴对齐盒惯量是对角阵。球各轴 I = 2mr²/5。盒半宽 a,b,c，绕 X 的 I = m(b²+c²)/3，其余轴轮换。`source/physxextensions/src/ExtRigidBodyExt.cpp:121–144,227–229,307–337` 通用路径按形状先求单位密度的质量、再缩放，极端尺度会遇到中间溢出。已知质量、单形状居中且轴对齐时，可直接代入上述 SDK 公式，双精度计算并预验各主惯量与倒数后走 SDK 的质量、惯量设置入口。组合形状还需质心、平行轴与主轴分解，不能套用此处单形状前提。
- `include/task/PxCpuDispatcher.h:40–49` 和 `include/task/PxTask.h:33–57` 要求运行并释放任务，释放时任务可回收自身。`include/foundation/PxAllocatorCallback.h:35–46` 要求 16 字节对齐、线程安全，分配失败不能返回空地址。

## 求解器对照

`include/common/PxTolerancesScale.h:55`、`include/PxSceneDesc.h:58–67,1077–1078` 规定默认长度 1、速度 10、恢复阈值 2 m/s，以及默认 PGS。TGS 对质量比悬殊、长链和关节约束可能收敛得更好，代价也更高。`include/PxShape.h:360` 给出单形状接触偏移 0.02 m。`include/PxRigidDynamic.h:381` 默认四次位置迭代、一次速度迭代。

考察半径 0.5 m、质量 1 kg 的两个相切球。无摩擦、无重力，恢复系数 1，x 初值 ±0.5 m，速度 ∓2 m/s，步长 h = 1/32 s。法向相对速度 −4 m/s 已满足恢复条件。`source/lowleveldynamics/src/DyTGSContactPrep.cpp:376–425,1512–1554` 把目标速度乘剩余时长计入分离误差，此后用累计位移和已过时间更新该误差。刚体偏置系数见 `source/lowleveldynamics/shared/DyCpuGpuBiasCoefficient.h:26–32`。

此特例只有一个法向约束，目标速度 4，初始误差 E₀ = 4h = 0.125，子步 δ = h/4，偏置系数 β = 0.8。由非负累计冲量约束得 uᵢ = max(−4, 4 − β Eᵢ/δ)，Eᵢ₊₁ = Eᵢ + (uᵢ − 4)δ。四次位置子步的相对速度依次为 −4、−2.4、2.72、3.744，最后 E₄ = 0.0005 m。速度迭代只更新速度到 3.9488 m/s。实测 TGS 首步 x = ±0.50025，v = ±1.9744，两球间隙小于 0.04 m，次步未收到 Lost。只改用 PGS 后首步 x = ±0.5625，v = ±2，次步 x = ±0.625 并收到 Lost。采用 PGS，保持 SDK 的接触偏移、恢复阈值与迭代次数，测试同时覆盖摩擦、堆叠与睡眠。该解析对照限于此相切正碰，不能推广为任意配对只持续一步。

## 本地边界

`Engine/Core/Public/Core/Module/ServiceRegistry.h` 提供跨模块类型服务，`cmake/MahoPlugin.cmake` 提供头文件接口和匿名后端。已存在 `FMemory` 的 16 字节默认对齐、按原分配器释放及统计。任务系统、读写阶段和已确认世界为外部依赖。插件不能另起常驻线程池，不能在回调里写 ECS。
