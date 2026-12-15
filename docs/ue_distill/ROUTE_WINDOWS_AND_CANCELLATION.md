# 到站时间、切片预算和取消后的结果

UE 5.6.1，CL 44394996。路径相对 `Engine/Source/Runtime/`。只读核对。接续[感知、目标与路线失效](AGENT_INFORMATION_AND_ROUTES.md)。以下三条调用链各有自己的进度和身份。

## 1　异步查询批次

- `NavigationSystem/Private/NavigationSystem.cpp:1916–1958`。UNavigationSystemV1 的 FindPathAsync 取得有效导航数据后创建查询，有效编号经 AddAsyncQuery 在游戏线程排队。缺数据可以直接返回无效编号。AbortAsyncFindPathRequest 按编号在待处理表 RemoveAtSwap，移走一笔还可能改变剩余次序。这里没有遍历已派发副本或完成表。
- 同文件 1766–1782、1969–1987、1990–2052。Tick 先换出已完成表，再触发新批并清空待处理表，最后派发换出的旧结果。TriggerAsyncQueries 给 PerformAsyncQueries 一份批次副本。逐项取得导航数据，失效可返回 Error。每算完一项才检查整批暂停，未做的后缀回队，已做的前缀进入完成表。DispatchAsyncQueriesResults 对仍绑定的委托传编号、状态和路径。`NavigationSystem/Public/NavigationSystem.h:1425–1449` 的 OnWorldPostActorTick 调 PostponeAsyncQueries，运行中的任务需要等待。
- 因此一笔请求被逻辑撤销时，仍要考虑稍后收到成功结果。另见 [Boost.Asio 定时器取消的 Remarks](https://www.boost.org/latest/doc/html/boost_asio/reference/basic_waitable_timer/cancel.html)，到期后已排队的成功通知可以继续执行。该例只对照完成和通知的间隔，两套 API 不共享取消契约。

## 2　移动任务

`AIModule/Private/AIController.cpp:880–898` 的 FindPathForMoveRequest 用 FindPathSync，成功时可观察目标。`AIModule/Private/Navigation/PathFollowingComponent.cpp:396–438,469–478` 的 RequestMove 留下移动号，在 OnPathUpdated 之后复查是否已切换。AbortMove 还查非空闲和请求等价，后者允许通配，见 `AIModule/Classes/AITypes.h:407–426`。`AIModule/Private/Tasks/AITask_MoveTo.cpp:285–305` 的 OnRequestFinished 对照具体移动号，并能忽略新请求引起的一类中止。移动号与上一节查询号分别属于跟随和搜索，不能串成默认异步移动链。到达目标、换目标和项目批准扣费还各需自己的条件。

## 3　单次搜索能证明什么

- `Navmesh/Private/DetourCrowd/DetourPathQueue.cpp:75–133` 的 dtPathQueue::update 按实际迭代量扣减预算，进行中查询可分片继续，完成后仍有未读结果的回收期限。
- `Navmesh/Private/Detour/DetourNavMeshQuery.cpp:2074–2111,2166–2178,2222–2278,2281–2341` 的 updateSlicedFindPath 复查引用，在迭代上限内取开放节点。邻居按多边形引用取节点，节点不足记录详情。累计费用和启发项之和参与替换及费用上限检查。目标出队和开放集耗尽都可见成功位。finalizeSlicedFindPath 可另外给出部分结果或缓冲不足。迭代额度、费用上限、存储容量和是否到目标须分别观察。此处没有为每个发车时刻保留到站前缀。
- [本树 Navigation.h](../../Plugins/World/GameWorld/Public/GameWorld/Navigation.h) 18–28、98–185。FNavigationSearch::Find 按发布版本检查，以节点为记录下标。搜索有扩展和检查边数两种限制，预算不足与不可达已经分开。下一次 Find 会重建开放集。[分帧准备](../ME05_BUDGET.md)另有固定步屏障与冻结约定。上面两者均不能直接推导出可跨步恢复的时刻表搜索或过期放弃政策。

## 4　什么前缀可以丢

[Dean，式 1、图 1 和式 2–3](https://people.computing.clemson.edu/~bcdean/journal-waiting.pdf#page=2)把离散时变网络展开成节点与时刻的组合，按地点收费的单位等候可作边。依赖连续等候时长的政策需要另外处理。[Phillips 与 Likhachev，SIPP 定理 1、2](https://www.cs.cmu.edu/~maxim/files/sipp_icra11.pdf#page=5)在同一安全区间内允许等待，早到能覆盖晚到的后继，优化的是到达时间。另收费用时还得比较等到同一刻后的总价及平局顺序。

早到花 3，晚到花 1，发车在两者之间。只保留低价到站者会丢失可行行程。发车改在晚到一刻，早到虽可等，仍可能更贵。要删去一个前缀，保留者须能在相同后续条件下覆盖其每一种有用续行，且最终排序不差。把时刻加入键只解决本次时间依赖，余票、方向或累计等候限制均可能再改变续行。异步准备还要核对出发锚点和使用时的目标与可见版本，完成通知本身没有权力推进世界。
