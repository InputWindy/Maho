# 控制通道的授权、绑定与多源混合

只读核对 UE 5.6.1 CL 44394996（`Engine/Build/Build.version:2–5`）。下列路径相对 `Engine/Source/Runtime/`。各节先列源码行为，再给出推导。复杂度按循环和容器分析，未计时。

## GameplayTasks 如何决定任务能否运行

本节路径相对 `GameplayTasks/`。仲裁范围是一个 `UGameplayTasksComponent` 的优先级队列。

- `Classes/GameplayTask.h:32–55,90–115,239–242` 的 Required 表示运行所需资源，Claimed 表示对后序任务声明的资源。两集合各用 16 位，优先级用 8 位。`Private/GameplayTask.cpp:16–27,77–86` 默认在初始化时把当时的 Required 并入 Claimed。`Private/GameplayTasksComponent.cpp:759–765` 随后分别追加两集合。`Private/GameplayTask.cpp:249–252,272–275` 只更新指定集合，追加需求不会自动同步。
- `Private/GameplayTasksComponent.cpp:471–527` 的 `AddTaskToPriorityQueue` 按优先级降序插入，同级默认新任务在前，也可排到同级末尾。请求取消的两种策略先收集优先级不高于新任务且 Claimed 相交的旧任务，再逐个请求取消。`Private/GameplayTask.cpp:199–206` 的默认 `ExternalCancel` 结束任务。
- `Private/GameplayTasksComponent.cpp:536–585` 的 `UpdateTaskActivations` 扫描队列。若当前 Required 与此前所有 Claimed 的并集无交集，则加入激活表并累计本轮占用，否则请求暂停。**受阻任务仍把 Claimed 加进阻挡集合**。扫描后才激活仍有效且未结束的候选。
- `Private/GameplayTask.cpp:307–355,367–385` 仅暂停已活跃的任务，未运行者保持等待。再次获准时，等待者首次激活，暂停者执行 `Resume`。`Private/GameplayTasksComponent.cpp:148–167,331–355,412–468` 结束触发移除事件，处理增删后重新裁决。激活产生新事件可再循环，超过 16 轮记录错误并清空剩余事件。
- `Private/GameplayTasksComponent.cpp:594–602` 的 `SetCurrentlyClaimedResources` 只在占用集合变化时广播新增和释放的资源位。

**推导。** 假定 A、B、C 依次降序，需求和声明分别同为 {X}、{X,Y}、{Y}。A 获准，B 因 X 受阻，C 仍被 B 的 Y 阻挡。撤掉 B 后 C 才能运行。若另一个只占 X 的任务直接接替 A，资源位不变，订阅占用变化无法发现换主。
固定宽度下，队列长 N 时单次插删最坏 O(N)，一轮裁决 O(N)，激活表 O(N)。一轮有 E 次增删时队列操作与裁决合计最坏 O((E+1)N)，N 取峰值，回调另计。16 轮限制不约束单轮事件数。

## Sequencer 如何绑定目标并更新贡献者

- `MovieSceneTracks/Private/Systems/MovieScenePropertyInstantiator.cpp:28–35,96–107,1097–1127` 按对象和属性路径分组。`ResolveProperty` 先按组索引查已解析项，缺失时才解析，失败则告警并返回失败。
- `MovieScene/Private/EntitySystem/MovieScenePropertyRegistry.cpp:107–155,158–208` 的 `FPropertyRegistry` 依次尝试自定义访问器、满足条件的固定偏移和经验证的动态绑定。带设置器的属性和对象引用不能直接走偏移路径。
- `MovieSceneTracks/Private/Systems/MovieScenePropertyInstantiator.cpp:268–300,324–391,534–564,638–705` 按 NeedsLink、NeedsUnlink 更新贡献者，忽略项从贡献者表移除。位图记录失效组，逐组重看所有贡献者和属性分量。多源、相对、加法、覆盖或带权重等条件会禁用单源直出。
- `MovieSceneTracks/Private/Systems/MovieScenePropertyInstantiator.cpp:758–813,894–952,1058–1075` 的 `InitializeFastPath` 与 `InitializeBlendPath` 在切换时迁移初值和元数据。已有输出且混合器类型不变时复用通道，回到直出时释放通道并标记旧输出解除链接。未配置混合器时走直出。同文件 `549–601` 无贡献者时清理旧组及其混合资源。

