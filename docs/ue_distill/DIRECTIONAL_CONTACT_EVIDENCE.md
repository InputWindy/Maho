# 一次未受阻，能否解除右行通道的阻塞？

## 两次成功覆盖了哪里

[第三轮](../PLATFORM_SUPPORT_AND_FEEDBACK.md)用最近一次尝试是否截短调节许可。若改问“甲现在能否沿原路往右走”，同一个答案可能指向完全不同的证据。

设甲的中心从 0 向 4 走，在 2 被挡住。随后只交给决策者一条“未截短”的报告。若平台把甲从 2 带回 0，墙一直留在前方也能成功。若甲沿原线从 2 自主走到 4，则这次已经穿过先前受阻的位置。两者行程同为 2，最早在**收到报告后是否解除原阻塞**上需要区分。即使改成向右从 0 走到 1，方向对了，仍未经过 2。沿隔壁通道从 0 走到 4 也没有检验原通道。

反过来，固定不动的几何、同一形体与姿态、对称的碰撞规则，若已证明整条轨迹处处有正净空，沿原轨迹反向扫过的空间集合相同，几何结论可复用。单向许可、沿途有运动障碍、换姿态、允许从初始穿入退出，任一项都可能破坏相应推论。平台把人带过同一段也可以贡献几何证据，前提是确实按相同条件检查了全段。自主行走能力、可选方向和价格还要各自找依据。

## UE 5.6.1 的扫掠证据

只读核对 `Engine/Build/Build.version:2–5`，CL 44394996。路径相对 `Engine/Source/Runtime/`。本节 `C/` 指 `Engine/Private/Components/`，`Q/` 指 `Engine/Private/Collision/`。仅追踪默认组件平移扫掠，不覆盖所有物理事件或连续旋转。

| 问题 | 实际读点与边界 |
| --- | --- |
| 本次真的扫过吗 | `C/CharacterMovementComponent.cpp:2447,2552–2586` 的 UpdateBasedMovement 在快速随台分支直接设变换，另一分支可忽略模拟基座的根演员并请求扫掠。`C/PrimitiveComponent.cpp:3085–3105,3120–3135,3154–3162` 的 MoveComponentImpl 对足够小且无旋转变化的移动可直接返回成功。扫掠还依赖查询碰撞启用，传入初始旋转。 |
| 用了哪种形体 | `Q/WorldCollision.cpp:460–493,494–505,515–562` 的 ComponentSweepMulti 传组件对象通道，ComponentSweepMultiByChannel 在物理场景缺失时返回假。零尺寸走射线，其余遍历筛选后的物理对象，跳过非凸查询形状，带忽略集和碰撞响应逐形状调用 GeomSweepMulti。无阻挡返回值本身不能证明所需胶囊做过查询。 |
| 向哪里试，碰到哪里 | `Engine/Classes/Engine/HitResult.h:35–91` 与 `Q/CollisionConversions.cpp:342–377,397–424` 的 ConvertQueryImpactHitImp。普通命中按距离与查询长度之比求 Time，Location 沿 TraceStart 到 TraceEnd 插值。球扫时这是球心，ImpactPoint 有有效位置数据时取表面接触点。Normal 描述扫掠形体一侧，ImpactNormal 另经 FindGeomOpposingNormal 求被碰侧法线。斜着撞同一平面可有相同面法线，尝试方向应看非零的终点减起点。 |
| 谁在接收通知 | `C/PrimitiveComponent.cpp:3396–3413` 与 `Engine/Private/Actor.cpp:3503–3506` 的 DispatchBlockingHit 可把同次命中通知另一方。`Engine/Classes/Engine/HitResult.h:278–291` 的 GetReversedHit 将两条法线反号并交换项与骨名，未交换查询起终点。对方收到通知不能算它也反向走过一次。 |
| 为什么还要读最终位置 | `C/PrimitiveComponent.cpp:2903–2907,3164–3169,3245–3258` 的 PullBackHit 调小 Time，移动位置按调整后的比例计算，极小位移还可归零。`C/CharacterMovementComponent.cpp:5473–5503` 的 MoveAlongFloor 可尝试跨阶或滑动。原始接触位置、这次组件移动终点、整段角色运动终点可能各不相同。 |

