# ME-04 场景代理 API

[冻结协议](ME04_SCENE_PROXY.md) · [UE 5.6 源码依据](ue_distill/ME04_SCENE_PROXY.md) · [ECS 发布约定](ME03_ECS_CORRECTNESS.md) · [动态更新与回收](ME04_DYNAMIC_PROXY.md)

入口为 `<GameWorld/SceneProxy.h>`，命名空间为 `Maho::Simulation`。构建目录和精查仅使用 CPU。没有渲染、导航、音频系统启动，也不改变既有迁移索引的逐部件约束。

## 注册与发布

世界在独占阶段建立一个 `FProxyLibrary`。每个 `FSceneCatalog` 绑定一个注册表、该库和可选的 `FWorldObjects`。三个被借用的对象都必须活得比目录久。首次构造目录、初始化托管实体或需要读取稳定窗口的追踪与回收会将库绑定到注册表，直到库销毁都不能迁到另一注册表。同一注册表和库可以有多个独立消费游标。

以下片段假设调用端已提供有效的世界和实体 GUID、已开启变化日志的 `IECSRegistry& Registry`。库和目录由世界持有，跨步复用。

```cpp
FProxyLibrary Library(WorldId);
FSceneCatalog Catalog(Registry, Library);
const auto Box = Library.AddBox({ -1, -1, -1 }, { 1, 1, 1 });
const auto Set = Library.AddSet(std::array{
    FProxyBinding{ Box, 0 },
    FProxyBinding{ Box, 3, FTransform{ { 4, 0, 0 } } }
});
if (!Set.IsValid()) { return false; }
const auto Entity = Registry.CreateEntity(FProxyOwner{ ObjectId, 0 },
    FTransformComponent{}, FCollisionProxy{ Set }, FTriggerProxy{ Set, KTriggerChannel });
if (!Entity.IsValid() || !Registry.PublishChanges() || !Catalog.Publish()) { return false; }

FSpatialRequest Request;
Request.Query.Start = { 4, 0, -2 };
Request.Query.End = { 4, 0, 2 };
const auto Hit = Catalog.Query(EProxyType::Collision, Request);
const auto* Proxy = Catalog.Find(EProxyType::Collision, Hit);
return Proxy && Proxy->Entity == Entity && Proxy->Slot == 3;
```

- 在世界初始化时调用一次 `Registry.ConfigureChanges(Capacity)`，容量按两次消费之间的最坏记录量选择。等待全部写任务完成并回放结构命令后，先调用 `Registry.PublishChanges()`，再调用各目录的 `Publish()`。读者与发布互斥。跨发布保存值，不能保留行指针。
- 已有逻辑对象目录时使用 `FSceneCatalog(Registry, Library, &Objects)`。`FProxyOwner{Id, Part}` 是 ECS 中的身份映射，取对应 `FLogicalObject::Id` 和 `Parts` 下标。`Matches` 以完整实体代际反查并核对该下标。外部身份表变化后同步映射并执行 `Publish(true)`，即使 ECS 没有变化。独立 ECS 可以直接持有身份。每个代理实体要求唯一的 `(Id, Part)`，指向同一逻辑对象的不同部件可各自从槽零开始。
- `FCollisionProxy`、`FTriggerProxy`、`FRenderProxy`、`FNavigationProxy`、`FAudioProxy` 是五种独立组件。每种仅含集合句柄、非零通道位和开关。直接按组件查询时可读到禁用行，目录查询会排除禁用行。无用途的实体无需额外组件。
- 移动写 `FTransformComponent`，开关写 `bEnabled`，策略写 `Channels`，几何或槽变更写 `Set`。通过 ECS 写入口声明写意图。移动和开关都复用资源，不要求分配新形状。每个绑定的局部矩阵右乘到实体当前相对坐标矩阵上，两者均采用现有 TRS 约定。

## 资源与几何

库按值接收盒、三角面和三角网格，复制传入数据。`AddSet` 校验归属、非空、槽号唯一、局部 TRS 有限且尺度非零，按槽号连续存放。失败返回无效句柄。句柄的 `IsValid()` 检查非空，归属校验由库的 `Find` 完成。库与目录使用发号模块域和不回绕的代号，发号耗尽后拒绝新实例。模块卸载前释放资源并丢弃句柄、游标和命中，不能将这些值写入存档。

资源内容不可变。移动和开关复用句柄。新版本显式换绑，创建者在最后一次写入 ECS 后调用 `Library.Release(Handle)`。加载时可用 `Library.TrackBindings(Registry)` 预建追踪表。所有目录完成发布且借用结束后，由世界在独占阶段调用 `Library.Collect(Registry)`。待释放资源仍可由在用集合、禁用组件和滞后目录保护。实际回收后旧句柄失效，复用槽号不会复用版本。详细流程和内存边界见[资源寿命](ME04_PROXY_RESOURCES.md)。碰撞与触发的同一网格版本在同一目录内共享一棵局部树，最后一个启用的精查引用退出后释放。

