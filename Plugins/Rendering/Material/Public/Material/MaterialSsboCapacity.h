/// @file
/// @brief The ONE source of truth for the unified `MaterialParamSSBO`'s CAPACITY ABI: the four region sizes,
///        the byte offsets the CPU writer and the emitted `std430` declaration must agree on, the GLSL
///        declaration text itself, and the capacity-bounded instance-slot allocator.
///
/// ── WHY THIS IS ITS OWN HEADER (R7A) ─────────────────────────────────────────────────────────────
///
/// The three capacity constants used to live in `MaterialParamLayout.h` and the region offsets were
/// computed a second time inside `MaterialParamBuffer::Initialize`, while `MaterialTypes.h` spelled the
/// same three numbers a THIRD time as `FMaterialServiceConfig`'s defaults. Three copies of one ABI is a
/// drift generator, and R7A changes the numbers: a stale copy would either clamp the service to the old
/// ceiling or lay `ParamData` out where the shader does not read it (the historical "six black slices"
/// bug). Everything is therefore derived from the constants below, ONCE:
///
///   - `MaterialParamLayout.h` includes this header (the ABI-wide names are unchanged, so no call site
///     moved);
///   - `MaterialTypes.h`'s `FMaterialServiceConfig` defaults ARE these constants;
///   - `MaterialParamBuffer` reads `KMaterialSsbo*OffsetBytes` / `KMaterialSsboBufferBytes` instead of
///     re-deriving them;
///   - the GLSL emitter appends `BuildMaterialParamSsboGlslDeclaration()` -- the ONLY text of the
///     `FMaterialParamBuffer` block in the repository -- so the shader's array lengths cannot disagree
///     with the CPU's regions. `Tests/Private/MaterialSsboCapacityTests.cpp`
///     (`Material.SsboCapacityContract`) re-parses that text and asserts every length against the CPU
///     region map, which is what makes this a single truth instead of a convention.
///
/// ── WHY THESE NUMBERS (R7A Phase A measurement, 2026-12-12) ──────────────────────────────────────
///
/// Instances (`KMaterialSsboMaxInstances = 4096`). The old ceiling was 64, which a 200-entity scene
/// already exceeded. Measured peaks (Phase A: the town project's `build_inventory_arch_verify_full.json`
/// crossed with every library asset's `asset.mspec.json` slot list, and the built scene package's own
/// `materials[]` array):
///   - the 313-placement town (48 admitted placed assets x their slot lists) = **83** distinct
///     `(asset, slot)` materials, **109** with the 26 per-entity emissive override slots;
///   - the same project's built 200-entity scene package = **67** material instances (one `.mmatinst` per
///     instance), i.e. exactly the scene that used to overflow 64;
///   - that project's whole asset library (60 assets) = **105** material slots;
///   - the industrial factory asset library available on this machine (825 assets) = **1089** material
///     slots (331 distinct local `.mmatinst` documents) -- a single library that ALONE exceeds 1024, and
///     the reason 1024 is a floor and not a target.
/// 4096 is therefore 1024 x 4 (the R7A rule: >= 1024 with >= 4x headroom) and, against the largest
/// measured demand, 37x the 313-town peak and 3.76x the full factory library. Each instance's GPU cost is
/// a constant 704 B (see below), so the capacity is bounded by MEMORY, not by the SSBO slot budget
/// (`IRHI` freezes Set 0 at four SSBOs and this whole table is ONE of them).
///
/// Per-instance quota (`KMaterialSsboParamVec4PerInstance = 32`, `KMaterialSsboTextureRefsPerInstance =
/// 16`). The old ABI derived these by division (`1024/64 = 16`, `256/64 = 4`), which coupled "how many
/// instances" to "how much one instance may carry"; they are now EXPLICIT constants and the region sizes
/// are their product, so raising the instance count can never shrink a material. Measured per-master
/// demand (`ComputeMaterialParamLayout` replayed over every master available on this machine):
///   - the town project: 5 masters, all 9 `vec4` / 4 textures (22 declared parameters);
///   - the factory library: 330 masters, max 11 `vec4` / 4 textures.
/// The old texture quota of 4 was therefore EXACTLY saturated by both libraries -- any material with a
/// fifth texture was silently rejected by the analyzer -- so 16 is 4x the measured demand (and 4x the old
/// quota), while 32 `vec4` is 2.9x the measured 11 (and 2x the old 16).
///
/// ── THE BYTE ACCOUNTING (what `KMaterialSsboBufferBytes` is made of) ─────────────────────────────
///
/// ```text
///   region          element stride   count                        bytes
///   Header          64 B             4096 instances               262 144   (256 KiB)
///   ParamData       16 B (vec4)      4096 x 32 = 131 072          2 097 152 (2 MiB)
///   TextureRefs      4 B (uint)      4096 x 16 =  65 536            262 144   (256 KiB)
///   CustomData      64 B             4096 instances               262 144   (256 KiB)
///   ─────────────────────────────────────────────────────────────────────────
///   ONE SLOT                                                    2 883 584 B (2.75 MiB)
/// ```
/// The ring is `K` of those (`K = IRHI::GetFramesInFlight()`, `r.FramesInFlight`, default 2), i.e. 5.50
/// MiB at the shipped K and 44 MiB in the worst legal case (`KMaxFramesInFlight == 16`). Both are far
/// inside Vulkan's GUARANTEED minimum `maxStorageBufferRange` of 128 MiB; on this machine the limit is
/// 4 294 967 295 B for both adapters (NVIDIA RTX 5070 / AMD Radeon iGPU), and the whole 44 MiB ring still
/// fits the guaranteed floor, which is what `KMaterialSsboBufferBytes * 16 <= 128 MiB` below asserts.
///
/// The buffer is `CpuToGpu` and only DIRTY RANGES are uploaded, so the ring's cost is VRAM, not bandwidth:
/// a value edit still pushes 16 bytes, never the region.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The capacities (baked into the emitted GLSL's `std430` array lengths -- ABI, not policy)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many material instances one `MaterialParamSSBO` can describe (R7A: 64 -> 4096).
inline constexpr std::uint32_t KMaterialSsboMaxInstances = 4096u;