**初穿要单列。** `Engine/Classes/Engine/HitResult.h:105–116,235–239` 的 IsValidBlockingHit 要求阻挡且没有初穿。头文件说明初穿时没有唯一触点，举出 ImpactPoint 与 Location 重合的情形。实际 `Q/CollisionConversions.cpp:298–303,538–606,621–650` 的 ConvertOverlappedShapeToImpactHit 将时间与距离置零，Location 取查询变换位置，ImpactPoint 若有有效返回点则取该点，否则取起点。不能靠两点相等识别初穿。有效法线可用于脱离，零距离或无有效法线的阻挡还会尝试另求。

`C/PrimitiveComponent.cpp:2923,2941–2951,2967–2975,3180–3205` 的 ShouldIgnoreHitResult 对极近或初穿命中，在未强制保留阻挡重叠时，可按移动方向与 ImpactNormal 点积忽略向外退出的命中。多个初穿候选还会比较哪个最迎向运动。由墙内退出成功，不能证明从外面走回墙内也能成功。

## 导航怎样判断这条边

以下 `N/` 指 `NavigationSystem/Private/`，`D/` 指 `Navmesh/Private/Detour/`，`H` 指 `Navmesh/Public/Detour/DetourNavMeshQuery.h`。限于默认点连接与 Detour 的 findPath 查询。

1. **方向在建图和查询两处生效。** `N/NavigationSystemTypes.cpp:94–107` 的 DefaultNavLinkProcessorImpl 对从右向左的点连接交换端点。`N/NavMesh/RecastNavMeshGenerator.cpp:1356–1374` 的 FOffMeshData::AddLink 依既有顺序写入两端，仅双向连接置双向位。`D/DetourNavMesh.cpp:1420,1450–1471,1272,1287–1292,1323–1354` 的 baseOffMeshLinks 和 connectExtOffMeshLinks 需要端点能接上多边形。单向连接也可存反向邻接，带 BACKTRACKER 标志。`D/DetourNavMeshQuery.cpp:70,1575,1673–1695` 与 `H:252–264` 的 isValidLinkSide 表明默认正向搜索排除这种反向边，反向搜索有自己的规则。只看邻接存在会误判。
2. **资格、费用和到达分别核对。** `N/NavMesh/PImplRecastNavMesh.cpp:436–445,1173–1214` 的 FindPath 建立带查询所有者的连接过滤器。`H:811–824` 在有过滤器且点连接编号非零等条件下调用 FRecastSpeciaLinkFilter::isLinkAllowed，要求能找到自定义连接且允许该所有者通过。`D/DetourNavMeshQuery.cpp:1689–1695,1727–1745,1809–1810` 先查多边形与连接过滤，再调用 getCost。默认内联费用见 `H:147–160`，按距离与区域费率计算，可另有跨区费用。最佳节点未到目标时置部分结果，`N/NavMesh/PImplRecastNavMesh.cpp:1246–1252` 另记搜索节点是否耗尽。部分路径不能证明整条路畅通，也不能据此定位一面墙。
3. **半径在生成时已起作用。** `N/NavMesh/RecastNavMeshGenerator.cpp:5071–5085,5110–5129` 的 SetupTileConfig 和 ConfigureBuildProperties 将代理半径除以格宽向上取整。见同文件 `3256–3287,3548,3747`，RecastErodeWalkable 在超过小半径阈值后按低高度区域配置选择侵蚀函数，失败可终止该步。建图的离散净空与本次实际形体扫过的空间须分别核对。

## 可推翻推论的对照

- 走同一条宽 1 米的笔直通道，忽略高度约束和其它障碍。圆形截面半径从 0.4 改到 0.6 米，沿中线的单侧余量从 +0.1 变为 −0.1 米。旧图和费用不变也会改变实际通行。另行重建导航图时须记录格宽和侵蚀结果，不能预设连续几何与栅格结论相同。
- 两处地面仅由一个有效单向点连接相连。固定资格和计价，反向做普通寻路应无法通过同一连接到达。另只改费率且不触及任何过滤或搜索预算边界，几何扫掠应保持不变。若改的是碰撞通道或忽略集，先前的成功也只覆盖原过滤条件。

以上为源码走读和条件推论，未运行 UE。报告到达与决策生效的区别见[接触反馈](CONTACT_DECISION_FEEDBACK.md)。从碰撞推断某条路何时重新开放，仍取决于报告覆盖的尝试、被检对象和当时有效的规则。
