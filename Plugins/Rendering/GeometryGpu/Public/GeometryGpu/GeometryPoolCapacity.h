/// One GPAG pool is one storage view. Transfer lanes are separate buffers.
/// See docs/ue_distill/RenderGeometryCapacity.md for the addressing contract.
#pragma once

#include <GeometryGpu/IGeometryGpu.h>

#include <algorithm>

namespace Maho::GeometryGpu
{
// Preserve the portable window for concurrent I/O and for full-column scans.
// Pool bytes are addressed in 32-bit words with 64 KiB physical slots.
inline constexpr U32 KPortableSlots = KStorageLimit/KPageBytes;
inline constexpr U32 KPoolSlotLimit = UINT32_MAX/KPageBytes;
inline constexpr U32 KMaxDemands = 32;
static_assert(KPoolSlotLimit==65535 && U64(KPoolSlotLimit)*KPageBytes/4<=INT32_MAX);

[[nodiscard]] constexpr U64 GeometrySeedWords(U32 Changes)
{
	return U64(Changes)*8+4*KMaxDemands;
}

[[nodiscard]] constexpr U64 GeometryUploadLaneBytes(U32 Changes)
{
	return 4*GeometrySeedWords(Changes)+U64(Changes)*KPageBytes;
}

struct FGeometryPoolLimits
{
	U64 BufferBytes{}, StorageBytes{};
	U32 MaxSlots{};

	explicit constexpr FGeometryPoolLimits(const FRHIBufferLimits& Device)
		: BufferBytes((std::min)(Device.MaxBufferSize,Device.MaxMemoryAllocationSize)),
		  StorageBytes((std::min)({BufferBytes,Device.MaxStorageBufferRange,U64(UINT32_MAX)})),
		  MaxSlots(static_cast<U32>(StorageBytes/KPageBytes))
	{
	}

	/// Zero indicates an invalid registration or an unavailable device.
	/// Explicit budgets may reserve more slots than current logical pages.
	[[nodiscard]] constexpr U32 ChooseSlots(U64 Pages,U64 Roots,U32 Requested) const
	{
		if (!Roots || Roots>Pages || Roots>MaxSlots) return 0;
		if (Requested) return Requested>=Roots && Requested<=MaxSlots ? Requested : 0;
		return static_cast<U32>((std::min)({Pages,Roots+KPortableSlots,U64(MaxSlots)}));
	}

	/// The pinned prefix is published in one batch. Each transfer lane
	/// contains seeds followed by the actual page payloads.
	[[nodiscard]] constexpr bool FitsUpload(U32 Changes,U64 Lanes) const
	{
		if (!Changes || Changes>MaxSlots || !Lanes) return false;
		const U64 Bytes = GeometryUploadLaneBytes(Changes);
		return Bytes<=BufferBytes && Bytes<=UINT64_MAX/Lanes;
	}
};
} // namespace Maho::GeometryGpu
