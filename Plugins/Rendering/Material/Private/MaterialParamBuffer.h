/// @file
/// @brief The ONE unified `MaterialParamSSBO` ring plus the four reserved 1x1 default textures.
///
/// Why one buffer: `IRHI` freezes Set 0 at four SSBO slots, so a per-material buffer would exhaust the whole
/// budget after four materials. This class therefore owns ONE buffer per frame in flight whose four regions
/// (`FMaterialGpuHeader[]` / `vec4 ParamData[]` / `uint TextureRefs[]` / `vec4 CustomData[][4]`) are laid out
/// exactly as `FMaterialGlobalConstants` describes, and every material instance is a header INDEX into it.
///
/// Why dirty ranges: a Material Instance value edit touches 16 bytes. Re-uploading the whole buffer (a few
/// hundred kilobytes) on every edit would be both wasteful and a needless GPU sync point, so the CPU keeps a
/// shadow copy, records COALESCED dirty ranges and pushes only those through `IRHI::UploadBuffer` — which on
/// a `CpuToGpu` buffer is a plain `memcpy` and is therefore NOT counted by `IRHI::GetBlockingUploadCount`.
#pragma once

#include <Material/MaterialParamLayout.h>
#include <Material/MaterialTypes.h>

#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::MaterialDetail
{

/// @brief One coalesced byte range of the parameter buffer that still has to reach the GPU.
struct FMaterialDirtyRange
{
	std::uint64_t OffsetBytes = 0;
	std::uint64_t SizeBytes   = 0;
};

/// @brief A ring of `MaterialParamSSBO`s with a CPU shadow, a dirty-range writer and the reserved textures.
class FMaterialParamBuffer
{
public:
	FMaterialParamBuffer() = default;
	~FMaterialParamBuffer() = default;
	FMaterialParamBuffer(const FMaterialParamBuffer&)            = delete;
	FMaterialParamBuffer& operator=(const FMaterialParamBuffer&) = delete;

	/// @brief Creates the per-slot SSBOs and (optionally) the four 1x1 default textures.
	/// @param Rhi `nullptr` keeps the class in pure CPU mode (headers / params live in the shadow only).
	/// @param FramesInFlight The ring depth, which is the DEVICE's K (`IRHI::GetFramesInFlight()`): it is
	///        used verbatim and a value of `0` is rejected. This class keeps no ceiling of its own.
	[[nodiscard]] bool Initialize(IRHI* Rhi, std::size_t FramesInFlight, std::uint32_t MaxInstances,
		std::uint32_t MaxParamVec4, std::uint32_t MaxTextureRefs, bool bCreateDefaultTextures);

	/// @brief Destroys every GPU object it created (idempotent, `nullptr` safe).
	void Shutdown(IRHI* Rhi);

	/// @brief Reserves one instance header slot (`-1` when the table is full).
	///
	/// "Full" is the ABI ceiling itself (`KMaterialSsboMaxInstances`, enforced by the header-only
	/// `FMaterialSsboSlotPool`), not a local copy of it.
	[[nodiscard]] std::int32_t AllocateInstance();
	void ReleaseInstance(std::uint32_t InstanceIndex);

	/// @brief Writes one header into the shadow and marks its 64 bytes dirty.
	void WriteHeader(std::uint32_t InstanceIndex, const FMaterialGpuHeader& Header);

	/// @brief Writes a contiguous run of `vec4` parameter values for one instance.
	void WriteParams(std::uint32_t ParamVec4Offset, std::span<const FVec4> Values);

	/// @brief Writes one packed texture reference.
	void WriteTextureRef(std::uint32_t TextureRefIndex, FMaterialTextureRef Reference);

	/// @brief Writes the L3 custom data of one instance.
	void WriteCustomData(std::uint32_t InstanceIndex, std::span<const FVec4> Values);

	/// @brief Pushes every pending dirty range of this ring slot to the GPU and clears the list.
	/// @return How many ranges were uploaded.
	std::uint32_t FlushDirty(IRHI* Rhi, std::size_t Slot);

	[[nodiscard]] FRHIBufferHandle GetBuffer(std::size_t Slot) const noexcept;
	[[nodiscard]] std::uint64_t GetBufferBytes() const noexcept { return BufferBytes; }
	[[nodiscard]] std::uint64_t GetHeaderOffsetBytes() const noexcept { return HeaderOffset; }
	[[nodiscard]] std::uint64_t GetParamOffsetBytes() const noexcept { return ParamOffset; }
	[[nodiscard]] std::uint64_t GetTextureOffsetBytes() const noexcept { return TextureOffset; }
	[[nodiscard]] std::uint64_t GetCustomOffsetBytes() const noexcept { return CustomOffset; }

	/// @brief Fills the region map a shader reads out of UBO 0.
	[[nodiscard]] FMaterialGlobalConstants MakeGlobalConstants() const noexcept;

	/// @brief The reserved default texture (`0` white, `1` black, `2` flat normal, `3` default ORM).
	[[nodiscard]] FRHITextureHandle GetDefaultTexture(std::uint32_t Index) const noexcept;

	/// @brief How many instances are live right now.
	[[nodiscard]] std::uint32_t GetLiveInstanceCount() const noexcept { return SlotPool.GetLiveCount(); }

	/// @brief The bindless slot registered for a default texture (`KInvalidBindlessIndex` when Desktop).
	[[nodiscard]] std::uint32_t GetDefaultBindlessSlot(std::uint32_t Index) const noexcept;

private:
	void MarkDirty(std::uint64_t OffsetBytes, std::uint64_t SizeBytes);

	std::vector<FRHIBufferHandle> Buffers;
	std::vector<std::byte>        Shadow;
	std::vector<FMaterialDirtyRange> DirtyRanges;

	FRHITextureHandle DefaultTextures[4] = {};
	std::uint32_t     DefaultBindlessSlots[4] = {
		KInvalidBindlessIndex, KInvalidBindlessIndex, KInvalidBindlessIndex, KInvalidBindlessIndex };

	/// @brief The header-index allocator: capacity = `min(config, KMaterialSsboMaxInstances)`.
	FMaterialSsboSlotPool SlotPool;

	std::uint32_t MaxInstancesValue  = 0;
	std::uint32_t MaxParamVec4Value  = 0;
	std::uint32_t MaxTextureRefsValue = 0;
	std::size_t   SlotCount          = 0;

	// The region map of ONE slot. R7A: these are the ABI constants (`Material/MaterialSsboCapacity.h`),
	// stored per instance only so `MakeGlobalConstants` can publish them without re-deriving anything.
	std::uint64_t HeaderOffset  = 0;
	std::uint64_t ParamOffset   = 0;
	std::uint64_t TextureOffset = 0;
	std::uint64_t CustomOffset  = 0;
	std::uint64_t BufferBytes   = 0;
};

} // namespace Maho::MaterialDetail
