# 游戏模拟研究归档

**2026-12-16 已挂起。** 最后一次研发提交为 `c8683d8`。保留 `gameplay` 的原始提交和研究记录。历史文档中的后续建议供复核，当前没有在推进的实验或接入任务。

## 主线已有的能力

`gameplay` 从 `2cd4e57` 分出。主线在 `37c8a71` 选择性合入了[按实际位移推进步态](LOCOMOTION_STEP.md)、读取已准备的控制命令、[位姿快照与显示插值](POSE_REPLICATION.md)，以及对应测试和两处测试启动时序修正。这些实现和测试与本分支逐文件一致。两份功能文档在本分支另保留导航集成背景和当时的测量记录。

要核对剩余工作，直接比较两个版本的文件。按共同祖先比较会把已经摘取的功能也列出来。

```powershell
git diff --stat 37c8a71 c8683d8 -- Engine Plugins Projects Tests
```

## 本分支独有的运行时代码与测试

相对上述主线，代码和构建清单的差异仅有四个文件。Core、Runtime、渲染和项目播放器没有差异。

| 文件 | 复核重点 |
| --- | --- |
| [Navigation.h](../Plugins/World/GameWorld/Public/GameWorld/Navigation.h) | 冻结有向图、带预算的 Dijkstra 查询、路径所属版本和按已确认位置跟随。调用方提供可通行关系和阻挡判决。 |
| [NavigationTests.cpp](../Tests/Private/NavigationTests.cpp) | 用另一种最短路算法核对 32 个点的全部 1,024 对起终点，并检查过期请求、查询预算与数值边界。 |
| [NavigationWorldTests.cpp](../Tests/Private/NavigationWorldTests.cpp) | 测试程序组装授权、碰撞、步态和位姿快照。直行用 2 步，绕墙用 5 步。快照在内存中延迟、丢弃和重复交付。 |
| [Tests/CMakeLists.txt](../Tests/CMakeLists.txt) | 额外注册 `World.Navigation` 和 `World.NavigationWorld`。 |

[寻路契约](AI_NAVIGATION.md)与[固定步集成记录](NAVIGATION_WORLD.md)说明了输入和预期轨迹。测试使用真实引擎接口，由夹具提供通路图、角色、墙体和传输顺序。默认播放器尚未接入这条链路。

**保留在分支的原因**

- **跟随精度。** 当某个非零分量舍入后无法改变角色中心，跟随器会返回 `PrecisionLoss`。需要补测正常场景尺度下的微小坡度，明确控制器收到该状态后如何恢复。
- **查询成本。** 扩展点数和检查边数都有预算，首次查询或图规模增长仍可能按总点数扩容。32 点热查询不能证明大图、多角色并发时满足帧预算。

## 六章研究与实验

从[六章总纲](SIMULATION_DESIGN_REVIEW.md)可按顺序查阅 12 轮推导、反例与历史验收。[最终验收表](ROOT_GAIT_REPLAY.md)逐章标明已证范围、未实现能力和仍需项目决定的规则。

| 主题 | 代表性材料 |
| --- | --- |
| Gameplay | [请求顺序与接管](GAMEPLAY_HANDOFF_EXPERIMENT.md) · [共同历史与重试](JOINT_HISTORY_AND_RETRY.md) |
| 物理 | [相对运动](RELATIVE_MOTION_EXPERIMENT.md) · [平台支撑](PLATFORM_SUPPORT_AND_FEEDBACK.md) · [局部载荷与权限](LOCAL_LOAD_AND_SHARING.md) |
| 动画 | [落足与重演](ANIMATION_REPLAY_EXPERIMENT.md) · [根运动与步态交接](ROOT_GAIT_REPLAY.md) |
| AI | [可见信息与路径决策](AI_ROUTE_EXPERIMENT.md) · [接触反馈与离台](CONTACT_SCOPE_AND_DEPARTURE.md) |
| 寻路 | [时间窗、预算、取消与迟到决定](ROUTE_DECISION_REPLAY.md) |
| 网络同步与恢复 | [移动平台重演](PLATFORM_REPLAY_EXPERIMENT.md) · [接触身份与历史裁剪](CONTACT_IDENTITY_AND_RECOVERY.md) · [双向接触的重演范围](CONTACT_REPLAY_SCOPE.md) |

[29 个 Python 实验](experiments/)使用标准库，独立于引擎构建。模型结论受各自的有限输入和假设约束。它们没有实现完整的物理回滚、骨骼动画切换或网络传输。各章链接到对应的[源码研究](ue_distill/)。

## 如何解读历史验收

- 分支最后一轮的[历史记录](ROOT_GAIT_REPLAY.md#6-独立验收)使用 `429fb77` 的引擎代码。与 `c8683d8` 相比，仅研究文档和实验发生变化。该轮两次 Release 全量各 107 项通过。
- 主线 `37c8a71` 注册 105 项，当次独立 CPU 验收在 Debug 和 Release 各运行 8 项机制测试与 2 项守卫。两边的验收范围不同。
- 本次挂起只整理资料，未重跑模拟、渲染或实验。构建目录、原始日志、截图和本机路径不随分支发布。
