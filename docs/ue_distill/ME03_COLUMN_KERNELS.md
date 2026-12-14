# ME-03 · 05e 乱序分组与列计算的源码核对

2026-12-15 · UE 5.6.1，CL 44394996。路径相对 UE 的 `Engine/`。以下区分源码机制与在 [05d 选行约定](../ME03_COLUMN_TRAVERSAL.md)下的推导，未据此指定性能阈值。

## 从位置到区间

- `Source/Runtime/MassEntity/Private/MassArchetypeTypes.cpp:72–106,127–146,161–194` 的 `FMassArchetypeEntityCollection` 在单个原型内收集有效索引、排序、可选去重，按块边界和不连续处切段。Maho 应先按完整身份定位，再比较原型、块、行三个字段。若输入 K 项，比较排序 O(K log K)，有序时只需 O(K) 检查与压缩。线性去重可免去从中间反复删除的搬移。
- `Source/Runtime/Core/Public/Containers/BitArray.h:1915–1954,1997–2035` 的 `TConstSetBitIterator` 跳过零字，逐次取最低有效位，限制末字的有效范围。可在触及的 D 块内各自按行置位，天然合并重复。每块最多 B 行、每字 W 位时，置位与按字枚举需 O(K + D⌈B/W⌉) 时间和 O(D⌈B/W⌉) 个字，另计块查找及排序。若用散列定位并比较排序块键，平均另计 O(K + D log D)，碰撞会放大成本。许多块各命中一行时要计入清零和空字扫描。
- `Source/Runtime/Core/Public/Templates/Sorting.h:434–508,559–611` 的 `RadixSort32` 和 `RadixSort64` 同一轮统计各段直方图，再求各桶起点。32 位版按低到高 10、11、11 位做稳定散布，计数表有 5,120 个元素。可借用计数和前缀和机制。跨度 U 较小的单键计数分桶需 O(K + U) 时间和暂存，稀疏大键域不宜按最大编号开表。每趟 H 桶、共 P 趟的基数排序需 O(P(K + H)) 时间，复用单趟表及交替缓冲需 O(K + H) 暂存。保留完整字段位宽，稳定地先行、再块、再原型，常量数位可跳过。对小集合应比较清表与搬运代价。

## 单精度列计算

- `Plugins/Runtime/MassGameplay/Source/MassMovement/Private/MassMovementProcessors.cpp:77–96,110–115` 的 `UMassApplyMovementProcessor::Execute` 在块外确定时间步、在块内取得各视图，逐个处理位置。该例给出访问结构，不能从向量类型推断跨行 SIMD。
- `Source/Runtime/SignalProcessing/Private/FloatArrayMath.cpp:1210–1233` 的 `ArrayMultiplyAddInPlace` 检查等长，再做单精度缩放累加。相邻的 `ArrayLerpAddInPlace` 在 1253–1285 行展示按完整向量处理前缀、标量收尾。只复用分段原则，常量步长直接使用同一个乘数。每次只访问当前区间，长度为零不解引用。
- `Source/Runtime/Core/Public/Math/UnrealMathSSE.h:553–556,766–769,1411–1418` 使用未对齐装载和存储，乘加可根据目标采用融合指令或分开计算。切片起点可能破坏块对齐。融合与分步舍入会有差异，须核对目标指令和独立标量参照，不能默认回放一致。

位置列原地更新且速度列独立时，每段 M 行、向量宽 V，最多有 ⌊M/V⌋ 个完整向量和 M mod V 个尾元素。部分重叠可能引入跨行依赖，应在写入前拒绝或按明确定义的标量顺序计算。分别核对错位、短尾、区间外哨兵与写入记录。比较索引循环与无执行策略的 `std::transform` 时应固定同一输入、分组和发布条件，同时报告内层和整步成本。
