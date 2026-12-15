# 姿势求值、动作时间与预测修正

## 先看两个无法从画面还原的过程

**反例一。** 设循环长度为 4 个刻度，局部姿势首尾相同，根每圈沿同一轴走 1 米，点标记在相位 1。从绝对刻度 0 到 8 只求两次姿势，和停在 0 的两次姿势完全相同。前者却有 2 米根位移和两次标记，后者两者都为零。再让两个静止片段的根原点相差 10 米。改变权重会移动混合后的根位置，但两个片段的区间位移始终都是零。只看混合结果相邻两帧的差，会把换片误判为角色行走。

**反例二。** 服务器在输出帧 105 确认已用客户端输入 40。客户端已算到本地状态 44。若输入 40 是一次开门，恢复后又从 40 开始消费，就会再开一次。即使门的终态相同，音效和计数也可能重复。再让两份状态在位置和整数动画刻度 3 上相同，余量分别为 0.75 与 0.25。下一步增加 0.5 刻度，仅前者跨过标记 4。仅比较位置会漏掉足以改变未来事件的差异。

以下为 UE **5.6.1，CL 44394996** 本机源码走读，版本来自 `Engine/Build/Build.version`。反例和实验均为推演，未运行 UE。行号按该版本记录。Maho 对照基线为 `35b3951`。本文不定义新增协议或接口。

## 动画 · 源码观察

本节路径相对 `Engine/Source/Runtime/`。表内 `A/` 代表 `Engine/Private/Animation/`，`C/` 代表 `Engine/Private/Components/`。

| 核对点 | 位置与实际行为 |
| --- | --- |
| 哪个时钟被跳过 | `C/SkinnedMeshComponent.cpp:5612–5663` 的 `FAnimUpdateRateParameters::SetTrailMode` 分开决定跳过更新和跳过求值，允许更新而不求值。跳过更新的秒数记入偏移，之后转为 AdditionalTime。`C/SkeletalMeshComponent.cpp:1840–1895` 的 `ShouldTickAnimation`、`TickPose` 区分外部时钟、更新频率优化和正常更新。只有更新分支调用 TickAnimation。 |
| 何时取姿势 | `A/AnimNode_SequencePlayer.cpp:85–105,120–142` 的 `FAnimNode_SequencePlayerBase::UpdateAssetPlayer` 计算播放率并建立 Tick 记录。`Evaluate_AnyThread` 给 GetAnimationPose 传入已累积的时间、区间记录、提取根运动标志和循环方式。这个序列节点的求值入口没有再推进播放时间。 |
| 切换时保留什么 | `AnimGraphRuntime/Private/AnimNodes/AnimNode_BlendListBase.cpp:185–264,291–365` 的 `FAnimNode_BlendListBase::Update_AnyThread` 从当前权重设置新目标，按时间推进并归一化。指定 ResetChildOnActivate 且当前权重足够低才重新初始化该子树。AlwaysTickChildren 可让零权重子树继续更新。`Evaluate_AnyThread` 只取相关姿势，按配置混合局部姿势、曲线和属性，可使用逐骨权重。 |
| 相位交接 | `A/AnimSync.cpp:132–148,172–193` 的 `FAnimSync::TickAssetPlayerInstances` 延续上次组长度比例，并在标记名仍有效时把上次结束位置作为起点。新领播者可覆盖同步位置。`A/AnimSequence.cpp:4163–4242` 的 `GetMarkerSyncPositionFromMarkerIndicies` 和 `GetCurrentTimeFromMarkers` 以相邻标记及其间比例编码、还原时间，处理跨循环边界。 |
| 标记不可用时 | `A/AnimSequenceBase.cpp:501–595` 的 `UAnimSequenceBase::TickAssetPlayer` 令领播者按播放率推进。可用标记但起点无效的跟随者可自行推进。关闭标记同步的跟随者按组的前后长度比例映射时间，再从差值及方向处理一次跨界。此分支前后时间相等时，初值为零的 DeltaTime 保持为零，无法由这两个比例恢复整圈数。 |
| 区间与根 | `A/AnimSequence.cpp:1530–1587` 的 `UAnimSequence::HandleAssetPlayerTickedInternal` 和 `ExtractRootMotion` 读取前时刻和带符号增量，按片段边界切分并复合。`A/AnimSync.cpp:85–103,217–226,339–354` 在 RootMotionFromEverything 模式下按各自根运动权重累加领播和跟随资产的提取量。`A/AnimSequence.cpp:1821–1855` 的 `GetBonePose` 传递根锁定设置，压缩路径在 `A/AnimationDecompression.cpp:273–277` 的 `DecompressPose` 中有条件地重置根骨。 |
| 谁消费根位移 | `C/SkinnedMeshComponent.cpp:5700–5723` 的 `GetInterpolationAlpha` 与 `GetRootMotionInterp` 在 TrailMode 可返回不同值，后者返回 1。LookAheadMode 按时间分摊。`C/SkeletalMeshComponent.cpp:4262–4275,4294–4310` 的 `ConsumeRootMotion` 及内部函数调用 `A/AnimInstance.cpp:4012–4027` 的 `ConsumeExtractedRootMotion`，按比例分别处理不取、全取并清空、部分消费。 |
| 点与持续通知 | `A/AnimSequenceBase.cpp:384–429,439–479,1076–1081` 的 `GetAnimNotifies`、`GetAnimNotifiesFromDeltaPositions` 和 `HandleAssetPlayerTickedInternal` 按区间收集。按实际触发时刻，零时长点正向属于 (前, 后]，反向属于 [后, 前)。持续通知按区间重叠判定，零步长也可重叠。跨圈收集有循环次数上限，不能据此保证任意跨度无损。 |
| 入队条件 | `Engine/Classes/Animation/AnimationAsset.h:938–946` 的 `FAnimAssetTickContext::ShouldGenerateNotifies` 返回是否领播。`A/AnimNotifyQueue.cpp:52–72` 的 `FAnimNotifyQueue::AddAnimNotifiesToDest` 还允许显式开启跟随通知，并检查权重、服务器选项、过滤和概率。状态通知使用 AddUnique，点通知用 Add。 |
| 显示缓存与层级 | `C/SkeletalMeshComponent.cpp:2720–2739,4680–4742` 的 `RefreshBoneTransforms`、`ParallelDuplicateAndInterpolate` 检查缓存规模，分别决定求值和插值。在这条插值路径中先插局部骨变换，再重建组件空间，同时处理曲线和属性。`Engine/Private/SkinnedAsset.cpp:450–456,487–512` 的 `USkinnedAsset::FillComponentSpaceTransforms` 标量路径要求父在子前，以子局部变换和父组件空间变换求子组件空间，并归一化旋转。 |

