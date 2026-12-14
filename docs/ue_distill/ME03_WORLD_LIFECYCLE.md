# ME-03　世界流送、驻留和生命周期

UE 5.6 源码走读，Maho 基线 `7dd437d`。对应[空间管理工单](../ME03_WORK_ORDERS.md)及 [D14–D18](../ME03_DATA_ORIENTED_DESIGN.md)。UE 路径相对 `Engine/Source/Runtime/`，Maho 的 WorldPartition、GameWorld、ECS 路径相对 `Plugins/World/`。下文将现有行为与待验证方案分开。仅处理 CPU 三维空间。步号用于模拟调度，修订用于一致性，请求代次用于拒收过期结果，均不进入空间键。小世界可全常驻。

## 07　请求与发布

**UE 依据**

- `Engine/Private/WorldPartition/WorldPartitionStreamingPolicy.cpp:289–312,722–779` 的 `OnStreamingStateUpdated` 在本轮使用完单元后复制当前状态、准备输入并可选地启动任务。部分引用依赖修改前等待。下一轮 `UpdateStreamingState` 汇合后按当前集合过滤待激活和待加载项。这里异步计算的是目标集合。实际包请求见 `Engine/Private/LevelStreaming.cpp:1763,1784–1799,1888–1910`，`AsyncLevelLoadComplete` 将取消转回未加载，加载失败另记。
- `CoreUObject/Private/Serialization/AsyncLoading2.cpp:5070–5132` 的 `UpdatePackagePriorityRecursive` 只传播升优先级的变化，先更新本包再递归导入包，按阶段调整读取或事件队列。`Engine/Private/StreamableManager.cpp:869–948` 的 `CancelHandle` 处理尚在排队的回调，解除引用和父子关系。取消一个消费者不能证明底层读取已停。

**Maho 断点与建议**

1. `GameWorld/Private/WorldStreamingBridge.cpp:118–131,357–399` 按 XY 分格，请求时置就绪标志，后续遍历内容并按键通知。`WorldPartition/Private/StreamingStateMachine.cpp:362–369` 只核对该键仍在加载。同格请求 A 取消后重发 B，A 的迟到成功也能通过这个检查。03 候选头 `WorldPartition/Public/WorldPartition/SparsePartition.h:91–108,147–166,206–218`（独立工作区，未计入基线）按 XYZ 区分无效、未登记、未加载和已加载，区域查询返回登记副本。只向任务传拥有寿命的数据，禁止跨写入或扩容持有 `Find` 指针。
2. 复用 `Plugins/Foundation/Asset/Private/AssetModule.cpp:2555–2647,2736–2782,2826–2851` 的 `RequestLoadAsync` 闭包去重、共享持有和释放。环可终止遍历，必需依赖全部成功才可用，`bComplete` 包括失败。单次闭包在散列均摊下按顶点 V、边 E 计 O(V+E) 工作、O(V) 访问标记与队列，另计注册表查找与复制。进度查询逐句柄检查，逐步轮询所有请求会重复遍历共享依赖。优先评估按完成项触发的反向等待表，空间随在途依赖边增长。
3. 在世界侧保存世界实例、格键、登记代次、请求代次和所需内容修订。取消或换包先使旧票失效，再释放本次持有。工作线程只准备独立数据。驱动线程核对完整票据、依赖与当前需求，失败保留旧修订并上报，重复或过期结果只清理其自身资源。代次耗尽拒绝复用。共享依赖取仍有效需求中的最高优先级，撤销后重算。现有 `Plugins/Foundation/Asset/Public/Asset/IAsset.h:370–398` 没有请求提权参数，世界准入排序无法保证在途 I/O 改序。
4. `Plugins/Foundation/Asset/Private/AssetModule.cpp:1544–1572` 的 `PumpCompleted` 排序仅覆盖本次取出的完成项，并校验槽代际。跨步完成差异仍会改变可用集合。对照 `Projects/DefaultGame/App/MahoGamePlayer/Private/Main.cpp:2963–3008`，建议在固定步任务汇合后、`PublishChanges` 前独占提交已预验批次，下一步脚本读取完整结果。决定业务的批次须预先确定成员和目标步，缺项时等待或明确失败并计时。可选预取可先驻留，不能凭到达次序改变业务结果。

