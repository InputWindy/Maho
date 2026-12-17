/// Single graphics queue. Page and group numbers are local to a registered
/// GPAG. Resource numbers index this revision, never the deployment manifest.
#pragma once

#include <GeometryBuilder/GeometryPagesTypes.h>
#include <VirtualResource/VirtualResource.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace Maho::GeometryGpu
{
using U32 = std::uint32_t;
using U64 = std::uint64_t;

/// The revision owner supplies non-repeating generations for reused indices.
/// Directory has passed Pages::DecodeDirectory against this exact Reader.
/// Roots alias the owner's immutable bytes until the initial upload commits.
struct FStreamResource
{
	U64 Generation{};
	std::shared_ptr<const FVirtualResourceReader> Reader;
	std::shared_ptr<const GeometryBuilder::Pages::FDirectory> Directory;
	std::vector<std::span<const std::byte>> Roots;
};

struct FDemand
{
	U32 Resource{}, Group{}, Priority{};
	U64 Generation{};

	bool operator==(const FDemand&) const = default;
};

/// GPU feedback for one requested refinement. Includes the pinned prefix.
/// Strictly ascending logical pages. Only the reader converts to MVRS IDs.
struct FClosure
{
	FDemand Demand;
	std::vector<U32> Pages;
};

/// Data is valid until the frame is accepted or rejected. Empty = unmap.
/// Range describes an actual streaming read (empty for pinned or unmap).
/// On reuse, LastUse and RetiredAt document the previous occupant's final
/// submitted use and the completion value observed before releasing its slot.
struct FPageChange
{
	U32 Resource{}, Page{}, Slot{};
	U64 SlotGeneration{};
	std::span<const std::byte> Data;
	FVirtualReadRange Range{};
	U64 LastUse{}, RetiredAt{};
};
} // namespace Maho::GeometryGpu
