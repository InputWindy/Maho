# ME-11　GAS 的打断请求何时生效

只读核对 UE 5.6.1 CL 44394996（`Engine/Build/Build.version:1–10`）。以下追踪权威端默认实现，算例由源码推导，未运行 UE。路径相对 `Engine/Plugins/Runtime/GameplayAbilities/Source/GameplayAbilities/Private/`。A 指 `Abilities/GameplayAbility.cpp`，C 指 `AbilitySystemComponent_Abilities.cpp`，T 指 `GameplayAbilityTypes.cpp`。ASC 指 `UAbilitySystemComponent`。

## 新能力先登记阻塞，再尝试取消旧实例

1. C:1791–1838,1851,1894–1902 的 `InternalTryActivateAbility` 先检验激活资格。已有活跃的 `InstancedPerActor` 实例时，允许重触发且有实例才直接调 `EndAbility`，传入 `bWasCancelled=false`，否则拒绝。此分支绕过 `CancelAbility` 的可取消性检查。`InstancedPerExecution` 每次创建新实例。
2. A:920–1009 的 `CallActivateAbility` 先走 `PreActivate`。实例置活跃、阻塞、可取消，添加持有标签，调用 `NotifyAbilityActivated` 广播（C:2526–2529），然后才应用阻塞和取消标签，重新查找规格并递增 `ActiveCount`，最后进入 `ActivateAbility`。T:201–205 的 `FGameplayAbilitySpec::IsActive` 要求能力有效且计数大于零。首次激活的广播回调里，实例已活跃，规格计数仍可为零。
3. C:1410–1441 的 `ApplyAbilityBlockAndCancelTags` 先给阻塞标签计数加一，再调用 `CancelAbilities`。后续准入会查阻塞标签（A:396–404）。C:1305–1348 持 ASC 列表锁扫描活跃规格，按资产标签匹配。`CancelAbilitySpec` 对实例化能力复制实例列表，逐个向非空且指针不同于请求者的实例发送取消请求。同一规格的其他实例仍在范围内。调用方没有等待取消完成或汇总成功数的步骤。
4. A:658–706 的 `SetCanBeCanceled` 和 `SetShouldBlockOtherAbilities` 分别控制可取消性和阻塞。活跃实例可单独撤销阻塞，此时不再触发取消扫描。非实例化能力的两个查询默认均返回真。

## 反例：两次执行只结束一次

同一规格已有两个可取消实例 X、Y，各给同一个阻塞标签贡献一次计数。X 在 `ApplyGameplayEffectSpecToTarget` 的目标循环中持锁（A:2100–2118，T:384–394 的 `FScopedTargetListLock`）。假设循环内的同步回调激活了符合资格的 Z。Z 的取消标签命中该规格，且 Z 自身不贡献上述阻塞标签。

- X 的 `CancelAbility` 检查可取消性后发现 `ScopeLockCount > 0`，只把对自身的调用排入 `WaitingToExecute`。Y 无锁且结束有效，当场退出。Z 可进入技能体，此时旧规格计数和该阻塞计数都从 2 降到 1。
- 假设回调返回前 X 执行 `SetCanBeCanceled(false)`。最外层解锁时 `DecrementListLock` 顺序执行委托，重入 `CancelAbility` 时再次检查可取消性，直接返回。X 仍在执行，未发取消广播。若该位保持真且结束有效，解锁后 X 才退出。

依据为 A:669–681,708–736,2145–2162。ASC 的规格列表锁与实例的目标列表锁有不同作用域。A:738–783 的 `EndAbility` 也可独立排队，重入时复核结束有效性，包括实例是否仍活跃、是否已经在结束、ASC 与规格活跃状态。

## 取消广播、释放占用和费用结算各有时点

- A:720–734,769–827 的 `CancelAbility` 先发取消广播，再调用 `EndAbility`。后者通过校验且无锁后，实例先置结束中，执行 `K2_OnEndAbility`，发实例结束广播，然后清活跃位、结束任务。实例结束广播时，默认清理流程尚未撤销阻塞。
- A:829–874 移除持有标签，若实例仍在阻塞才扣减其阻塞贡献，随后调用 ASC 的 `NotifyAbilityEnded`。C:1201–1259 先减规格计数，再发组件结束广播，回调后重新查规格，随后按实例化和复制策略清理执行实例。组件广播时仍可能有同规格的其他执行。
- A:559–575,625–655,1115–1121 的 `CommitAbility` 复核失败直接返回假，成功则依次施加冷却和费用。A:769–882 的默认结束路径没有反向施加费用或移除已提交冷却的步骤。若 Y 曾以瞬时效果支付费用，取消释放的是 Y 的阻塞贡献，已扣数值仍保留。效果本身的存续规则见 [ME-10](ME10_EFFECTS.md)。
