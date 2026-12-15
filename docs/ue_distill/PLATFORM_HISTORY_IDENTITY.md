# 平台号和步号都对，为什么仍可能重演错？

[六章总纲](../SIMULATION_DESIGN_REVIEW.md) · [移动平台联合实验](../PLATFORM_REPLAY_EXPERIMENT.md) · [基座变换的读点](PLATFORM_MOTION_AND_REPLAY.md) · [身份与发布约定](../ME03_ECS_CORRECTNESS.md)

## 同一位置的两类歧义

**同号重生。** 平台 7 在步 1 结束时位于 1，随后销毁。步 2 开始时新平台复用编号 7 和位置 1。若规则要求支撑关系随旧平台销毁而解除，拿旧绑定继续跟随就已出错。即使新平台恰好静止，首个差异也在检查支撑归属时出现。

**同一寿命改写历史。** 保留联合实验的甲连续三次获准、每次向右走 2、墙在 5、初始时钟为 0。允许第三步平台改变方向。两版轨迹在步 3 的平台号、位置、时间和角色终态都相同。

| 平台位置（步 0 至 3） | 每步自主进展 | 最后中心与时钟 | 左脚落足的步与世界坐标 |
| --- | --- | --- | --- |
| 旧版 (0,1,2,1) | (2,1,1) | 5、4 | 步 3，位置 5 |
| 新版 (0,1,0,1) | (2,2,0) | 5、4 | 步 2，位置 4 |

步 2 随台后，甲分别在 4 和 2。新版步 3 先随台到墙，不能再自主前进。若随台位移来自相邻绝对位置之差，只把新版步 2 的平台样本换成旧版，重算就会沿着旧轨迹走完全程，留下错误脚印。只有需要区分这两次历史的读者才要求保留足够证据。

## UE 5.6.1 源码核对

版本见 `Engine/Build/Build.version:2–5`，CL 44394996。以下只走读源码，未运行 UE。对象引用和预测服务分开考察，没有假定传统角色移动通过该服务重演。

### 对象槽能否继续解析

以下相对 `Engine/Source/Runtime/CoreUObject/`，限定关闭 `UE_WITH_REMOTE_OBJECT_HANDLE` 的本地分支。

- `Private/UObject/UObjectArray.cpp:231,275–307,364–414` 的 FUObjectArray::AllocateUObjectIndex、FreeUObjectIndex 允许常规池复用索引。释放清空指针和序列号，满足回收条件才把索引加入空闲表。`Private/UObject/WeakObjectPtr.cpp:29–50` 的 FWeakObjectPtr 赋值记录对象索引并调用 AllocateSerialNumber。后者在 `UObjectArray.cpp:501–528` 对零值申请新序列号，并发竞争采用已经写入的值。计数溢出走致命错误分支。
- `Public/UObject/WeakObjectPtr.h:416–428,466–492,541–545` 的 SerialNumbersMatch、Internal_GetObjectItem、Internal_Get 依次区分槽与序列号、对象可用性。索引仍在却序列号不同，取不到对象。第 172–180 行的普通相等比较还允许两个失效引用相等。第 204–211 行的 HasSameIndexAndSerialNumber 才直接比较原始二元组。远程句柄分支另比远程标识。
- 弱引用约束本地对象解析。若项目在同一个存活对象上重置玩法寿命，以上分支没有读取这种业务重置。它也不能证明同一存活对象的旧变换属于所需历史。

### 网络实例、时步和历史修正

以下相对 `Engine/Plugins/Runtime/NetworkPrediction/Source/NetworkPrediction/`。表中 `P/` 为 `Public/`，`S/` 为 `Public/Services/`，范围限于固定步自主代理及其回退服务。

