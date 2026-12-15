# 修正前的接触能否圈定重演对象

UE 5.6.1，Build.version 的 Changelist 44394996。只读走查，未运行 UE。源码路径相对 `Engine/Source/Runtime/Experimental/Chaos/`。

角色与两件物体从左到右相隔 2、1，速度原来均为 2。一秒内无接触。改后两件的速度到 0、−2，按一维等质量完全弹性碰撞，半秒时后两件先碰，3/4 秒时角色碰到邻体。只改中间一件则要等到第 1 秒。重演时要分开看选帧、恢复与重新求解。

## 选帧和复原

- `Private/RewindData.cpp` 1265–1280、1282–1354、1356–1418，FRewindData::FindValidResimFrame 默认按触发重演的岛检查，也单独加入标为需要重演的粒子，避免漏掉没有岛的对象。由请求帧向前找 PostPushData。动态目标检查有状态、启用和三份目标历史非空等前提。自定义输入和状态检查有需要重演、已找到且有效的历史对象等前提。
- 同文件 1447–1479 优先选择两类检查都满足的帧，仍可退到只满足目标检查的帧。连这种帧也没有时，默认不启用残缺历史，返回 INDEX_NONE。`Private/PBDRigidsSolver.cpp` 1990–2005 的 ConditionalApplyRewind_Internal 遇负帧清理并返回。
- RewindToFrame（`Private/RewindData.cpp` 390–414、426–474）还会拒绝早于窗口，或处在最老槽、需要保存且容量已满的请求。实际遍历 DirtyParticles，按回退前是否动态或休眠判定跟随，分支读取历史。这里不能用选帧时查过哪些岛推断只恢复哪些粒子。

## 接触、岛与求解

- `Private/Chaos/PBDRigidsEvolutionGBF.cpp` 572–589、633–677 先跑宽相和窄相，再建约束图和岛，随后 ReloadParticlesCache、BuildGroups。393–429 中 FullResim 粒子跳过逐步缓存回填。
- `Private/Chaos/Framework/PhysicsSolverBase.cpp` 235 构造时关闭碰撞重演缓存。若使用缓存且正在重演，`Public/Chaos/Collision/SpatialAccelerationBroadPhase.h` 340、664–685 对失同步粒子视图做空间重叠查询。同目录 SpatialAccelerationCollisionDetector.h 27–68 生成碰撞、收集约束，有缓存时还从清理后的旧约束补入并保存。`Public/Chaos/EvolutionResimCache.h` 111–149 删除端点失效或任一端硬失同步的旧对，写入软失同步的两行已注释。不能由此推断自动递归恢复所有邻体。
- `Private/Chaos/Island/IslandManager.cpp` 486–505 的 FPBDIsland::UpdateSyncState 沿约束端点合并重演标志。`Private/Chaos/Island/IslandGroupManager.cpp` 112–135 的 BuildGroups 重演时挑出醒着、有约束、需要重演的岛。分组服务于本次求解，无法单凭分组推断历史上每次输入的可用性。

## 交叉核对与适用范围

[Epic 的网络物理概述](https://dev.epicgames.com/documentation/en-us/unreal-engine/networked-physics-overview)说明按物理帧缓存、纠正和重放输入，另行处理显示插值。线上概述不作为 5.6.1 默认开关依据。[Box2D 作者对模拟岛的说明](https://box2d.org/posts/2023/10/simulation-islands/)把接触和关节作为约束边，解释了同一时刻的连通性。跨时间还需问边出现和消失的顺序。用 [Raymond 的等质量一维碰撞推导](https://phys.libretexts.org/Bookshelves/University_Physics/Radically_Modern_Introductory_Physics_Text_I_%28Raymond%29/10%3A_Dynamics_of_Multiple_Particles/10.04%3A_Collisions)可以把速度交换与自由直线穿越作对照，隔离出缺少初速度的影响。这一简化不适用于带摩擦、旋转、休眠、关节或持续驱动的求解器。

Maho 已有的[世界确认和读者约定](../WORLD_STATE_WRITERS.md)区分写入、发布修复和消费。预测没有重做权威写入的权限。精确性要按读者、起始状态与时间窗单独检查。
