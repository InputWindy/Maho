# ME-10　刷新时长与保持周期

沿用 [ME-10 单层计时核对](ME10_TIMED_ATTRIBUTE.md)。以下为 UE 5.6.1 CL 44394996 的 `Engine/Plugins/Runtime/GameplayAbilities/Source/GameplayAbilities/Private/GameplayEffect.cpp`，只读走查。

| 行号 | 行为 |
|---|---|
| 3507–3531 | FindStackableActiveGameplayEffect 要求属于同一个效果定义。来源聚合还要求发起者能力组件一致。匹配到的是已有聚合实例。 |
| 4083–4097 | 已有实例的时长刷新和周期重置分别判断。NeverRefresh 抑制重新设置时长，NeverReset 单独抑制重新设置周期。 |
| 4226–4253 | 期限使用一次性计时器。周期使用另一循环计时器，受独立开关控制。 |
| 4865–4873 | RestartActiveGameplayEffectDuration 更新多个起点，标记变更并通知。起点的刷新和周期回调排程处在不同位置。 |

本地模型保留这两种决策的独立性。层的 Start 是周期相位基准，无需为了更新截止而覆盖它。独立截止和来源寿命下有多个可匹配层，要求显式序号选择唯一一层，排除容器顺序歧义。
