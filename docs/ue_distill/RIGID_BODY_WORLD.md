# 刚体写回与接触交付

[数学模型和反例](../RIGID_BODY_WORLD.md) 先区分求解器内部状态、可读取的世界投影和接触序列。在 [WORLD_FEEDBACK](WORLD_FEEDBACK.md) 上补核 UE 5.6.1 CL 44394996 单粒子路径。以下路径相对 `Engine/Source/Runtime/`，P 指 `Engine/Private/PhysicsEngine/Experimental/PhysScene_Chaos.cpp`。静态走读，未运行 UE。

1. `PhysicsCore/Private/ChaosScene.cpp:545–576` 的 `FChaosScene::EndFrame` 检查完成事件并取得求解器列表，先复制查询加速结构。逐求解器依次同步刚体、交换事件缓冲、同步事件及查询材质，最后广播场景通知。此顺序只说明每个求解器内部的先后，不是跨求解器原子提交。
2. P:2337–2389 的 `FPhysScene_Chaos::OnSyncBodies` 将脏代理分派给不同处理路径。单粒子分支经关联数据查找 BodyInstance 与所属组件，跳过未声明从模拟更新的运动学对象。比较不含缩放的变换，有变化时可暂存位移与目标旋转，并更新加速结构。没有待移位姿仍可产生唤醒通知。
3. P:2520–2548 在提取脏代理后遍历暂存列表。组件仍在且存在新变换才调用 `MoveComponent`，使用 `MOVECOMP_SkipPhysicsMove` 避免将刚取出的运动再次写给物理。后续仍检查所有者、组件和唤醒事件。这里有可借鉴的单向写回与分阶段收集，并未提供跨对象写入失败回滚。
4. P:576、1088–1108、1150–1174 的注册和碰撞路径按批次时间及数组非空判断，分发待处理通知后清空。可靠读者的独立确认仍需由 Maho 的外层世界驱动提供。不能用 UE 这里的批次时间判断代替逐读者进度。

## 与后端语义的交叉核对

- [NVIDIA PhysX 模拟与回调顺序](https://nvidia-omniverse.github.io/PhysX/physx/5.4.1/docs/Simulation.html#callback-sequence)区分接触发生瞬间的可选附加数据与步末状态。只观察步末速度不能恢复求解前速度。碰撞事实只承诺后端实际提供的字段。
- [PxSimulationEventCallback.h](https://github.com/NVIDIA-Omniverse/PhysX/blob/4f5f47733d72bc0966af6b1e469eb76acbae7d69/physx/include/PxSimulationEventCallback.h#L810-L819) 规定回调中不修改 SDK 状态，必要操作先缓冲。该头文件的 [onContact 说明](https://github.com/NVIDIA-Omniverse/PhysX/blob/4f5f47733d72bc0966af6b1e469eb76acbae7d69/physx/include/PxSimulationEventCallback.h#L878-L893)禁止在回调返回后保存参数引用。集成层只能复制自含值，提交后才允许下游决定新的输入。这里核对的是公开接口约束，具体编译版本和可用字段以插件验收为准。
- 本次核对的 NVIDIA 源码版本为 `4f5f47733d72bc0966af6b1e469eb76acbae7d69`。同版 [PxScene.h:489–503](https://github.com/NVIDIA-Omniverse/PhysX/blob/4f5f47733d72bc0966af6b1e469eb76acbae7d69/physx/include/PxScene.h#L489-L503) 提醒活跃列表须启用场景选项并等求解结束，可能包含已释放的对象。向世界交接的只是受管理的身份与数值，不输出借用的 SDK 指针。
