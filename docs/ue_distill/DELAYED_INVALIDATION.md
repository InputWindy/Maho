# 个人观察依赖共享标定，何时停用它？

个人原始读数 C 在手，换算成宽度要用共享标定 T。两段历史向读者交付的内容相同。权威在其中一段已经撤销 T 的许可，通知还在路上。只靠本地记录，读者无法区分两段历史。若规定撤销立即生效，第一笔依赖旧 T 的待决申请在权威端就应得到不同裁决。若另有完全独立的个人测量能得到同一宽度，旧申请所引用的依据仍已变。

[上一轮](SHARING_SCOPE_CHANGES.md)追踪了复制对象何时退出范围，[第五轮](PREDICTION_DEPENDENCIES.md)区分了预测键追平和拒绝。本轮只读核对 UE 5.6.1，`Engine/Build/Build.version:2–5`，CL 44394996，未运行 UE。以下相对 `Engine/Plugins/Runtime/GameplayAbilities/Source/GameplayAbilities/Private/`。

## 谁收到依赖变化

- `GameplayEffectComponents/TargetTagRequirementsGameplayEffectComponent.cpp:19–35,38–51,72–116` 的 CanGameplayEffectApply 查施加条件和移除条件。OnActiveGameplayEffectAdded 另收集持续条件引用的标签，在具备权威或允许客户端按标签移除时也收集移除条件的标签。按效果句柄订阅 NewOrRemoved，初值另读当前标签，效果移除时注销订阅。仅配置施加条件不会为它建立持续监听。
- `GameplayEffectTypes.cpp:499–509,564–615` 的 FGameplayTagCountContainer 为标签及其父标签收集回调。若两个来源给了同一标签，撤去一个令计数从 2 到 1，GatherTagChangeDelegates 会收集已登记的 OnAnyChange，跳过 OnNewOrRemove。问“还有任何来源吗”可以用这个边界。问“原来那份标定还能用吗”会漏掉这次变更。即便读到计数 1，仍不知道留下的是哪一份。
- 上述组件的 OnTagChanged 和 HaveRemovalRequirementsBeenMet（118–159 行）考虑回调重入，重新找拥有者与效果，失效则不继续。读取当前标签全集，满足移除条件时移除，否则按持续条件决定是否抑制。`AbilitySystemComponent.cpp:288–332` 的 SetActiveGameplayEffectInhibit 仅在状态变化时撤下或恢复授予的标签和修改器，回调可能使效果进入待移除状态，广播前再检查。这里重读的是该组件已知的状态，无法提前反映未交付的远端变化。

## 申请、激活与扣费各查了什么

以下 A 指 `AbilitySystemComponent_Abilities.cpp`，G 指 `Abilities/GameplayAbility.cpp`。取无事件数据、未批处理的本地预测路径。

1. A 1791–1808、1904–1949、4192–4215 的 InternalTryActivateAbility 先查 CanActivateAbility。本地预测分支设置预测键，CallServerTryActivateAbility 发请求，客户端可以继续执行预测。服务端在 A 1988–1991、2038–2095 的 InternalServerTryActivateAbility 重新查技能规格和执行策略，并自行调用 InternalTryActivateAbility。客户端发出时还在的技能，到达时已经移除，可直接拒绝。
2. A 2251–2265、2289–2304 的 ClientActivateAbilityFailed_Implementation 对正键先广播拒绝，再找技能，找不到即返回，有匹配实例才按键处理并结束实例。通知带句柄与键，无法由这次失败唯一推出“共享许可已撤销”。反过来，在 A 1874–1902 的非本地、非仅服务器执行分支，服务端发起激活成功通知的调用在 CallActivateAbility 之前。这里给出调用顺序，客户端实际收到的时刻还取决于交付。
3. G 345–396、495–503 的激活检查包含自身标签是否满足 ActivationRequiredTags。G 559–575、615–656 的基类 CommitAbility 调用 CommitCheck，核对句柄、角色信息、技能规格，以及未被配置忽略的冷却和费用。通过后 CommitExecute 应用冷却和费用。这里没有全面重跑激活标签检查，源码说明激活本身就可能改变再次激活的条件。因此，激活后等待目标期间失去某个必需标签，单靠这条提交路径不能保证拒绝。

**适用界限。** 上述机制分别说明如何找受影响者、复查其当前条件、裁决一次激活。它们没有约定个人记录对某次共享授予和标定版本的依赖。若规则要求提交时仍有资格，校验必须覆盖实际依赖，且与权威变更有明确的先后顺序。本地收到通知后停用受影响的解释和待决结果，不能保证通知前已读出的内容消失，也不提供撤销既往独立结算的依据。
