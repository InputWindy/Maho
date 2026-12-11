/// @file
/// @brief Wave 1 / W1-4 (shared base B5): the ONE engine-wide SoA GPUScene instance table every subsystem
///        indexes with the same id.
///
/// WHAT PROBLEM THIS SOLVES
///   Before Wave 1 five subsystems each kept their own per-object arrays (VoxelSDF compose lists,
///   SpatialAccel TLAS instances, SurfaceCache card records, GPUDriven cull instances, Material parameter
///   blocks) with five different indices and five different lifetimes. Any cross-module query -- "give me
///   the SDF asset of the object that owns this card", "cast this shadow ray against the same instance the
///   rasterizer culled" -- needed a translation table, and every translation table is a bug farm.
///   This header defines ONE instance id domain plus ONE packed SoA layout that all five read:
///
///     `Bounds` (32 B) -> SpatialAccel TLAS / cull / VoxelSDF Cull (the hot path: center + radius + extent)
///     `Meta`   (64 B) -> rasterizer / material / SDF compose / card lookup / NanoMesh page lookup
///     `Custom` (64 B) -> `Plugins/Rendering/Material`'s optional L3 per-instance payload
///
/// THE BIT BUDGET (ported from UE 5.6 `SceneDefinitions.h:14-28, 84`)
///   `KPrimitiveIdNumBits = 20` (1 048 576 ids) and `KInstanceIdNumBits = 24` (16 777 216 ids). UE packs the
///   primitive id and the instance id of a GPUScene instance into one 32-bit word with exactly these widths,
///   and the whole renderer's `FPrimitiveSceneInfo` indexing depends on them; a subsystem that quietly needs
///   more bits is a subsystem that must change the contract, not its own local constant.
///
/// THE PACKED .w CHANNELS (ported from `DistanceFieldLightingShared.ush:150-200, 232-301`)
///   UE packs a bounds record as `2 x float4` (`CenterHigh.xyz + SphereRadius`, `CenterLow.xyz`, `BoxExtent`
///   `+ flags`) and a data record as a float4 stream whose `.w` lanes carry non-float payload. This table
///   keeps that idea but makes the split explicit and provable: rows 0..2 of `Meta` are the 3x4 transform
///   (translation in `.w`), and row 3 carries SIX packed metadata values in four words with a documented
///   bit layout and `static_assert`s -- nowhere is a `float4` reinterpreted by hand.
///
/// THE DELTA SCATTER UPLINK
///   10 000 instances x 160 B = 1.6 MB. Re-uploading that every frame is ~96 MB/s of pure waste when 100
///   instances moved. `FlushDirtyToGpu` (in the module) therefore uploads ONLY the dirty rows into a
///   `CpuToGpu` delta buffer and records one `StreamingCore.InstanceScatter` compute pass that scatters them
///   into the resident `GpuOnly` tables -- 1 % of instances moved costs ~1 % of the full upload, and the
///   steady-state `IRHI::GetBlockingUploadCount()` delta is exactly `0`.
///
/// @note PURE MECHANISM, CPU-COMPLETE: `FUnifiedInstanceTable` names no `IRHI` at all, so the whole
///       insert / update / dirty-set / grow cycle is unit-testable in a process with no device. Only the
///       module's GPU half names the RHI.
/// @note Naming discipline: classification enums / fields are `...Type`, never `Kind`.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The explicit id bit budget (ported from UE 5.6 SceneDefinitions.h:14-28, 84)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Bits of the primitive id (`20`), i.e. 1 048 576 distinct primitives in one scene.
inline constexpr std::uint32_t KPrimitiveIdNumBits = 20u;

/// @brief Bits of the instance id (`24`), i.e. 16 777 216 distinct instances.
inline constexpr std::uint32_t KInstanceIdNumBits = 24u;

/// @brief How many distinct primitive ids exist (`1 048 576`).
inline constexpr std::uint32_t KPrimitiveIdMaxCount = 1u << KPrimitiveIdNumBits;

/// @brief The largest legal primitive id (`1 048 575`).
inline constexpr std::uint32_t KPrimitiveIdMaxIndex = KPrimitiveIdMaxCount - 1u;

/// @brief How many distinct instance ids exist (`16 777 216`), i.e. the largest table capacity.
inline constexpr std::uint32_t KInstanceIdMaxCount = 1u << KInstanceIdNumBits;

/// @brief The largest legal instance slot (`16 777 215`).
inline constexpr std::uint32_t KInstanceIdMaxIndex = KInstanceIdMaxCount - 1u;

static_assert(KPrimitiveIdNumBits == 20u && KPrimitiveIdMaxCount == 1048576u,
	"the primitive budget is frozen at 20 bits (UE 5.6 SceneDefinitions.h)");
static_assert(KInstanceIdNumBits == 24u && KInstanceIdMaxCount == 16777216u,
	"the instance budget is frozen at 24 bits (UE 5.6 SceneDefinitions.h)");
// NOTE: the two budgets are SEPARATE domains (a primitive id addresses the primitive registry, an instance
// id addresses THIS table). A consumer that needs both in one 32-bit word must define its own packing and
// `static_assert` it there; this header deliberately does not assume one, because the table's own capacity
// is bounded by `KInstanceIdMaxCount` alone.

/// @brief The material-instance budget reuses the primitive budget (`20` bits, shared id domain).
inline constexpr std::uint32_t KUnifiedMaterialIdNumBits = KPrimitiveIdNumBits;

/// @brief The vertex-factory type budget (`8` bits, 256 factories).
inline constexpr std::uint32_t KUnifiedVertexFactoryTypeNumBits = 8u;

