# Runtime 行为基线与首轮迁移边界

以 [重设计](RUNTIME_REDESIGN.md) 第 0、1 步和[验收规约](RUNTIME_REDESIGN_ACCEPTANCE.md)为准。先把可观察行为绑定到旧实现，再改变图动作的物理归属。旧实现取自 8a0ffb8，Engine、Tests、Tools 的 Git 树与 85c65c5 逐项相同。本阶段不开放动态范围、提前选择、外部效果重放或有界资源服务。

## 用旧接口判断正确性

若直接请求和图内动作各有一个相同代次的票据，先收到前者的成功，直接回调却抛出异常，则后者仍需找到原图和原动作。若第一张图已经退出，第二张图还在等待，第三张图又复用了空位，仅靠当前遍历顺序就不能区分这些归属。再考虑一个已准备完毕却遇到 Busy 的动作，另一个请求可以在它下一次尝试前取得同一输入。工厂已经成功这件事无法证明当前持有输入的访问权。

用独立的外部观察检查这些次序。下表的用例均带 Runtime. 前缀。设备由驱动控制何时回复，CPU 走真实 Core 工作线程。检查点放在确定的推进或等待边界，避免用睡眠推测任务是否完成。

| 规约 | 可执行用例 | 核对的观察 |
| --- | --- | --- |
| C1 | ComputeExecution、ComputeGraphRetirement、ComputePlanner | 首帧资格、仅设备执行与纯查询不混淆 |
| C2 | ComputeCpu、ComputeRoundTrip | 原生访问链、句柄、设置异常、执行异常、捕获销毁与收取前已完成 |
| C3 | ComputeGraphFailure、ComputeExecution、ComputeMixedRetirement | 源绑定时拒绝、已接纳工厂失败、回调异常和禁止重入 |
| C4 | ComputePlanner、ComputePlannerOracle、ComputePortMapping、ComputeGraphFailure | 搜索、预算、端口去重、回溯、实际副本与失败零输出 |
| C5 | ComputeRetirement、ComputeGraphRetirement、ComputeRoundTrip | 旧代或旧序号不得退休新工作，撤销不覆盖真实故障 |
| C6 | ComputeGraphRetirement、ComputeGraphFailure、ComputePreparedRetry | 跨图设备输入、已准备动作的再次尝试及直通目标的互斥 |
| C7 | ComputeFairness、ComputeExecution | 满槽时同步转换、三图竞争、等待顺序和有界推进 |
| C8 | ComputeGraphRetirement、ComputeRoundTrip | 可重试的拒绝、排空无法推进、已接纳但仍未退出的访问 |
| C9 | ComputeMixedRetirement、ComputeLifecycle、ComputeGraphRetirement | 物理和图回调观察到的计数、发布任务、关闭后合法内部后继 |
| C10 | PluginLifecycle、ComputeLifecycle、ComputeRetirement、ComputeHistory | 回滚、注销和换代、捕获析构、读者仍持有的快照 |
| C11 | ComputeHistory、ComputeIncremental、ComputeProfile | 确认、跳过、背压、复用证明和测量作用域 |

这张表给出入口和覆盖范围。CPU 可以在 AddTask 返回前完成，公共接口无法强制这个内部交错。等待 CPU 完成后再收取，能确定检验的是提前完成时没有提前交付。测试中的有限 Pending 也无法证明故障设备永远会回复。外部持有者在卸载前归还插件对象仍是调用方义务。B1 至 B12 的新增能力仍按规约单独验收。

## 改动前锁定第 1 步的判据

[登记与关闭](ue_distill/TASK_COMPLETION_UE56.md)给出登记先于对外可完成、执行体与调度状态分离的依据。[重复执行](ue_distill/RUNTIME_SCHEDULING_UE56.md)给出稳定拓扑索引与可变实例分离的依据。这里仅替换图内部每动作的完成函数。

- 一个稳定的物理槽在任何时刻只服务一个归属。直接提交存用户完成函数，图内动作存稳定实例引用和动作索引。存活实例不能因图遍历顺序变化而移动或在未退休时销毁。归属先于可观察的异步回报建立。拒绝须解除预留。
- 驱动收取时先核对物理票据，错票保留原槽。图内结算还要验证动作范围和节点的完整物理票据。外部迟到允许忽略，内部归属破坏须在释放资源前暴露。执行体只能发布结果，不能自行操作实例。保留直接回调的异常隔离与原有析构时机。
- 同步转换没有物理票据。它仍在驱动上直接推进。不得改变轮询顺序、取消优先级、访问登记、规划、图容量、工作线程策略或公共接口。

旧实现的图回调捕获实例指针和索引，能够放进 [TUniqueFunction 的内联空间](../Engine/Core/Public/Core/Base/UniqueFunction.h)。因此没有依据预测每个节点少一次堆分配。检验对象是内部归属能否核对、每次派发和退休是否还要构造及调用通用回调，以及相应的端到端代价。按规约第 4 节进行整矩阵、独立长测与长期内存比较。分别报告结构变化和实测收益，不能仅凭移除一个间接调用宣称加速。

## 旧实现实测

三配置串行干净构建，Release、Debug 各 21/21，无失败、跳过或禁用。各自新增 3 项，旧 18 项及断言保留。Shipping 仅 Core 和 Runtime 两库。三配置编译零警告、零错误，导入清单通过。另在两种测试配置各独立启动 48 次，三个新用例各 12 次，其他十二个重点用例各一次。两项守卫另行核对退出码。混合退休用例故意让直接回调抛出异常，每次恰有一条相应诊断，后续四次交付按预期到达。

本机记录在 Saved/Build/R4Contracts 与 Saved/R4/NativeA/checks.json。重建版和存档版的文件哈希不同。对照用的 Runtime、Core 和基准与重建版各自的 PE 代码段哈希相同。旧压力宿主仅用于兼容压测，新断言在同期宿主独立运行。本次只改测试和文档，不计为优化轮次。
