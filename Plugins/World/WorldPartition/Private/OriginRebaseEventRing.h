/// @file
/// @brief LWC 原点重定事件的**有界多消费者游标环**（第 3 层内部机制，零 Delegate）。
///
/// 语义与 `Plugins/Foundation/Common/FileWatch` 的 `ReadEvents` 完全一致，因为它们是同一个 Maho 范式：
///   - **事件是值，不是回调。** 没有任何 `Delegate` / 注册步骤；每个消费者自己持有一个
///     `std::uint64_t` 游标，读事件不会"消费"别人的那一份。
///   - **序号从 1 起、严格递增。** `Reset` 也不会复用旧序号（一个还握着旧游标的消费者永远不会收到
///     一条"看起来更旧"的事件）。
///   - **环有界（64 条），游标是消费者的。** 落后超过容量的消费者从**最旧的一条保留事件**恢复，而不是
///     重放垃圾或静默丢序 —— 这正是"无漏收"可以被测出来的边界。
///   - **读是纯只读的。** `Read` 只推进调用方传进来的游标，因此 HUD / 物理 / 导航可以同时订阅。
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace Maho::WorldPartitionDetail
{

/// @brief 原点重定事件环。
class COriginRebaseEventRing
{
public:
	/// @brief 环容量：一次原点重定至少间隔"走过一个吸附格"，64 条足够覆盖任何诊断窗口。
	static constexpr std::uint32_t KCapacity = 64;

	/// @brief 清空事件并复位序号（`Reset` 是唯一的"换世界"入口）。
	void Reset() noexcept
	{
		Events.clear();
		NextSequence = 1;
	}

	/// @brief 追加一条事件（`Sequence` 由环分配）。环满时丢掉最旧的一条。
	void Push(FWorldOriginRebaseEvent Event)
	{
		Event.Sequence = NextSequence;
		++NextSequence;
		if (Events.size() >= KCapacity)
		{
			Events.pop_front();
		}
		Events.push_back(Event);
	}

	/// @brief 读出比 `InOutCursor` 更新的事件，并把游标推进到读到的最后一条。
	///
	/// @param InOutCursor 入：本消费者最后看到的序号（0 = 还没读过）。出：本次读到的最后序号
	///                    （没有新事件时保持不变）。
	/// @param OutEvents   先清空，再按序号升序追加。
	/// @return 本次读到的事件数。
	[[nodiscard]] std::size_t Read(std::uint64_t& InOutCursor,
		std::vector<FWorldOriginRebaseEvent>& OutEvents) const
	{
		OutEvents.clear();
		if (Events.empty())
		{
			return 0;
		}

		// 落后超过容量：从最旧的一条保留事件恢复（不重放、不丢序）。
		std::uint64_t Cursor = InOutCursor;
		const std::uint64_t Oldest = Events.front().Sequence;
		if (Cursor + 1 < Oldest)
		{
			Cursor = Oldest - 1;
		}

		for (const FWorldOriginRebaseEvent& Event : Events)
		{
			if (Event.Sequence <= Cursor)
			{
				continue;
			}
			OutEvents.push_back(Event);
			Cursor = Event.Sequence;
		}
		InOutCursor = Cursor;
		return OutEvents.size();
	}

	[[nodiscard]] std::uint64_t GetLatestSequence() const noexcept
	{
		return (NextSequence > 1) ? (NextSequence - 1) : 0;
	}

	[[nodiscard]] std::uint32_t GetCount() const noexcept
	{
		return static_cast<std::uint32_t>(Events.size());
	}

private:
	std::deque<FWorldOriginRebaseEvent> Events;
	std::uint64_t                       NextSequence = 1;
};

} // namespace Maho::WorldPartitionDetail