### 推论与适用前提

- **局部姿势随求值时刻取样。** 同一骨架映射、父链、所需骨集合、曲线和属性版本下，才可复用局部缓存。相同骨数不能证明映射相同。权威碰撞若读取某骨骼的当前位置，该骨及其祖先在该读点就有求值需求。只影响显示的插帧误差不能改变玩法。
- **相位描述动作进行到哪里。** 两段长度相同的动作也可能有不同的支撑期。切换时先明确重启、继续独立时间或按组同步。标记同步需要可匹配的相邻标记、播放方向和足以消除重名歧义的上下文。若后续需要知道经过了几圈，还要保存带方向的展开时间或等价的区间记录。
- **根运动描述经过的变换。** 位移来源、混合权重生效时刻和已消费区间必须能追溯。仅在播放率、权重、驱动模式与所有中途可观察结果允许合并时，才能把跳过的更新折成一次长更新。中途转向、阻挡、换主或通知反过来改变状态时应按读点分段。Maho [距离驱动](../LOCOMOTION_STEP.md)使用实际位移推进动作，[根驱动](../ROOT_MOTION_WORLD_STEP.md)使用动作区间产生位移意图。两者在同一平移轴上不能重复计入。
- **事件描述穿过了什么。** 点、状态开始、持续和结束有不同的观测条件。两段资产都含同名落足通知时，需要指定哪一次落足拥有业务含义。既不能靠显示求值次数触发，也不能只凭名称去重。以上只核对序列、同步组和 BlendList 路径，不外推到所有蒙太奇、程序动画或求值节点。

## 网络 · 源码观察

本节路径相对 `Engine/Plugins/Runtime/NetworkPrediction/Source/NetworkPrediction/`，`S/` 代表 `Public/Services/`。限定固定步自主代理与对应服务。独立时间步、传统角色移动复制和其它物理复制实现另有路径。

