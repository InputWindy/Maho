/// @file
/// @brief 8-byte generation-stamped task handle (`FTaskHandle`) replacing legacy 64-bit hash keys.
///
/// Why an 8-byte `(Index, Generation)` handle instead of a 64-bit hash key:
///   - O(1) direct chunked-array indexing into `FTaskGraph` with zero hash-table lookups.
///   - ABA-safe across node slot recycling: a recycled slot increments `Generation`, so any stale
///     handle immediately observes completion in a single atomic load.
///   - Zero cross-thread RPC (`FResolveReply`) when waiting or attaching predecessors.
#pragma once

#include <cstdint>

namespace Maho
{

struct FTaskHandle
{
	static constexpr std::uint32_t KInvalidIndex = 0xFFFFFFFFu;

	std::uint32_t Index      = KInvalidIndex;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Index != KInvalidIndex && Generation != 0;
	}

	[[nodiscard]] constexpr bool operator==(const FTaskHandle& Other) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FTaskHandle& Other) const noexcept = default;
};

inline constexpr FTaskHandle KInvalidTaskHandle{};

} // namespace Maho
