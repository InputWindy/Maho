/// @file
/// @brief Implementation of the unified parameter-buffer ring and the reserved default textures.
#include "MaterialParamBuffer.h"

#include <Log/ILog.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

/// @brief Rounds `Value` up to the next multiple of `Alignment` (a power of two).
[[nodiscard]] constexpr std::uint64_t AlignUp(std::uint64_t Value, std::uint64_t Alignment) noexcept
{
	return (Value + Alignment - 1ull) & ~(Alignment - 1ull);
}

/// @brief The four reserved 1x1 texels: white, black, flat normal `(128,128,255)`, default ORM.
///
/// The ORM convention is `r = AO`, `g = roughness`, `b = metallic`; `(255, 128, 0)` is therefore "no
/// occlusion, half rough, non-metal", which is exactly what an unset ORM parameter should mean.
constexpr std::uint8_t KDefaultTexels[4][4] = {
	{ 255u, 255u, 255u, 255u },
	{ 0u, 0u, 0u, 255u },
	{ 128u, 128u, 255u, 255u },
	{ 255u, 128u, 0u, 255u },
};

} // namespace

bool FMaterialParamBuffer::Initialize(IRHI* Rhi, std::size_t FramesInFlight, std::uint32_t MaxInstances,
	std::uint32_t MaxParamVec4, std::uint32_t MaxTextureRefs, bool bCreateDefaultTextures)
{
	// The GLSL array sizes are ABI: clamp (never silently overflow) to what the emitted shader declares.
	MaxInstancesValue  = (MaxInstances == 0u) ? 1u : (std::min)(MaxInstances, KMaterialSsboMaxInstances);
	MaxParamVec4Value  = (MaxParamVec4 < 16u) ? 16u : (std::min)(MaxParamVec4, KMaterialSsboMaxParamVec4);
	MaxTextureRefsValue = (MaxTextureRefs < 16u) ? 16u
		: (std::min)(MaxTextureRefs, KMaterialSsboMaxTextureRefs);
	// The slot allocator enforces the ABI ceiling itself (`FMaterialSsboSlotPool`): the N+1-th live
	// instance is refused here, LONG before any region could be overrun, and the very same allocator is
	// graded by `Material.SsboCapacityContract` with no device installed.
	SlotPool = FMaterialSsboSlotPool(MaxInstancesValue);

	// ── The ring depth is accepted AS GIVEN, never clamped ─────────────────────────────────────────
	// The single source is the device's K (`IRHI::GetFramesInFlight()`, forwarded by
	// `IRenderService::GetFramesInFlight()` and resolved in `FMaterialModule::Initialize`). This class used
	// to hold a third copy of that number (`KMaxRingSlots = 16`) and silently truncate anything larger,
	// which left the material ring shallower than the frame ring it was recording into. A depth of zero is
	// not a shape this buffer can express, so it is REJECTED instead of being turned into 1.
	if (FramesInFlight == 0u)
	{
		MAHO_LOG_ERROR("Material", "the MaterialParamSSBO ring refuses a depth of 0");
		return false;
	}
	SlotCount = FramesInFlight;

	// ── The one place the byte accounting is PRINTED (R0: measured, not claimed) ───────────────────
	// `KMaterialSsboBufferBytes` is a compile-time constant, so this line is the run-time ECHO of it plus
	// the ring total the device's K actually allocates. An operator (and the acceptance run) reads the
	// four regions, the per-slot size and the ring footprint from here instead of trusting a comment.
	MAHO_LOG_INFO("Material",
		"MaterialParamSSBO ABI: {} instances x ({} vec4 + {} texture refs); regions header={} B param={} B "
		"texture={} B custom={} B; one slot={} B ({} KiB); ring of {} = {} KiB",
		KMaterialSsboMaxInstances, KMaterialSsboParamVec4PerInstance,
		KMaterialSsboTextureRefsPerInstance, KMaterialSsboParamDataOffsetBytes,
		KMaterialSsboTextureRefOffsetBytes - KMaterialSsboParamDataOffsetBytes,
		KMaterialSsboCustomDataOffsetBytes - KMaterialSsboTextureRefOffsetBytes,
		KMaterialSsboBufferBytes - KMaterialSsboCustomDataOffsetBytes, KMaterialSsboBufferBytes,
		KMaterialSsboBufferBytes / 1024ull, SlotCount, (KMaterialSsboBufferBytes * SlotCount) / 1024ull);

	// ── The region offsets are the FROZEN SHADER ABI, never the runtime service config ────────────
	// The emitted GLSL declares ONE std430 block whose arrays are sized with the `KMaterialSsboMax*`
	// constants (`Header[Instances * 16]`, `ParamData[MaxParamVec4]`, `TextureRefs[MaxTextureRefs]`,
	// `CustomData[Instances * 4]`), so the byte offset of every region is a compile-time property of the
	// SHADER, not of `FMaterialServiceConfig`. Sizing the ring from the (smaller) config used to disagree
	// with the shader: a config of 16 instances laid `ParamData` out at byte 1024 while the shader read it
	// at byte 4096, so every material sampled its "BaseColor" from a zeroed tail -- the "six black slices /
	// Inf" bug. The ring therefore reserves the full ABI footprint and the config only bounds how many
	// entries are USED.
	//
	// R7A: the offsets are no longer re-derived here at all. They come from `Material/MaterialSsboCapacity.h`
	// -- the same header that renders the emitted declaration -- so "the CPU lays out X" and "the shader
	// reads X" are one expression. The asserts below pin that byte map against the REAL CPU struct sizes.
	HeaderOffset  = KMaterialSsboHeaderOffsetBytes;
	ParamOffset   = KMaterialSsboParamDataOffsetBytes;
	TextureOffset = KMaterialSsboTextureRefOffsetBytes;
	CustomOffset  = KMaterialSsboCustomDataOffsetBytes;
	BufferBytes   = KMaterialSsboBufferBytes;
	static_assert(KMaterialSsboHeaderOffsetBytes == 0ull,
		"the header region opens the buffer: a shader reads `Header[InstanceId * 16]` from byte 0");
	static_assert(KMaterialSsboParamDataOffsetBytes
			== static_cast<std::uint64_t>(KMaterialSsboMaxInstances) * sizeof(FMaterialGpuHeader),
		"the parameter region starts exactly after the last 64-byte instance header");
	static_assert(KMaterialSsboTextureRefOffsetBytes
			== KMaterialSsboParamDataOffsetBytes
				+ static_cast<std::uint64_t>(KMaterialSsboMaxParamVec4) * sizeof(FVec4),
		"the texture region starts exactly after the last `vec4 ParamData` row");
	static_assert(KMaterialSsboCustomDataOffsetBytes
			== AlignUp(KMaterialSsboTextureRefOffsetBytes
					+ static_cast<std::uint64_t>(KMaterialSsboMaxTextureRefs) * 4ull, 16ull),
		"the `vec4 CustomData` region is 16-byte aligned and starts right after the texture references");
	static_assert(KMaterialSsboBufferBytes
			== KMaterialSsboCustomDataOffsetBytes
				+ static_cast<std::uint64_t>(KMaterialSsboMaxInstances)
					* KMaterialSsboCustomBytesPerInstance,
		"one slot ends exactly after the last instance's four `vec4 CustomData` rows");
	// `FVec4` is four `float`s with no `alignas`, so its CPU alignment is 4 while its SIZE -- the only
	// thing the region stride depends on -- is the 16 bytes of a std430 `vec4`. The shadow is a byte
	// buffer that is written with `memcpy`, so the source's alignment never participates in the layout.
	static_assert(sizeof(FVec4) == 16u,
		"`vec4 ParamData` / `vec4 CustomData` are 16-byte std430 elements, so their CPU stride IS sizeof");

	Shadow.assign(static_cast<std::size_t>(BufferBytes), std::byte{ 0 });
	DirtyRanges.clear();
	SlotPool.Clear();
	Buffers.assign(SlotCount, FRHIBufferHandle{});

	if (Rhi == nullptr)
	{
		// Pure CPU mode: the shadow still exists, so header/param bookkeeping (and the layout assertions the
		// Sandbox runs) work with no device at all.
		return true;
	}

	for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = BufferBytes;
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
		Desc.DebugName = "MaterialParamSSBO";
		Buffers[Slot]  = Rhi->CreateBuffer(Desc);
		if (!Buffers[Slot].IsValid())
		{
			MAHO_LOG_ERROR("Material", "failed to create the MaterialParamSSBO ring slot {}", Slot);
			return false;
		}
	}

	if (!bCreateDefaultTextures)
	{
		return true;
	}

	for (std::uint32_t Index = 0; Index < 4u; ++Index)
	{
		FRHITextureDesc Desc{};
		Desc.Width     = 1;
		Desc.Height    = 1;
		Desc.MipLevels = 1;
		Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
		Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		Desc.DebugName = "MaterialDefaultTexture";
		DefaultTextures[Index] = Rhi->CreateTexture(Desc);
		if (!DefaultTextures[Index].IsValid())
		{
			MAHO_LOG_ERROR("Material", "failed to create default texture {}", Index);
			return false;
		}

		const std::byte Texel[4] = { static_cast<std::byte>(KDefaultTexels[Index][0]),
			static_cast<std::byte>(KDefaultTexels[Index][1]),
			static_cast<std::byte>(KDefaultTexels[Index][2]),
			static_cast<std::byte>(KDefaultTexels[Index][3]) };
		if (!Rhi->UploadTexture(DefaultTextures[Index], std::span<const std::byte>(Texel, 4u)))
		{
			MAHO_LOG_ERROR("Material", "failed to upload default texture {}", Index);
			return false;
		}

		// HighEnd publishes them into the reserved slots 0..3 of the global bindless table; Desktop keeps
		// KInvalidBindlessIndex and samples them through the Set 0 fallback instead.
		DefaultBindlessSlots[Index] = Rhi->RegisterBindlessTexture(DefaultTextures[Index],
			ERHISamplerType::LinearRepeat);
	}
	return true;
}