/// @brief The SDF asset budget (`20` bits, shared with the primitive budget).
inline constexpr std::uint32_t KUnifiedSdfAssetIdNumBits = KPrimitiveIdNumBits;

/// @brief The `SurfaceCache` card-lookup offset budget (`12` bits -> 4096 global card slots).
inline constexpr std::uint32_t KUnifiedCardLookupNumBits = 12u;

/// @brief The NanoMesh asset budget (`20` bits).
inline constexpr std::uint32_t KUnifiedNanoMeshAssetIdNumBits = KPrimitiveIdNumBits;

/// @brief The largest card-lookup offset a packed meta record can carry (`4095`).
inline constexpr std::uint32_t KUnifiedCardLookupMaxOffset = (1u << KUnifiedCardLookupNumBits) - 1u;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Capability bits
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What one instance can be asked for. A consumer tests ONE bit instead of probing five services.
///
/// The bit VALUES are frozen: they are stored in the GPU meta record and in `.masset`-side scene data, so a
/// new capability is APPENDED.
enum class EUnifiedInstanceFlags : std::uint32_t
{
	None            = 0,
	HasSdfAsset     = 1u << 0, ///< `SdfAssetId` indexes the `VoxelSDF` asset table
	HasSurfaceCards = 1u << 1, ///< `CardLookupOffset` indexes the `SurfaceCache` `CardLookup[6]` table
	HasNanoMesh     = 1u << 2, ///< `NanoMeshAssetId` selects the NanoMesh cluster DAG
	IsDynamic       = 1u << 3, ///< the transform changes; refit instead of rebuild
	TwoSided        = 1u << 4, ///< the material is two-sided (culling / SDF sign handling)
	AxisXFlipped    = 1u << 5, ///< the instance is mirrored on X (winding / normal handedness)
	CastsShadow     = 1u << 6, ///< the instance contributes to the CSM / SDF shadow pass
	Visible         = 1u << 7, ///< the instance passes the application's own visibility filter
};

[[nodiscard]] constexpr EUnifiedInstanceFlags operator|(EUnifiedInstanceFlags Lhs,
	EUnifiedInstanceFlags Rhs) noexcept
{
	return static_cast<EUnifiedInstanceFlags>(static_cast<std::uint32_t>(Lhs)
		| static_cast<std::uint32_t>(Rhs));
}

[[nodiscard]] constexpr EUnifiedInstanceFlags operator&(EUnifiedInstanceFlags Lhs,
	EUnifiedInstanceFlags Rhs) noexcept
{
	return static_cast<EUnifiedInstanceFlags>(static_cast<std::uint32_t>(Lhs)
		& static_cast<std::uint32_t>(Rhs));
}

[[nodiscard]] constexpr bool HasFlag(EUnifiedInstanceFlags Value, EUnifiedInstanceFlags Flag) noexcept
{
	const std::uint32_t Bits = static_cast<std::uint32_t>(Flag);
	return Bits != 0u && (static_cast<std::uint32_t>(Value) & Bits) == Bits;
}

/// @brief Every capability bit the table understands (the `static_assert` below pins the set).
inline constexpr std::uint32_t KUnifiedInstanceAllFlags =
	static_cast<std::uint32_t>(EUnifiedInstanceFlags::HasSdfAsset)
	| static_cast<std::uint32_t>(EUnifiedInstanceFlags::HasSurfaceCards)
	| static_cast<std::uint32_t>(EUnifiedInstanceFlags::HasNanoMesh)
	| static_cast<std::uint32_t>(EUnifiedInstanceFlags::IsDynamic)
	| static_cast<std::uint32_t>(EUnifiedInstanceFlags::TwoSided)
	| static_cast<std::uint32_t>(EUnifiedInstanceFlags::AxisXFlipped)
	| static_cast<std::uint32_t>(EUnifiedInstanceFlags::CastsShadow)
	| static_cast<std::uint32_t>(EUnifiedInstanceFlags::Visible);

