# ME-03 · 稀疏活跃集合与持续处理

UE 5.6.1，CL 44394996。以下路径相对 `Engine/`。本次补充[信号合并与块遍历](ME03_SYSTEM_TRAVERSAL.md)之后的处理路径。复杂度由源码推导，未计时。

## 选择性唤醒与持续更新

- `Plugins/AI/MassAI/Source/MassAIBehavior/Private/MassStateTreeProcessors.cpp:151–176,194–215,241–268,281–305,326–356` 中，`UMassStateTreeActivationProcessor` 主动查询新对象并发出初次激活信号。`UMassStateTreeProcessor` 订阅具体信号，按距上次更新的时间推进。未进入运行态时，当次允许一次零时长重试，仍未成功的实体再发信号。这种有限重试不能替代每步持续运动，也不能保证每个业务事件独立执行。
- `Plugins/Runtime/MassGameplay/Source/MassLOD/Public/MassSimulationLOD.h:36–71` 的 `ShouldTickChunkThisFrame` 在缺少变频片段时默认运行。同模块 `Private/MassSimulationLOD.cpp:160–172` 用块查询更新频率。这条途径可以减少实际计算，却仍有查找候选块的费用。Maho 应分别统计首轮建集、每步持续成员、当轮唤醒和休眠移出。没有新通知的下一步仍须处理未休眠成员。

## 从稀疏身份到当前行

以下文件相对 `Source/Runtime/MassEntity/`。

1. `Private/MassEntityUtils.cpp:72–93` 的 `CreateEntityCollections` 对输入句柄逐一验代际，再以当前原型为键聚集有效成员。它只为命中的原型建组。若输入 K 个句柄，哈希查找平均常数时分组耗时 O(K)，临时空间 O(K)，极端碰撞另计。
2. `Internal/MassArchetypeData.h:187,278–279` 的 `GetInternalIndexForEntity` 从原型内的 `EntityMap` 取位置。`Private/MassArchetypeData.cpp:286–319,642–671` 在补洞和压缩时修正幸存成员的位置。`Private/MassArchetypeTypes.cpp:72–89,105–106,146,161–193` 将实体转为内部索引并排序，`BuildEntityRanges` 遇到行号间隙或块边界就切段。若已去重，组内有 k 行，比较排序 O(k log(k+1))，切段 O(k)。按物理行分组不保证业务事件顺序。
3. `Private/MassEntityCollection.cpp:32–48,95–113` 的 `FEntityCollection` 保存句柄并按需重建缓存。任一组过期会清空所有缓存组。`Private/MassArchetypeTypes.cpp:33–36` 的 `IsUpToDate` 比较原型的实体顺序版本。缓存有效时仍需检查覆盖的原型，频繁迁移下应对照直接按句柄访问。只有选中行足够聚集时，排序和分组的代价才有可能由连续访问节省的时间收回。

## 观察组成变更的边界

`Private/MassObserverManager.cpp:280–331,334–374` 的 `OnPostEntitiesCreated`、`OnPreEntitiesDestroyed` 和 `OnCompositionChanged` 按操作求观察类型与组成变化的交集。创建期间变更会使集合失效，持锁时移除观察者可能在数据消失后才运行。这类通知无法单独发现已有列的普通值写入。Maho 的增量消费者须分别处理结构变化、写入意图与显式唤醒，保留离开所需的旧身份。只在结构稳定的读取期解析当前行，历史丢失时从明确的状态来源重建，不能靠重扫恢复已丢失的事件序列。
