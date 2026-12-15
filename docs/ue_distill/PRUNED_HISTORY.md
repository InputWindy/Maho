# 裁剪后，还能认出哪一笔撤回？

沿用[第五轮的共同标定](PREDICTION_DEPENDENCIES.md)。A、B 合用可证明宽度不足，C 单独也能证明。两条历史都收到三份报告，裁剪后都只留下同一提示和报告数。第一条的 C 用标定 S，第二条用独立标定 T，A、B 都用 S。此时新到的权威修订撤销旧 S。第一次重新读证据时，前者已不能证明，后者仍有 C。若已丢失 C 的来历，连该不该隐藏提示都不能由剩下的信息决定。过去已执行的同一笔付费，在两条历史中都不能因重新取证而再扣一次。

只读核对 UE 5.6.1，`Engine/Build/Build.version:2–5`，CL 44394996，未运行 UE。以下三个系统分别处理移动、复制状态和模拟提示，各自的确认范围不同。

## 客户端能否定位旧动作

`Engine/Source/Runtime/Engine/Private/Components/CharacterMovementComponent.cpp` 中，8757 调用 CreateSavedMove。12063、12141–12152 显示默认上限为 96，达到上限再创建时记录警告，释放并清空整个 SavedMoves。正常确认则由 12224–12248 的 AckMove 保存最后一次确认并删除至该项为止的前缀。

10744–10799 的 ClientHandleMoveResponse 在普通位置修正分支调用 ClientAdjustPosition_Implementation。10979–11038 先查基座，缺基座时相对位置修正直接返回，绝对位置仍可继续。12200–12222 的 GetSavedMoveIndex 在上次确认不属于时间戳重置前的旧段时，可提前排除不晚于它的时间戳。否则逐项找相等时间戳。找不到也返回 INDEX_NONE，调用方在确认、换算位置之前就退出。**已确认的旧动作与因超限遗失的未确认动作可以落入同一返回分支。** 这里无法单凭查找失败判定一笔权威撤回已处理。

## 复制基准失效后，谁还可以引用它

以下路径相对 `Engine/Source/Runtime/Experimental/Iris/Core/Private/Iris/ReplicationSystem/`。W 为 `ReplicationWriter.cpp`，R 为 `ReplicationReader.cpp`。

- W 1778–1806 的 ProcessDeliveryNotification 分送交付与丢包结果。1202–1215、1714–1722 分别把有效的新基准提升为已确认、通知丢失并清除待确认项。W 2455–2488 的 WriteObjectAndSubObjects 按连接、对象和已确认索引查找压缩基准。若该基准已失效，3962–3976 的 InvalidateBaseline 连同该对象在途记录中的新基准索引一起清除，避免旧回执重新确认它。建立新基准时还要把在途变化补入变化掩码，按复制条件再过滤。
- W 2564、2241–2268 的 SerializeObjectStateDelta 在没有已确认基准时按掩码写非差分状态。R 1330、681–725 的 DeserializeObjectStateDelta 依发送端的索引选择读法。若指定差分基准，710 用 check 要求本地槽已存在。1345–1374 从接收状态建立或覆盖新基准，更新前后索引。这里没有在接收端丢失指定槽后自动补齐历史的分支。

这条路径说明，失效也要覆盖仍可能晚到的确认。按掩码复制的单对象状态并不保证路段、许可、报告及标定在同一个修订上齐备。比如仅收到恢复后的 A、B 清单，若不知它是否覆盖 C，就不能把缺行解释成 C 已撤回。

## 已裁掉的提示如何避免重复派发

以下路径相对 `Engine/Plugins/Runtime/NetworkPrediction/Source/NetworkPrediction/Public/`，N 为 `NetworkPredictionCues.h`。接续[第一轮的重演核对](POSE_TIME_AND_RECONCILIATION.md)，只看固定步自主代理。

1. `NetworkPredictionSerialization.h:396–443` 的 TFixedTickReplicator_AP::NetRecv 读最后消费的输入帧和服务器输出帧，交给 NetRecvSavedCues 的是服务器帧。N 602–644 先查复制目标，再丢弃不晚于上一次 LastRecvFrame 的有帧号记录。即使旧提示已被裁掉，这道检查仍在。N 670–671 在整批末尾直接赋入接收进度。这里没有自行验证前缀连续性或取历次最大值。
2. N 327–336、615、646–668 只在本批开始前已有的记录中按类型和载荷等价性查找，命中就标为网络确认。这个比较没有强制区分同载荷的两次发生，也不在刚追加的同批记录里去重。
3. `Services/NetworkPredictionService_Finalize.inl:60` 经 `NetworkPredictionDriver.h:471–475` 调用 DispatchCueRecord。N 676–721 对已被进度越过却未获确认的提示、重演未匹配的待撤项分别触发撤销。728–769 检查是否已经派发及是否到时。按帧裁剪时，接收进度为正才取它与当前帧减窗口的较小值，否则只按窗口。733–737、785–800 删除到最后一个满足裁剪条件的下标为止的前缀。

**适用边界。** 丢弃旧帧冗余提示的前提是以后不再需要接纳这些帧上的新事实。一次新修订可以指向很早发生的 S，按 S 的采样时刻过滤会漏撤。反过来，只记最新收到的修订号也无法证明中间没有缺项。还要分清证据恢复与外部效果处理。若删掉已付费记录，恢复一份完全正确的宽度证明仍不能判断重送的确认是否应再执行。上述调用点没有提供跨进程的扣费防重保证。