| 核对点 | 位置与实际行为 |
| --- | --- |
| 输入到达与消费 | `Public/NetworkPredictionSerialization.h:116–155` 的 `TFixedTickReplicator_Server::NetRecv` 按输入帧窗口读取，已收或已消费的命令只读过。未断粮时可复制上一输入补缺，断粮恢复时可越过缺帧。`S/NetworkPredictionService_Input.inl:112–168` 的 `TRemoteInputService::ProduceInput` 分开记录收到和消费的位置，处理溢出、等待积累和按序取下一条。这里没有把迟到输入插回已经结算的服务器历史。 |
| 确认映射 | `Public/NetworkPredictionSerialization.h:375–382,396–444,449–475` 的 `TCommonReplicator_AP::NetSend`、`TFixedTickReplicator_AP::NetRecv/NetSend` 传递最后消费的客户端输入帧、服务器输出帧、同步状态、辅助状态、物理序列化数据与 Cue。已知消费帧时，偏移量为服务器帧减消费帧再减 1。尚未消费任何输入时采用独立分支，不能把偏移初值当实测确认。 |
| 步内读写 | `Public/NetworkPredictionTickState.h:94–106` 的 `FFixedTickState::GetNextTimeStep/GetNextServiceTimeStep` 将本地输入槽 n 和输出槽 n+1 映射到服务器时间。`S/NetworkPredictionService_Ticking.inl:24–43,114–140` 的 `TTickUtil::DoTick` 与 `TLocalTickServiceBase::Tick_Internal` 从输入槽读 InputCmd、SyncState、AuxState，先延续辅助状态再允许写出。自主代理重演时保留后续输入，模拟代理的输入复制有专门分支。 |
| 修正读点 | `S/NetworkPredictionService_Rollback.inl:67–106,123–148,173–210,216–254` 的 `TFixedRollbackService::QueryRollback/PreStepRollback/StepRollback/ApplyCorrection` 按帧偏移找到历史槽，用模型比较同步与辅助状态，可另查物理。首次回退先注入该帧修正、通知 Cue，再恢复所管理实例的历史状态，包括未单独请求修正的碰撞参与者。后续步按帧注入其它修正。 |
| 跨服务顺序与限制 | `Private/NetworkPredictionWorldManager.cpp:161–181,190–199,205–263` 的 `UNetworkPredictionWorldManager::ReconcileSimulationsPostNetworkUpdate_Internal` 选最早请求，仅当回退帧早于 PendingFrame 时循环到原头部之前。每步所有服务先 PreStepRollback 再 StepRollback。等于或超前分支只记录日志。**该版本第 195 行的物理解算器分支有 check(false)，第 196 行 RewindToFrame 被注释。** 不能以这段流程为完整刚体倒带已可用的证据。 |
| 重演期间的副作用 | `Public/NetworkPredictionCueTraits.h:87–94,140–147` 的 Weak 不复制、不重演，Strong 复制并允许重演。`S/NetworkPredictionService_Ticking.inl:102–109` 的 BeginRollback 通知分发器。`Public/NetworkPredictionCues.h:804–824,462–518` 的 `NotifyRollback` 标记待撤销记录，`FNetSimCueDispatcher::Invoke` 在 Resimulate 上下文匹配到旧记录后取消其待撤销标志并抑制重复调用。 |
| 确认、撤销与匹配粒度 | `Public/NetworkPredictionCues.h:327–336,602–671,676–721,739–769,784–800` 的 `FSavedCue::NetIdentical` 按类型及载荷等价性比较。`TNetSimCueDispatcher::NetRecvSavedCues` 过滤已确认旧帧并匹配既有记录，646–648 明示匹配基本忽略调用时刻。`DispatchCueRecord` 对未确认且被确认进度越过、或重演未再出现的记录发出回滚回调，对已派发记录避免再派发，并按窗口清理。 |

### 推论与适用前提

恢复边界取决于下一步会读取什么。对输出状态 X[n] 和产生下一状态的输入 I[n]，从校正后的 X[k] 重演到头部 X[h] 需要 I[k] 到 I[h−1]。在第一个网络反例中，偏移为 64，本地确认状态为 41，依次重放 41、42、43。确认收到了某个输入包，不能单独证明该输入已经影响某个服务器状态。服务器是否允许历史重算是另一项明确的玩法决定。

