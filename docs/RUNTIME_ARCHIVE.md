# 统一异构计算架构研究归档

**2026-12-16 挂起。** 本分支保留独立实验，最后一次经过构建和压测的代码为 `3175d2e`。不推进下一阶段，不向主线合入，不接入应用。游戏开发继续沿用 TaskGraph 与 RDG。各历史报告中的后续建议仅记录当时的判断。

## 结论与边界

- 微小任务在高线程数下变慢，直接走 Core 也能复现。空闲线程反复探测队列以及唤醒通知增加了派发成本。缩短空转在部分宽图上有效，也会拖慢串行链。没有把诊断用的等待策略带入交付代码。见[派发归因](DISPATCH_ATTRIBUTION.md)。
- 图宿主要处理规划、参数准备、提交、轮询和退休。各段工作可能重叠，不能用独立路径的 P50 相减来分摊成本。前两轮减少了规划分配和端口复制。后两轮加强了退休时的归属核验并收回额外固定内存，未证实普遍提速。
- 设备提交返回时，设备仍可能访问数据。取消意图、实际访问结束和结果交付必须分别处理。这条约束可单独用于审查跨域同步，无需先完成统一架构。
- 验证使用真实 CPU 与可控异步后端。没有测量真实 GPU、RDG 或游戏帧时间。现有证据不足以量化应用收益。

## 如何读这条分支

`codex/runtime-isolated` 是独立根历史。`fbf5400` 从当时的工作副本抽出 Core 和 Runtime，已经包含主线尚未提交的计算图升级。复核第一轮时必须使用该根提交。同一时期的 `master` 无法替代它。自独立基线到归档版本，Core 和 Runtime 公共头文件未变。

| 轮次 | 对照与交付 | 实验结论 |
| --- | --- | --- |
| [第一轮](RUNTIME_BENCHMARK.md) | `fbf5400` → `6079b07` | 减少规划分配，优先重试等待提交。完整图 P50 在 320 对中胜出 298 对。 |
| [第二轮](RUNTIME_R2.md) | `6079b07` → `85c65c5` | 提交时复用端口数组，完整图胜出 221/320。只读规划仍有退化。 |
| [第三轮](RUNTIME_R3.md) | 保留 `85c65c5`，报告 `d363b60` | 三方复测中宽图只读规划仅胜 1/12，撤回候选。 |
| [第四轮](RUNTIME_R4.md) | 第二轮存档 → `59585f1`，报告 `99d1511` | 在解除访问前校验物理票据与图动作归属。完整图胜出 155/320，额外占用每槽 8 字节。 |
| [第五轮](RUNTIME_R5.md) | `59585f1` → `3175d2e` | 28 对容量实验均收回每槽 8 字节。完整图胜出 156/320，短任务和长尾仍有代价。 |

完整图胜出按同一负载下配对进程的 P50 计算。第四、五轮的[累计复测](results/r5/cumulative/)直接比较改造前与第五轮。4 线程、容量 64 时，宽图与串行链各胜 11/24，配对改善中位数分别为 −1.56% 和 −0.99%。第五轮 Release 和 Debug 各通过 21/21 项，Shipping 仅构建 Core 和 Runtime。

## 设计与实施进度

1. [同步反例](TASK_SYNC_REVIEW.md)和[调度研究](TASK_SCHEDULING_RESEARCH.md)讨论了异步完成、可见性与进展。[四元组边界](TASK_MODEL_COMPLETENESS.md)和[形式模型](TASK_MODEL_FORMAL_METHODS.md)给出表达能力与反例。
2. [从计算行为推导模型](MAHO_SCHEDULING_MODEL.md)区分单项任务、组合关系和外部效果。[目标设计](RUNTIME_REDESIGN.md)第 8 节列出五步实施顺序，[验收规约](RUNTIME_REDESIGN_ACCEPTANCE.md)给出各步判据。
3. 第 0 步在 `456a0d0` 固化[行为基线](RUNTIME_BEHAVIOR.md)。第 1 步在第四、五轮落实归属核验和内存调整。第 2 至 4 步仍停留在设计阶段，包括归并驱动职责、显式复用计划，以及扩展范围、选择和交付语义。
4. 实现依据包括 [UE 5.6 调度](ue_distill/RUNTIME_SCHEDULING_UE56.md)、[派发](ue_distill/RUNTIME_DISPATCH_UE56.md)、[任务完成](ue_distill/TASK_COMPLETION_UE56.md)、[独立调度实验设计](SCHEDULING_DESIGN.md)和[派发归因设计](DISPATCH_DESIGN.md)。

## 数据留存与复核

仓库包含[构建与运行说明](../README.md)、[计时工具](../Tools/CompareRuntime.py)、[压力工具](../Tools/ComparePressure.py)和[逐轮汇总及清单](results/)。复测按各轮报告选择基线、候选、同版宿主与新输出目录。旧压力宿主的对照结果和新增行为用例分开看。

原始证据包、构建产物和日志仅在本机留存。以下为归档时核对的 SHA-256。第一轮的 AB 压缩包包含持续提交数据，另保留早期 Evidence 包。第三轮未采用的候选差分保存在该轮证据包内。

| 本机相对路径 | SHA-256 |
| --- | --- |
| `Saved/Independent/Runtime-AB.zip` | `007cfb245eee1dc1fee14470c32b8e4730baa1e93d1ce51beeedef1459a1cca6` |
| `Saved/Independent/Runtime-Evidence.zip` | `36210a7b85f40397b33ff64a92a265a369c1760c160ccbfc0117eae831e577a7` |
| `Saved/R2/Runtime-R2.zip` | `c2203e64655228c60b7d77158a1b5770746b984aa5ca89446462adba4db9f083` |
| `Saved/R3/Runtime-R3.zip` | `26b0595e6923e0ea7e127b4501bd9cb62aca68ee6decd430a1721e1c5d88240c` |
| `Saved/R4/Runtime-R4.zip` | `ea391e9816db8aeee740676206ab60f403a7d737c5c9df7518e6abd3a8a1c327` |
| `Saved/R5/Runtime-R5.zip` | `da2e9aa5cac0fbcea97b14dda757500dc2c5b839587bf1312c805a9535999ac4` |
