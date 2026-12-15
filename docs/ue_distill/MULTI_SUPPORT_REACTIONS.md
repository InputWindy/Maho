# 三个支点都贴地，一次求解能证明谁必须承载吗？

[第七轮](LOCAL_CONTACT_LOADS.md)追到逐点结果和事件合计。现在连力矩也给出。三个支点横坐标 −1、0、1，向上反力合计 2，关于中点的力矩为 0。静力平衡和反力非负允许 (1, 0, 1) 与 (0, 2, 0)。三个间隙都为零，两种分配在第一次询问中点是否承载时就分歧。即使求解器每次都稳定地交付其中一组，也还需问哪条条件排除了另一组。

只读 UE 5.6.1，CL 44394996，见 `Engine/Build/Build.version:2–5`。以下相对 `Engine/Source/Runtime/Experimental/Chaos/`，C 为 `Private/Chaos/`，H 为 `Public/Chaos/Collision/PBDCollisionSolver.h`。未运行 UE。

## 前一点会改变后一点读到的误差

- C 下 `PBDCollisionConstraints.cpp:351,365–398` 的 `FPBDCollisionConstraints` 初始选 Gauss–Seidel。`CreateSceneSolver` 直接创建标量容器，`CreateGroupSolver` 按类型选择，另有 SIMD 和部分 Jacobi 路径。`PBDRigidsEvolutionGBF.cpp:74–76,463–487,516` 的 `UpdateCollisionSolverType` 可按配置更换求解器。下文只追标量路径。
- C 下 `Collision/PBDCollisionContainerSolver.cpp:683–691,740–809` 的 `ApplyPositionConstraints` 进入 `SolvePositionImpl`，可按迭代更新碰撞，末几轮可加摩擦。H 第 1005–1011、1047–1075 行两条路径都经过 `SolvePositionNoFriction`。它按点号递增，硬接触误差为负或已累计的法向推出量超过小量才处理该点。
- H 第 956–1003、742–783 行，`InitManifoldPoint` 记录力臂叉法线并清零累计量，`FinalizeManifold` 更新有效质量。第 822–857 行 `CalculateContactPositionCorrectionNormal` 读当前刚体平移和转动增量。第 432–451、569–601 行 `CalculatePositionCorrectionNormal` 和 `ApplyPositionCorrectionNormal` 先按刚度、误差和有效质量求增量，允许回减到累计为零，随即改写动态体的平移和转动。下一个点已经能读到这次修正。

**沿这个公式手算一次。** 只看一轮法向位置修正。假定三个点已送入求解器，法线平行，另一侧固定。取单位逆质量、相关轴单位逆惯量，刚度 1，软层厚度 0，初始刚体增量为零，三个初始法向误差均为 −h，h 为正。坐标 x 处的有效质量为 1/(1+x²)。该点施加推出量 p 后，坐标 y 处的误差增加 (1+xy)p，分别来自平移和转动。

先中后两端，中点推出 h，两端误差已归零。先左后右再中，左点推出 h/2，对右点的误差贡献为零，右点也推出 h/2，中点误差归零。两者都得到平移 h、净转动零，逐处累计却不同。这里改变的是已给流形的遍历次序，未证明碰撞检测会生成这两种排列。h 描述求解器内部的穿入修正，不能把它当作开头的静载荷。

## 平均点只能解释一部分冲量

C 下 `Collision/PBDCollisionSolver.cpp:44–55,61–109,158–179` 的平均点速度开关初值为关。若开启，H 第 1081–1143 行 `SolveVelocity` 在多点时先调用 `SolveVelocityAverage`。按 H 第 949–954 行 `ShouldSolveVelocity` 筛后还要有多个合格点，才在平均位置求一次法向速度修正，并把这次冲量平分记入合格点。源码第 89–108 行已说明各点贡献不等时的局限。随后仍逐点处理，常规法向速度分支要求正的硬推出量，允许负冲量抵消推出引入的速度。最终各点冲量不能从这一次平分推出。

C 下 `Collision/PBDCollisionContainerSolver.cpp:345–386` 的 `UpdateCollisionConstraintFromSolver` 分开写回净推出量和净冲量，未求解点也可写零。要追问**这次解**，需实际参与情况、部位对应、覆盖区间和所取物理量。要追问**所有合法静力分配**，需明确接触、单向约束、合力与力矩，检查能否在同一组条件下同时找到该点正反力和零反力的分配。二者兼有时，精确取值还需逐处测量或另有经验证的变形与支承条件。单次迭代、平均分摊和通知合计都没有补上这项证据。
