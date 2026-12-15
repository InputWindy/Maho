# 被控端是否都需要状态图

**Maho 推导。** 建议统一输入与反馈边界，按能力选择内部推进方式。用状态图表达离散选择，用专用求解器推进连续量，把能跨越一次执行的效果独立计时。若将三者压成一个当前节点，同一角色已经落地、施法已经结束、冷却仍在继续时，就要额外编码三者的组合。

以下是 UE 5.6.1 CL 44394996 源码事实，路径相对 `Engine/`。

## 移动模式选择求解器，切换时传递剩余时间

`Source/Runtime/Engine/Private/Components/CharacterMovementComponent.cpp`

- `SetMovementMode` 与 `OnMovementModeChanged`（1335–1378、1416–1453）记录前后模式，进入步行时将速度投影到垂直于重力的平面，重查地板和支撑对象。`StartNewPhysics`（3427–3468）按当前模式分派到步行、下落、游泳等求解器。
- `PhysFalling`（4789–4794、4920–4944）先扣一个子步。若移动中撞到可落地面，把该子步未走完的比例乘以子步时长，加回剩余时间。`ProcessLanded`（6197–6260）先通知落地，若回调后仍在下落才设置落地后的模式。再把剩余时间和原迭代计数交回 `StartNewPhysics`。回调可以改变下一段求解方式。
- 默认最大子步 0.05 秒、最大迭代数 8（690–692）。`GetSimulationTimeStep`（7965–7989）在最后一轮可取全部余时，超过通常的子步上限。若此轮触发切换，重新分派仍受迭代上限和最小时间限制（3429–3432）。跳跃顶点细分还会退回一次迭代，另计尝试次数（4858–4889）。因此 8 不能直接当成每帧碰撞查询数的上限。

## 能力执行与冷却各有寿命

`Plugins/Runtime/GameplayAbilities/Source/GameplayAbilities/Private/Abilities/GameplayAbility.cpp`

- `CanActivateAbility`（473–499）分别检查冷却、资源和标签要求。`CallActivateAbility` 先调用 `PreActivate`，再进入能力实现。前者设置实例活动标志、添加激活期标签、处理阻塞与取消（943–1009）。能力实现负责调用提交并处理失败（884–915）。
- `CommitAbility`（559–575、632–656）再次检查冷却与资源，成功才应用冷却和消耗。`ApplyCooldown` 将配置的 GameplayEffect 施加到拥有者，默认 `CheckCooldown` 依据该效果授予的标签检查拥有者是否已匹配（1050–1089、1197–1200）。
- `EndAbility`（769–791、812–874）结束任务、移除激活期标签并解除阻塞。此处未一并撤销已提交的冷却效果。同插件 `Plugins/Runtime/GameplayAbilities/Source/GameplayAbilities/Private/GameplayEffect.cpp:4223–4236,5053–5110,5144–5160` 用效果句柄注册时限回调，到期复核并按叠层策略移除或刷新。因此已结束的能力仍可因冷却标签而无法再激活。

## StateTree 选择活动路径并驱动任务

`Plugins/Runtime/StateTree/Source/StateTreeModule/Private/StateTreeExecutionContext.cpp`

- `SelectStateInternal`（5426–5445、5764–5794）在需要检查前置条件时评估进入条件。配置为顺序选子节点时，递归尝试兄弟节点，首个成功即停止。另有随机策略。
- `Tick`（1394–1409、3727–3766）先更新任务，再尝试转移。任务处理遍历活动路径，受事件、配置和失败状态影响。`TickTriggerTransitionsInternal`（1531–1597）每次调用最多尝试五轮，选中转移后先退出，非终态再进入。进入即失败或完成时可立即重选，进入运行态则停止。五轮限制约束这段选态循环，移动求解和冷却计时各有自己的推进规则。

## Maho 验收建议

给定相同的已授权输入，分别检查步内落地后只推进余时、能力退出后冷却仍阻止重启、同一次选态连续失败能有界退出。反馈保留实际运动结果、能力执行结果和下一次激活资格，让上层能分别观察三者。
