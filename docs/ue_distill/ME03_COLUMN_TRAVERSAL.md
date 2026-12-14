# ME-03 · 05d 同步列遍历的源码核对

2026-12-15 · UE 5.6.1，CL 44394996。Mass 路径相对 `Engine/Source/Runtime/MassEntity/`。以下复杂度由源码推导，未计时。任务粒度另见[块遍历与任务粒度](ME03_SYSTEM_TRAVERSAL.md)。

## 选行和绑定

- `Private/MassArchetypeTypes.cpp:72–90,105–146,161–194` 的 `FMassArchetypeEntityCollection` 将同一原型的多个实体映射到存储索引，排序后可选去重。`BuildEntityRanges` 遇到块边界或行号不连续就开新区间。K 个输入索引排序通常需 O(K log K)，已排好序且无重复时构造 R 个区间只需 O(K) 时间、O(R) 输出空间。另计 O(K) 索引暂存。多次从中间删除重复项可能累计搬移 O(K²) 个索引。
- `Private/MassEntityQuery.cpp:266–315` 的 `ForEachEntityChunk` 先更新匹配原型缓存。指定集合时核对原型资格并传入区间，否则遍历匹配原型。`Private/MassArchetypeData.cpp:484–562` 的两种 `ExecuteFunction` 在块条件通过后分别按区间或整个非空块绑定并回调。同块多个不连续区间会重复绑定。该区间路径将非正长度解释为从起点到有效末尾，显式空选集必须单独处理。
- `Private/MassArchetypeData.cpp:677–689,760–806` 的 `GetRequirementsFragmentMapping` 和 `BindEntityRequirements` 将声明映射到列号，按同一起点和有效长度生成组件与实体视图。缺少预计算映射时逐声明查表。已知列号时，每次绑定 F 列为 O(F)。`Public/MassExecutionContext.h:430–447` 的 `GetFragmentView` 和 `GetMutableFragmentView` 仍按类型线性找视图，可写入口另检查读写模式。逐行重复索取全部视图可能引入每行 O(F²) 的查找。

## 权限与失效

- `Private/MassRequirements.cpp:19–36,279–285` 的 `ExportRequirements` 将声明导出为读写集合。`Private/MassProcessorDependencySolver.cpp:287–336` 的 `CanAccess` 和 `CanAccessRequirements` 检查写写、写读、读写交集。组件冲突还考虑原型是否重叠，外部子系统单独判断。仅凭两组行号不同不能放宽外部资源依赖。
- `Private/MassEntityQuery.cpp:41–60` 的 `FScopedEntityQueryContext` 在成功的查询退出时先清理执行数据，再尝试刷新延迟命令。`Private/MassExecutionContext.cpp:44–60` 的 `ClearExecutionData` 清除组件和实体视图，`FlushDeferred` 仅在允许且存在命令缓冲时要求管理器刷新。视图只借用到遍历结束。

## 可迁移到 Maho 的部分

以 `b575adf` 的 `Plugins/World/ECS/` 为基线。`Public/ECS/EntityQuery.h:354–368,406–438,473–491` 已从同一组访问声明生成列视图与写入类型。`Private/ArchetypeStorage.cpp:889–923,1038–1109` 对单实体可写访问记录 `WriteIntent`，对整块可写查询打列戳并记录 `ColumnIntent`。这些是 Maho 的发布语义，Mass 的可写视图检查不能替代它们。

- 在已取得访问权的稳定阶段，以完整身份验证当前位置与资格。迁移或尾行换位后重查。只读和空选集不登记写入。局部写入若扩大为整列通知，下游就可能按整块重新分类，需分别核对实际写入行、列戳和发布记录。结构操作延迟到视图释放后。
- K 行分布于 D 块、形成 R 个区间时，D ≤ R ≤ K。可先按块组织行号，每块绑定一次，再遍历稀疏索引、连续区间或整块有效行。已知列号且每行计算固定时，绑定与计算合计 O(DF + K)，逐区间重新绑定则为 O(RF + K)。另计身份核验、列查找、分组、排序及通知成本。稀疏暂存可按选中行与触及块预留 O(K + D)，无需按世界规模分配。全块只覆盖有效行，不能读写容量尾部。