| 必须可恢复或可重建的信息 | 缺失时最早可能出现的偏差 |
| --- | --- |
| 会话、对象身份与寿命、控制来源和授权期、输入帧与输出帧映射、步长、修订标识 | 重生后命中旧对象，换主后旧命令生效，或重复消费边界输入 |
| 边界上的运动状态与模式、计时器和效果、AI 记忆与路线进度、随机流、动画片段与展开时间、余量、转场状态、已消费根区间和持续通知集合 | 当前姿势相同，下一步的目标、位移、标记或到期事件不同 |
| 后续有序输入，区分保持值和一次性边沿，记录缺样裁决与外来结果的生效步 | 缺帧复制把一次按下变成多次操作，或把当前手柄值用于所有历史步 |
| 每步参与求解的障碍、其它对象、查询原点与内容版本，或能够一致重建它们的历史 | 用今天的门位置重算昨天的接触。跨对象回退只恢复一方也会改变结果 |
| 预测事实、已派发记录、外部确认进度和撤销能力 | 一次视觉效果重复出现，已取消效果仍保留，或外部账目重复入账 |

这些是按模型依赖选择的恢复条件。不可变数据可以通过仍然有效的版本引用重建，纯显示缓存可以失效后重新求值。每个网络包都携带全部历史没有必要。Maho 的 [MPS1](../POSE_REPLICATION.md) 只给观察者提供身份、寿命、步、连续段、实际位姿与动画时钟，缺少自主预测所需的输入确认和历史依赖。其两样本显示窗口无法充当回退历史。

重演需要重新计算业务状态，同时保留外界已经观察到的记录。若对外输出也跟着模拟状态一起回退，重演者将忘记哪些效果已经发出。可逆表现按稳定发生身份匹配，例如对象寿命、动作实例、循环序号、标记和同次发生的序号。还应比较载荷，区分保留、替换、新增和撤销。仅以类型或相似时间比较会吞掉合法邻近事件。已不可逆的操作应等权威确认，并由接收方按业务身份幂等处理。有限窗口和撤销回调都无法单独保证外部操作恰好一次。缺少历史或依赖版本时，需明确报告无法重演并重新取得一致基准。

## 可证伪实验 · 尚未执行

| 改动一个条件 | 预期与失败判据 |
| --- | --- |
| 动作更新每步执行，显示分别每 1、2、4 步求值，同一时刻额外求值一次。使用开头的双圈轨道 | 每条轨迹在共同的直接采样点局部姿势相同，累计根意图 2 米，标记恰在 1、5 出现。插值显示允许滞后。重复求值改变游标、根消费量或事件数即失败。另把更新也合并，并在步 3 换向，检验是否丢失中途读点。 |
| 父骨绕轴从 0 转至 180°，子骨局部平移固定为垂直于轴的 1 米，无缩放。单独比较局部插值和子端点直接线性插值 | 中点时正确重建的父子间距仍为 1 米，直接插子端点得到 0。再换同骨数但不同父链的骨架，旧缓存不得沿用。 |
| 两片段时长均为 1 秒。同名标记对分别位于 (0.1, 0.5)、(0.2, 0.8)。在第一段 0.3 秒切换领播，另测无标记模式 | 同步标记间比例为 0.5，匹配该对时第二段时刻为 0.5 秒。按整段比例则为 0.3 秒。对静止但根原点不同的两段执行原地转场，区间根位移应为零。 |
| 本地预测至 44，收到 (105, 40) 的权威修正，再重复同一修正并延迟交付旧包。让唯一差异先后为游标余量、移动门历史、一次输入边沿 | 对照从完整基准直接运行的逐步状态、阻挡和事件。第一轮只重演三个区间，输入 40 不重付。重复修正不新增外部效果。删除必要历史再试，应显式拒绝错误重演。 |
| 同一动作连续两次产生同名落足，给它们不同发生序号。第一次修正保留两次，第二次只保留后一次并新增另一项 | 若均为可撤销表现，保留项不重发，前一次只撤销一次，新增项只发一次。只按名称匹配的对照应暴露漏发或漏撤。另用不可逆计数验证确认前为零，确认重传后仍只增加一次。 |
