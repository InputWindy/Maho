# ME-05 10a　调度、分帧准备与场景发布

[调度依据](ue_distill/ME05_SCHEDULING.md) · [时间轮](ME05_SCHEDULE.md) · [准备队列](ME05_BUDGET.md) · [固定步](ME04_SCENE_STEP.md) · [局部域](ME05_DOMAINS.md)

## 独占提交

`FScheduledSceneStep3d` 组合一个场景固定步驱动、一套时间轮和一个准备队列。三者借用期跨越整个组合驱动寿命。场景时钟是唯一时钟。宿主在步间请求步数、更新频率、排事件和准备私有结果。调用只在提交线程进行。若未完成本步发布，不得启动下一步或让其他消费者读未发布的行。

组合按队列最早目标步核对修订和进度。匹配的组冻结后，时间轮才准备下一步。结构验证成功后调用游戏写者推进到期组，随后交付本步全局有序事件，再由已有 Core 执行器运行世界系统。场景发布成功后才确认时间轮并消耗准备结果。

场景拒绝预验时撤销本轮选择，整步可重试。写者失败后停止。写入成功但发布失败时保留时间轮选择、已接受的票据副本以及场景修复阶段，只允许原步修复，不重复提交写者、事件、结构指令或系统。

## 调用顺序

```cpp
FScheduledSceneStep3d Driver(Scene, Schedule, Queue);
const auto Result = Driver.Advance(Host, Step, Current, Write, Deliver, Input);
```

- Scene 是 `FSceneStep3d`，由宿主预先请求或累积步数。Host 来自其绑定的 `FTaskSystem::Advance`，Step 是已完成步加一。Schedule 是 `FSimulationSchedule`，必须对齐已完成步。Queue 是 `FPreparationQueue`。使用同一驱动直到本步成功或停止。禁止其他路径直接调用底层 Advance、RetryPublication、Prepare、Abort、Acknowledge 和队列发布。
- 准备输入时按帧调用 Pump，按票据用 Inspect 读取进度。不要提前调用 Check 冻结未来步，否则该步之前的空步也无法推进。误封后在接受写入前调用 Reopen，参数是误封的步号。PublishStep 即使在空步也借用队列，拒绝重入，并在成功后更新发布水位。空步不扫描未来作业。
- Current 对当前队列中的每张本步票据核对不可变输入版本。项目从相同暂存区构造完整的 `FSceneInput3d`，空步可省略。若队列尚未就绪，驱动不会读取声明。项目负责暂存与票据对应，并保持数据在结构提交期间有效。
- Write 接收 `std::span<const FScheduleDue>` 和 `std::span<const FPreparationTicket>`。按自身 LastStep 和 TargetStep 用 ForEachInterval 推进。Deliver 接收 `std::span<const FScheduleEvent>`，按 Order 应用事件。两个回调都返回 bool，成功路径各调用一次，允许空跨度。仅在调用期间借用数据，禁止保留行地址、未汇合工作和回调视图。游戏写者返回前须完成其任务，之后再运行注册的世界系统。
- 仅有 Committed 才可发布给外部读者。若还使用局部坐标域，须先更新所有受影响域并检查成功。组合本身不发布跨 Registry 的事务，也不撤销项目写入。

## 返回与恢复

`FScheduledSceneResult3d.Status` 是组合结果。`Scene` 保留底层场景诊断，未进入场景时为 NoStep。`Preparation` 表示队列本次发布结果，若已进入队列的提交回调但被时间轮或场景拒绝，则为 Failed，具体原因看组合结果和 Scene。