/// @brief How many `vec4` parameter rows ONE instance owns (`32` == 128 scalar slots).
///
/// A fixed per-instance STRIDE is what makes a Material Instance edit a `memcpy` into a slice that no
/// neighbour can move: the header carries the slice's base, and the analyzer rejects a schema that would
/// not fit, so the buffer can never be overrun at run time.
inline constexpr std::uint32_t KMaterialSsboParamVec4PerInstance = 32u;

/// @brief How many packed texture references ONE instance owns (`16`; the legacy ABI gave 4).
///
/// The Desktop (non-bindless) track can only SAMPLE four slots per stage (`Set 0` bindings 4..7), but the
/// table itself indexes all 16: the HighEnd bindless track samples any of them, and the Desktop track's
/// four are the ones it binds. Keeping the storage wider than the Desktop sampling path is what stops a
/// 5-texture material from being rejected outright.
inline constexpr std::uint32_t KMaterialSsboTextureRefsPerInstance = 16u;

/// @brief Total `vec4` parameter slots in the SSBO's parameter region (`4096 x 32`).
inline constexpr std::uint32_t KMaterialSsboMaxParamVec4 =
	KMaterialSsboMaxInstances * KMaterialSsboParamVec4PerInstance;

/// @brief Total packed texture-reference slots in the SSBO's texture region (`4096 x 16`).
inline constexpr std::uint32_t KMaterialSsboMaxTextureRefs =
	KMaterialSsboMaxInstances * KMaterialSsboTextureRefsPerInstance;

/// @brief The per-instance region strides, as the `std430` declaration spells them.
///
/// `Header` is `uint Header[Instances * 16]` (one 64-byte cache line per instance, so ONE load fetches a
/// whole header) and `CustomData` is `vec4 CustomData[Instances * 4]` (the L3 per-instance block).
inline constexpr std::uint32_t KMaterialSsboHeaderWordsPerInstance = 16u;
inline constexpr std::uint32_t KMaterialSsboCustomVec4PerInstance = 4u;

/// @brief One instance's GPU header, in bytes (one cache line; `FMaterialGpuHeader` asserts this size).
inline constexpr std::uint32_t KMaterialGpuHeaderBytes = KMaterialSsboHeaderWordsPerInstance * 4u;

