# Chaos 碰撞反馈何时可见、何时清理

只读核对 UE 5.6.1 CL 44394996（`Engine/Build/Build.version:1–10`）。以下路径相对 `Engine/Source/Runtime/`，C 代表 `Experimental/Chaos/`。本文追踪游戏线程同步一个求解器的路径，反例由源码推导，未运行 UE。

## 生产与换缓冲

1. C 下 `Private/ChaosSolversModule.cpp:185–186` 创建求解器，单线程用单缓冲，其余用双缓冲。`Private/PBDRigidsSolver.cpp:652–662,1207` 将模式传给事件管理器并注册系统事件。
2. C 下 `Private/PBDRigidsSolver.cpp:581–594` 在求解器结束该步前调用 `FillProducerData`，传入的重置标志为假。`Private/EventManager.cpp:47–66` 与 `Public/EventManager.h:269–271` 把生产缓冲交给注册函数。`Private/EventDefaults.cpp:61–95,286–305` 显示，碰撞函数只在标志为真时重置，每次更新批次时间，向同一数组追加有效碰撞，并为关联代理登记索引。若一次交换前采集多次，数组可保留多次结果，批次时间只反映最后一次采集。
3. `PhysicsCore/Private/ChaosScene.cpp:500,545–576` 的 `FChaosScene::EndFrame` 检查任务完成后逐求解器同步刚体、交换事件缓冲、分发、更新查询材质，最后广播场景步后通知。调用落在 C 下 `Public/PBDRigidsSolver.h:246` 与 `Private/PBDRigidsSolver.cpp:1416–1419`。
4. C 下 `Private/EventManager.cpp:68–128`、`Public/EventManager.h:288–299`、`Public/EventsData.h:63–75` 及 `Public/Chaos/Framework/MultiBufferResource.h:64–100` 给出回收时点。双缓冲在写锁内先清旧消费区的代理索引和碰撞数据，再互换两个指针。分发后本批保留到下次交换。单缓冲跳过事前交换，在所有容器分发后清理。

## 一个批次可供多人读取，确认进度由谁维护

C 下 `Public/EventManager.h:76–79,191–220,304–370` 从消费区取同一份只读数据。按代理筛选的路径先去重相关处理器，再调用无代理过滤的处理器。另一条路径遍历全部处理器。回调无返回值，分发期间新登记的处理器在本轮调用结束后加入。默认允许空批次通过空检查，便于跟踪碰撞消失（`Private/EventManager.cpp:9–11`），后续代理筛选仍可跳过处理器。

具体消费者见 `Engine/Private/PhysicsEngine/Experimental/PhysScene_Chaos.cpp:575–576,1088–1174`。场景注册 `HandleCollisionEvents`，仅在数组非空且批次时间严格大于上次处理时间时，为已登记组件收集通知，并在通知世界与角色后清空待发列表。函数末尾的全局碰撞路径在这个时间判断之外。事件管理器没有替每个处理器保存独立确认进度。

**最小反例。** 双缓冲下，A 和 B 均无代理过滤，收到同一批带一条碰撞的数据。A 处理完，B 因自身满载直接返回。按正常路径下次交换会清掉旧批，B 无法向管理器单独补读。若人为在交换前再调一次 `DispatchEvents`，两者的回调都会再次收到原批。是否重复产生业务效果取决于各自的去重逻辑。正常场景同步每次交换后只调一次分发。验证跨步反馈时，应分别检查批次身份、每个读者是否处理完成，以及何时允许生产者回收该批。
