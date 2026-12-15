# ME-04　流送的预留与发布

[固定步管理](ME04_DYNAMIC_SCENE.md) · [UE 5.6 源码依据](ue_distill/ME04_DYNAMIC_SCENE.md) · [原有流送预算](ME03_STREAMING.md)

UE 的 `WorldPartitionStreamingPolicy.cpp:289–312,722–780` 在消费异步结果时重新核对目标，`LevelStreaming.cpp:1784–1800,1888–1910` 的 `AsyncLevelLoadComplete` 区分加载完成、显示、取消与失败。Maho 在固定步驱动线程上将同一批票据的预验和驻留发布分开，使解码、实体和代理准备期间仍可查询上一修订。

## 使用顺序

单个写者持有 `FWorldStreaming3d`，其寿命覆盖 `FPublication`。池和源代码须覆盖流送器。预留对象默认空，禁止复制和移动。所有预留操作与流送器的写入在同一线程串行执行。跨线程的已发布读者继续使用 `Acquire`。

1. `HasRequest()` 表示有活动批次，包含零目标的卸载请求和已预留的批次。用空对象调用 `PrepareCommit(Step, Out)`。无活动请求返回 `Idle`，步号不符返回 `WrongStep`。准备会收件和补发，绝不等待工作线程完成。遇到 `Pending` 可稍后再试，遇到 `BlockedByReaders` 需释放旧读者。源失败返回 `SourceFailed` 并撤销请求，调用方显式重发。取消后的迟到工作仍可由 `Pump()` 收尾。
2. 仅 `Ready` 建立预留，此时 `bool(Out)` 为真。按 XYZ 顺序读取 `Out.Changes()`，`Before.Request` 或 `After.Request` 为零表示对应侧缺席。`Out.Preview(Key)` 借用将要驻留的不可变载荷，覆盖新增、换版、继续使用和预算允许的滞留项。卸载、未命中和空对象均返回空指针。预览不增加引用计数，不允许保存指针或字节视图到预留结束后。旧 `GetChanges()`、驻留、分区、修订及读者账目仍按先前发布状态查询。
3. 预留期间，替换请求、再次准备和直接调用流送器的 `Commit(Step)` 均返回 `Invalid`，`Cancel()` 无效。被其他流送器占用的输出对象也会被拒绝。若预验拒绝，`Out.Reset()` 或析构释放独占权，保留计划和已备字节，可原步重试。确需丢弃计划时，先释放预留再取消。
4. 代理发布成功后，在同一独占阶段调用 `Out.Commit()`。逐项转移旧读者和新驻留预算，更新分区，刷新最后需求步，交换驻留数组和变更列表，最后推进流送修订。无变更也推进一次。提交和放弃都会清空预留对象，并使此前的预览和变更借用失效。空对象上的两种操作均无效。旧的 `Commit(Step)` 复用同一准备和发布流程，无活动请求时保留 `WrongStep` 语义。

## 数据与成本

设总登记 N、旧驻留 R、计划 P、变更 C、分区树高 H。收件和补发沿用三维流送成本。准备按指针数组遍历旧驻留与计划，核对票据和分区修订余量，排序变更，用时 O(R + P + C log(C+1))。预览按键查表，单次 O(log(N+1))。放弃 O(1)。发布用时 O(P + C × (log(N+1) + H))，另计旧读者账本的互斥等待与实际释放。提交不分配内存，也不等待源任务。

计划、双缓冲驻留指针与变更记录沿用原有高水位容量，总空间 O(R + P + C)，按跨批峰值计。准备阶段可扩容，分配异常发生在取得预留之前。新增状态仅流送器和预留对象各一根指针。外部读者持有旧载荷时，发布将其从驻留转入读者账本，直到最后一次释放实际字节后归还额度。预览期间不创建跨期所有权。

## Release 实测

`World.StreamPublication` 检查异步未就绪、短读、预留冲突、放弃后重试、取消重发、换版与卸载并存、旧读者阻塞及滞留到期。每次关键提交前后用 `FMemory::CaptureSnapshot()` 核对分配计数。

两个工作线程从内存加载两组各 32 格，每格 4 字节。交替选中两组，预热三步后测量 128 步，每步换入 32 格并卸载 32 格。下表为五次独立进程的单步均值，单位微秒。计时从 `Wait()` 成功后开始，排除规划和读取。

| 阶段 | 中位数 | 范围 |
|---|---:|---:|
| 准备并排序 64 条变更 | 1.723 | 1.550–2.041 |
| 预览 64 个键并核对结果 | 1.354 | 1.289–1.409 |
| 提交并归还旧载荷 | 9.240 | 7.786–9.923 |

五次运行的计量窗口内，准备至发布合计均为零次分配。x64 预留对象占 8 字节，每条变更记录占 152 字节，载荷峰值 256 字节。峰值只计流送字节预算，不含容器和任务。未测磁盘、硬件缓存和跨线程账本竞争的尾延迟。

```powershell
cmake --preset runtime
cmake --build build/runtime --config Release --target MahoEngineContractTests
ctest --preset runtime-release -R '^World\.(StreamPublication|Streaming3d|StreamingBudget|StreamingScale|SpatialScale|Migration)$' --repeat until-fail:5 --no-tests=error -V
```
