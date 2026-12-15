# ME-05　分频、唤醒与分帧调度

只读核对 UE 5.6.1 CL 44394996。UE 路径相对 `Engine/`，前两节的 MassLOD 和 MassSignals 相对 `Engine/Plugins/Runtime/MassGameplay/Source/`。复杂度按源码分析，未计时。

## 按块降频，按实体计时

- `MassLOD/Private/MassSimulationLOD.cpp:160–172` 从世界取一次时间，遍历匹配块。`MassLOD/Public/MassLODTickRateController.h:101–154` 的 `UpdateTickRateFromLOD` 从原型标签取得块的 LOD。`TickRate` 表示时间间隔。启用首次错峰时，在一个周期内随机选起点，确定性模式固定为半周期，同档仍会集中。上次执行过则重置间隔，非确定性模式另加 ±10% 抖动，其余轮扣减帧时长。倒计时到期或跟踪中的块修改序号变化都会使块获准执行。首次等待期间暂缓跟踪修改。
- 同文件 `157–173` 按进入函数时的 `bWasChunkTicked` 遍历实体，返回值则是新算出的资格。实体时间差取世界时间减上次时间，旧值为零时取帧时长。档位不符时延迟交换标签。`MassLOD/Public/MassSimulationLOD.h:31–38,54–72` 将时间戳保存在实体，将执行资格保存在块。缺少变频片段时，LOD 收集过滤器返回假，普通变频处理器允许执行。
- 单次控制器遍历为 O(C + R)，C 是候选块数，R 是进入实体循环的行数。另计标签迁移和 LOD 计算。降频仍有遍历 C 个块的成本。

## 即时、延后提交与定时信号

- `MassSignals/Private/MassSignalSubsystem.cpp:62–66,82–96,108–115,127–134` 按名称广播句柄批次。延后提交会复制句柄，等命令执行时才调用发送接口。延后提交的定时信号在命令执行时才按世界时间加延迟计算截止点。`29–49` 的 `Tick` 每次扫描全部 D 批，已到期的广播后用末项补洞。检查 O(D)，另计订阅者处理，批次先后次序可能改变。
- `MassSignals/Private/MassSignalProcessorBase.cpp:30–56,75–136,143–155` 加锁接收并轮换缓冲区，按原型聚集，按信号名记位，同一轮折叠实体重复项。位数不足时分轮。接收 E 个句柄的追加摊销 O(E)，原型切换时线性匹配 A 个候选，最坏 O(EA)，另计每轮扫描、集合排序及回调。此路径适合合并唤醒，无法保留逐次事件的次数和顺序。
- `Plugins/AI/MassAI/Source/MassAIBehavior/Private/MassStateTreeProcessors.cpp:160,194,288–305` 在激活时记录世界时间，处理信号时按实际间隔推进。持续更新与唤醒可参照[稀疏活跃集合](ME03_ACTIVE_SET.md)。

## 跨帧注册与预算反馈

- `Source/Runtime/Engine/Private/Level.cpp:1803–1813,1832–1893,1961–2024` 的 `ULevel::IncrementalUpdateComponents` 先排父子顺序，再按条件预注册、注册、收尾。批量为零代表全量。增量注册每次尝试一个 Actor，全部组件注册完才推进游标。收尾确认异步工作已完成。`Source/Runtime/Engine/Private/World.cpp:3674–3711` 的 `UWorld::AddToWorld` 在批间检查超时，超时后可停止新任务并继续处理在途工作。游标维护每次 O(1)，初始化排序、单次注册和异步收尾均另计，预算是软限。
- `Plugins/Runtime/AnimationBudgetAllocator/Source/AnimationBudgetAllocator/Private/AnimationBudgetAllocator.cpp:190–197,239–323,469–505,534–575,622–677` 的 `FAnimationBudgetAllocator` 累计游戏线程上次更新与完成耗时，平滑每工作单元成本。预算毫秒除以单位成本，再与最低质量要求取较大值。按重要性分配完整更新、插值与降频。平滑需求与预算之比，切换和恢复采用不同阈值并限制每轮改动数。扫描 N 个组件为 O(N)，对各候选组另有比较排序成本，规模为 K 的组通常为 O(K log(K+1))。

## 局部坐标和空间候选

`Source/Runtime/Core/Private/Misc/LargeWorldRenderPosition.cpp:63–83` 在双精度下消去原点再收窄。`Source/Runtime/Engine/Public/WorldPartition/RuntimeSpatialHash/RuntimeSpatialHashGridHelper.h:97–130` 的 `GetCellCoords` 按固定网格原点、格长和有限网格半宽将 XY 向下取整并校验范围。单点换算 O(1)。[三维分区](ME03_SPARSE_PARTITION.md)与[动态代理](ME04_DYNAMIC_PROXY.md)给出按相交子树收集候选的依据。访问 V 个节点需 O(V)，全部重叠时可遍历整树。

## 时间轮的独立出处

Varghese 与 Lauck，[Hashed and Hierarchical Timing Wheels](https://www.cs.columbia.edu/~nahum/w6998/papers/ton97-timing-wheels.pdf)，1997，§VI，方案 6、7。

- 方案 6 以低位选无序桶，高位记录剩余轮数。直接插入 O(1)，有节点句柄和双向链时取消 O(1)。推进一格检查桶内 B 项，成本 O(1 + B)，包括尚未到期的项。全体碰撞时 B 可达定时器总数。
- 方案 7 以粗细不同的多层轮覆盖长间隔。逐层选层至多 O(L)，L 为层数。粗轮进位时将相关项移到细轮，单项最多跨 L−1 层。评估峰值须计入同格迁移和集中到期。

## Maho 推导与核验边界

1. 用稳定身份在周期内分配可复现相位，显式区分首次运行与时刻零。周期、事件和到期同时命中时可合并执行资格，有序事件独立保留。以模拟时钟计算自上次成功推进后的实耗步数。暂停、单步、跨多圈、取消及槽复用分别验证，出队复核代际与完整截止步。
2. 沿用[世界坐标约定](ME03_WORLD_SPACE.md)的三维格键。重定局部原点只影响相对值。跨格时更新空间成员，保留逻辑身份和计时状态。调度队列不长期保存可移动行地址。
3. 以可恢复游标记录未完成批次，区分开始、完成和对外发布。耗时反馈可调节可延期工作，确定性模拟须明确可重放的决策依据。分别记录候选块、访行数、桶内检查数、实际到期数、积压年龄、批间超时与收尾耗时，按[过载与发布约定](../ME03_ECS_CORRECTNESS.md)检查失败后是否漏交或重交。
