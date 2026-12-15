# ME-05 / 09　稳定局部坐标域

依据 [UE 5.6 局部坐标与候选](ue_distill/ME05_SCHEDULING.md)、[世界位置转换](ue_distill/ME03_WORLD_SPACE.md) 和 [动态树](ME04_DYNAMIC_TREE.md)。入口为 `GameWorld/SceneDomains3d.h`，命名空间为 `Maho::Simulation`。

## 使用顺序

1. 同一世界 ID 下按需创建独立的 Registry、资源库和目录。每个目录绑定一个固定的双精度绝对锚点，单位为米。用 `FSceneEntities3d` 时初始 `FWorldOriginState::Origin` 必须是这个锚点。直接写 ECS 时先用 `TryWorldRelative`，只写相对位置。目录无法从矩阵反推出调用方选择的原点。
2. 在独占阶段完成 `Registry.PublishChanges()` 和 `Catalog.Publish()`，成功后调用 `auto H = Domains.Register(Catalog, Anchor)`。检查 `H.IsValid()`。一个目录只允许一次有效注册，未发布、世界不符、精度或容量不足时返回空句柄。空目录也可注册。
3. 后续每个发生变更的目录发布成功后，调用 `Domains.Update(H, Catalog)`。跨域搬迁由上层在同一独占阶段撤出旧行、按新锚点创建新行，保留逻辑 ID，分别发布并更新两边。域句柄与 ECS 句柄均不充当持久身份。不同域可以拥有相同的局部句柄或相同的逻辑 ID，查询不会跨域去重。
4. 在完整的发布屏障后发起只读查询。回调中的域视图、目录、代理行都是借用。退出回调前复制所需的值。读者全部离开后，才允许注册、更新、移除、切换观察原点或销毁相关对象。卸载调用 `Domains.Remove(H)`，重注册产生独立代际，旧句柄不能更新新条目。

```cpp
FSceneDomains3d Domains(WorldId);
const auto H = Domains.Register(Catalog, Anchor);
if (!H.IsValid() || !Domains.SetObserver(CameraAbsolute)) { return false; }

FSceneDomainCounters3d Counts;
return Domains.Region(EProxyType::Collision, AbsoluteArea,
    [&](const FSceneDomainView3d& D, const FSceneProxy& P)
    {
        Consume(D.Handle, P.Id, P.Part, P.Slot, D.AbsoluteBounds(P));
    }, &Counts);
```

`SetObserver` 只更新观察用的 `FWorldOriginState`。用 `TryWorldRelative(Domains.Observer(), Absolute, Out)` 获得观察坐标，转换可能因距离过远而失败。绝对查询不经过观察坐标。旧的 `FSceneStep3d` 输入 `NewOrigin` 仍然是单域物理重定位，会重写相对行。已注册目录不得直接改变存储原点，实际重定位须先移除，再用新锚点重新注册。

## 发布与失效

每个目录只额外保存一个可空指针，指向域目录中地址稳定的订阅记录。发布真正换修订时标记失效，对未确认的重复发布只记一次。位置可能离开旧根盒，空域也可能出现首个代理，因此任一失效都会让 `Candidates` 和 `Region` 在首次回调之前返回 false，直到所有失效条目更新或移除。更新只接受原目录。精度检查失败保留失效状态，可修复后重试。目录先销毁会清除来源并保留待移除的失效条目，域索引先销毁会解除订阅。两者都不能在回调内销毁。

无变化发布或失败发布不改变已发布修订。域索引不读取待提交的 ECS，也无法推断跨多个 Registry 的业务步是否完整。上层必须检查每次发布的结果，失败时停在独占阶段修复，不能只检查 `Pending()`。支持嵌套只读查询，访问计数拒绝回调重入写，包括向另一已注册目录发布。该计数不能替代外部读写屏障。

## 查询与精度