| 状态 | 处理 |
| --- | --- |
| NoStep、WrongStep、Busy | 核对时钟、目标步和调用位置。空闲时调用修复也返回 Busy。 |
| Waiting | 任务未完成，保留原步并继续准备。时间轮尚未准备。 |
| PreparationRejected | 队列次序错误、冻结冲突、输入失效、版本回调抛出或暂存票据分配失败。处理后在原步重试。失效票据要在接受写入前显式解冻、撤销、重建。 |
| ScheduleRejected | 排查时钟未对齐、已有外部准备、超出容量或周期越界。未消费事件。 |
| SceneRejected | 尚未接受写入。撤回选择并保留待办。修正帧、场景命令或流送输入后重试原步。 |
| Repair | 在独占阶段修复 ECS 行，再调用 `Driver.RetryPublication(Step)`。重复失败仍然保留原选择，调用 Advance 不重跑。 |
| Halted | 写者失败、写后异常、跨步篡改或发布状态不一致。放弃当前驱动和未发布世界，不能以重试当作回滚。 |
| Committed | 时钟、时间轮与队列均已确认该步。 |

相同的 WrongRegistry、WrongStep 或 JournalFailed 可能出现在不同阶段，驱动读场景的 IsRepairing 与 IsHalted 判定恢复路径。写后至修复完成期间，禁止更改已接受的输入、替换底层驱动、解除冻结或篡改时间轮。修复入口不重查已变化的实时版本。它比对完整的票据序列并使用场景中已经接受的世界状态。后续作业可在独占调用之间继续私有准备，不能修改本步快照。

## 成本

队列按步排序。空步只读队首，驱动不为其分配。K 张本步票据在进入场景前复制到驱动私有数组，修复时按完整身份逐项比较。额外时间和空间为 O(K)，峰值容量复用，首次或扩大峰值可能分配。时间轮、队列内部移除、ECS 结构操作、Core 任务和目录发布另计。
## CPU 回放

[长期测试](../Tests/Private/ScheduleIntegrationTests.cpp) 以真实 GameWorld、ECS、Core 执行器运行 16 步，周期 4 与 8 的两组分别按固定步和最大 3 步的子间隔推进。第 3 步按全局顺序交付 4 条事件，含重复载荷。第 6 步提前唤醒，第 7 步事件切断长间隔，第 8 步同时命中周期和事件。每步世界系统提交两个独立读取任务，逐项比较 ECS 结果与独立标量计算，另比对整段事件序列。

两份分帧作业生成 257 条场景声明，第 3 步同批进入锚点在 X=10,000 m 的局部域。另有一个第 1 步进入的标记代理。第 9 步移动首个远山代理。每步切换观察原点，核对目录修订、全部绝对代理盒位置和身份以及局部射线命中。故障组在第 1、3 步分别破坏代理资源引用，模拟空组和有作业组的发布失败。通过修复原行重试，写入次数、事件数量、系统任务次数和发布前后的时钟均有断言。

测试也覆盖空步保护、未来步误封、过期修订、版本检查异常、时间轮过载、非法声明、错误宿主帧、写者抛错、重入、修复错步、修复多次失败，以及相同 WrongRegistry 在预验、写入、发布三阶段的不同处理。

MSVC x64 Release 一次实测如下。校验值由每步两组的成功步、累计位移、速度、代理数、累计事件数和全部有序事件通过现有 FEntityGuid 哈希计算。测试同时比较原始记录，不依赖哈希相等判断一致性。

| Core 工作者 | 注册、入队 | 帧预算 | 等待次数 | 修复步数 | 事件数 | 校验值 |
| ---: | --- | ---: | ---: | ---: | ---: | --- |
| 1 | 正序 | 7 | 37 | 0 | 6 | `e627b32b996cae47` |
| 4 | 逆序 | 1024 | 1 | 2 | 6 | `e627b32b996cae47` |

本例 CTest 单进程约 0.07 s，包含两次运行时启动与退出。该时间只用于功能复验，未单独测量驱动耗时、分配或硬件计数器。

```powershell
cmake --build build/runtime --config Release --target MahoEngineContractTests --parallel 4
ctest --test-dir build/runtime -C Release -R '^World[.]ScheduleIntegration$' --no-tests=error -V
```