/// @brief One instance's L3 custom-data block, in bytes.
inline constexpr std::uint32_t KMaterialSsboCustomBytesPerInstance = KMaterialSsboCustomVec4PerInstance * 16u;

/// @brief The Set 0 storage binding the whole table occupies (`IRHI` freezes 12..19 for SSBOs).
inline constexpr std::uint32_t KMaterialSsboBinding = 12u;

/// @brief The GLSL block + instance handle a generated material shader addresses the table through.
inline constexpr const char* KMaterialSsboBlockName   = "FMaterialParamBuffer";
inline constexpr const char* KMaterialSsboInstanceName = "uMaterial";

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The region map (absolute BYTE offsets, the same numbers UBO 0 publishes to the shader)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace MaterialSsboDetail
{

/// @brief Rounds `Value` up to the next multiple of `Alignment` (a power of two).
[[nodiscard]] constexpr std::uint64_t AlignUp(std::uint64_t Value, std::uint64_t Alignment) noexcept
{
	return (Value + Alignment - 1ull) & ~(Alignment - 1ull);
}

} // namespace MaterialSsboDetail

/// @brief `FMaterialGpuHeader[]` region start (always 0: the headers are the first thing a shader reads).
inline constexpr std::uint64_t KMaterialSsboHeaderOffsetBytes = 0ull;
/// @brief `vec4 ParamData[]` region start.
inline constexpr std::uint64_t KMaterialSsboParamDataOffsetBytes =
	KMaterialSsboHeaderOffsetBytes
	+ static_cast<std::uint64_t>(KMaterialSsboMaxInstances) * KMaterialGpuHeaderBytes;
/// @brief `uint TextureRefs[]` region start.
inline constexpr std::uint64_t KMaterialSsboTextureRefOffsetBytes =
	KMaterialSsboParamDataOffsetBytes + static_cast<std::uint64_t>(KMaterialSsboMaxParamVec4) * 16ull;
/// @brief `vec4 CustomData[]` region start (16-byte aligned: a `vec4` array may not start mid-`vec4`).
inline constexpr std::uint64_t KMaterialSsboCustomDataOffsetBytes = MaterialSsboDetail::AlignUp(
	KMaterialSsboTextureRefOffsetBytes + static_cast<std::uint64_t>(KMaterialSsboMaxTextureRefs) * 4ull, 16ull);
/// @brief ONE slot of the ring: the whole table for one frame in flight.
inline constexpr std::uint64_t KMaterialSsboBufferBytes = KMaterialSsboCustomDataOffsetBytes
	+ static_cast<std::uint64_t>(KMaterialSsboMaxInstances) * KMaterialSsboCustomBytesPerInstance;

/// @brief What ONE material instance costs inside the buffer (its header + its two slices).
inline constexpr std::uint64_t KMaterialSsboBytesPerInstance = KMaterialGpuHeaderBytes
	+ static_cast<std::uint64_t>(KMaterialSsboParamVec4PerInstance) * 16ull
	+ static_cast<std::uint64_t>(KMaterialSsboTextureRefsPerInstance) * 4ull
	+ KMaterialSsboCustomBytesPerInstance;

// ── The compile-time contract every consumer relies on ────────────────────────────────────────────
//
// These are deliberately redundant: each one fails the BUILD (not a run) if a future edit re-derives a
// number instead of scaling it, so a "capacity raised, stride left behind" mistake cannot compile.

/// @brief The R7A floor: the old 64-instance ceiling is gone and may never come back.
static_assert(KMaterialSsboMaxInstances >= 1024u,
	"R7A: the unified MaterialParamSSBO must describe at least 1024 instances (>= 4x the measured peaks); "
	"the historical 64 ceiling dropped every material past the 64th");
/// @brief The per-instance quotas may never shrink below the pre-R7A ABI (`16` vec4 / `4` textures).
static_assert(KMaterialSsboParamVec4PerInstance >= 16u,
	"one instance must keep at least the legacy 16 vec4 rows (64 scalar slots)");
static_assert(KMaterialSsboTextureRefsPerInstance >= 4u,
	"one instance must keep at least the legacy 4 texture references");

