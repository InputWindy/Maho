# ME-03　05d 同步列遍历

2026-12-15 · 基线 `b575adf` · [遍历约定](ME03_SYSTEM_KERNELS.md) · [Mass 区间执行](ue_distill/ME03_COLUMN_TRAVERSAL.md) · [块执行与调度](ue_distill/ME03_SYSTEM_TRAVERSAL.md)

## 接口与所有权

```cpp
#include <ECS/EntityColumns.h>

TEntityColumns<TWrite<FPosition>, TRead<FVelocity>> Motion(Registry.Query().WithNone<FFrozen>());
Motion.Reserve(MaxActiveRows, MaxChunks);
const bool Completed = Motion.ForEachSelected(Set.Selection(),
    [Dt](FEntityChunkInfo Info, TWriteSpan<FPosition> Positions, TReadSpan<FVelocity> Velocities)
    {
        for (std::size_t I = 0; I < Info.Count(); ++I)
        {
            Positions[I].X += Dt * Velocities[I].X;
        }
    });
```

- 每个查询计划属于一个容器，固化访问类型和查询条件。沿用 `TRead`、`TWrite`、`CChunkAccesses` 与类型化块绑定。标签只作过滤，同列原地计算只声明一次写入。需要改变 `WithChanged` 阈值时重新构建计划。
- `ForEachChunk` 处理所有匹配块。`ForEachSelected` 接收本容器的 `std::span<const FActiveEntity>`，既能接单集合，也能接共享组的一个消费者。调用方负责身份来源和借用期。按句柄重新定位，忽略输入中可能过期的位置。失效或不再匹配的身份跳过，重复身份只执行一次。物理顺序不承诺业务顺序。
- 两者都在调用线程执行，空集成功，同一计划重入返回 false。回调只收到当前连续范围的实体和对应的列切片，禁止持有到回调外。结构变动延迟提交。异常原样传播，释放执行占用，已有写入及写意图保留。调用方根据成功与否确认或取消活跃批次。
- 使用独占阶段，或在外层任务构造时调用 `DeclareClaims(Builder)`，再在任务体内收集和执行，保证读取前置写入的结果。变更过滤列也要声明读依赖。调用方另行声明外部资源，保证收集、缓存、打戳和追加日志由单一所有者串行执行。列声明本身不提供并发修改容器元数据的权限。

## 选行与发布

1. 保留可复用的定位和收集空间。稀疏输入不收集全世界的块。按原型、块、行分组，输入有序时跳过排序。空集直接结束。单块内连续行合并为最大连续区间，整块全选只回调一次。
2. 每个候选块只评估一次过滤条件，之后才允许打戳。复用原有原型匹配、变更筛选、视图构造和列访问机制。每个命中块只绑定一次列。区间遍历过程不再查实体、解析类型或分配内存。
3. `WithChanged` 保持块粒度。整块写入每列记一次 `ColumnIntent`。部分命中只为命中行的各写列记 `WriteIntent`，避免下游按整列展开。只读、无结果和已淘汰行不产生日志。写意图表示授予访问权，不保证数值发生变化。
4. 设输入为 K 行，候选 D 块，输出 M 行、R 段，类型与过滤条件固定。稀疏路径目标为有序 O(K + D + R + M)，乱序增加 O(K log K)。计入写日志的额外开销，部分块与写入行数成正比，整块与块数成正比。全量查询保留原型缓存并扫描匹配块。临时容量按输入与块数的历史高水位复用，不为每个 System 预留全世界大小的索引。

## 验收

- `World.ColumnTraversal` 核对权限、阶段依赖、身份变动、区间边界、变更发布、空集和异常恢复。
- `World.ColumnScale` 用独立参照核对未选中行，固定十个目标比较集中与跨块分布，另测全量、短尾和分段成本。稳态分配、任务与工作量作为硬条件。时间只作实测，不设跨机器门槛。05e 再单独验证数据级优化。
