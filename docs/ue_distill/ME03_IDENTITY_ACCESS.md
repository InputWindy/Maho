# ME-03 · 实体寿命与列访问权限

核对 UE 5.6.1，CL 44394996。下文 UE 路径相对 `Engine/Source/Runtime/MassEntity/`，Maho 路径相对 `Plugins/World/ECS/`。源码基线 `31a60ac`。以下只讨论存储和视图契约，未测调度性能。

## 句柄的有效期

- `Public/MassEntityHandle.h:12–46` 的 `FMassEntityHandle` 用索引和序号判等。`IsValid` 仅查二者非零。`Private/MassEntityManager.cpp:1829–1841` 的 `IsEntityValid` 向所在管理器核对索引及当前序号，`IsEntityBuilt` 另查实体状态。非空、指向当前实体、已经建好是三个条件。
- `Public/MassEntityManagerStorage.h:172,223–227` 和 `Private/MassEntityManagerStorage.cpp:112–121,423–448,521–534` 展示两种发号域。单线程存储的 `AcquireOne` 从原子计数领取序号，再复用或追加索引。并发存储给槽位保留 30 位代际，领取和释放时更新。两者都要区分同一索引的先后使用者。这些代码无法证明有限位宽可永远不重复，也没有为不同管理器定义同一身份空间。
- Maho `Private/ArchetypeStorage.cpp:24–50,371–400` 中各容器独立分配索引，共用代际源。32 位计数加一回绕后将结果 0 改成 1，下一次仍会发出 1。要在保留句柄布局和跨容器区分能力的条件下避免重复，须在耗尽时拒绝创建，先于占用槽位或写入行。释放、清空、另建容器均不能重置共用计数。若代际源随模块卸载而消亡，模块之外的旧引用必须在其生命周期结束前失效。

## 声明、借用与实际可写范围

- `Public/MassRequirements.h:176–184` 的 `AddRequirement` 记录类型、在场条件和访问模式。`Private/MassRequirements.cpp:17–36` 的 `ExportRequirements` 从同一要求导出读集合和写集合。`Private/MassArchetypeData.cpp:760–805` 的 `BindEntityRequirements` 按映射绑定当前区间的列，缺失的可选列为空。
- `Public/MassExecutionContext.h:17–24,431–447` 分开只读与可写的取列接口。`GetMutableFragmentView` 通过 `checkf` 检查视图存在且已声明可写。这是断言，不能推导所有构建都有访问隔离。`Public/MassEntityView.h:18–20` 只保证临时视图在创建作用域内有效。跨结构变更应保留句柄并重新绑定。
- Maho `Public/ECS/EntityQuery.h:320–331,414–476` 在查询时登记写列，`Private/ArchetypeStorage.cpp:1016–1034` 在命中块上保守盖戳。基线 `Public/ECS/IECS.h:98–138` 却允许从未声明写入的块取得任意可写列，公开的原始回调也能取得可写指针。只读收集只需要实体和只读列。类型化块回调只需要元数据及按声明提供的列。将权限限制放在每块绑定处，可避免逐行权限检查。写戳表示可能写过整列，无法证明某行的值确有变化。
