# ME-03 · 共享通知和类型分发

核对 UE 5.6.1，CL 44394996。以下 Mass 实体文件相对 `Engine/Source/Runtime/MassEntity/`。本次关注多个消费者如何共享准备工作，单个集合的定位与失效见[活跃集合](ME03_ACTIVE_SET.md)。复杂度是源码推导，未计时。

## 类型订阅和共享范围

- `Private/MassObserverManager.cpp:541–567,571–600` 的 `AddObserverInstance`、`RemoveObserverInstance` 按操作与元素类型维护处理器列表和观察类型位集。单个列表内排除重复处理器，最后一个退出时移除该类型。列表内去重无法排除同一处理器经多个类型收到同一实体。
- 同文件第 474–539 行，`OnCollectionsCreatedImpl` 先合并多个集合的片段和标签类型，再分别与观察位集求交。`HandleElementsImpl` 遍历命中类型，查处理器列表并传入相同的集合视图。`Private/MassExecutor.cpp:79–108` 的 `RunProcessorsView` 对非空输入逐集合调用处理器组。若集合数为 B，命中类型数为 T，各类型订阅者数为 Sᵢ，类型查找平均 O(T)，集合与处理器配对次数可达 B × ΣSᵢ，另计位集与实际计算。共享类型筛选不会消除真实的多方消费。
- `Private/MassObserverManager.cpp:373–394,685–705` 和 `Public/MassObserverNotificationTypes.h:349–371` 的 `AddNotification` 在启用合并时仅检查缓冲末条，操作和组成相同才追加对象。释放锁后按通知类型派发。交替出现的两种变化仍可能占用与输入条数相同的缓冲项，不能据此承诺恒定空间或按身份去重。

## 分组的适用边界

`Private/MassEntityQuery.cpp:565–580,594–662` 的 `GroupBy` 与 `SortArchetypes` 缓存原型的分组标识，逐层排序原型索引并划分相同标识的子区间。A 个原型、D 个分组维度的标识存储为 O(AD)。同原型的两行可以有不同组件值，按行值进行互斥分发还需读取每个候选的当前状态。

`Engine/Plugins/Runtime/MassGameplay/Source/MassSignals/` 中，`Public/MassSignalSubsystem.h:35–38` 与 `Private/MassSignalSubsystem.cpp:62–66` 按名称找委托并广播。每个 `UMassSignalProcessorBase` 在 `Private/MassSignalProcessorBase.cpp:30–35,143–156` 订阅并复制句柄。一次广播 K 个句柄给 S 个此类处理器，接收端合计复制 O(KS) 个句柄。这里没有单独确认、落后重建或失败重试的承诺。

## 对 Maho 的约束

共享的前提是同一世界、同一发布上界、同一关注范围和同一纯分类规则，并能把每个候选直接分到至多一个目的组。各组独立保留确认位置、持续成员和容量。可从最早仍有效的游标读取一次日志，按记录位置排除已消费组，只有过期组参与基线重建。持续成员换组时旧组应退出，新组按自身未读变化或显式唤醒选入。失败组保留自己的未确认进度，不能迫使已成功的组重复消费。重建仅恢复可重算状态，业务事件仍需独立保序。