void FMaterialParamBuffer::Shutdown(IRHI* Rhi)
{
	if (Rhi != nullptr)
	{
		for (std::uint32_t Index = 0; Index < 4u; ++Index)
		{
			if (DefaultBindlessSlots[Index] != KInvalidBindlessIndex)
			{
				Rhi->UnregisterBindlessTexture(DefaultBindlessSlots[Index]);
				DefaultBindlessSlots[Index] = KInvalidBindlessIndex;
			}
			if (DefaultTextures[Index].IsValid())
			{
				Rhi->DestroyTexture(DefaultTextures[Index]);
				DefaultTextures[Index] = FRHITextureHandle{};
			}
		}
		for (FRHIBufferHandle& Buffer : Buffers)
		{
			if (Buffer.IsValid())
			{
				Rhi->DestroyBuffer(Buffer);
				Buffer = FRHIBufferHandle{};
			}
		}
	}
	else
	{
		for (std::uint32_t Index = 0; Index < 4u; ++Index)
		{
			DefaultTextures[Index]   = FRHITextureHandle{};
			DefaultBindlessSlots[Index] = KInvalidBindlessIndex;
		}
		for (FRHIBufferHandle& Buffer : Buffers)
		{
			Buffer = FRHIBufferHandle{};
		}
	}
	Buffers.clear();
	DirtyRanges.clear();
	Shadow.clear();
	SlotPool.Clear();
}

