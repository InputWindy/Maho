# ME-10　UE Gameplay Effects 的属性求值与生命周期

只读核对 UE 5.6.1 CL 44394996（`Engine/Build/Build.version:1–10`）。以权威端常规路径为主。下文短文件名相对 `Engine/Plugins/Runtime/GameplayAbilities/Source/GameplayAbilities/Private/`，头文件相对同模块的 `Public/`，`TimerManager.cpp` 位于 `Engine/Source/Runtime/Engine/Private/`。ASC 指 `UAbilitySystemComponent`。算例是源码推导，未运行 UE。

## 哪些写入会随效果一起消失

`AbilitySystemComponent.cpp:798–878,898–908,937–957,995–1023` 的 `ApplyGameplayEffectSpecToSelf` 先过权限、应用查询、定义及属性检查。普通瞬时效果复制 Spec、捕获目标并执行。持续和无限效果进入活跃容器。预测客户端有例外，瞬时可以按无限效果暂存，周期不允许预测。

| 路径 | 发生的写入 | 源码 |
|---|---|---|
| 瞬时执行、周期每次触发 | 更新目标标签并先算一轮幅值，按修饰项数组顺序执行，随后可有自定义执行输出。属性集的执行前钩子可拒绝单项。通过的项读取当时的基础值，依操作写回基础值，再调用执行后钩子 | `GameplayEffect.cpp:3065–3115,3135–3155,3907–3946,3973–3979` 的 `ExecuteActiveEffectsFrom`、`InternalExecuteMod`、`ApplyModToAttribute`，`GameplayEffectAggregator.cpp:447–478` 的 `StaticExecModOnBaseValue` |
| 无周期的活跃效果生效 | 在目标属性聚合器上按通道和操作追加带活跃句柄的项。抑制或移除时按该句柄撤项。此路径不撤销已经执行的基础值写入 | `GameplayEffect.cpp:4312–4354,4652–4674` 的 `AddActiveGameplayEffectGrantedTagsAndModifiers` 和对应移除函数 |
| 基础值或贡献变更 | 按属性惰性创建聚合器并绑定脏回调。有聚合器时基础值写入触发重算，普通属性由回调写当前值，无聚合器则直接更新当前值 | `GameplayEffect.cpp:3263–3287,3307–3365,3765–3800,3803–3856` 的 `FindOrCreateAttributeAggregator`、`OnAttributeAggregatorDirty`、`InternalUpdateNumericalAttribute`、`SetAttributeBaseValue` |

例如基础值 10，持续项乘 2，期间一次执行加 3。无其他钩子时当前值依次为 20、26，撤项后为 13。只保存初值并在结束时恢复会丢掉执行结果。

## 通道、层数和撤销是三种运算

- `GameplayEffectAggregator.cpp:28–73,379–382,421–430` 的 `Evaluate` 先检查标签要求、预测项、忽略句柄及过滤条件，还允许自定义资格函数。`FindOrAddModChannel` 按键升序排序，前一通道的输出作为下一通道输入（同文件 231–260）。
- 按 `GameplayEffectTypes.h:111–148`、`GameplayEffectTypes.cpp:105–110`、`GameplayEffectAggregator.cpp:12–24,76–98,216–228` 的 `EvaluateWithBase`，通道内首个合格 Override 直接返回。否则计算 `((x + A) × M / D × C) + F`。A、F 分别为前加和后加的合格项之和，M、D 对各自合格项按 `1 + Σ(m − 1)` 求值，C 连乘。D 近零时此版本告警并改用 1。
- `GameplayEffect.cpp:1933–1945,3142–3155` 的普通修饰项由 `bFactorInStackCount` 决定是否放大，自定义执行输出另查是否已手动处理层数。`GameplayEffectTypes.cpp:105–130` 的 `ComputeStackedModifierMagnitude` 对 Override 保持原值，其他操作按 `b + n × (m − b)`，只有加性乘与加性除的偏置 b 为 1。因而两项独立的 MultiplyCompound 各 1.5 得 2.25，同一项按两层放大则得 3。两项 MultiplyAdditive 各 1.5 得 2。
- `GameplayEffectAggregator.cpp:135–160,318–329,408–419,487–520` 的 `EvaluateContribution` 用包含和排除句柄的两次求值之差。实际删除扫描通道并交换删除，更新则按句柄删掉该属性的旧项，重新追加再报脏。数组次序可能改变，不能把首个合格覆盖解读为永久的施加先后顺序。
- 同文件 101–132、285–304 的 `ReverseEvaluate` 遇合格覆盖或 M 不大于小量会失败，外层退回输入终值。反算还直接除以 C。其调用点之一在网络更新的普通数值属性分支（`GameplayEffect.cpp:3318–3356`）。它没有一般可逆保证，撤项路径也不靠它。

## 捕获什么，何时失效