- 上层 `FDynamicSpatialTree` 的一个可见叶对应一个非空域。只合并目录五条用途树的有效根盒，忽略全隐藏树。局部根盒逐端加锚点，利用浮点加法单调性包含所有按同样方式投影的闭盒。锚点、观察原点和根界均要求有限，且每轴朝绝对值增大方向的相邻双精度间距不能超过世界坐标既有 0.5 mm 往返预算。
- `Region` 判断已发布代理盒与绝对查询盒的闭区间相交。先把绝对区间两端各向外扩展一个可表示值，再减域锚点。这样即使多个局部偏移舍入到同一个绝对坐标，也能保留候选。局部树遍历完成后按 `D.AbsoluteBounds(P)` 复核，去除扩展引入的额外候选。结果顺序依赖树形，权威消费须按项目稳定身份排序。
- `Candidates(AbsoluteArea, Visit)` 返回相交域，范围需由调用方覆盖整段扫掠、形状半径、胶囊半段和转换误差。可在回调中用 `D.Cast(Type, StartAbsolute, EndAbsolute, Settings)` 求该域最近命中。端点替换 `Settings` 的相对起终点，按锚点走 `TryWorldRelative`，每轴限制 8192 m，往返误差限制 0.5 mm。非有限、越界或不同端点收窄后重合时返回无效请求。长射线需由调用方拆为可表示的局部段，并按统一距离比较。禁止将无效请求当成未命中。
- 精查继续使用目录 CPU 后端，只支持碰撞和触发。通道、忽略对象、修订和几何约束沿用 `FSpatialQuery`。命中点保留局部坐标，通过 `TryWorldAbsolute({ D.Anchor }, Hit.Point, Out)` 转回绝对位置。用 `D.Catalog.Find(Type, Hit)` 复核来源和修订。其他操作可在同一回调内显式转换后调用 `D.Catalog.Query`。

## 成本与回归

D 个域的目录使用稳定地址的有序映射，注册、更新、移除的查找和树维护为 O(log(D+1))，注册另有页分配与页表扩容。注册时按域数预留上层树容量，空域转为可见和更新都无需分配。每次更新只读常数个根盒。已注册目录新增修订的通知、待处理检查、观察切换均为 O(1)。两层查询按实际相交节点数计费，全部重叠时可能遍历所有域和代理。调用方计数器分别累计两个层级已进入节点数与候选叶数。

`World.SceneDomains` 覆盖 10 km 远山、跨域贴面、精查、域外移入、目录析构与地址复用、重复发布、精度失败与恢复、只读回调重入、空域与仅音频代理等场景。`World.SceneDomainsScale` 建立 100 个独立 Registry，每域 1,000 个真实碰撞代理，锚点沿 X 每隔 10 km 放置。世界全域查询在计时前后各执行一次，逐行按独立构造的网格位置、ID 和域句柄核对，拒绝缺项与重复。测试还核对每个目录的修订、ECS 日志、单叶与整树重算计数。

一次 MSVC x64 Release 实测，CPU 单线程查询。100 批，每批 100 次操作，表中时间为每批纳秒。计时包含生成输入、结果计数和轻量核对，不包含全量核对与报告。

| 阶段 | 平均 | P99 | 最大 | 分配 / 释放 |
|---|---:|---:|---:|---:|
| 观察原点切换 | 958 | 1,000 | 1,100 | 0 / 0 |
| 单点碰撞区域查询 | 28,551 | 87,100 | 169,700 | 0 / 0 |

建域、创建 ECS 行及初次发布合计 75.98 ms。10,000 次切换后的目录修订仍为 1，单叶重算和整树重算叶数均为零。10,000 次单点查询进入 77,200 个域树节点、145,920 个局部树节点，两层各产生 10,000 个候选。两层访问数由树形和位置共同决定。上层映射与树的动态容量合计 30,128 B，局部目录池 47,284,000 B，局部树 13,113,600 B。进程 FMemory 实测存活 74,855,349 B、峰值 74,867,888 B，包含运行时及 ECS。时间与字节数作为观测值，持续回归断言检查查询等价性、没有重算、热路径零分配和树剪枝。

```powershell
cmake --build build/runtime --config Release --target MahoEngineContractTests
ctest --test-dir build/runtime -C Release -R '^World\.SceneDomains(Scale)?$' -V --no-tests=error
```