## 08　准入与驻留

UE `Engine/Private/WorldPartition/WorldPartitionRuntimeCellData.cpp:111–136` 的 `SortCompare` 依次比较源优先级、层级、格优先级与空间分值。`Engine/Private/WorldPartition/WorldPartitionSubsystem.cpp:1267–1319,1338–1364` 分开排序，先激活再加载，非服务端、非阻塞且启用限制时扣除正在加载和待加载数量。`Engine/Private/WorldPartition/WorldPartitionStreamingPolicy.cpp:931–991` 已加载转激活不占新加载名额。`Core/Private/FileCache/FileCache.cpp:394–415,440–453,742–749` 的 `AcquireAndLockSlot` 只驱逐未锁槽，最后一次释放才归还槽，槽不足时允许绕过缓存。这两种限制都不保证世界字节峰值。

- Maho `WorldPartition/Private/StreamingStateMachine.cpp:481–504,636–646,663–684` 遍历登记，加载按距离、优先级、键排序后截取数量。需用“远处高优先级与近处低优先级争一个名额”锁定新契约，建议先按项目优先级，再按有限三维距离和完整稳定键决胜。用 03 查询候选与已有在途、驻留集合求差，传送后也能回收旧区。候选 C 全排序 O(C log(C+1))，暂存 O(C)。仅前 K 个且成本相同时可对照有界堆 O(C log(K+1))、O(K) 选取空间。字节成本不同时须明确队首不适配时的处理和饥饿风险。
- 准入前对唯一资源核算新增预留。分列在途预留、解码暂存、待提交、驻留、旧读者保留及队列容量，按实际所有权转账避免重复计费。源文件大小不能代表解码上界。无可靠上界须按受限分块申请或拒绝。被共享依赖、旧读者或未保存状态占用的数据不可强驱逐。超大单项显式拒绝，可恢复压力推迟并限制积压，取消后仍占用的工作待实际释放才还账。比较立即回收与有预算的滞留，测同轨迹回收延迟和重复加载。

## 09　保存增量

UE `Engine/Private/GameplayStatics.cpp:2364–2377,2396–2418` 的 `AsyncSaveGameToSlot` 先写头并序列化对象，再异步写字节。`Net/Core/Classes/Net/Serialization/FastArraySerializer.h:431–456,886–967,1407–1449` 的网络增量按条目标识和版本识别新增、变更和删除。集合版本未变可跳过，变化后仍可能遍历整表。这里只借鉴版本和删除记录，存档耐久性需另证。

Maho `GameWorld/Private/GameWorldModule.cpp:644–656,729–756` 保存扫描全部块，替换加载先清空再逐项创建。`ECS/Public/ECS/EntityPublication.h:33–69` 的发布窗口有借用期限，列写意图可能涵盖多行，销毁后已无法靠活实体反查 GUID。

- 建议独立存档消费者在受保护阶段按逻辑 GUID 收集候选，销毁前记录删除，卸载只转移脏状态。核对规范值后按 GUID 有序写入基线标识、版本、变更和删除。保留未驻留对象的覆盖数据。日志丢段时从完整逻辑目录及脏状态重建，缺少依据须拒绝推进。不可从当前驻留集推断删除。
- 固定保存上界，异步写新批次，校验成功并可靠切换清单后仅确认该上界，期间新写入继续保留。恢复先在隔离状态校验基线、版本、长度、校验和、引用和层级，成功才发布。注入截断、错基线、写失败和保存中再次修改，核对上个可恢复版本与运行世界不变，再逐步比较恢复后的状态和有序事件。
- 若访问候选行 R、唯一脏对象 D、编码字节 B，在散列均摊与定长比较下约 O(R+D log(D+1)+B) 工作、O(D+B) 暂存，另计身份查找和变长比较。全量重建、增量链重放与合并峰值单列。

## 10c.2　世界唤醒与休眠

