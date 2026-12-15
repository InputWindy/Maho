# 转台离开脚底时，继承谁在何处的速度？

## 先看两对无法由终点回答的问题

1. **同一中心，两侧相反。** 水平转台中心固定，角速度沿 +Z 为 2 弧度每秒。甲、乙的脚点相对中心分别为 (1,0) 和 (−1,0) 米。若完整继承该点瞬时速度，且两人相对台面静止，离台的水平速度分别为 (0,2) 和 (0,−2) 米每秒。中心速度给两人都算出零。
2. **相同起终位姿，转速不同。** 同一脚点从 (1,0) 出发，一秒内匀速正转一圈、反转一圈或静止。三个末端的朝向、脚点坐标与整步净位移都相同。离台前一瞬的切向速度却分别为 (0,2π)、(0,−2π) 和 (0,0)。若只给两个端点，解不出这三种后继。

这两例假定平台刚性、无滑移、无阻挡且离台瞬间速度连续。角速度正向按右手叉积约定。若明确选择不继承，平台速度仍不同，角色可以得到相同的结果。[前轮支撑研究](BLOCKED_BASE_SUPPORT.md)已经分开失去可走地面和真正停止跟随的时刻。

## UE 5.6.1 的实际读写

只读核对 `Engine/Build/Build.version:2–5`，CL 44394996。下文路径相对 `Engine/Source/Runtime/`。C 指 `Engine/Private/Components/CharacterMovementComponent.cpp`，A 指 `Engine/Private/Character.cpp`。限定传统同步角色移动，物理接口和求解器另列。未运行 UE。

### 位置跟随和速度继承取的点

- **位置。** C 2474–2502、2531–2550、2579–2586 的 `UpdateBasedMovement` 在基座变换读取失败时返回。常规重力下用旧基座的逆变换求胶囊底部的局部坐标，再用新变换还原目标，忽略缩放。bIgnoreBaseRotation 控制朝向处理，底部的位置换算仍用两端旋转。带扫掠的分支按目标差值请求移动，遇阻可跟不满。自定义重力另有计算。此处无法证明扫掠覆盖了完整转动圆弧。
- **速度查询点 P。** C 1170–1202 的 `GetImpartedMovementBaseVelocity` 对可移动基座取线速度。若启用角速度继承，取当前组件中心沿重力方向偏移胶囊半高，再求该处切向项。最后按世界 X、Y、Z 开关选择分量。这里没有读取地面命中点或动画足骨。
- **切向项的原点 O。** A 667–716 的 `GetMovementBaseTangentialVelocity` 和 `GetMovementBaseTransform` 按骨名查刚体并读角速度 W。无骨名时 O 取组件原点，有名时取相应骨骼或插槽的世界位置。返回 W × (P−O)。没有刚体、角速度近零或取变换失败时，切向项为零。`Engine/Private/SkeletalMeshComponentPhysics.cpp:1825–1852` 的 `USkeletalMeshComponent::GetBodyInstance` 用根刚体索引或物理资产中的骨名索引。插槽变换可用不保证有同名刚体。
- **线速度。** A 627–665 的 `GetMovementBaseVelocity` 在有骨名且找到刚体时直接返回该体速度。其它情况先取组件速度，若为零再查拥有者，仍为零可查默认刚体。`Engine/Private/PrimitiveComponentPhysics.cpp:1266–1278` 和 `Engine/Private/Components/SceneComponent.cpp:2976–2979` 显示模拟物理且有刚体时可读刚体速度，另一路读取 ComponentVelocity。

### 对照物理层的点速度

`Engine/Private/PhysicsEngine/BodyInstance.cpp:2811–2820,2844–2888` 的 `FBodyInstance` 分别提供线速度、每秒弧度角速度和指定世界点速度。在 `PhysicsCore/Private/ChaosEngineInterface.cpp:610–617,635–642,716–729`，前两项读取游戏线程接口的 V 和 W。第三项 `GetWorldVelocityAtPoint_AssumesLocked` 的外部句柄路径要求句柄有效且可按运动学体处理，否则返回零。可按刚体处理时以世界质心 G 为原点，其它适用对象取物理对象变换的平移。返回 V − (P−G) × W。质心由物体位置加上旋转后的局部质心偏移求得，见 `Experimental/Chaos/Public/Chaos/Particle/ParticleUtilities.h:23–30,139–143,213`。

**角速度的来源也有区别。** `Experimental/Chaos/Private/Chaos/PBDRigidsEvolutionGBF.cpp:897–905,964–1059` 的动态积分用 V 推进质心。`ApplyKinematicTargets` 的位置模式则用子步前后位置和旋转估计速度，步长不足或对应变化未达门槛时该项为零。最后一个子步转入 Reset，后续无新目标时清速度。速度模式直接用已有速度推进。`Experimental/ChaosCore/Public/Chaos/Rotation.h:230–232` 和 `Experimental/ChaosCore/Private/Rotation.cpp:107–123` 的单精度 `CalculateAngularVelocity1` 先选最短弧，再以四元数差分和旧姿态共轭求角速度。没有证据表明角色离台读取的一定是刚完成的那个物理子步。

### 哪一次加法会保留到下一步

C 1431–1446、2602–2615 的 `OnMovementModeChanged` 和 `UpdateBasedMovement` 分别处理普通下落与空中暂留基座。前者在不暂留时施加继承，后者在暂留且下查不再命中原附着根时施加。C 2651–2664 的 `ApplyImpartedMovementBaseVelocity` 把继承量加到 Velocity。若运动进行中且存在叠加根运动，也更新 LastPreAdditiveVelocity，供下一次恢复使用。

- C 4385–4403、4444–4451、4800–4804 在叠加前保存速度，下一次下落子步若发现已叠加则恢复并清标志。两份速度是当前值和恢复基准，不能把它们再相加。
- C 2115–2132、2866–2898、4409–4431、4485–4495、4851–4856 显示动画根运动能重写水平速度，覆盖型根运动也可改写速度。下落时另按分支加回保留的前基座速度或其水平分量，再处理衰减。相关设置关闭或半衰期为零时清除保留量。仅数代码中的加法次数无法判断重复继承，也没有看到按离台事件身份防重的保证。

## 可证伪推论

1. **换原点。** 同一时刻、同一刚体、未做轴过滤，若线速度 V 属于质心 G，却拿 O 作切向原点，结果比质心公式多 W × (G−O)。取 G=(1,0)、O=(0,0)、P=(2,0)、V=(0,0)、W 沿 +Z 为 1，两个结果分别为 (0,2) 和 (0,1)。若先把线速度换算为 O 点速度，两条计算应相等。先核实线速度来源，不能将这个条件反例当作 UE 实测缺陷。
2. **换时间跨度。** 一秒绕固定轴匀速正转 90°，半径一米，脚点从 (1,0) 到 (0,1)。整步平均速度为 (−1,1)，末端瞬时速度为 (−π/2,0)。上述单步四元数差分对短弧角 θ 给出角速率 2 sin(θ/2) / Δt，此例为 √2。应分别比较端点位置、速度读取时刻与离台后首段轨迹。
3. **换速度的含义。** 若输入只含自主速度，完整继承需要加一次平台点速度。若输入已是同一时刻含随台贡献的世界速度，再加会重复。固定离台边界，分别检查应用前、应用后、下一次恢复后的速度，再用同一修正重演。零角速度、脚点在轴上、缺失角速度三种输入须分开，只有前两种可以据几何或已知转速断定切向项为零。
