# ME03 · 实体数据与空间同步

核对 UE 5.6.1，CL 44394996。下文 Mass 路径相对 `Engine/Source/Runtime/MassEntity/`，其他 UE 文件从 `Engine/` 起算。复杂度是按代码推导的工作量，未计时。

## 句柄能跨步，组件地址只在访问期间有效

- `Public/MassEntityHandle.h:12–50` 的 `FMassEntityHandle` 按索引和序号判等，`IsValid` 只看两者非零。单线程存储 `Private/MassEntityManagerStorage.cpp:112–121` 复用槽时重新取序号。`Private/MassEntityManager.cpp:1829–1846` 检查索引范围、序号和创建状态，`Public/MassEntityManager.h:497–515` 的 `IsEntityActive` 还排除了仅预留的槽。句柄没有世界标识，跨步访问须在原管理器重新验证，跨世界或重载另用稳定身份。
- `Public/MassEntityView.h:18–20` 明示视图仅在创建作用域内有效。`Private/MassArchetypeData.cpp:286–319,462–481,642–671` 展示尾行补洞、迁移到新原型及压缩。即使目标实体还活着，删除另一个实体也会使旧行地址失效。`Internal/MassArchetypeData.h:204–207` 的顺序版本记录此类变化。跨步仅留句柄，进入受保护的访问阶段后重新取列或行，结构写入前结束借用。

## 原型匹配、列绑定与结构变更

`Private/MassEntityQuery.cpp:119–200,271–313` 的 `CacheArchetypes` 按版本补充匹配原型和列映射，管理器或查询要求变化时重置。`Private/MassArchetypeData.cpp:540–558,760–805` 逐块绑定实体和各列的连续范围，缺失的可选列给空视图。缓存命中后，遍历 A 个原型、C 个块，给 B 个通过条件的块绑定 F 列，再按行做固定工作，约 O(A + C + BF + N)，N 为访问行数。列映射约 O(AF)，不含首次匹配、共享片段和并行调度。

`Private/MassEntityManager.cpp:22–23` 对处理中调用同步接口设检查。`Public/MassExecutionContext.h:280` 可取延迟命令缓冲。`Private/MassCommandBuffer.cpp:109–135,147–188,210` 按操作组稳定排序并在相关删除操作前释放观察锁。该排序不保证全局提交先后。Maho 应保留 `Plugins/World/ECS/Public/ECS/IECS.h:243` 已约定的槽号及槽内记录顺序。

## 分配时找有空位的块

`Private/MassArchetypeData.cpp:194–264` 的 `GetOrAddChunk` 从头顺扫，优先第一个未满、非空且共享值匹配的块，然后回收记下的首个空块，最后追加。223–224 行提出可缓存首个可用块。固定共享值比较成本时单次最坏 O(C)，额外空间 O(1)。从空开始连续逐个插入 N 行、每块容量 K，无删除且共享值相同，累计探测 O(N + N²/K)。批量路径（1112–1137、1271–1329）从上次块号续扫，要求共享值匹配，按可用连续区间填入，固定列布局下扫描和写入共 O(C + N)。

Maho `Plugins/World/ECS/Private/ArchetypeStorage.cpp:309–326,411–447,956–977` 当前取最小可用块号并按块号遍历，删除会交换行。两者都不能据此推导稳定的实体遍历顺序。若要保持当前选块行为，可按原型维护分级空位位图，新增、满块、删除、迁移和清空同步维护。机器字宽 W，存储 O(⌈C/W⌉) 个字，查找和更新至多 O(1 + log_W C) 层。后进先出栈会改变选块顺序。对照顺扫记录实际探测次数、填充率和维护开销。

## 空间同步的粒度

- `Engine/Plugins/AI/MassAI/Source/MassNavigation/Private/MassNavigationProcessors.cpp:159–239,253–298` 在移动之后按标签分别入格、移动、离格，保留旧格位置，并观察格位置片段的移除。更新仍遍历全部符合要求的实体。`Engine/Source/Runtime/AIModule/Public/HierarchicalHashGrid2D.h:324–338` 仅格位置改变才移除再加入。这是二维候选优化，格内位移仍会改变三维精确几何。
- `Internal/MassArchetypeData.h:84–117,130–133` 的块序号在增减行及回收时更新。`Public/MassExecutionContext.h:431–446` 返回直接访问列的视图，不能据此检测每次位置写入。Maho 同一 `ArchetypeStorage.cpp:788–811,965–997` 的写版本覆盖整块的一列，匹配写查询也会打标。筛出的块仍需逐行判定，删除信息还要单独保留。
- 可借鉴 Chaos 的显式变化队列。`Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/PBDRigidsEvolution.h:495–497,547–561,848–864` 按唯一索引合并更新，删除时撤销内部待更新项并安排异步删除。同模块 `Private/Chaos/PBDRigidsEvolution.cpp:673–701` 应用队列、同步时间戳并处理延后释放。Maho 可按完整世代句柄和部件合并写入，删除保留旧空间键，提交时统一发布世界与索引修订。D 个不同的变化项至少需 O(D) 的记录处理，另计发现变化、去重与更新索引，未经追踪的写入会破坏增量正确性。

## 世界分区查询要覆盖实际包围盒

UE `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionEditorSpatialHash.cpp:145–167,302–323,354–398` 将对象挂入所选层的各相交格，查询先与世界范围相交，再沿实际子节点下探，按 GUID 去重并复核对象盒。另一条路径在 `Engine/Source/Runtime/Engine/Public/WorldPartition/RuntimeHashSet/StaticSpatialIndex.h:412–480,613–637`，从元素实际盒向上合并，跳过不相交子树，叶内复核。前者有多格登记和去重成本，后者是静态构建，均未承诺动态更新代价或 Maho 键序。

Maho `CSpatialHash::Query` 的键只表示归属。跨格内容可能命中键所在行之外的区域，固定截断行数也会漏掉远端非空行。应按实际包围盒保守筛选并跳过空域，末端按闭区间三维相交复核，每键只返回一次。另保留 `QueryCellsAt` 的逐层坐标语义。比较时记录访问节点与候选数，最坏重叠时仍可能访问全部登记项。