UE `Engine/Private/TickTaskManager.cpp:2384–2406` 的 `SetTickFunctionEnable` 在切换时移出再加入调度集合。`Engine/Private/Components/PrimitiveComponent.cpp:4367–4438` 的 `UpdateOverlapsImpl` 去掉前后共有项，再通知离开和进入。`Engine/Private/TimerManager.cpp:693–706,730–750,997–1032` 可按对象清理，堆顶按需移除已取消项并取出到期项。延迟删除会留住远期取消记录。

Maho `ECS/Public/ECS/EntityActiveSet.h:59–76,128–171,218–222` 区分持续、按变更、休眠与排除，休眠需要显式唤醒。`ECS/Public/ECS/EntityActiveGroup.h:30–66,214–260` 适合互斥路由。跨系统重叠订阅独立选行和确认。`ECS/Public/ECS/EntityPublication.h:86–142,158–190` 分离可合并唤醒与有序事件。

建议从已提交的空间变更查询受影响的旧、新范围，对照关系差集，明确步内穿越事件。到期通知沿用固定步调度，按目标步及稳定序号决胜。卸载撤销所属任务和订阅，重验已排队身份，需持久化的事件转交逻辑对象。满队列保留上游输入或拒绝，失败消费者重试同一批。已排序关系差集 O(旧项+新项)，另计查询和排序。若用调度堆，T 项占 O(T)，弹出 P 项含失效项需 O(P log(T+1))。测休眠空步、同时到期、慢消费者、卸载后同槽重生及取消记录峰值。

## 11　跨格迁移

UE `Engine/Private/WorldPartition/WorldPartitionStreamingGeneration.cpp:1760–1797` 在生成期按 GUID 引用聚簇并校验格网等约束。`NavigationSystem/Private/NavigationOctree.cpp:325–330,353–366` 的 `UpdateNode` 复制、移除、更新包围盒再插入，按稳定来源句柄更新树内位置。两处分别说明依赖闭包与索引位置可变，均未提供跨系统原子提交。

Maho `GameWorld/Public/GameWorld/WorldObjects.h:195–235,301–329,356–409` 有层级预验及销毁后子项保留世界变换的语义。`GameWorld/Public/GameWorld/SimulationSpatial.h:35–90` 支持整体替换和同键更新。03 候选 `WorldPartition/Public/WorldPartition/SparsePartition.h:167–204` 的 `Update` 移动单条登记，目标键已占用会拒绝。对象移入已登记格只应改变成员关系。

建议按稳定身份去重迁移命令，展开子树与强依赖，弱引用按 GUID 延迟解析。预验目标驻留、父链、冲突、销毁、变更日志和旧读者容量。父先子后暂存变换，统一发布归属、身份、索引、存档脏项与唤醒。失败保留原修订。参照 `GameWorld/Public/GameWorld/WorldObservation.h:169–214` 的不可变快照和占用返回 `Busy`，旧视图持有资源至释放，不能借用 ECS 行地址。闭包 H 个对象、L 条边的遍历均摊 O(H+L)，另计目录、排序、索引写入和旧版保留。测双向交换、目标未加载、链式引用、父子同时移动与销毁、旧读者阻塞及代际复用。

## 12b　独立压力对照

UE `Engine/Private/Tests/WorldPartition/WorldPartitionStaticSpatialIndexTests.cpp:33–57,177–227` 的 `PerformTests` 以列表查询作参照，比较排序后的汇总结果、吞吐和分配空间。Maho 应逐查询、逐步核对，避免不同查询的错误相互抵消。

- 保存种子、输入轨迹、预算、失败注入和完成排列。以同步串行、全量重建、逐项穷举为参照。规模从万到百万，固定活跃数和固定活跃比例分别测，交叉改变高度分层、密集重叠、空域传送、共享扇入、冷热往返、全量写入及旧读者寿命。全重叠单次输出可达 O(N)，全对关系可达 O(N²)，单列输出和队列过载。
- 同一 CPU 构建交错重复，分开冷启动、预热、稳态和恢复。记录候选与实访、任务数、拒绝和陈旧数、等待和积压、回收和事件延迟、增量字节、重复读取、吞吐、均值、p99、最坏值、分配及峰值。记录统计覆盖的分配器与未测项。以上为源码依据与验收建议，尚无本批实测数据或项目预算结论。