static_assert(KUnifiedInstanceAllFlags == 0xFFu, "the eight capability bits occupy the low byte");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The packed SoA GPU records
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `InstanceBounds` (32 B): the two `float4` rows a cull / TLAS / SDF-cull pass reads.
///
/// Ported from UE 5.6 `DistanceFieldLightingShared.ush:150-200` (`FDFObjectBounds`), which stores
/// `Center + SphereRadius` and `BoxExtent + packed flags` as two float4 rows so a cull pass touches exactly
/// two 16-byte loads per instance. UE needs a THIRD row (`PositionLow`) for its large-world double-precision
/// center; Maho uses a single-precision world (the engine's `FVec3` is float), so the second row is free for
/// the extent and the flags.
///
///   `CenterRadius = (center.x, center.y, center.z, radius)`
///   `ExtentFlags  = (extent.x, extent.y, extent.z, asfloat(flags))`
struct alignas(16) FUnifiedInstanceBoundsGpu
{
	float CenterRadius[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	float ExtentFlags[4]  = { 0.0f, 0.0f, 0.0f, 0.0f };

	[[nodiscard]] float GetRadius() const noexcept { return CenterRadius[3]; }

	/// @brief The capability bits, read back out of the `.w` lane.
	[[nodiscard]] std::uint32_t GetFlags() const noexcept
	{
		return std::bit_cast<std::uint32_t>(ExtentFlags[3]);
	}
};

static_assert(std::is_trivially_copyable_v<FUnifiedInstanceBoundsGpu>);
static_assert(sizeof(FUnifiedInstanceBoundsGpu) == 32,
	"the bounds record is exactly 2 x float4 (one 32 B cache line shared by two instances)");
static_assert(alignof(FUnifiedInstanceBoundsGpu) == 16, "std430 rows are 16 B aligned");
static_assert(offsetof(FUnifiedInstanceBoundsGpu, ExtentFlags) == 16, "ABI: row 1 starts at byte 16");

/// @brief `InstanceMeta` (64 B): the 3x4 transform plus SIX packed metadata values.
///
/// CONVENTION (the one place it is defined): **row-major, row = output axis**.
///   `WorldPos = float3(dot(Row0.xyz, Local), dot(Row1.xyz, Local), dot(Row2.xyz, Local))
///              + (Row0.w, Row1.w, Row2.w)`
/// i.e. `Row0/1/2` are the WORLD basis vectors of the instance's local X/Y/Z axes and the `.w` lanes are the
/// world translation. This is the "basis rows + translation" form, which is what a rasterizer wants (three
/// dots and an add) and what a cull pass wants (project the sphere center, scale the radius by the largest
/// row length). It is NOT a 4x4 and it is NOT a column-vector matrix: a consumer that transposes it will get
/// a plausible-looking wrong answer, so the GLSL helper in `KInstanceMetaGlsl` is the sanctioned accessor.
///
/// Row 3 carries the metadata, 6 values in 4 words with a frozen bit layout:
///   `Packed[0]` = `asfloat(flags)`                       (8 bits used, 24 reserved)
///   `Packed[1]` = `MaterialInstanceId(20) | VertexFactoryType(8) | 4 reserved`
///   `Packed[2]` = `SdfAssetId(20) | CardLookupOffset(12)`
///   `Packed[3]` = `NanoMeshAssetId(20) | 12 reserved`
struct alignas(16) FUnifiedInstanceMetaGpu
{
	/// @brief World basis X (`.xyz`) + world translation X (`.w`).
	float Row0[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
	/// @brief World basis Y (`.xyz`) + world translation Y (`.w`).
	float Row1[4] = { 0.0f, 1.0f, 0.0f, 0.0f };
	/// @brief World basis Z (`.xyz`) + world translation Z (`.w`).
	float Row2[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
	/// @brief The four packed metadata words (see the bit layout above).
	float Packed[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

	[[nodiscard]] std::uint32_t GetFlags() const noexcept { return std::bit_cast<std::uint32_t>(Packed[0]); }
	[[nodiscard]] std::uint32_t GetMaterialInstanceId() const noexcept
	{
		return std::bit_cast<std::uint32_t>(Packed[1]) & ((1u << KUnifiedMaterialIdNumBits) - 1u);
	}
	[[nodiscard]] std::uint32_t GetVertexFactoryType() const noexcept
	{
		return (std::bit_cast<std::uint32_t>(Packed[1]) >> KUnifiedMaterialIdNumBits)
			& ((1u << KUnifiedVertexFactoryTypeNumBits) - 1u);
	}
	[[nodiscard]] std::uint32_t GetSdfAssetId() const noexcept
	{
		return std::bit_cast<std::uint32_t>(Packed[2]) & ((1u << KUnifiedSdfAssetIdNumBits) - 1u);
	}
	[[nodiscard]] std::uint32_t GetCardLookupOffset() const noexcept
	{
		return (std::bit_cast<std::uint32_t>(Packed[2]) >> KUnifiedSdfAssetIdNumBits)
			& KUnifiedCardLookupMaxOffset;
	}
	[[nodiscard]] std::uint32_t GetNanoMeshAssetId() const noexcept
	{
		return std::bit_cast<std::uint32_t>(Packed[3]) & ((1u << KUnifiedNanoMeshAssetIdNumBits) - 1u);
	}

	/// @brief Applies a 3x4 row-major transform (row = output axis) with the documented `.w` translation.
	void SetTransform(const float (&Rows)[3][4]) noexcept
	{
		for (std::uint32_t Column = 0; Column < 4u; ++Column)
		{
			Row0[Column] = Rows[0][Column];
			Row1[Column] = Rows[1][Column];
			Row2[Column] = Rows[2][Column];
		}
	}

	/// @brief Writes the four packed metadata words from their unpacked values.
	void SetMetadata(std::uint32_t Flags, std::uint32_t MaterialInstanceId, std::uint32_t VertexFactoryType,
		std::uint32_t SdfAssetId, std::uint32_t CardLookupOffset, std::uint32_t NanoMeshAssetId) noexcept
	{
		Packed[0] = std::bit_cast<float>(Flags & KUnifiedInstanceAllFlags);
		Packed[1] = std::bit_cast<float>((MaterialInstanceId & ((1u << KUnifiedMaterialIdNumBits) - 1u))
			| ((VertexFactoryType & ((1u << KUnifiedVertexFactoryTypeNumBits) - 1u))
				<< KUnifiedMaterialIdNumBits));
		Packed[2] = std::bit_cast<float>((SdfAssetId & ((1u << KUnifiedSdfAssetIdNumBits) - 1u))
			| ((CardLookupOffset & KUnifiedCardLookupMaxOffset) << KUnifiedSdfAssetIdNumBits));
		Packed[3] = std::bit_cast<float>(NanoMeshAssetId & ((1u << KUnifiedNanoMeshAssetIdNumBits) - 1u));
	}
};

static_assert(std::is_trivially_copyable_v<FUnifiedInstanceMetaGpu>);
static_assert(sizeof(FUnifiedInstanceMetaGpu) == 64,
	"the meta record is exactly 4 x float4: 3 transform rows + 1 packed row");
static_assert(alignof(FUnifiedInstanceMetaGpu) == 16, "std430 rows are 16 B aligned");
static_assert(offsetof(FUnifiedInstanceMetaGpu, Row1) == 16, "ABI: row 1 starts at byte 16");
static_assert(offsetof(FUnifiedInstanceMetaGpu, Row2) == 32, "ABI: row 2 starts at byte 32");
static_assert(offsetof(FUnifiedInstanceMetaGpu, Packed) == 48, "ABI: the packed row starts at byte 48");

/// @brief `InstanceCustomData` (64 B): the OPTIONAL L3 per-instance payload `Plugins/Rendering/Material` consumes.
///
/// A material parameter block that is per-instance (a wind phase, a damage factor, a colour tint) cannot live
/// in the shared parameter SSBO without a per-instance indirection. This record is that indirection's
/// payload: four `float4` rows, interpreted entirely by the material graph, never by the engine.
struct alignas(16) FUnifiedInstanceCustomDataGpu
{
	float Data[16] = {};

	[[nodiscard]] bool IsZero() const noexcept
	{
		for (const float Value : Data)
		{
			if (std::bit_cast<std::uint32_t>(Value) != 0u)
			{
				return false;
			}
		}
		return true;
	}
};

static_assert(std::is_trivially_copyable_v<FUnifiedInstanceCustomDataGpu>);
static_assert(sizeof(FUnifiedInstanceCustomDataGpu) == 64, "the custom payload is exactly 4 x float4");
static_assert(alignof(FUnifiedInstanceCustomDataGpu) == 16, "std430 rows are 16 B aligned");

/// @brief One dirty row as the scatter pass consumes it: `16 B header + 32 + 64 + 64` (`176 B`).
///
/// The header carries the destination slot, so the pass needs no separate index buffer (`Set 0` only has
/// four storage-buffer slots: rows, bounds, meta, custom -- exactly the four this needs).
struct alignas(16) FUnifiedInstanceScatterRowGpu
{
	std::uint32_t              InstanceIndex = 0;
	std::uint32_t              Generation    = 0;
	std::uint32_t              Flags         = 0;
	std::uint32_t              Reserved      = 0;
	FUnifiedInstanceBoundsGpu  Bounds;
	FUnifiedInstanceMetaGpu    Meta;
	FUnifiedInstanceCustomDataGpu CustomData;
};

static_assert(std::is_trivially_copyable_v<FUnifiedInstanceScatterRowGpu>);
static_assert(sizeof(FUnifiedInstanceScatterRowGpu) == 176,
	"one scatter row is 16 B of header + 32 B bounds + 64 B meta + 64 B custom");
static_assert(offsetof(FUnifiedInstanceScatterRowGpu, Bounds) == 16, "ABI: bounds start at byte 16");
static_assert(offsetof(FUnifiedInstanceScatterRowGpu, Meta) == 48, "ABI: meta starts at byte 48");
static_assert(offsetof(FUnifiedInstanceScatterRowGpu, CustomData) == 112,
	"ABI: custom data starts at byte 112");

/// @brief The full per-instance uplink size (`32 + 64 + 64 = 160 B`), the denominator of the delta ratio.
inline constexpr std::uint32_t KUnifiedInstanceFullBytesPerSlot = sizeof(FUnifiedInstanceBoundsGpu)
	+ sizeof(FUnifiedInstanceMetaGpu) + sizeof(FUnifiedInstanceCustomDataGpu);

/// @brief The per-dirty-row uplink size (`176 B`), the numerator of the delta ratio.
inline constexpr std::uint32_t KUnifiedInstanceScatterBytesPerRow =
	static_cast<std::uint32_t>(sizeof(FUnifiedInstanceScatterRowGpu));

// The scatter pass's push constant (`InstanceScatterPush as uScatter` in `KInstanceScatterGlsl`),
// declared ONCE in `Public/StreamingCore/Shaders/Blocks/InstanceScatterPush.block`. The include below is
// the generated CPU half of that one declaration, and the asserts under the struct pin every field with
// `offsetof` against the offset the generated GLSL declares. `KInstanceScatterPushBlockBytes` is the
// block's std430 size -- exactly the `VkPushConstantRange::size` the scatter pipeline declares and the
// size its dispatch pushes, so the number is stated once, by the generator, and read at both sites.
#include "InstanceScatterPush.generated.h"

/// @brief The scatter pass's push constants (16 B, `std430`-friendly; the CPU mirror of `uScatter`).
struct alignas(16) FInstanceScatterPushConstants
{
	std::uint32_t RowCount         = 0;
	std::uint32_t InstanceCapacity = 0;
	std::uint32_t bFullUpload      = 0; ///< `1` when the rows cover every live instance
	std::uint32_t FrameEpochLow    = 0; ///< low 32 bits of the submitting epoch (stale-frame gating)
};

static_assert(std::is_trivially_copyable_v<FInstanceScatterPushConstants>,
	"a push-constant block crosses the CPU -> GPU boundary as raw bytes");
static_assert(sizeof(FInstanceScatterPushConstants) == KInstanceScatterPushBlockBytes,
	"FInstanceScatterPushConstants must be exactly the generated std430 block of "
	"`Shaders/Blocks/InstanceScatterPush.block` (16 B, four words)");
static_assert(offsetof(FInstanceScatterPushConstants, RowCount) == KInstanceScatterPushOffset_RowCount,
	"ABI: `RowCount` is the word the kernel early-outs on (`RowIndex >= uScatter.RowCount`)");
static_assert(offsetof(FInstanceScatterPushConstants, InstanceCapacity)
		== KInstanceScatterPushOffset_InstanceCapacity,
	"ABI: `InstanceCapacity` is the word that stops the kernel writing past the resident tables");
static_assert(offsetof(FInstanceScatterPushConstants, bFullUpload)
		== KInstanceScatterPushOffset_bFullUpload,
	"ABI: `bFullUpload` is the word that says the rows cover every live instance");
static_assert(offsetof(FInstanceScatterPushConstants, FrameEpochLow)
		== KInstanceScatterPushOffset_FrameEpochLow,
	"ABI: `FrameEpochLow` is the word carrying the low half of the submitting epoch");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The CPU-side handle and description
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A stable `(slot, generation)` handle (`8 B` POD): it survives every grow and every reuse.
///
/// The generation is bumped whenever a slot is RECYCLED, so a handle captured before a removal can never
/// alias the instance that takes the slot afterwards -- the same discipline the RHI uses for its value
/// handles, and it is what makes "no dangling instance" checkable instead of hopeful.
struct FUnifiedInstanceHandle
{
	std::uint32_t Index      = std::numeric_limits<std::uint32_t>::max();
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Index != std::numeric_limits<std::uint32_t>::max() && Generation != 0u;
	}

	[[nodiscard]] constexpr bool operator==(const FUnifiedInstanceHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FUnifiedInstanceHandle&) const noexcept = default;
};

static_assert(std::is_trivially_copyable_v<FUnifiedInstanceHandle>);
static_assert(sizeof(FUnifiedInstanceHandle) == 8, "a handle is two 32-bit words");

/// @brief Everything a caller must supply to create or update one instance.
///
/// A `const char*` name is deliberately ABSENT: the table stores no name at all, so there is nothing to
/// dangle. Debug naming lives in the caller's own map, keyed by the handle.
struct FUnifiedInstanceDesc
{
	/// @brief World-space bounding sphere center.
	float Center[3] = { 0.0f, 0.0f, 0.0f };
	/// @brief World-space bounding sphere radius (`> 0`).
	float Radius = 1.0f;
	/// @brief World-space AABB extent (half-size); used by the box cull and by VoxelSDF.
	float Extent[3] = { 1.0f, 1.0f, 1.0f };
	/// @brief `EUnifiedInstanceFlags` bits.
	std::uint32_t Flags = 0;

	/// @brief Local -> world, **row-major, row = output axis** (see `FUnifiedInstanceMetaGpu`).
	float LocalToWorld[3][4] = { { 1.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f, 0.0f },
		{ 0.0f, 0.0f, 1.0f, 0.0f } };

	std::uint32_t MaterialInstanceId = 0;
	std::uint32_t SdfAssetId         = 0;
	std::uint32_t CardLookupOffset   = 0;
	std::uint32_t VertexFactoryType  = 0;
	std::uint32_t NanoMeshAssetId    = 0;

	/// @brief The optional L3 payload (`Plugins/Rendering/Material`), 16 floats.
	float CustomData[16] = {};

	/// @brief Sets an axis-aligned scale + translation transform (the common case, spelled once).
	void SetScaleTranslation(const float Scale[3], const float Translation[3]) noexcept
	{
		LocalToWorld[0][0] = Scale[0];
		LocalToWorld[0][1] = 0.0f;
		LocalToWorld[0][2] = 0.0f;
		LocalToWorld[0][3] = Translation[0];
		LocalToWorld[1][0] = 0.0f;
		LocalToWorld[1][1] = Scale[1];
		LocalToWorld[1][2] = 0.0f;
		LocalToWorld[1][3] = Translation[1];
		LocalToWorld[2][0] = 0.0f;
		LocalToWorld[2][1] = 0.0f;
		LocalToWorld[2][2] = Scale[2];
		LocalToWorld[2][3] = Translation[2];
	}

	/// @brief Translates the instance without touching its rotation / scale.
	void SetTranslation(const float Translation[3]) noexcept
	{
		LocalToWorld[0][3] = Translation[0];
		LocalToWorld[1][3] = Translation[1];
		LocalToWorld[2][3] = Translation[2];
		Center[0]          = Translation[0];
		Center[1]          = Translation[1];
		Center[2]          = Translation[2];
	}

	[[nodiscard]] bool IsSane() const noexcept
	{
		return Radius > 0.0f && Extent[0] >= 0.0f && Extent[1] >= 0.0f && Extent[2] >= 0.0f
			&& (Flags & ~KUnifiedInstanceAllFlags) == 0u && CardLookupOffset <= KUnifiedCardLookupMaxOffset;
	}
};

/// @brief Builds the bounds record from a description (the ONLY place the `.w` flags lane is written).
[[nodiscard]] inline FUnifiedInstanceBoundsGpu MakeInstanceBounds(const FUnifiedInstanceDesc& Desc) noexcept
{
	FUnifiedInstanceBoundsGpu Bounds;
	Bounds.CenterRadius[0] = Desc.Center[0];
	Bounds.CenterRadius[1] = Desc.Center[1];
	Bounds.CenterRadius[2] = Desc.Center[2];
	Bounds.CenterRadius[3] = Desc.Radius;
	Bounds.ExtentFlags[0]  = Desc.Extent[0];
	Bounds.ExtentFlags[1]  = Desc.Extent[1];
	Bounds.ExtentFlags[2]  = Desc.Extent[2];
	Bounds.ExtentFlags[3]  = std::bit_cast<float>(Desc.Flags & KUnifiedInstanceAllFlags);
	return Bounds;
}

/// @brief Builds the meta record from a description.
[[nodiscard]] inline FUnifiedInstanceMetaGpu MakeInstanceMeta(const FUnifiedInstanceDesc& Desc) noexcept
{
	FUnifiedInstanceMetaGpu Meta;
	Meta.SetTransform(Desc.LocalToWorld);
	Meta.SetMetadata(Desc.Flags, Desc.MaterialInstanceId, Desc.VertexFactoryType, Desc.SdfAssetId,
		Desc.CardLookupOffset, Desc.NanoMeshAssetId);
	return Meta;
}

/// @brief Builds the custom-data record from a description.
[[nodiscard]] inline FUnifiedInstanceCustomDataGpu MakeInstanceCustomData(
	const FUnifiedInstanceDesc& Desc) noexcept
{
	FUnifiedInstanceCustomDataGpu Custom;
	for (std::size_t Index = 0; Index < 16u; ++Index)
	{
		Custom.Data[Index] = Desc.CustomData[Index];
	}
	return Custom;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The CPU-side table (SoA mirror + dirty set + pow2 growth)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The engine's ONE instance table: SoA GPU records, stable handles, an exact dirty set.
///
/// Lifetime contract:
///   - `AddInstance` returns a handle whose `Index` NEVER moves. Growing the SoA arrays is a `resize`, so a
///     consumer may hold a slot index across a grow (`GetCapacity()` changes, the index does not);
///   - `RemoveInstance` bumps the slot's generation, so an old handle is detectably stale;
///   - every mutation marks the slot dirty; `ClearDirty()` is called once the uplink has been recorded.
class FUnifiedInstanceTable
{
public:
	/// @brief Creates `InitialCapacity` (rounded up to a power of two) empty slots.
	void Reserve(std::uint32_t InitialCapacity = 64u)
	{
		Bounds.clear();
		Meta.clear();
		CustomData.clear();
		Generations.clear();
		bLive.clear();
		bDirty.clear();
		DirtyIndices.clear();
		FreeSlots.clear();
		Capacity    = 0;
		LiveCount   = 0;
		NextSlot    = 0;
		GrowthCount = 0;
		PeakCapacity = 0;
		EnsureCapacity((InitialCapacity > 0u) ? InitialCapacity : 1u);
	}

	[[nodiscard]] std::uint32_t GetCapacity() const noexcept { return Capacity; }
	[[nodiscard]] std::uint32_t GetLiveCount() const noexcept { return LiveCount; }
	[[nodiscard]] std::uint32_t GetPeakCapacity() const noexcept { return PeakCapacity; }
	[[nodiscard]] std::uint32_t GetGrowthCount() const noexcept { return GrowthCount; }
	[[nodiscard]] std::uint32_t GetDirtyCount() const noexcept
	{
		return static_cast<std::uint32_t>(DirtyIndices.size());
	}
	[[nodiscard]] std::span<const std::uint32_t> GetDirtyIndices() const noexcept
	{
		return std::span<const std::uint32_t>(DirtyIndices.data(), DirtyIndices.size());
	}

	// ── Mutation ─────────────────────────────────────────────────────────────────────────

	/// @brief Appends (or recycles) one instance and returns its stable handle.
	/// @return An INVALID handle when the description is refused (counted in `InvalidDescRejections`).
	[[nodiscard]] FUnifiedInstanceHandle AddInstance(const FUnifiedInstanceDesc& Desc)
	{
		if (!Desc.IsSane())
		{
			++InvalidDescRejections;
			return FUnifiedInstanceHandle{};
		}

		std::uint32_t Slot = 0;
		if (!FreeSlots.empty())
		{
			Slot = FreeSlots.back();
			FreeSlots.pop_back();
		}
		else
		{
			EnsureCapacity(NextSlot + 1u);
			Slot = NextSlot;
			++NextSlot;
		}

		Bounds[Slot]     = MakeInstanceBounds(Desc);
		Meta[Slot]       = MakeInstanceMeta(Desc);
		CustomData[Slot] = MakeInstanceCustomData(Desc);
		Generations[Slot] = (Generations[Slot] == 0u) ? 1u : Generations[Slot];
		bLive[Slot]      = 1u;
		++LiveCount;
		MarkDirty(Slot);

		FUnifiedInstanceHandle Handle;
		Handle.Index      = Slot;
		Handle.Generation = Generations[Slot];
		return Handle;
	}

	/// @brief Removes the instance and bumps the slot's generation (`false` on a stale handle).
	[[nodiscard]] bool RemoveInstance(FUnifiedInstanceHandle Handle)
	{
		if (!IsLive(Handle))
		{
			++StaleHandleRejections;
			return false;
		}
		bLive[Handle.Index] = 0u;
		--LiveCount;
		++Generations[Handle.Index];
		if (Generations[Handle.Index] == 0u)
		{
			Generations[Handle.Index] = 1u; // 0 is "never used", never a live generation
		}
		FreeSlots.push_back(Handle.Index);
		// The removed slot is NOT dirtied: an uplink of a dead instance would resurrect it on the GPU. The
		// consumer learns about the removal from `LiveCount`, which the delta pass publishes every frame.
		DirtyIndices.erase(std::remove(DirtyIndices.begin(), DirtyIndices.end(), Handle.Index),
			DirtyIndices.end());
		bDirty[Handle.Index] = 0u;
		return true;
	}

	/// @brief Overwrites the instance's records and marks it dirty (`false` on a stale handle / bad desc).
	[[nodiscard]] bool UpdateInstance(FUnifiedInstanceHandle Handle, const FUnifiedInstanceDesc& Desc)
	{
		if (!IsLive(Handle))
		{
			++StaleHandleRejections;
			return false;
		}
		if (!Desc.IsSane())
		{
			++InvalidDescRejections;
			return false;
		}
		Bounds[Handle.Index]     = MakeInstanceBounds(Desc);
		Meta[Handle.Index]       = MakeInstanceMeta(Desc);
		CustomData[Handle.Index] = MakeInstanceCustomData(Desc);
		MarkDirty(Handle.Index);
		return true;
	}

	/// @brief Reads one instance back into a description (round trip for a test / a tool).
	[[nodiscard]] bool GetInstance(FUnifiedInstanceHandle Handle, FUnifiedInstanceDesc& OutDesc) const
	{
		if (!IsLive(Handle))
		{
			return false;
		}
		const FUnifiedInstanceBoundsGpu& B = Bounds[Handle.Index];
		const FUnifiedInstanceMetaGpu&   M = Meta[Handle.Index];
		OutDesc.Center[0] = B.CenterRadius[0];
		OutDesc.Center[1] = B.CenterRadius[1];
		OutDesc.Center[2] = B.CenterRadius[2];
		OutDesc.Radius    = B.CenterRadius[3];
		OutDesc.Extent[0] = B.ExtentFlags[0];
		OutDesc.Extent[1] = B.ExtentFlags[1];
		OutDesc.Extent[2] = B.ExtentFlags[2];
		OutDesc.Flags     = M.GetFlags();
		OutDesc.LocalToWorld[0][0] = M.Row0[0];
		OutDesc.LocalToWorld[0][1] = M.Row0[1];
		OutDesc.LocalToWorld[0][2] = M.Row0[2];
		OutDesc.LocalToWorld[0][3] = M.Row0[3];
		OutDesc.LocalToWorld[1][0] = M.Row1[0];
		OutDesc.LocalToWorld[1][1] = M.Row1[1];
		OutDesc.LocalToWorld[1][2] = M.Row1[2];
		OutDesc.LocalToWorld[1][3] = M.Row1[3];
		OutDesc.LocalToWorld[2][0] = M.Row2[0];
		OutDesc.LocalToWorld[2][1] = M.Row2[1];
		OutDesc.LocalToWorld[2][2] = M.Row2[2];
		OutDesc.LocalToWorld[2][3] = M.Row2[3];
		OutDesc.MaterialInstanceId = M.GetMaterialInstanceId();
		OutDesc.VertexFactoryType  = M.GetVertexFactoryType();
		OutDesc.SdfAssetId         = M.GetSdfAssetId();
		OutDesc.CardLookupOffset   = M.GetCardLookupOffset();
		OutDesc.NanoMeshAssetId    = M.GetNanoMeshAssetId();
		for (std::size_t Index = 0; Index < 16u; ++Index)
		{
			OutDesc.CustomData[Index] = CustomData[Handle.Index].Data[Index];
		}
		return true;
	}

	// ── Uplink description ───────────────────────────────────────────────────────────────

	/// @brief Builds the rows the scatter pass consumes, in first-touch order (deterministic).
	/// @param bAllLiveSlots `false` (default) uploads the DIRTY set; `true` uploads every live slot, which is
	///        what a grow / a resident-buffer reallocation needs (the old buffers are gone, so every slot's
	///        row must be restored, not just the ones that changed).
	/// @return How many rows were written (`0` when nothing moved this frame).
	std::size_t BuildScatterRows(std::vector<FUnifiedInstanceScatterRowGpu>& OutRows,
		bool bAllLiveSlots = false) const
	{
		OutRows.clear();
		OutRows.reserve(bAllLiveSlots ? LiveCount : DirtyIndices.size());
		if (bAllLiveSlots)
		{
			for (std::uint32_t Slot = 0; Slot < Capacity; ++Slot)
			{
				if (bLive[Slot] == 0u)
				{
					continue;
				}
				OutRows.push_back(MakeRow(Slot));
			}
			return OutRows.size();
		}
		for (const std::uint32_t Slot : DirtyIndices)
		{
			if (Slot >= Capacity || bLive[Slot] == 0u)
			{
				continue;
			}
			OutRows.push_back(MakeRow(Slot));
		}
		return OutRows.size();
	}

	/// @brief Bytes the next uplink will push (`dirtyRows * 176`).
	[[nodiscard]] std::uint64_t GetPendingUploadBytes() const noexcept
	{
		return static_cast<std::uint64_t>(DirtyIndices.size())
			* static_cast<std::uint64_t>(KUnifiedInstanceScatterBytesPerRow);
	}

	/// @brief Bytes a FULL table upload would push (`capacity * 160`), the delta ratio's denominator.
	[[nodiscard]] std::uint64_t GetFullUploadBytes() const noexcept
	{
		return static_cast<std::uint64_t>(Capacity)
			* static_cast<std::uint64_t>(KUnifiedInstanceFullBytesPerSlot);
	}

	/// @brief The fraction the next uplink represents (`0` when the table is empty).
	[[nodiscard]] float GetPendingUploadFraction() const noexcept
	{
		const std::uint64_t Full = GetFullUploadBytes();
		return (Full == 0u) ? 0.0f
							: (static_cast<float>(GetPendingUploadBytes()) / static_cast<float>(Full));
	}

	/// @brief Clears the dirty set after the uplink has been recorded.
	void ClearDirty() noexcept
	{
		for (const std::uint32_t Slot : DirtyIndices)
		{
			bDirty[Slot] = 0u;
		}
		DirtyIndices.clear();
	}

	// ── Raw records (the GPU-facing views) ──────────────────────────────────────────────

	[[nodiscard]] const FUnifiedInstanceBoundsGpu& GetBounds(std::uint32_t Slot) const noexcept
	{
		return Bounds[(Slot < Capacity) ? Slot : 0u];
	}
	[[nodiscard]] const FUnifiedInstanceMetaGpu& GetMeta(std::uint32_t Slot) const noexcept
	{
		return Meta[(Slot < Capacity) ? Slot : 0u];
	}
	[[nodiscard]] const FUnifiedInstanceCustomDataGpu& GetCustomData(std::uint32_t Slot) const noexcept
	{
		return CustomData[(Slot < Capacity) ? Slot : 0u];
	}
	[[nodiscard]] bool IsLiveSlot(std::uint32_t Slot) const noexcept
	{
		return Slot < Capacity && bLive[Slot] != 0u;
	}
	[[nodiscard]] bool IsLive(FUnifiedInstanceHandle Handle) const noexcept
	{
		return Handle.Index < Capacity && bLive[Handle.Index] != 0u
			&& Generations[Handle.Index] == Handle.Generation;
	}
	[[nodiscard]] std::uint32_t GetGeneration(std::uint32_t Slot) const noexcept
	{
		return (Slot < Capacity) ? Generations[Slot] : 0u;
	}

	/// @brief How many handles this table refused for a bad description / a stale index (diagnostics).
	[[nodiscard]] std::uint64_t GetInvalidDescRejections() const noexcept { return InvalidDescRejections; }
	[[nodiscard]] std::uint64_t GetStaleHandleRejections() const noexcept { return StaleHandleRejections; }

private:
	/// @brief One slot's packed GPU row (the single place the four records are gathered).
	[[nodiscard]] FUnifiedInstanceScatterRowGpu MakeRow(std::uint32_t Slot) const noexcept
	{
		FUnifiedInstanceScatterRowGpu Row;
		Row.InstanceIndex = Slot;
		Row.Generation    = Generations[Slot];
		Row.Flags         = Meta[Slot].GetFlags();
		Row.Bounds        = Bounds[Slot];
		Row.Meta          = Meta[Slot];
		Row.CustomData    = CustomData[Slot];
		return Row;
	}

	/// @brief Grows every SoA array to `Required`, rounded UP to a power of two.
	///
	/// A power of two is not cosmetic: a GPU buffer sized `capacity` can then be indexed with a mask by a
	/// hash-based consumer, and the growth history is reproducible (`64, 128, 256, ...`), which is what makes
	/// "the handle did not move across a grow" assertable.
	void EnsureCapacity(std::uint32_t Required)
	{
		if (Required <= Capacity)
		{
			return;
		}
		std::uint32_t NewCapacity = (Capacity == 0u) ? 1u : Capacity;
		while (NewCapacity < Required)
		{
			NewCapacity <<= 1u;
		}
		NewCapacity = (std::min)(NewCapacity, KInstanceIdMaxCount);

		Bounds.resize(NewCapacity);
		Meta.resize(NewCapacity);
		CustomData.resize(NewCapacity);
		Generations.resize(NewCapacity, 0u);
		bLive.resize(NewCapacity, 0u);
		bDirty.resize(NewCapacity, 0u);
		Capacity = NewCapacity;
		PeakCapacity = (std::max)(PeakCapacity, Capacity);
		++GrowthCount;
	}

	void MarkDirty(std::uint32_t Slot)
	{
		if (Slot >= Capacity || bDirty[Slot] != 0u)
		{
			return;
		}
		bDirty[Slot] = 1u;
		DirtyIndices.push_back(Slot);
	}

	std::vector<FUnifiedInstanceBoundsGpu>     Bounds;
	std::vector<FUnifiedInstanceMetaGpu>       Meta;
	std::vector<FUnifiedInstanceCustomDataGpu> CustomData;
	std::vector<std::uint32_t>                 Generations;
	std::vector<std::uint8_t>                  bLive;
	std::vector<std::uint8_t>                  bDirty;
	std::vector<std::uint32_t>                 DirtyIndices;
	std::vector<std::uint32_t>                 FreeSlots;
	std::uint32_t                              Capacity       = 0;
	std::uint32_t                              LiveCount      = 0;
	std::uint32_t                              NextSlot       = 0;
	std::uint32_t                              GrowthCount    = 0;
	std::uint32_t                              PeakCapacity   = 0;
	std::uint64_t                              InvalidDescRejections = 0;
	std::uint64_t                              StaleHandleRejections = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The `StreamingCore.InstanceScatter` compute pass (GLSL)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The sanctioned GLSL accessors for the packed records (the CPU twin is in the structs above).
#include "Shaders/KInstanceMetaGlsl.glsl.h"

/// @brief The delta-scatter kernel: one thread per dirty row writes three resident SSBO rows.
///
/// Set 0 usage is exactly the four storage-buffer slots (`12..15`): the delta rows, the bounds table, the
/// meta table and the custom-data table. The destination slot travels INSIDE the row header, so no fifth
/// buffer (an index list) is needed -- which is what makes this fit the frozen Set 0 table with zero
/// bindless requirements, on both device tiers.
#include "Shaders/KInstanceScatterGlsl.glsl.h"

} // namespace Maho