**推导。** 绑定缓存回答如何访问目标，直出或混合回答如何得到最终值。动态绑定也可直出。已知组索引时缓存探测 O(1)。失效组 i 有 nᵢ 个贡献者、dᵢ 个分量，元数据内层遍历 O(Σ nᵢdᵢ)，另计发现、位图扫描、查表、解析和实体迁移。

## 静态依赖、动态调度与数值成本

- `MovieSceneTracks/Private/Systems/MovieScenePiecewiseDoubleBlenderSystem.cpp:607–673,750–784` 在类默认对象上声明通道、基值和权重等求值前置依赖。持久任务依次清零、分组累积、同步、合成。
- `MovieScene/Private/EntitySystem/MovieSceneEntitySystemRunner.cpp:951–970,1063–1093` 以结构变化或绑定失效判定是否执行生成阶段。启用自定义调度时，实例化后重建任务计划，求值时执行。`MovieScene/Private/EntitySystem/MovieSceneEntitySystemGraphs.cpp:525–562` 重建时逐系统登记持久任务。关闭时改用 `OnRun`。
- `MovieSceneTracks/Private/Systems/MovieScenePiecewiseDoubleBlenderSystem.cpp:804–828` 的 `OnRun` 在结构缓存过期时重建累积缓冲，否则清零复用。判据见 `MovieScene/Private/EntitySystem/MovieSceneCachedEntityFilterResult.cpp:12–20`。
- `MovieSceneTracks/Private/Systems/MovieScenePiecewiseDoubleBlenderSystem.cpp:96–119,325–368,391–425` 按通道累加加权值和权重。`BlendResultsWithInitial` 将相对值转到初值基准。绝对权重在 (0,1) 时用初值补足，合并归一后再加增量。绝对和相对总权重为零时从初值起算，最后处理覆盖。
- `MovieScene/Private/EntitySystem/MovieSceneBlenderSystem.cpp:64–102` 分配首个空位或追加，通道号小于 65535。释放只清位，压缩只去尾部空位。`MovieSceneTracks/Private/Systems/MovieScenePiecewiseDoubleBlenderSystem.cpp:972–975,1007–1034,1080–1097` 按位图长度分配和清零普通累积数组。

**推导。** 固定分量数、无覆盖且缓冲已建时，B 个普通累积数组、通道跨度 H、输入行数 I、输出行数 R，清零和数值循环合计 O(BH + I + R)，缓冲 O(BH)。内部空洞仍占成本。计划构建、过滤和属性写入另计。

## 撤销后谁继续运行，值如何恢复

`MovieScene/Private/EntitySystem/MovieScenePreAnimatedStateSystem.cpp:117–142` 逆序调用各系统恢复接口，再停止跟踪待解除链接的实体。`MovieScene/Private/Evaluation/PreAnimatedState/MovieScenePreAnimatedStateExtension.cpp:152–185` 将贡献者总数和要求恢复的贡献者数分开计数。后者减至零时请求恢复暂态。若仍有其他贡献者，向存储层请求保留持久状态。

**对通用控制通道的推导。** 先按目标和通道确认哪些来源获准，再按通道语义合成获准值。同级顺序、等待者是否预留资源、是否允许混合都需要显式约定。撤销时按来源身份重算资格，恢复仍有效的候选。是否回写旧值由独立的状态保留策略决定。任务恢复、混合用初值、撤销时恢复快照各有触发条件，不能相互替代。