1. `GameplayEffect.cpp:1609–1630,1748–1773,4153–4159` 中 `FGameplayEffectSpec::Initialize` 准备捕获定义并捕获来源。应用到目标时才捕获目标属性。瞬时入口另见 `AbilitySystemComponent.cpp:898–908`。
2. `CaptureAttributeForGameplayEffect` 选择复制聚合器或保留引用。快照复制基础值与通道，读取时仍能按传入参数求值（`GameplayEffect.cpp:2280–2289,3751–3763`，`GameplayEffectAggregator.cpp:579–583,653–665`）。非快照捕获把活跃句柄登记为依赖者，按变化的聚合器匹配刷新（`GameplayEffect.cpp:2389–2414,2542–2566,4196`）。
3. `GameplayEffectAggregator.cpp:585–649,668–699` 的 `BroadcastOnDirty` 批处理期间以集合去重，最外层退出再广播。普通广播通知属性并复制依赖列表遍历。深度计数超过 10 时转递归回调，跳过普通依赖传播。这里没有环路收敛保证，脏集合也不保存每次变化的顺序。
4. `GameplayEffect.cpp:3368–3424,3488–3504` 的 `OnMagnitudeDependencyChange` 逐项检查并更新相关幅值，仅对未抑制且无周期者收集属性、重挂聚合项。周期执行还会再次计算幅值。

## 叠加的身份、载荷与两只计时器

- `GameplayEffect.cpp:3507–3531` 的 `FindStackableActiveGameplayEffect` 跳过瞬时与禁用叠加者，在目标容器线性查找同定义项。按来源聚合还要求发起者 ASC 非空且相同，按目标聚合不比较来源。
- `ApplyGameplayEffectSpec` 在**旧层数已等于上限**时进入溢出处理。先应用关联的溢出效果，若拒绝且要求清栈，再移除原效果。因此拒绝主申请仍可能有副作用。从 2 层一次加 2 层、上限 3 时，此分支只截到 3，不调用溢出处理（同文件 3533–3553、4008–4055）。
- 接受叠加会注销旧捕获回调，保留活跃句柄，换入新 Spec 并写合并层数，重新捕获目标与登记依赖。旧的各层没有各自独立的 Spec 和截止。即使层数未变也会走 `OnStackCountChange`，其中全量刷新聚合项受新旧层数不同的条件限制（同文件 4059–4079、4153–4196、4271–4282、3427–3467）。
- 时长刷新与周期重置分别判断。`NeverRefresh` 跳过重启起点和本次时长定时器重设，Spec 的时长计算仍在。允许刷新时起点取当前世界时间。`NeverReset` 跳过本次周期安排。安排周期时，可选的首发通过 `SetTimerForNextTick` 另行登记，再设置循环定时器（同文件 4081–4097、4199–4253、4865–4873）。首发委托的入队时机见 `TimerManager.cpp:640–676`，不在施加调用栈内同步执行。

## 抑制、截止与重入

- `GameplayEffectComponents/TargetTagRequirementsGameplayEffectComponent.cpp:19–34,72–115,118–158` 分离应用条件、持续条件和移除条件。监听相关标签的出现与消失，变化时先查移除，再按持续条件切换抑制。`AbilitySystemComponent.cpp:288–331` 的 `SetActiveGameplayEffectInhibit` 批量撤挂贡献和标签，回调可使句柄失效。
- `GameplayEffect.cpp:4286–4309,4354–4368,4464–4495` 中初次激活也经抑制切换。被抑制时跳过周期执行，时长照走。恢复时权威端按策略保留周期、重置周期或另排一次执行并重置。每次实际执行后可通知目标与来源。
- 同文件 5053–5174 的 `CheckDuration` 按句柄重查当前起点及持续时间，处理已过期或容差内到期。策略可清整栈、减一层并刷新，或仅刷新。只有整栈退出或减到最后一层退出时才检查末次周期。若周期计时器仍存在、剩余时间不大于容差且未抑制，则先执行一次。回调若已移除该效果立即退出，否则清周期再移除。
- `TimerManager.cpp:251–267,997–1014,1032–1069,1094–1103` 的堆仅比较截止时间，`Tick` 以严格大于触发，循环项一次算出 `trunc((当前时间 − 截止) / 周期) + 1` 次并连续调用，期间可被取消或限制每帧一次。若 A 首次在 2、周期 2，B 单次在 3，一步到 5，无中途修改时可得到 A、A、B。逐次推进到 2.5、3.5、5 则为 A、B、A。单效果末次检查没有提供跨效果的同刻全序或跳步等价。
- `GameplayEffect.cpp:4499–4540,4565–4606,4624–4649` 的部分移除只减层并通知。完整移除先标待删、撤销生效项、清外部依赖、广播移除，再清计时器。已有外层锁时延迟物理删除。数组空间不足的新增可进入待加链表，最外层 `DecrementLock` 归并、交换删除并清理句柄（同文件 4101–4143、6137–6207）。作用域锁保护遍历期间的存储，溢出、条件效果和移除通知都可重入，不能据此推导失败回滚或重试只执行一次。