| 形状 | 区域检索 | 碰撞与触发精查 |
|---|---|---|
| 盒 | 变换局部盒求世界 AABB | 仅接受仍为轴对齐的非退化盒。变换矩阵每个输出轴必须仅依赖一个输入轴，不用容差吞掉旋转 |
| 三角面 | 三个变换后顶点的包围盒 | 现有双面三角形精查 |
| 三角网格 | 变换局部树根盒的保守包围盒 | 现有网格实例和局部树，命中保留面号 |

碰撞及触发的旋转盒、秩亏变换、越界或舍入后退化的直接图元都会使发布失败。禁用项仍须是可有效投影的声明，便于原槽恢复。镜像和非均匀缩放受相同的有效性检查。网格的逐面精度检查沿用空间查询的错误状态。

## 读取

`ForEach(Owner, Visit)` 和 `ForEach(Owner, Type, Visit)` 接受完整实体或逻辑 GUID，按部件、用途、槽顺序访问活动行。`Bounds(Owner, Type)` 每次只合并指定用途的当前边界，移除极值后可缩小。省略用途得到显式联合范围，无活动匹配时返回空值。

`Region(Type, Area, Visit, Counters)` 在对应用途的 BVH 上做闭区间 AABB 检索，回调顺序没有稳定性保证。可选计数器累加节点与叶候选数。它只给出宽相结果。

`Query(Type, Request, Out)` 为碰撞或触发在私有索引上解析并立即执行精查计划。用途控制是否查触发，通道、忽略对象、指定修订和操作沿用空间查询契约。`All` 需要传结果数组，其他操作不传。其余三个用途返回 `Unsupported`。先检查 `bValid` 再检查 `bHit`。

`Hit.Part` 是当前目录修订内同一逻辑 GUID 下的稠密序号。用 `Find(Type, Hit)` 取得真实的 `Part`、`Slot`、`Entity` 和共享形状句柄。来源域、目录代号、修订、命中和用途都必须匹配。同世界同修订的另一目录或同址重建的目录都拒绝旧命中。直接空间查询的来源字段为空。x64 Release 的 `FSpatialHit` 从 88 字节增至 96 字节，新字段从偏移 84 开始，原字段偏移保持不变。使用该公开类型的模块应一起重新编译。

## 更新成本和失败行为

| 路径 | 访问与可见性 |
|---|---|
| 空批 | 读取变化窗口，不访问实体及索引，不改变目录修订 |
| 稀疏 | 顺序读两段记录，展开相关列意图对应的当前块，保留结构变化和销毁记录。按完整代际排序去重，只重读这些实体。原键位移、直接图元换版、过滤和开关变化按差量处理 |
| 结构变更 | 只重排受影响逻辑对象的槽，修复实体反查和叶引用。网格换绑复用已有缓存或为新版本构建局部树 |
| 全量重建 | 首次发布、日志丢段、显式失效时，从匹配任意用途的实体重建，成功后整体换入 |
| 失败 | 未发布、日志禁用、输入无效或身份冲突均不推进游标、不改变上次可读数据。修复输入并发布 ECS 后重试。若日志已覆盖则重建 |

每个用途维护一棵[动态空间树](ME04_DYNAMIC_TREE.md)。碰撞与触发在各自树上复用 `FSpatialIndex` 的精查逻辑。先预验全部用途并准备提交所需内存，再在同一独占阶段内应用变化，最后确认窗口上界。目录修订和 ECS 的会话、序列相互独立。调用方不得假设首次发布的修订号。

设 P 为包含禁用项的代理数，E 为相关实体数，D 为展开日志块后的实体记录数，A 为实际展开的代理数，M 为变化代理数。稀疏处理包括日志读取、O(D log(D+1)) 排序、O(D log(E+1)) 反查、O(A) 变换比较和最多 O(M log(P+1)) 的树更新。结构修改还要遍历并排序受影响逻辑对象的绑定、修复索引，另计新网格预处理。详见[目录更新](ME04_CATALOG_UPDATE.md)。日志恢复期间新旧版本共存。节点页和暂存容量可保留至历史峰值。

`Stats()` 报告本次发布尝试的工作量。用 `bRebuilt` 区分从 ECS 整体重建与局部更新。`World.SceneProxy` 覆盖用途独立性、同槽重生、身份冲突、共享、失败重试和来源隔离。
