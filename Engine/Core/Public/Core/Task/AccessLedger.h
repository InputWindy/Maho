/// @file
/// @brief Pimpl-encapsulated memory access frontier ledger (`FMemoryAccessLedger`) with exact
///        byte-interval overlap conflict detection.
///
/// Handles all four combinations cleanly with zero aliasing blind spots:
///   - Point vs Point (`TRead<T>` / `TWrite<T>`): O(1) hash lookup by exact address.
///   - Span  vs Span  (`TReadSpan<T>` / `TWriteSpan<T>`): byte-interval overlap test `[Begin, End)`.
///   - Point vs Span  (and Span vs Point): exact overlap detection between `ExactSlots` and `RangeSlots`
///     within the same `Region`. Disjoint slices / elements never create false edges!
#pragma once

#include <Core/Base/Export.h>
#include <Core/Task/Access.h>
#include <Core/Task/TaskHandle.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace Maho
{

class MAHO_CORE_API FMemoryAccessLedger
{
public:
	explicit FMemoryAccessLedger(std::size_t InFramesInFlight = 2);
	~FMemoryAccessLedger();

	FMemoryAccessLedger(const FMemoryAccessLedger&) = delete;
	FMemoryAccessLedger& operator=(const FMemoryAccessLedger&) = delete;

	void DerivePredecessors(std::uint64_t Frame, std::span<const FAccessClaim> Claims,
		std::vector<FTaskHandle>& OutPredecessors);

	void Commit(FTaskHandle Handle, std::uint64_t Frame, std::span<const FAccessClaim> Claims);

	[[nodiscard]] std::vector<FTaskHandle> Record(FTaskHandle Handle, std::uint64_t Frame,
		std::span<const FAccessClaim> Claims);

	/// @brief Reclaims all point and range slots whose `LastTouchedFrame` is >= `K` frames old.
	std::size_t CollectExpiredSlots(std::uint64_t CurrentFrame);

	[[nodiscard]] std::size_t ActiveEntryCount() const noexcept;
	[[nodiscard]] std::size_t TrackedSlotCount() const noexcept;
	[[nodiscard]] std::size_t FramesInFlight() const noexcept;

	void Clear() noexcept;

private:
	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

} // namespace Maho
