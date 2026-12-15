# 两端都贴地，哪一端在承载？

[第六轮](CONTACT_EPISODES.md)追到约束与通知。本轮再往里看同一对形体的多个流形点。假定左右两端都在平面上，第一段左端承载 2、右端 0。下一段分别改成 (0, 2) 或 (1, 1)。两种历史的总体接触从未中断，总载荷始终是 2。在第二段刚开始时，要求指出当前承载部位的读者就必须给出不同答案。两端都曾承载过，也不能判明是否同时承载。这里的数字只表示约定方向的非负支承量。

UE 5.6.1，CL 44394996，见 `Engine/Build/Build.version:2–5`。只读源码，未运行 UE。下文相对 `Engine/Source/Runtime/`，C 指 `Experimental/Chaos/Private/`，H 指 `Experimental/Chaos/Public/Chaos/Collision/`，E 指 `Engine/Private/`。约束实现指 C 下 `Chaos/Collision/PBDCollisionConstraint.cpp`。

## 为什么按点号续接会有歧义？

- **沿用或重建。** C 下 `Chaos/Collision/ParticlePairMidPhase.cpp:451–545`，`FSingleShapePairCollisionDetector::GenerateCollisionImpl` 的非探针路径会复用约束。满足上轮已用、允许恢复等条件才尝试恢复。约束实现 781–913 的 `TryRestoreManifold` 先看相对平移和旋转，再按点分解法向间距和横向偏移。横向偏移在容差内可更新间距和接触位置，过大则禁用该点。活跃点少于原点数与 4 的较小值，恢复失败。调用方在未恢复时清活跃点和结果，若未延后窄相则重新检测。这里禁用可能仅因横向滑动，恢复也不要求法向间距为零。
- **增量匹配。** C 下 `Chaos/CollisionResolution.cpp:151–181` 的 `UpdateContactPoint` 对已设置的点调用 `AddIncrementalManifoldContact`。约束实现 574–660、749–779 的流形分支先由包围盒尺度定容差，核对法线后，任一侧的局部点足够接近就可匹配。`FindManifoldPoint` 遇到首个正分候选便退出。匹配后覆盖该槽，未匹配就新增。关闭流形时只重用第一个槽。因此相邻两处即使都满足容差，返回下标也不能证明唯一对应。
- **另一条有条件的替换路径。** C 下 `Chaos/CollisionOneShotManifolds.cpp:67–68,820–879` 的凸体对构造在允许 GJK 替换时尝试 `TryAddManifoldContact`。约束实现 915–990、1089–1117 要求法线通过检查且两侧局部点都近才就地比较深度。未匹配时，四点已满且允许插入才尝试从五点中选四点，原槽可以改放新点。这两个开关源码初值均为关。勿把这个分支当作默认行为。
- **摩擦记忆。** 约束实现 471–480、1119–1186、1242–1288 中 `Activate` 调用 `AssignSavedManifoldPoints`。重新匹配成功可继承锚点和初始间距，清除点的初触标记。简单查找按局部距离容差匹配，通常取两侧距离平方的较小值，仅一侧为二次曲面时看该侧。这里的继承服务于求解，不能给出上轮至今从未分离的证明。

## 写回的零和未观测到的零

C 下 `Chaos/Collision/PBDCollisionContainerSolver.cpp:345–386,652–675` 的 `ScatterOutput` 经 `UpdateCollisionConstraintFromSolver` 回写。约束和求解器的点号可能不同，禁用点不消耗求解器点号。取到结果时分别按法向和两条切线合成净推出量与净冲量。未求解的点也以零调用 `SetSolverResults`。同目录 `PBDCollisionContainerSolverSimd.cpp:237–239,257–295,518–550` 保留下标对应，非活跃点也走零写回。

H 下 `PBDCollisionConstraint.h:539–558,749–774,815–822` 有三处区别。

1. `IsManifoldPointActive` 检查约束启用、下标上界和点未禁用。它不查力。
2. `SetSolverResults` 保存两项向量并把结果标为有效，包含上述零写回。反之，点存在但结果数组没有对应项时，`GetManifoldPointResult` 返回默认对象。见 H 下 `ContactPoint.h:182–202`，两项也是零，但有效位为假。仅查有效位不能保证实际求解过。
3. 约束累计量加上 `NetImpulse + NetPushOut / Dt`，连续检测的 `SetCCDResults` 也可往累计量里加冲量。C 下 `PBDRigidsSolver.cpp:2444–2496` 的统计分别看约束累计量和有效点的净推出量是否近零。两种统计都未按指定部位给出正向支承力的时间区间。

## 何时已经无法拆分？

约束实现 554–572 的 `CalculateWorldContactLocation` 取最近流形点两侧世界位置的中点，法线也取该点。C 下 `EventDefaults.cpp:123–174,198–229` 的 `RegisterCollisionEvent` 对通过通知、代理等检查的约束写一个位置、一条法线、两侧形体索引和整个约束累计量。普通约束累计量为零会被筛掉，有点的探针可例外。即使只有一个约束，代表位置也没有按承载量选取。

E 下 `PhysicsEngine/Experimental/PhysScene_Chaos.cpp:1008–1041` 又把累计量投影到该条记录的法向，累加至待通知的组。若各点法线不同，这个投影一般也不等于分别投影再求和。`Actor.cpp:5630–5664` 的 `DispatchPhysicsCollisionHit` 用组内首项填命中信息，给出组的法向总量。哪怕两端法向平行、代表位置不变，开头两种分配仍可产生同一合计。

**对逐处撤回的限制。** 只问整体是否仍接触、某部位此时是否承载、同一部位这是第几次承载，需要的依据依次不同。左端卸载后再加载，即使始终贴地也会有两次承载。若中间还曾抬起，接触次数也变了。要只撤回其中一次，必须由知道部位、覆盖时段和承载定义的来源消除歧义。流形重建、点号重排、零结果或回调缺席本身都无法证明某一处应该撤回。上游若只交付上述合计，精确分配应留待补证。
