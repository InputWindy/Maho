# 三维角色位姿的碰撞约束

## 模型与反例

给定同一查询帧中起点中心 p、单位姿态 q、一个步内已合成的世界位移 d（米）、起点局部增量旋转 r。代理是直立胶囊，沿 +Y，独立于姿态。空场输出 (p+d, qr)，世界坐标增量旋转等价于 q r q⁻¹。位移已积分，不能再乘步长、在碰撞后重取整段位移或把受阻的路程推迟到下一步。

一次连续扫掠取最早接触比例 t，在 p+td 处仅处理余量 a=(1−t)d。外法线 n 的局部无穿透约束为 n·u≥0。对单面，最小化 ‖u−a‖² 得 u=a−n min(0,n·a)/(n·n)。新面与前一面所成内角不超过直角时，若继续投影会回到旧墙内，滑行沿两面交线 c=n×n₀，保留 c(c·a)/(c·c)。退化情形须区分平行、反向和没有入射的切向。每次投影长度不增。连续分段求可行路径，无全局最短距离或多体冲量保证。最后按实际中心差反馈，不从输入速度反推。

- 斜向撞墙若整段停下，会丢掉沿墙升降。若截断后投影整段，会重复已走的切向分量。斜撞锐角墙两次只投影新面，会重新指向第一面。两墙夹缝中应保留交线上的非零分量。
- 起点贴墙向外走不应被旧法线吸住。接触中心按最近 float 舍入可能已在墙内，连续输入会产生起点穿透。落位必须再次按真实查询验证，不能固定向外平移一段距离或无界重试。
- 先旋转再用新姿态转本步局部位移会改变路径。平移撞墙时缩短四元数、网络修复后再用一次 r 都不符合该几何代理。斜向运动中的姿态不改变胶囊上轴。

## 源码与一手资料

核对 UE 5.6.1 CL 44394996，版本来自 `Engine/Build/Build.version`。以下文件相对 `Engine/Source/Runtime/Engine/Private/Components/`。

- `CharacterMovementComponent.cpp:2043–2065,2082–2098,2947–2956` 的 ConvertLocalRootMotionToWorld、SimulateRootMotion 及普通角色路径均区分空间转换、平移物理、朝向。世界旋转增量左乘角色朝向，局部增量等价地右乘。SimulateRootMotion 结束后清除已消费参数。
- `CharacterMovementComponent.cpp:2101–2132,4325–4383` 的 CalcAnimRootMotionVelocity 用时长折算速度，ConstrainAnimRootMotionVelocity 对下落保留重力方向速度。PhysFlying 从速度积分一次，受阻时区分踏阶和按余量滑动，非瞬移且无接管才回算速度。三维输入与地面规则应有显式选择。
- `MovementComponent.cpp:711–775,778–810` 的 ComputeSlideVector、SlideAlongSurface 和 TwoWallAdjust。首次滑动将剩余位移投影至切面，再碰撞按剩余比例缩减。两外法线点积非正时用归一化叉积取交线分量，否则投影到新面。继续运动须向前。相近法线另有固定偏移，不能直接带入本引擎米制的任意坐标尺度。对照[模式交接与地面路径](ME06_MOVEMENT.md)。
- [PhysX 5.4.1 Character Controllers](https://nvidia-omniverse.github.io/PhysX/physx/5.4.1/docs/CharacterControllers.html) 的 Kinematic Character Controller 与 Overlap Recovery Module 把给定位移的扫掠滑动和起点重叠修复分开。直立代理允许姿态独立变化。
- [Box2D Character Mover](https://box2d.org/documentation/md_character.html) 的 Cast mover、Collide mover、Solve planes 区分扫掠、接触生成和多约束优化。其几何角色使用固定朝向并单独裁剪速度。带软约束、同时脱困的平面优化需要额外接触集和迭代控制，不能由单次最近命中等价实现。

## 本地已有条件

基线 `e21a27d`。在 `Plugins/World/GameWorld/Public/GameWorld/` 下，`CharacterMotion.h` 的 Air 段对非落地阻挡按停住处理，Ground 调用既有地面电机，`MotionMix.h` 的外部速度只有水平分量。`SimulationSpatial.h` 的 Search 用 ExactFraction、形状身份、面序确定最早命中，`SimulationGeometry.h` 的 CastHull 与 Cast 已处理贴面分离和切向，`bPenetratingOnly` 可用于静止重叠验证。三维滑动可复用同一查询，毋须复制窄相或开第二套索引。