std::int32_t FMaterialParamBuffer::AllocateInstance()
{
	// The allocator is the capacity contract itself (`FMaterialSsboSlotPool`, header-only): `-1` means the
	// ABI ceiling really is reached, never that a local cursor ran out a number earlier than the shader's
	// array does.
	return SlotPool.Allocate();
}

void FMaterialParamBuffer::ReleaseInstance(std::uint32_t InstanceIndex)
{
	SlotPool.Release(InstanceIndex);
}

void FMaterialParamBuffer::MarkDirty(std::uint64_t OffsetBytes, std::uint64_t SizeBytes)
{
	if (SizeBytes == 0ull || OffsetBytes >= BufferBytes)
	{
		return;
	}
	const std::uint64_t Clamped = (std::min)(SizeBytes, BufferBytes - OffsetBytes);

	// Coalesce with the last range when it OVERLAPS or TOUCHES it; otherwise append. The writers below
	// emit ranges in creation order, which is NOT monotonic (`UploadInstance` writes header[i], then
	// param[i] far above, then the texture / custom regions, then header[i+1] back near the start), so
	// the test must be "the ranges intersect", not merely "the new offset is below the last end" -- the
	// latter silently swallowed every header after instance 0 and made all slices read instance 0.
	if (!DirtyRanges.empty())
	{
		FMaterialDirtyRange& Last = DirtyRanges.back();
		const std::uint64_t LastEnd = Last.OffsetBytes + Last.SizeBytes;
		const std::uint64_t NewEnd  = OffsetBytes + Clamped;
		if (OffsetBytes <= LastEnd && NewEnd >= Last.OffsetBytes)
		{
			const std::uint64_t Begin = (std::min)(Last.OffsetBytes, OffsetBytes);
			const std::uint64_t End   = (std::max)(LastEnd, NewEnd);
			Last.OffsetBytes = Begin;
			Last.SizeBytes   = End - Begin;
			return;
		}
	}
	FMaterialDirtyRange Range;
	Range.OffsetBytes = OffsetBytes;
	Range.SizeBytes   = Clamped;
	DirtyRanges.push_back(Range);
}

