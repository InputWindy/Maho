# 站在移动平台上，重演角色能否重现落足？

## 先分清谁移动了

设角色在平台上站定，平台向前平移 3，另一角色在静止平台上主动走 3。两者世界位移相同。若步态只由实际自主行走驱动，前者应保持原时钟，后者应前进 3 个距离单位。[Maho 的 AdvanceLocomotion](../../Plugins/World/GameWorld/Public/GameWorld/LocomotionStep.h)（`35b3951`，第 36、63–66 行）取本次求解前后的中心距离。判断它能否复用，先要知道随台移动算进了哪个区间。

再让两份历史中角色和平台都从 0 出发，前方固定墙的净空为 3。假定先无阻随台平移 +1 或 −1，再申请向前走 3，遇墙即停。两次自主行走分别在走完 2 时受阻和走完 3 时仍未碰墙。若下个标记恰差 3，只有后一份历史落足。即使下步让平台都回到 0，已有的接触和通知仍不同。这里给定了运动次序和步态规则，未假设连续同时运动会给出相同答案。

## UE 5.6.1 的读点

版本见 `Engine/Build/Build.version:2–5`，CL 44394996。下文限定传统角色移动组件的同步路径及自主代理修正。行号默认相对 `Engine/Source/Runtime/Engine/Private/Components/CharacterMovementComponent.cpp`。只读源码，未运行 UE。

### 跟随基座与主动行走

| 读点 | 观察 |
| --- | --- |
| `PerformMovement` 2741、2932、3013，`MaybeUpdateBasedMovement` 和 `MaybeSaveBaseLocation` 2392–2444，`PostPhysicsTickComponent` 1771–1785 | 在进入 StartNewPhysics 前检查基座。使用相对位置且基座未受物理模拟驱动时立即更新。受模拟驱动时登记物理后更新，模式 2 在此之前也更新。不能统一假定每步只跟随一次且总在行走之前。 |
| `SaveBaseLocation` 3097–3128，`UpdateBasedMovement` 2454–2491、2531–2550 | 保存基座位置、旋转，按条件另存角色相对位置。跟随时重新读组件和骨名所指的变换，读取失败即返回。常规重力下用旧变换将胶囊底部转入局部空间，再用新变换转回，计入平面约束。自定义重力另有分支。 |
| `UpdateBasedMovement` 2552–2594，`OnUnableToFollowBaseMove` 2621–2624 | 快速路径假设没有其它障碍，可直接设置位姿。另一条路径请求扫掠，比较实际终点与期望终点，差异超出近零判定才调用回调。默认回调为空。平台走完不保证角色跟足。 |
| `StartNewPhysics` 3443–3451，`PhysWalking` 5600–5613，`MoveAlongFloor` 5430–5481、5499–5503 | 步行模式中非零移动可进入沿地面扫掠。初始穿入、可走斜面、尝试上台阶、沿表面滑动有不同处理。单轴遇墙即停只覆盖受限情形。 |

**可推翻的简化。** 只有实际随台位移等于平台平移量、无其它被动位移时，两者从世界净位移中相减才给出自主净位移。设平台推进 2，站立者随台推进 1 后被墙挡住，期间未迈步。相减得到 −1，取模会虚增步态。若允许滑移或脱离，先要区分随台受阻与行走受阻。旋转基座还涉及接触点相对旋转中心的位置。

### 修正时用哪一刻的平台

1. **相对位置的转换。** `ClientAdjustPosition_Implementation` 11001–11039、11061–11119 收到有基座却未能解析的相对位置时，直接忽略该修正。绝对位置仍可使用，满足条件时会在新位置找地面。匹配移动记录后，先确认该记录，再对相对位置调用 TransformLocationToWorld。设置位置、速度、移动模式和基座后重新保存基座，置位 bUpdatePosition。
2. **基座存在也可能读错时刻。** 同目录上一级 `Character.cpp:691–740` 的 `MovementBaseUtility::GetMovementBaseTransform` 读取调用时的组件或插槽变换，没有按移动时间戳取样。骨名无效时输出组件变换并返回失败。TransformLocationToWorld 依然写出换算结果并传递失败值。上述修正处第 11034 行没有检查该值，与第 2474–2477 行跟随时的检查不同。基座身份可解析、目标骨骼有效、变换属于指定历史步是三项独立条件。
3. **确认前缀。** `FNetworkPredictionData_Client_Character::GetSavedMoveIndex` 和 `AckMove` 12200–12248 按时间戳匹配，考虑时间戳重置。未匹配时修正处第 11018–11025 行返回。匹配后保留最后确认记录，从 SavedMoves 移除截至该项的整个前缀。
4. **重演剩余移动。** `TickComponent` 1683–1691、`ClientUpdatePositionAfterServerUpdate` 8409–8449、8461–8494、8517 对自主代理处理该标志。根组件正在模拟物理或没有剩余记录时不执行重演循环。循环逐项调用 PrepMoveFor、MoveAutonomous、PostUpdate。第 10423–10465 行的 MoveAutonomous 调用 PerformMovement，但其后普通非根运动的 TickCharacterPose 要求 bClientUpdating 为假，重演循环期间此标志为真。不能据移动重算次数推出动画通知次数。
5. **记录覆盖范围。** `FSavedMove_Character::SetInitialPosition` 12450–12469、`PostUpdate` 12491–12499、12514–12527 记录角色起止状态、基座引用和骨名，按条件记录相对位置、起始基座旋转及相对加速度。PrepMoveFor（12936–13010）处理根运动、跳跃等状态。这里没看到逐条恢复平台轨迹。`GetRevertedLocation`（12643–12659）可按当前附着点或基座换算旧起点，见 `ReplicateMoveToServer` 8767–8788 的待发移动合并检查，不应把它当作上述重演循环的历史平台恢复步骤。

## 六章交界处的验收预期

- [规则与接触](SIMULATION_RULES_AND_CONTACTS.md)说明预检、扣费与物理写回的范围。固定逻辑次序，交换双方完成顺序，先查逐笔授权、扣费归属，再比较各自实际随台量、行走量与阻挡。相同余额不足以证明同一个人取得使用权。
- [感知与路径](AGENT_INFORMATION_AND_ROUTES.md)指出发单时可能重新查询目标。若观察者只获延迟报告，在其它可见输入相同时，报告交付前两世界的行动、路线及申请应相同。重演也要按当时已交付的证据发单。若角色已获自身碰撞反馈，须先核对观察历史是否仍相同。接触求解依赖对应步真实几何，沿用过时报告同样会出错。
- [动画与修正](POSE_TIME_AND_RECONCILIATION.md)另查了 NetworkPrediction 服务与 Cue。这里没有假设传统角色移动会调用该服务。沿用开头的墙例，保持申请相同，逐步核对接触、展开时钟、落足身份与载荷。仅在确认后执行的效果另查重复交付。若不能还原影响阻挡的平台轨迹或等价结果，就不能宣称精确重演。显式报告缺失是本实验的要求，UE 上述忽略修正的分支并未提供这项保证。
