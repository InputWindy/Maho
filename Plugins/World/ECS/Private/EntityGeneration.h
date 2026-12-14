/// @file
/// @brief Finite generation domain shared by the registries of one loaded ECS service.
#pragma once

#include <atomic>
#include <cstdint>
#include <limits>

namespace Maho::Detail
{

class FEntityGenerationSource
{
public:
	explicit constexpr FEntityGenerationSource(std::uint32_t LastIssued = 0) noexcept
		: Last(LastIssued) {}

	/// Zero means exhausted. The last valid generation can only win one compare-exchange.
	/// This counter does not publish entity data. Each registry still owns its structural barrier.
	[[nodiscard]] std::uint32_t TryAcquire() noexcept
	{
		std::uint32_t Current = Last.load(std::memory_order_relaxed);
		while (Current != (std::numeric_limits<std::uint32_t>::max)())
		{
			if (Last.compare_exchange_weak(Current, Current + 1u, std::memory_order_relaxed))
			{
				return Current + 1u;
			}
		}
		return 0;
	}

private:
	std::atomic<std::uint32_t> Last;
};

} // namespace Maho::Detail
