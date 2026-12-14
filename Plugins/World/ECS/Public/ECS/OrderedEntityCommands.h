/// @file Logical producer order for structural commands, independent of worker assignment.
#pragma once

#include <ECS/EntityCommandBuffer.h>

#include <algorithm>
#include <compare>

namespace Maho
{

/// A producer owns a stable logical range. Never derive Source from a worker,
/// storage row or chunk number. Recording order supplies the final tie breaker.
struct FEcbSource
{
	std::uint32_t Phase = 0;
	std::uint32_t System = 0;
	std::uint64_t Source = 0;

	auto operator<=>(const FEcbSource&) const noexcept = default;
};

/// Sort P producer keys once, then record into distinct slots directly. At the
/// barrier the raw slot order already matches the plan. No command sort or
/// payload copies on merge. The plan and arena capacities survive playback.
class FOrderedEntityCommands
{
public:
	explicit FOrderedEntityCommands(std::span<const FEcbSource> Sources, FEcbLimits Limits = {})
		: Order(Sources.begin(), Sources.end())
		, Buffer(Order.size(), Limits)
	{
		if (!std::is_sorted(Order.begin(), Order.end()))
		{
			std::sort(Order.begin(), Order.end());
		}
		bValid = std::adjacent_find(Order.begin(), Order.end()) == Order.end();
	}

	[[nodiscard]] bool IsValid() const noexcept { return bValid; }

	/// Exactly one writer per declared source per pass, including empty ranges.
	/// An unknown or repeated source rejects the entire pass before playback.
	[[nodiscard]] FEntityCommandBuffer::FParallelWriter Record(FEcbSource Source) noexcept
	{
		const auto It = std::lower_bound(Order.begin(), Order.end(), Source);
		const auto Slot = bValid && It != Order.end() && *It == Source
			? static_cast<std::size_t>(It - Order.begin()) : Buffer.SlotCount();
		return FEntityCommandBuffer::FParallelWriter(Buffer, Slot, true);
	}

	/// Driver only, after joining the producers. Validates recording completeness.
	[[nodiscard]] bool Ready() const noexcept
	{
		if (!bValid || !Buffer.CanPlayback())
		{
			return false;
		}
		for (std::size_t I = 0; I < Order.size(); ++I)
		{
			if (!Buffer.Buckets[I].Sealed)
			{
				return false;
			}
		}
		return true;
	}

	/// True means the complete recording was submitted to raw Playback. That
	/// void API skips expired targets and does not report individual operation
	/// failures or roll back previously executed operations.
	[[nodiscard]] bool TryPlayback(IECSRegistry& Registry)
	{
		if (!Ready())
		{
			return false;
		}
		Registry.Playback(Buffer);
		return true;
	}

	/// Abandon a pass only after all producer tasks and writers have exited.
	void Clear() noexcept { Buffer.Clear(); }

private:
	std::vector<FEcbSource> Order;
	FEntityCommandBuffer Buffer;
	bool bValid = false;
};

} // namespace Maho