void FMaterialParamBuffer::WriteHeader(std::uint32_t InstanceIndex, const FMaterialGpuHeader& Header)
{
	const std::uint64_t Offset = HeaderOffset
		+ static_cast<std::uint64_t>(InstanceIndex) * sizeof(FMaterialGpuHeader);
	if (Offset + sizeof(FMaterialGpuHeader) > Shadow.size())
	{
		return;
	}
	std::memcpy(Shadow.data() + Offset, &Header, sizeof(FMaterialGpuHeader));
	MarkDirty(Offset, sizeof(FMaterialGpuHeader));
}

void FMaterialParamBuffer::WriteParams(std::uint32_t ParamVec4Offset, std::span<const FVec4> Values)
{
	const std::uint64_t Offset = ParamOffset + static_cast<std::uint64_t>(ParamVec4Offset) * 16ull;
	const std::uint64_t Bytes  = static_cast<std::uint64_t>(Values.size()) * 16ull;
	if (Bytes == 0ull || Offset + Bytes > Shadow.size())
	{
		return;
	}
	std::memcpy(Shadow.data() + Offset, Values.data(), static_cast<std::size_t>(Bytes));
	MarkDirty(Offset, Bytes);
}

void FMaterialParamBuffer::WriteTextureRef(std::uint32_t TextureRefIndex, FMaterialTextureRef Reference)
{
	const std::uint64_t Offset = TextureOffset + static_cast<std::uint64_t>(TextureRefIndex) * 4ull;
	if (Offset + 4ull > Shadow.size())
	{
		return;
	}
	std::memcpy(Shadow.data() + Offset, &Reference.Packed, sizeof(std::uint32_t));
	MarkDirty(Offset, 4ull);
}

void FMaterialParamBuffer::WriteCustomData(std::uint32_t InstanceIndex, std::span<const FVec4> Values)
{
	const std::uint64_t Offset = CustomOffset + static_cast<std::uint64_t>(InstanceIndex) * 64ull;
	const std::uint64_t Bytes  = (std::min)(static_cast<std::uint64_t>(Values.size()) * 16ull, 64ull);
	if (Bytes == 0ull || Offset + Bytes > Shadow.size())
	{
		return;
	}
	std::memcpy(Shadow.data() + Offset, Values.data(), static_cast<std::size_t>(Bytes));
	MarkDirty(Offset, Bytes);
}

std::uint32_t FMaterialParamBuffer::FlushDirty(IRHI* Rhi, std::size_t Slot)
{
	if (Rhi == nullptr || Slot >= Buffers.size() || !Buffers[Slot].IsValid() || DirtyRanges.empty())
	{
		DirtyRanges.clear();
		return 0u;
	}

	std::uint32_t Uploaded = 0;
	for (const FMaterialDirtyRange& Range : DirtyRanges)
	{
		const auto* Begin = Shadow.data() + static_cast<std::size_t>(Range.OffsetBytes);
		const std::span<const std::byte> Bytes(Begin, static_cast<std::size_t>(Range.SizeBytes));
		if (Rhi->UploadBuffer(Buffers[Slot], Bytes, Range.OffsetBytes))
		{
			++Uploaded;
		}
	}
	DirtyRanges.clear();
	return Uploaded;
}

FRHIBufferHandle FMaterialParamBuffer::GetBuffer(std::size_t Slot) const noexcept
{
	return (Slot < Buffers.size()) ? Buffers[Slot] : FRHIBufferHandle{};
}

FMaterialGlobalConstants FMaterialParamBuffer::MakeGlobalConstants() const noexcept
{
	FMaterialGlobalConstants Constants;
	Constants.HeaderOffsetBytes     = static_cast<std::uint32_t>(HeaderOffset);
	Constants.ParamDataOffsetBytes  = static_cast<std::uint32_t>(ParamOffset);
	Constants.TextureRefOffsetBytes = static_cast<std::uint32_t>(TextureOffset);
	Constants.CustomDataOffsetBytes = static_cast<std::uint32_t>(CustomOffset);
	Constants.InstanceCount         = SlotPool.GetLiveCount();
	Constants.LayoutMagic           = KMaterialLayoutMagic;
	return Constants;
}

FRHITextureHandle FMaterialParamBuffer::GetDefaultTexture(std::uint32_t Index) const noexcept
{
	return (Index < 4u) ? DefaultTextures[Index] : FRHITextureHandle{};
}

std::uint32_t FMaterialParamBuffer::GetDefaultBindlessSlot(std::uint32_t Index) const noexcept
{
	return (Index < 4u) ? DefaultBindlessSlots[Index] : KInvalidBindlessIndex;
}

} // namespace Maho::MaterialDetail
