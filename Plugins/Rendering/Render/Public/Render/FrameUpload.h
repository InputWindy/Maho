/// @file
/// @brief Per-admitted-slot upload storage. Single recording owner per stream.
#pragma once

#include <RHI/IRHI.h>

#include <cstddef>
#include <vector>

namespace Maho
{

/// @brief Acquire one mapped parameter buffer for an RDG pass.
///
/// Leave [0, Reserved) to the explicit command-list API. Every graph slot
/// has an independent column. The host resets the ordinal only after admission
/// waited that slot's fence. Variable pass counts never wrap into another slot.
/// The owner releases the whole vector with its other GPU resources.
[[nodiscard]] inline FRHIBufferHandle AcquireFrameUpload(IRHI& Device,
	std::vector<FRHIBufferHandle>& Pool, std::size_t Reserved,
	std::size_t Slot, std::size_t Ordinal, const FRHIBufferDesc& Desc)
{
	const auto Depth = Device.GetFramesInFlight();
	if (Slot >= Depth || Reserved > SIZE_MAX - Slot) return {};
	const auto Base = Reserved + Slot;
	if (Base >= Pool.max_size() || Ordinal > (Pool.max_size() - 1 - Base) / Depth) return {};
	const auto Index = Base + Ordinal * Depth;
	if (Index >= Pool.size()) Pool.resize(Index + 1);
	if (!Pool[Index].IsValid()) Pool[Index] = Device.CreateBuffer(Desc);
	return Pool[Index];
}

} // namespace Maho