/// @brief The region sizes are the PRODUCT of the instance count and the per-instance stride.
static_assert(KMaterialSsboMaxParamVec4 == KMaterialSsboMaxInstances * KMaterialSsboParamVec4PerInstance,
	"the parameter region is (instances x vec4-per-instance): raising one must raise the other");
static_assert(KMaterialSsboMaxTextureRefs == KMaterialSsboMaxInstances * KMaterialSsboTextureRefsPerInstance,
	"the texture region is (instances x refs-per-instance)");
static_assert(KMaterialSsboMaxInstances % 64u == 0u,
	"the instance count stays a multiple of the old 64 so an old ABI slice is still an aligned prefix");

/// @brief The instance count stays addressable by the 16-bit index fields already in the tree.
///
/// `Plugins/WorldFX/Terrain/Public/Terrain/ITerrain.h` packs a material instance as
/// `(Generation << 16) | (Index & 0xFFFF)` so a terrain consumer never includes this plugin's headers.
/// That packing is a published contract on the OTHER side of the dependency edge, so this header -- not a
/// comment over there -- is what keeps the ABI inside the field.
static_assert(KMaterialSsboMaxInstances <= 65536u,
	"a material instance index is packed into 16 bits by `ITerrain.h` (`KTerrainMaterialIndexBits`): the "
	"SSBO capacity may never exceed that field, or a terrain draw would silently address another instance");

/// @brief The header region is exactly `instances` 64-byte lines, i.e. the GLSL `uint Header[N*16]`.
static_assert(KMaterialSsboParamDataOffsetBytes == static_cast<std::uint64_t>(KMaterialSsboMaxInstances)
		* KMaterialGpuHeaderBytes,
	"the parameter region starts exactly after the last instance header");
static_assert(KMaterialSsboTextureRefOffsetBytes == KMaterialSsboParamDataOffsetBytes
		+ static_cast<std::uint64_t>(KMaterialSsboMaxParamVec4) * 16ull,
	"the texture region starts exactly after the last vec4 parameter row");
/// @brief `vec4 CustomData[]` must start on a 16-byte boundary (a `std430` vec4 array cannot straddle).
static_assert(KMaterialSsboCustomDataOffsetBytes % 16ull == 0ull,
	"the custom-data region must be 16-byte aligned");
/// @brief The `std430` declaration has NO padding, so the CPU must not invent any either.
static_assert(KMaterialSsboCustomDataOffsetBytes == KMaterialSsboTextureRefOffsetBytes
		+ static_cast<std::uint64_t>(KMaterialSsboMaxTextureRefs) * 4ull,
	"the emitted declaration packs the four regions back to back: no padding may be inserted between the "
	"texture region and CustomData, or the shader would read the wrong bytes");
/// @brief The whole slot ends exactly after the last `vec4 CustomData` row.
static_assert(KMaterialSsboBufferBytes == KMaterialSsboCustomDataOffsetBytes
		+ static_cast<std::uint64_t>(KMaterialSsboMaxInstances) * KMaterialSsboCustomBytesPerInstance,
	"BufferBytes must be CustomDataOffset + instances x 64");
/// @brief A region offset is published to the shader as a `uint32`, so the whole slot must fit one.
static_assert(KMaterialSsboBufferBytes <= 0xFFFFFFFFull,
	"the region map is published as uint32 byte offsets (FMaterialGlobalConstants)");
/// @brief `VK_EXT` / core Vulkan guarantee `maxStorageBufferRange >= 128 MiB` on EVERY device.
static_assert(KMaterialSsboBufferBytes <= 128ull * 1024ull * 1024ull,
	"one slot must fit Vulkan's guaranteed minimum maxStorageBufferRange (128 MiB)");
