# 累计量覆盖哪些段，确认覆盖哪次执行？

三段的中点反力各自都允许零，但若合计为 1，就不能同时卸载。一次改道已扣费，申请人未见回执就换了证明，重送时不能再扣一次。再让记录员成功、脚印读者已处理却未确认，重发的范围还应更小。三问都要先找到所读信息的产生点和失效点。

只读走查 UE 5.6.1，CL 44394996（`Engine/Build/Build.version:2–5`），未运行 UE。

## 哪个时间窗里的合计

下列路径相对 `Engine/Source/Runtime/Experimental/Chaos/`，C 为 `Private/`，H 为 `Public/Chaos/`。沿[逐点静力对照](MULTI_SUPPORT_REACTIONS.md)中的标量路径往两端追。

1. C 下 `PBDRigidsSolver.cpp:515–555,565–594` 的 AdvanceOneTimeStepTask 在 BeginFrame 后按剩余时间与步数调用 AdvanceOneTimeStep。外面已分步时这层至多一次，余量太短或耗尽步数时可能没有覆盖全部时间。循环后才调用 FillProducerData，传入不清空缓冲，再 EndFrame。
2. H 下 `Collision/CollisionConstraintAllocator.h:365–388,86–105` 的 BeginDetectCollisions 推进 CurrentEpoch 并清活跃表。C 下 `Chaos/Collision/ParticlePairMidPhase.cpp:534–546` 对通过距离条件或延后窄相的约束尝试激活。同一代去重，首次激活进入 C 下 `Chaos/Collision/PBDCollisionConstraint.cpp:471–486`，匹配旧流形点后清零 AccumulatedImpulse。点能匹配也不能推定旧累计量留存。
3. C 下 `Chaos/Collision/PBDCollisionContainerSolver.cpp:353–386` 对未求解点也可传零。H 下 `Collision/PBDCollisionConstraint.h:766–774,815–822` 的 SetSolverResults 分存每点推出和冲量，约束累计加的是 NetImpulse 与 NetPushOut / Dt 的和。C 下 `EventDefaults.cpp:105–128,205–229,286–301` 读取当前约束，把 SolverTime 和约束合计等写入事件，代理缺失会跳过，筛选后向缓冲追加。

缓冲能累积多次收集，不保证内循环每一段都有记录。要约束同一材料部位的载荷积分，须另给该部位对应、覆盖、单位和联合测量。[Boyd 与 Vandenberghe §2.1.4](https://web.stanford.edu/~boyd/cvxbook/bv_cvxbook.pdf#page=38)给出凸组合封闭性。若可行历史为凸集且反力非负，对每一段分别找该段正载的历史，再平均，便能同时全正。要某些段为零时，必须先把所有这些零约束一起加入，否则平均会破坏它们。

## 预测键能否找回原来的扣费结果

相对 `Engine/Plugins/Runtime/GameplayAbilities/Source/GameplayAbilities/`，A 指 `Private/AbilitySystemComponent_Abilities.cpp`。

- `Public/AbilitySystemComponent.h:1753–1757,1777–1789` 声明可靠的激活请求和成功、失败通知。A 4192–4214 在同一发送批内按句柄拦截已开始的重复调用，批外直接发出。A 2038–2095 的 InternalServerTryActivateAbility 查当前规格和执行策略，清理相关复制数据、开启预测窗口，再尝试激活。规格已被移除可以失败。这里讨论调用方没有收到业务结果后重新发起请求，不能由此断言可靠传输会把单个调用执行两次。
- A 1874–1902 所示非本地且非仅服务端分支先调用激活成功通知，再 CallActivateAbility。网络到达顺序另论。`Private/Abilities/GameplayAbility.cpp:559–575,643–656` 的 CommitAbility 另做 CommitCheck，费用不足仍可失败，CommitExecute 才施加冷却与费用。沿用[持续条件检查](DELAYED_INVALIDATION.md)的范围限制。
- `Private/GameplayPrediction.cpp:170–178,646–672` 的 GenerateNewPredictionKey 在计数回到非正时重新从 1 开始，复制键环有 32 个槽，过旧的回调有追平、拒绝或移除等处理。该链没有按持久业务意图找回结算结果的步骤。

[RFC 9110 §9.2.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-9.2.2)限定重复请求的预期效果，响应可以不同。[AWS 的请求标识实践](https://aws.amazon.com/builders-library/making-retries-safe-with-idempotent-APIs/)区分同号异意图与迟到请求。[Stripe 的 v1 约定](https://docs.stripe.com/api/idempotent_requests)把未开始执行的验证失败和已开始后的结果分开，并有保存期限。若证明本身限定付款授权，改证就改变意图。若调用人只授权固定结果且允许更换证明，仍需明确谁能替换、何时封存和谁能读取旧结果。这一选择由业务规则给出。

## 重演何时结束，谁能确认

相对 `Engine/Plugins/Runtime/NetworkPrediction/Source/NetworkPrediction/`，S 指 `Public/Services/`。

- `Private/NetworkPredictionWorldManager.cpp:176–205,226–258` 在回退帧早于待处理帧时进入重演。物理分支第 195 行有失败检查，下一行回退调用已注释，不能据此宣称物理已可恢复。S 下 `NetworkPredictionService_Rollback.inl:173–210` 的 PreStepRollback 在首步注入修正，通知回退并对受管实例逐一 RestoreFrame。后续按帧注入，StepRollback 按需 TickResim。
- 同一管理器 556–565 行调用固定步最终处理。S 下 `NetworkPredictionService_Finalize.inl:44–61` 在实例循环内先 FinalizeFrame 再 DispatchCues，然后才到下一实例。不能把第一个回调当作所有实例均已完成的证明。
- `Public/NetworkPredictionCues.h:676–721,728–782` 的 DispatchCueRecord 对过期未匹配或重演后仍待撤的记录回调并移除。到期的保存事件先写 bDispatched 再调用处理器。临时事件另行派发后清空。这里没有逐读者成功确认或跨实例发布修复。

对照 Maho 的 [SceneStep3d.h](../../Plugins/World/GameWorld/Public/GameWorld/SceneStep3d.h) 201–229、269–294 行，写完及任务汇合后发布，变更日志成功后目录仍可失败，修复只重走发布。[WorldFeedbackStep.h](../../Plugins/World/GameWorld/Public/GameWorld/WorldFeedbackStep.h) 69–94、101–113、123–130 行只在外层成功后开启整批读取。每个固定读者单独成功才确认，未清空前阻塞下一步，空批也需确认。已在回调内执行的副作用由读者自行暂存或防重。此处的世界确认与网络预测修正处于不同边界。