| 读写点 | 源码行为与边界 |
| --- | --- |
| `P/NetworkPredictionID.h:8–33`、`P/NetworkPredictionWorldManager.h:39–56,142–143`、`P/NetworkPredictionProxy.h:186–214`、`P/NetworkPredictionProxyInit.h:27–45,73–82` | CreateSimulationID 为客户端分配临时负号，服务端从 1 递增。代理 NetSerialize 传输整数编号。已初始化的代理收到不同编号时保留 TraceID，经配置回调调用 RemapClientSimulationID，移动实例记录并移除旧键。FNetworkPredictionID 相等按 SpawnID 判断。这里是预测实例的编号域，不能拿本地弱引用的序列号替代。 |
| `P/NetworkPredictionSerialization.h:396–444` 的 TFixedTickReplicator_AP::NetRecv、`P/NetworkPredictionTickState.h:94–106` | 已知最后消费输入 n 时，服务器帧减去偏移得到本地状态 n+1。尚未消费时偏移置零，不能由此推断已消费输入。GetNextServiceTimeStep 分别给出当前输入槽和下一输出槽。 |
| `S/NetworkPredictionInstanceData.h:67–113` 的 TInstanceFrameState、TClientRecvData 与 `P/NetworkPredictionBuffer.h:155–191,211–216` | 接收记录含服务器帧和实例、帧表索引。帧表初始容量为 64，帧元素保存输入、同步与辅助状态。连续环的下标按掩码取槽。初始容量下帧 1 和 65 指向同槽。下标运算本身不校验槽内仍是所求帧，不能由此推断上层必会请求已覆盖的帧。 |
| `S/NetworkPredictionService_Rollback.inl:67–106,145–170,173–210,216–254` 的 TFixedRollbackService | QueryRollback 按服务端帧减偏移读取历史，调用模型的 ShouldReconcile。请求回退和标记本轮收到的修正是两个判断。PreStepRollback 首步注入该帧修正，再恢复本服务管理的所有实例。ApplyCorrection 只在本地帧匹配时写入同步与辅助状态，后续步可立即调用 RestoreFrame。 |
| `Private/NetworkPredictionWorldManager.cpp:117,160–181,190–225,250–263` 的 ReconcileSimulationsPostNetworkUpdate_Internal | 取最早回退请求。早于当前待算帧才进入重演，每步各服务先完成 PreStepRollback，再执行 StepRollback。等于或超前时只记录日志。物理解算器分支第 195 行有检查失败，第 196 行的倒带调用被注释。 |

上述顺序可以让下一步读到已注入的修正。所列通用帧元素和注入逻辑没有展示跨角色、平台与事件的一致修订校验或原子发布。具体模型可能自行保存更多资料。[预测与副作用](POSE_TIME_AND_RECONCILIATION.md)另述确认和撤销的边界。

## 用哪几组输入推翻错误的恢复承诺

下表是假定要求精确重演时的实验判据。修订表示一次有明确来源的历史发布，步号表示模拟时间。试验中的旧版只曾用于预测，尚未确认冲突事件。

| 只改一项 | 应当最先检查什么 |
| --- | --- |
| 保持数值相同，换成复用编号的另一次寿命 | 在读支撑变换前拒绝错配。对照组在重生边界有明确的解除和新绑定，按新身份继续。若重演的是重生以前的区间，保留的旧寿命快照仍可合法使用。 |
| 保持寿命相同，把新版需要的步 2 样本换成未获准的旧版样本 | 在求接触前报告来源不相容。绕过检查的对照应得到表中的旧脚印。若只比较终态，这次错误会漏检。 |
| 修订不同，但新版明确沿用完整的步 1 边界，步 2 起给出新历史 | 允许从共同边界继续，逐步对照新版直算。沿用须覆盖角色、绑定、时钟、已交付观察等所有后继依赖。仅凭基座位置相同不能证明兼容，要求整段编号绝对相同又会误拒该组。 |
| 只把目标帧覆盖成同槽的较新帧 | 区分槽可寻址与目标历史仍在。若无可重建的基准和输入，明确报告无法重演。 |

拒绝时核对确认进度、已交付事实、可见脚印和扣费均未改变。补齐后重试，对照有效组的每步记录及外部确认次数。若允许撤回已经确认的事实，需要另定补偿规则，不能将此处的预测改写直接推广。