/// @brief The WORST legal ring (`KMaxFramesInFlight == 16`) must still fit that guaranteed minimum.
static_assert(KMaterialSsboBufferBytes * 16ull <= 128ull * 1024ull * 1024ull,
	"even a 16-deep ring (RHI's KMaxFramesInFlight) must fit Vulkan's guaranteed storage range");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The emitted `std430` declaration -- the ONLY text of this block in the repository
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Builds the complete `FMaterialParamBuffer` declaration a generated material shader appends.
///
/// The four array lengths are the constants above rendered with `std::to_string`, which is exactly the
/// R22 split ("C++ composes, `.glsl` carries text"): the lengths are ABI numbers, so they may not be
/// spelled by hand in a shader file that no CPU assert can reach. Every line ends with `\n`.
[[nodiscard]] inline std::string BuildMaterialParamSsboGlslDeclaration()
{
	std::string Out;
	Out.reserve(256u);
	Out += "layout(std430, set = 0, binding = " + std::to_string(KMaterialSsboBinding)
		+ ") readonly buffer " + KMaterialSsboBlockName + "\n";
	Out += "{\n";
	Out += "    uint Header[" + std::to_string(KMaterialSsboMaxInstances * KMaterialSsboHeaderWordsPerInstance)
		+ "u];\n";
	Out += "    vec4 ParamData[" + std::to_string(KMaterialSsboMaxParamVec4) + "u];\n";
	Out += "    uint TextureRefs[" + std::to_string(KMaterialSsboMaxTextureRefs) + "u];\n";
	Out += "    vec4 CustomData[" + std::to_string(KMaterialSsboMaxInstances * KMaterialSsboCustomVec4PerInstance)
		+ "u];\n";
	Out += "} " + std::string(KMaterialSsboInstanceName) + ";\n";
	return Out;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The capacity-bounded instance-slot allocator
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Allocates / recycles the header INDEX of a material instance inside the unified buffer.
///
/// It lives HERE, next to the capacity it enforces, for the same reason the layout math does: it is pure
/// CPU (no device, no RHI, no `Material.dll`), so `Tests/Private/MaterialSsboCapacityTests.cpp` can prove
/// -- without a GPU -- that the N+1-th instance is the FIRST one refused, and that instance 64 is no
/// longer special.
///
/// The policy is a bump cursor plus a LIFO free list: slots are handed out in creation order and a
/// released slot is reused before a new one is taken, which keeps a long-lived scene's live slots dense
/// (the buffer is uploaded by dirty range, so density is what keeps a frame's upload small).
class FMaterialSsboSlotPool
{
public:
	/// @brief A pool bounding itself to the ABI maximum.
	FMaterialSsboSlotPool() = default;

	/// @brief A pool bounding itself to `Capacity` (clamped into `[1, KMaterialSsboMaxInstances]`).
	explicit FMaterialSsboSlotPool(std::uint32_t Capacity) noexcept
		: CapacityValue((Capacity == 0u) ? 1u : (Capacity < KMaterialSsboMaxInstances
			? Capacity : KMaterialSsboMaxInstances))
	{
		FreeSlots.reserve(static_cast<std::size_t>(CapacityValue) / 8u);
	}

	/// @brief Reserves one slot (`-1` when every one of `GetCapacity()` slots is live).
	[[nodiscard]] std::int32_t Allocate()
	{
		std::uint32_t Index = 0;
		if (!FreeSlots.empty())
		{
			Index = FreeSlots.back();
			FreeSlots.pop_back();
		}
		else if (NextSlot < CapacityValue)
		{
			Index = NextSlot;
			++NextSlot;
		}
		else
		{
			return -1;
		}
		++LiveCount;
		return static_cast<std::int32_t>(Index);
	}

	/// @brief Returns one slot to the free list (an out-of-range index is ignored, never corrupts).
	void Release(std::uint32_t Index) noexcept
	{
		if (Index >= CapacityValue)
		{
			return;
		}
		FreeSlots.push_back(Index);
		if (LiveCount > 0u)
		{
			--LiveCount;
		}
	}

	/// @brief Forgets every slot (used by `Shutdown`: the next `Initialize` starts from empty).
	void Clear() noexcept
	{
		FreeSlots.clear();
		NextSlot  = 0u;
		LiveCount = 0u;
	}

	[[nodiscard]] std::uint32_t GetCapacity() const noexcept { return CapacityValue; }
	[[nodiscard]] std::uint32_t GetLiveCount() const noexcept { return LiveCount; }
	[[nodiscard]] bool          IsFull() const noexcept
	{
		return FreeSlots.empty() && NextSlot >= CapacityValue;
	}

private:
	std::uint32_t              CapacityValue = KMaterialSsboMaxInstances;
	std::vector<std::uint32_t> FreeSlots;
	std::uint32_t              NextSlot  = 0u;
	std::uint32_t              LiveCount = 0u;
};

} // namespace Maho
