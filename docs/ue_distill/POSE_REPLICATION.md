# UE 5.6 固定步角色快照与显示

查阅本机 UE 5.6 源树，以下均相对 `Engine/`。只取状态流转和时间边界，不兼容 UE 线路格式。

| 源码位置 | 核对结果 | Maho 约束 |
| --- | --- | --- |
| `Source/Runtime/Engine/Private/ActorReplication.cpp:432–469` | 物理根可从复制缓存取得状态和对应服务器帧，按帧判断是否更新。在另一条路径读取刚体实际状态。 | 已提交的世界状态和步号必须来自同一次读取，意图、动画终点和到包时钟均不能替代它们。 |
| `Source/Runtime/Engine/Private/RepMovementNetSerializer.cpp:265–325,327–345` | 位置、旋转和可选帧号分别解码到临时值，最后交给目标。差量依赖前值和一致的量化设置。 | 本轮按字段发独立全量包，校验完整才写接收历史。省去基线确认，不依赖上一个包到达。 |
| `Plugins/Runtime/NetworkPrediction/Source/NetworkPrediction/Public/Services/NetworkPredictionService_Interpolate.inl:133–207,276–302,352–378` | 固定步接收按服务器帧索引，区分单帧与双帧可见性。缺帧可用较早帧和最新帧按时间比例插值，最终显示按插值时刻计算。 | 以两个连续收到且同段的服务器样本为边界，直接计算请求时刻，跨缺口成本不随步数增加。 |
| `Source/Runtime/Engine/Private/Components/CharacterMovementComponent.cpp:8186–8256,8347` | 角色平滑将插值与显示写入分开，线性路径从客户端和服务器时间计算比例，并有受限前推策略。 | 显示采样只返回值。当前没有可靠的外推速度，因此窗口外保持端点。 |
| `Source/Runtime/Core/Private/Math/UnrealMath.cpp:1226–1255` 与 `Source/Runtime/Core/Public/Math/Quat.h:660–662` | 短弧球面插值并归一化。 | 复用 [刚性轨道](ANIMATION_ROOT_MOTION.md) 已核对的旋转实现。 |

绑定寿命、连续段、定宽小端和迟包策略由本引擎的发布语义决定。帧号有序本身无法解决同一身份重新生成、换查询坐标系或传送时的跳变。
