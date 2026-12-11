/// @file
/// @brief The INDEPENDENT voxel / signed-distance-field mechanism (`IVoxelSDFService`): a two-level
///        sparse brick volume (L1 `R32_UInt` indirection + L2 `R8_UNorm` physical brick pool), a pure-CPU
///        exact mesh-to-SDF baker with a `.masset` payload, a FOUR-cascade toroidal 3D clipmap and the
///        standard GLSL snippet a compute pass includes (`KVoxelSdfGlsl`: empty-brick short-circuit,
///        1-texel-border trilinear brick sampling, wrap-aware clipmap sampling, global sphere trace).
///
/// Why the storage is TWO-LEVEL (UE Volumetric Lightmap / UE5 Global SDF shape):
///   - **Level 1 is one `R32_UInt` texel per brick.** It packs `BrickX(10b) | BrickY(10b) | BrickZ(10b)
///     | State(2b)`, so a `texelFetch` answers "is there anything here at all?" for an entire
///     `6x6x6`-voxel cell. `Empty` (pure air) and `Solid` (deep interior) cost ZERO level-2 storage and
///     a sphere trace skips the whole brick AABB / returns `-MaxDistance` after ONE fetch.
///   - **Level 2 is a fixed-budget `R8_UNorm` pool.** A physical brick is `8x8x8` texels: `6` usable
///     voxels plus a `1`-texel protective border on BOTH sides. The border is what makes a hardware
///     trilinear `sampler3D` fetch seamless across a brick edge (the last usable voxel of brick N and
///     the first usable voxel of brick N+1 are the SAME world sample, duplicated into both borders), and
///     it is what makes a central-difference gradient read a neighbouring brick instead of clamping.
///   - The `6 + 2 = 8` arithmetic is deliberate: `8` is a cache line, a GPU workgroup, and a power of
///     two, so a brick's pool address is `(Brick.xyz * 8)` with no multiply/shift chain at all.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` only. It names no
///       `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SpatialAccel` / `SurfaceCache` symbol, and it
///       does not include `<Asset/...>` (the optional `.masset` codec lives in `VoxelSDFCodec.h`).
///       `VoxelSDF.dll` therefore installs in a CLI / server process with no device and no asset hub.
///
/// ### Wave 2 / Task W2-1 changelog (VX-04a, VX-05, VX-06, VX-09), all in this header
///   - **VX-04a / VX-05 (O(1) brick allocator).** `FSparseVoxelVolume` replaced the `O(N)` "lowest
///     unreferenced slot" scan and the `O(N)` "highest referenced slot" scan with an explicit
///     `FreeSlots` LIFO, a `NextUnusedSlot` high-water mark and a per-slot occupancy bitmap -- the
///     `FDistanceFieldBlockAllocator` shape of UE 5.6 `DistanceFieldStreaming.cpp:460-489`. The
///     amortised cost is O(1) per allocate / free, and a monotone build still assigns slots
///     `0, 1, 2, ...`, so its bytes are identical to the pre-Wave-2 implementation's.
///   - **VX-06 (band + sign fast path).** `EVoxelSdfEncoderType` / `EVoxelSdfSignMethodType` and
///     `FMeshSdfInput::TaskSystem` expose the narrow band, UE's 98-direction sign vote and the
///     host-lent `FTaskSystem` the baker parallelises over (this plugin still owns no thread pool).
///   - **VX-09 (band + mip chain + early-out).** `FMeshSdfAsset` gained `MipLevels` (a conservative
///     `2x2x2` box downsample), `EncoderType` / `BandSizeInVoxels` / `SignMethod` provenance and
///     `SampleMipChainLocalDistance`; `VoxelSdfMipChainWantsFiner` / `IsVoxelSdfOutsideBand` are the
///     CPU twins of the two new GLSL predicates at the bottom of this file.
/// @note Nothing above changed shape: every new field was APPENDED and every new default reproduces the
///       pre-Wave-2 answer, so an existing caller compiles and behaves exactly as before.
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Brick geometry constants (the whole format is derived from these three numbers)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Voxels a brick really covers per axis (`6`).
inline constexpr std::uint32_t KVoxelBrickUsable = 6;

/// @brief Protective border texels per side (`1` each -> the usable range is `[1, 6]` in the physical).
inline constexpr std::uint32_t KVoxelBrickBorder = 1;

/// @brief Physical brick edge in texels (`6 + 2 == 8`, a power of two / cache line / workgroup).
inline constexpr std::uint32_t KVoxelBrickPhysical = KVoxelBrickUsable + 2u * KVoxelBrickBorder;

/// @brief Texels in ONE physical brick (`8 * 8 * 8 == 512`).
inline constexpr std::uint32_t KVoxelBrickTexels =
	KVoxelBrickPhysical * KVoxelBrickPhysical * KVoxelBrickPhysical;

/// @brief Largest brick coordinate the 10-bit L1 field can carry (`0 .. 1023`).
inline constexpr std::uint32_t KVoxelBrickCoordMax = 1023u;

/// @brief Number of nested toroidal 3D clipmap cascades (`16 m / 64 m / 256 m / 1024 m`).
inline constexpr std::uint32_t KVoxelSdfClipmapCascades = 4u;

/// @brief Largest number of SDF instances the service will track at once.
inline constexpr std::uint32_t KVoxelSdfMaxInstances = 256u;

/// @brief The state a level-1 indirection texel carries in bits 30..31.
///
/// The three values are the whole point of the two-level scheme: only `Allocated` consumes a level-2
/// brick, so a scene that is 80 % air and 10 % interior spine pays for 10 % of the bricks.
enum class EVoxelBrickState : std::uint32_t
{
	Empty     = 0, ///< pure air: every sample is `+MaxDistance` (0 physical brick, trace skips the AABB)
	Solid     = 1, ///< deep interior: every sample is `-MaxDistance` (0 physical brick, trace stops)
	Allocated = 2, ///< a real `8x8x8` physical brick lives at `(BrickX, BrickY, BrickZ)` in the pool
};

/// @brief Packs one level-1 indirection entry (`BrickX(10) | BrickY(10) | BrickZ(10) | State(2)`).
[[nodiscard]] constexpr std::uint32_t EncodeVoxelBrickEntry(std::uint32_t BrickX, std::uint32_t BrickY,
	std::uint32_t BrickZ, EVoxelBrickState State) noexcept
{
	return ((BrickX & KVoxelBrickCoordMax))
		| ((BrickY & KVoxelBrickCoordMax) << 10u)
		| ((BrickZ & KVoxelBrickCoordMax) << 20u)
		| ((static_cast<std::uint32_t>(State) & 3u) << 30u);
}

/// @brief Brick X of a level-1 entry (`bits 0..9`).
[[nodiscard]] constexpr std::uint32_t GetVoxelBrickX(std::uint32_t Entry) noexcept
{
	return Entry & KVoxelBrickCoordMax;
}

/// @brief Brick Y of a level-1 entry (`bits 10..19`).
[[nodiscard]] constexpr std::uint32_t GetVoxelBrickY(std::uint32_t Entry) noexcept
{
	return (Entry >> 10u) & KVoxelBrickCoordMax;
}

/// @brief Brick Z of a level-1 entry (`bits 20..29`).
[[nodiscard]] constexpr std::uint32_t GetVoxelBrickZ(std::uint32_t Entry) noexcept
{
	return (Entry >> 20u) & KVoxelBrickCoordMax;
}

/// @brief State of a level-1 entry (`bits 30..31`).
[[nodiscard]] constexpr EVoxelBrickState GetVoxelBrickState(std::uint32_t Entry) noexcept
{
	return static_cast<EVoxelBrickState>(Entry >> 30u);
}

/// @brief Encodes one signed distance into the `R8_UNorm` brick-pool convention.
///
/// `norm = clamp(d / MaxDistance * 0.5 + 0.5, 0, 1)`: `0` is `-MaxDistance` (deep interior), `128/255`
/// is the surface, `255` is `+MaxDistance` (far air). Clamping is CONSERVATIVE on purpose: a decoded
/// value is always `<=` the true distance, which is exactly the invariant sphere tracing needs to never
/// step through a surface.
[[nodiscard]] inline float EncodeVoxelSdfDistance(float Distance, float MaxDistance) noexcept
{
	const float Range = (MaxDistance > 0.0f) ? MaxDistance : 1.0f;
	const float Norm  = Distance / Range * 0.5f + 0.5f;
	return (Norm < 0.0f) ? 0.0f : ((Norm > 1.0f) ? 1.0f : Norm);
}

/// @brief Decodes an `R8_UNorm` brick-pool texel back to a signed distance.
[[nodiscard]] inline float DecodeVoxelSdfDistance(float Norm, float MaxDistance) noexcept
{
	return (Norm * 2.0f - 1.0f) * MaxDistance;
}

/// @brief Quantizes `Distance` to the exact byte a `R8_UNorm` brick pool stores.
[[nodiscard]] inline std::uint8_t QuantizeVoxelSdfDistance(float Distance, float MaxDistance) noexcept
{
	const float      Norm  = EncodeVoxelSdfDistance(Distance, MaxDistance);
	constexpr float  KScale = 255.0f;
	float            Byte  = Norm * KScale + 0.5f;
	if (!(Byte > 0.0f))
	{
		Byte = 0.0f;
	}
	else if (Byte > KScale)
	{
		Byte = KScale;
	}
	return static_cast<std::uint8_t>(Byte);
}

/// @brief Decodes a stored pool byte back to its signed distance (the GPU's view of the same texel).
[[nodiscard]] inline float DecodeVoxelSdfByte(std::uint8_t Byte, float MaxDistance) noexcept
{
	return DecodeVoxelSdfDistance(static_cast<float>(Byte) / 255.0f, MaxDistance);
}

/// @brief The `R8_UNorm` byte that encodes exactly the surface (`0`): `0.5 * 255 + 0.5 == 128`.
///
/// Named because the conservative mip downsample has to ask "does this block straddle the surface?"
/// (i.e. does it hold a byte below AND a byte at-or-above this one), and a magic `128` in that test would
/// be indistinguishable from an off-by-one in the ten other places the encoding appears.
inline constexpr std::uint8_t KVoxelSdfZeroByte = 128u;

static_assert(KVoxelBrickPhysical == 8u && KVoxelBrickTexels == 512u,
	"the physical brick is 8^3 texels: a cache line, a compute workgroup and a power of two");
static_assert(KVoxelBrickUsable + 2u * KVoxelBrickBorder == KVoxelBrickPhysical,
	"a brick is its usable voxels plus one protective border on each side");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1b) Narrow-band encoding, the conservative mip chain and the sign method (Wave 2 / VX-06, VX-09)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `FTaskSystem` is only ever borrowed by pointer (the host owns it; this plugin owns no pool).
///
/// The forward declaration is deliberate: the PUBLIC contract must not drag
/// `<Core/Task/TaskSystem.h>` (a `deque` / `thread` / graph builder include) into every consumer that
/// only wants to trace a ray, and a `BakeMeshSdf` caller that has no task system simply passes `nullptr`.
class FTaskSystem;

/// @brief How many voxels from the surface the narrow band still encodes (`4`, the UE cook default).
///
/// Ported from UE 5.6: `Engine/Source/Runtime/Renderer/Public/DistanceFieldAtlas.h` (`DistanceField::
/// BandSizeInVoxels`) used by `Engine/Source/Developer/MeshUtilities/Private/
/// MeshDistanceFieldUtilities.cpp:446-449`.
inline constexpr std::uint32_t KVoxelSdfBandSizeInVoxels = 4u;

/// @brief The early-out factor of the self-coarse-to-fine mip query (`0.25`).
///
/// Ported from UE 5.6: `Engine/Shaders/Private/DistanceFieldLightingShared.ush:465`
/// (`DistanceToMeshSurfaceStandalone`: `if (abs(DistanceField) > .25 * MaxEncodedDistance) break;`).
inline constexpr float KVoxelSdfMipEarlyOutFactor = 0.25f;

/// @brief Largest mip chain a baked block may carry (level 0 plus seven halvings).
inline constexpr std::uint32_t KVoxelSdfMaxMipCount = 8u;

/// @brief `true` when `Level` / `MaxEncoded` still need a FINER level sampled.
///
/// The ONE predicate both the CPU mip-chain sampler and the GLSL driver in this header share, so the
/// two can never disagree about where the chain stops. Ported from UE 5.6:
/// `Engine/Shaders/Private/DistanceFieldLightingShared.ush:452-472` (`DistanceToMeshSurfaceStandalone`).
///
/// @param Distance            The signed distance sampled at `Level`.
/// @param MaxEncodedDistance  That level's `R8_UNorm` decode range (`Decode(1.0) == +MaxEncodedDistance`).
/// @param Level               The level just sampled (`0` == the finest, which has nothing finer).
/// @return `true` while the answer is CLOSE to the surface (descend), `false` when it is far enough that
///         the coarse level is already the answer (stop).
[[nodiscard]] inline bool VoxelSdfMipChainWantsFiner(float Distance, float MaxEncodedDistance,
	std::uint32_t Level) noexcept
{
	if (Level == 0u || !(MaxEncodedDistance > 0.0f))
	{
		return false;
	}
	// `fabs` (not a comparison chain) so a NaN `Distance` stops the chain instead of walking it: every
	// ordered comparison against a NaN is false, and `abs(NaN) > x` is therefore false -> stop.
	return std::fabs(Distance) <= KVoxelSdfMipEarlyOutFactor * MaxEncodedDistance;
}

/// @brief `true` when a decoded distance is the narrow band's "no data" sentinel (`GLSL` twin below).
///
/// The narrow-band encoder writes the byte `255` for every voxel farther than `MaxDistance` from the
/// surface, and `255` decodes to exactly `+MaxDistance`. The threshold is the MIDPOINT between the decode
/// values of the bytes `254` (`Max * (1 - 2/255)`) and `255`, so it separates "saturated" from "the last
/// representable value" exactly once and never classifies a real in-band sample as no-data.
[[nodiscard]] inline bool IsVoxelSdfOutsideBand(float Distance, float MaxEncodedDistance) noexcept
{
	if (!(MaxEncodedDistance > 0.0f))
	{
		return true;
	}
	return Distance >= MaxEncodedDistance * (1.0f - 1.0f / 255.0f);
}

/// @brief Which algorithm produced the SIGN of a baked block.
///
/// Two implementations, and the distinction is the whole VX-06 sign story:
///   - `WindingNumber` is the EXACT generalised winding number (`sum of the triangles' solid angles /
///     4 pi`, `|w| > 0.5` == inside). It is the offline ORACLE: it costs `O(triangles)` per voxel and
///     cannot be fooled by a hole, a self-intersection or a badly wound triangle.
///   - `Hemisphere98` is UE's fast path: 98 deterministic stratified hemisphere sample directions
///     (`49 + 49 mirrored`) are cast at the mesh and the voxel is `inside` when
///     `Hit > 0 && HitBack > 0.25 * 98`. Ported from UE 5.6:
///     `Engine/Source/Developer/MeshUtilities/Private/MeshDistanceFieldUtilities.cpp:369-383` (the
///     direction set) and `:279-283` (the vote).
enum class EVoxelSdfSignMethodType : std::uint8_t
{
	/// @brief The exact generalised winding number (the offline oracle; `O(triangles)` per voxel).
	WindingNumber = 0,
	/// @brief UE's 98-direction stratified hemisphere backface vote (the fast path; needs a BLAS).
	Hemisphere98 = 1,
};

/// @brief Which distance range a bake encodes into the `R8_UNorm` block.
enum class EVoxelSdfEncoderType : std::uint8_t
{
	/// @brief Legacy: `MaxDistance = 0.5 * max(AABB extent)`, i.e. every voxel is encoded exactly.
	FullRange = 0,
	/// @brief Narrow band: `MaxDistance = voxelDiag * BandSizeInVoxels`, band-exterior writes `255`.
	///
	/// Ported from UE 5.6: `Engine/Source/Developer/MeshUtilities/Private/
	/// MeshDistanceFieldUtilities.cpp:446-449` (`MaxDistanceForEncoding = voxelDiag * BandSizeInVoxels`).
	/// Everything beyond the band is UE's `+MaxDistance` ("no data"): it decodes to `+MaxDistance`, it
	/// classifies as `EVoxelBrickState::Empty` during sparse-ization, and a sphere trace treats it as air.
	/// The trade is explicit: the surface keeps `1 / (2 * BandSizeInVoxels)` of the range instead of
	/// `1 / (2 * maxExtent / voxelDiag)`, i.e. roughly an order of magnitude more surface precision for
	/// the same 8 bits -- at the cost of `-MaxDistance` no longer being reachable (deep interiors read
	/// as "no data" and are expected to be closed by the caller's `Solid` classification, exactly like
	/// UE's `bMostlyTwoSided` objects).
	NarrowBand = 1,
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1c) Large-world coordinates, surface expansion and the 9-cone AO (Wave 3 / VX-11 + VX-12)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many clipmap cascades the FORMAT can carry (`6`).
///
/// `KVoxelSdfClipmapCascades` stays the DEFAULT cascade count (`4`, the W0-2 contract); this constant is
/// the ARRAY capacity, i.e. the plan's "4 levels, configurable up to 6". Every fixed array in this header
/// is sized by the capacity and every default loop bound by the default, so a caller that keeps the
/// defaults observes exactly the pre-Wave-3 shape.
inline constexpr std::uint32_t KVoxelSdfClipmapMaxCascades = 6u;

/// @brief `SdfAssetId` value meaning "this instance has no baked block" (`0xFFFFFFFF`).
///
/// Declared here (rather than next to the compose record) because `FSdfInstanceDesc::SdfAssetId` needs it
/// first: a forward use of a constant is a compile error, not a style preference.
inline constexpr std::uint32_t KSdfInvalidAssetId = 0xFFFFFFFFu;

/// @brief Default `FVoxelSdfConfig::PerFrameUploadBytes`: `8 MiB` per frame.
///
/// Ported from UE 5.6 `Engine/Source/Runtime/Renderer/Private/DistanceFieldStreaming.cpp:906-913`
/// (`CVarTextureUploadLimitKBytes`, `8192 KB`): the dirty-brick budget UE ships with is the industrial
/// starting point for the same workload (a brick is `512 B` there and here), so a single-brick edit costs
/// `516 B` of a `8 MiB` budget and a full 512^3 re-bake is amortised over ~25 frames instead of stalling.
inline constexpr std::uint64_t KVoxelSdfDefaultPerFrameUploadBytes = 8ull * 1024ull * 1024ull;

/// @brief Upper bound on dirty bricks consumed by ONE `UploadDirtyBricksToGpu` call (`4096`).
///
/// A second, absolute bound next to the byte budget: it keeps the number of RECORDED `CopyBufferToTexture`
/// commands per frame bounded (one copy per brick), which matters because a command list is a finite
/// resource even when its bytes are not.
inline constexpr std::uint32_t KVoxelSdfDefaultMaxDirtyBricksPerUpload = 4096u;

/// @brief `GLOBAL_DISTANCE_FIELD_INFLUENCE_RANGE_IN_VOXELS` (`4`).
///
/// Ported from UE 5.6 `Engine/Shaders/Private/DistanceField/GlobalDistanceFieldShared.ush:94`; the clipmap
/// decode range in UE is `2 * 4 * voxelExtent` (`:222`), i.e. +/- eight voxels around the surface. Maho
/// keeps the CONFIGURED `FVoxelSdfConfig::MaxDistance` as the decode range (the W0-2 contract) and uses
/// this constant only to derive a sensible default when a caller configures `0`.
inline constexpr float KVoxelSdfInfluenceRangeInVoxels = 4.0f;

/// @brief Hard step ceiling of one clipmap segment trace (`256`).
/// Ported from UE 5.6 `GlobalDistanceFieldUtils.ush:129` (`const uint MaxSteps = 256;`).
inline constexpr std::uint32_t KVoxelSdfMaxTraceSteps = 256u;

/// @brief Sphere-trace step multiplier applied to the sampled distance (`1.0`).
/// Ported from UE 5.6 `GlobalDistanceFieldUtils.ush:185` (`DistanceField * TraceInput.StepFactor`).
inline constexpr float KVoxelSdfDefaultStepFactor = 1.0f;

/// @brief Floor of one step, in voxel extents (`0.5`).
/// Ported from UE 5.6 `GlobalDistanceFieldUtils.ush:107` (`MinStepFactor * ClipmapVoxelExtent`).
inline constexpr float KVoxelSdfDefaultMinStepFactor = 0.5f;

/// @brief `ONE_SIDED_BAND_SIZE` (`4.0 * CoverageDownsampleFactor`, and coverage IS 1 here).
/// Ported from UE 5.6 `GlobalDistanceFieldUtils.ush:5`.
inline constexpr float KVoxelSdfOneSidedBandSize = 4.0f;

/// @brief Surface expansion multiplier for a FULLY COVERED voxel (`1.0`).
/// Ported from UE 5.6 `Engine/Source/Runtime/Renderer/Private/GlobalDistanceField.cpp:216`.
inline constexpr float KVoxelSdfCoveredExpandSurfaceScale = 1.0f;

/// @brief Surface expansion multiplier for a NOT-covered voxel (`0.6`).
///
/// Ported from UE 5.6 `GlobalDistanceField.cpp:224`. The pair (covered, not covered) is the whole
/// thin-surface story: expanding the surface is what stops a grazing ray from leaking through a one-sided
/// quad, and shrinking the expansion where the field has no coverage is what stops that same expansion
/// from eating the geometry.
inline constexpr float KVoxelSdfNotCoveredExpandSurfaceScale = 0.6f;

/// @brief Min-step multiplier inside a NOT-covered voxel (`4.0`).
/// Ported from UE 5.6 `GlobalDistanceField.cpp:239` (`r.LumenScene.GlobalSDF.NotCoveredMinStepScale`).
inline constexpr float KVoxelSdfNotCoveredMinStepScale = 4.0f;

/// @brief `VoxelSizeRelativeBias` of a trace whose caller did not choose one (`0.0`, UE's setup default).
/// Ported from UE 5.6 `GlobalDistanceFieldUtils.ush:57-73` (`SetupGlobalSDFTraceInput`).
inline constexpr float KVoxelSdfDefaultVoxelSizeRelativeBias = 0.0f;

/// @brief Cone directions of the 9-cone AO (`SpacedVectors9`, UE 5.6 verbatim).
///
/// Ported from UE 5.6 `Engine/Source/Runtime/Renderer/Private/DistanceFieldAmbientOcclusion.cpp:189-200`:
/// "Sample set restricted to not self-intersect a surface based on cone angle .475882232; coverage of
/// hemisphere = 0.755312979". They live in the tangent frame (`x` / `y` = tangent axes, `z` = the normal),
/// so a consumer rotates them with `FindBestAxisVectors`-style basis vectors and never has to store a
/// per-normal table. Declared as `float[9][3]` (not `FVec3`) so the identical table can be spliced into
/// the GLSL twin below with no conversion step.
inline constexpr float KVoxelSdfConeDirections[9][3] = {
	{ -0.573257625f, 0.625250816f, 0.529563010f },
	{ 0.253354192f, -0.840093017f, 0.479640961f },
	{ -0.421664953f, -0.718063235f, 0.553700149f },
	{ 0.249163717f, 0.796005428f, 0.551627457f },
	{ 0.375082791f, 0.295851320f, 0.878512800f },
	{ -0.217619032f, 0.00193520682f, 0.976031899f },
	{ -0.852834642f, 0.0111727007f, 0.522061586f },
	{ 0.745701790f, 0.239393353f, 0.621787369f },
	{ -0.151036426f, -0.465937436f, 0.871831656f },
};

/// @brief How many cone directions the 9-cone AO walks (`NUM_CONE_DIRECTIONS`, UE 5.6).
///
/// `KVoxelSdfConeDirections` declares exactly this many rows, and the GLSL twin declares the matching
/// `KVS_TX_CONE_DIRECTIONS = 9`. Naming it (instead of spelling `9u` in the loops) is what makes the table
/// and the loop bound ONE fact: adding a direction is a one-line change that both sides see.
inline constexpr std::uint32_t KVoxelSdfConeDirectionCount =
	static_cast<std::uint32_t>(sizeof(KVoxelSdfConeDirections) / sizeof(KVoxelSdfConeDirections[0]));

/// @brief How many steps one cone marches (`GAONumConeSteps = 10`, UE 5.6 `DistanceFieldAOShared.ush:10`).
inline constexpr std::uint32_t KVoxelSdfConeStepCount = 10u;

/// @brief The quadratic step-ladder exponent (`GAOStepExponentScale = 0.5`, UE 5.6
///        `DistanceFieldAmbientOcclusion.cpp:77`).
///
/// `AOStepScale = LargestSampleOffset / 2^(e * (Steps - 1))` and `t_i = S * ((e * i)^2 + 1)` reconstruct the
/// geometric ladder UE's `DistanceFieldAOShared.ush:36-39` uses. The GLSL twin carries the same literal
/// (`KVS_TX_STEP_EXPONENT = 0.5`), which is why the CPU oracle and the kernel cannot drift.
inline constexpr float KVoxelSdfAOStepExponentScale = 0.5f;

/// @brief Cone half-angle whose nine cones cover the hemisphere with EQUAL solid angles.
///
/// `cos(theta) = 1 - 1 / N` with `N = 9`, i.e. `2 pi (1 - cos) / 9` steradians per cone. Ported from
/// UE 5.6 `DistanceFieldAmbientOcclusion.cpp:267` (`GAOConeHalfAngle`), which is where the `8/9` comes
/// from. Kept as the cosine AND derived below so the CPU oracle and the GLSL literal cannot drift.
inline constexpr float KVoxelSdfAOConeHalfAngleCos =
	1.0f - 1.0f / static_cast<float>(KVoxelSdfConeDirectionCount);

/// @brief `tan(acos(1 - 1/N))`, saturated to a finite positive value for a degenerate `N`.
[[nodiscard]] inline float GetVoxelSdfAOConeHalfAngleTangent() noexcept
{
	const float Cos = KVoxelSdfAOConeHalfAngleCos;
	const float SinSq = 1.0f - Cos * Cos;
	const float Sin   = (SinSq > 0.0f) ? std::sqrt(SinSq) : 0.0f;
	return (Cos > 1.0e-6f) ? (Sin / Cos) : 1.0e6f;
}

/// @brief `AOLargestSampleOffset = Dmax / (1 + tan(halfAngle))` (UE 5.6 `:277`).
[[nodiscard]] inline float ComputeVoxelSdfAOLargestSampleOffset(float MaxOcclusionDistance) noexcept
{
	const float Dmax = (MaxOcclusionDistance > 0.0f) ? MaxOcclusionDistance : 0.0f;
	return Dmax / (1.0f + GetVoxelSdfAOConeHalfAngleTangent());
}

/// @brief `AOStepScale = LargestSampleOffset / 2^(AOStepExponentScale * (NumConeSteps - 1))` (UE 5.6 `:281`).
///
/// The quadratic step form (`GetStepOffset`) then reconstructs the geometric ladder:
/// `t_i = S * ((e * i)^2 + 1)`, which is UE 5.6's `DistanceFieldAOShared.ush:36-39` replacement for the
/// original `S * exp2(e * i)` heuristic.
[[nodiscard]] inline float ComputeVoxelSdfAOStepScale(float MaxOcclusionDistance) noexcept
{
	const float Largest = ComputeVoxelSdfAOLargestSampleOffset(MaxOcclusionDistance);
	return Largest / std::exp2(KVoxelSdfAOStepExponentScale
		* static_cast<float>(KVoxelSdfConeStepCount - 1u));
}

/// @brief `t_i = S * ((e * i)^2 + 1)` -- the cone step offset a GPU trace and its CPU twin share.
[[nodiscard]] inline float ComputeVoxelSdfAOStepOffset(float StepScale, std::uint32_t StepIndex) noexcept
{
	const float T = KVoxelSdfAOStepExponentScale * static_cast<float>(StepIndex);
	return StepScale * (T * T + 1.0f);
}

/// @brief `InterleavedGradientNoise` (Jorge Jimenez 2014), bit-for-bit the UE 5.6 form.
///
/// Ported from UE 5.6 `Engine/Shaders/Private/Random.ush` (`InterleavedGradientNoise`) via its two call
/// sites here: `GlobalDistanceFieldUtils.ush:98` (one dither value per ray) and `:173` (one per step). The
/// `52.9829189` / `0.06711056` / `0.00583715` constants and the `fract` chain are the whole function; a
/// "close enough" noise would decorrelate the CPU twin from the shader and turn every AO comparison into a
/// statistical one, so they are copied verbatim.
[[nodiscard]] inline float VoxelSdfInterleavedGradientNoise(float PixelX, float PixelY,
	std::uint32_t FrameIndex) noexcept
{
	// `FrameIndex & 63` keeps every intermediate small: UE's `StateFrameIndexMod8` is the same reduction.
	const float Jitter = static_cast<float>(FrameIndex & 63u);
	const float X = PixelX + Jitter;
	const float Y = PixelY + Jitter;
	const float F = 0.06711056f * X + 0.00583715f * Y;
	const float Inner = 52.9829189f * (F - std::floor(F));
	return Inner - std::floor(Inner);
}

/// @brief The surface-expansion amount a clipmap voxel adds at ray time `RayTime` (VX-R07 / VX-12).
///
/// Ported from UE 5.6 `Engine/Shaders/Private/DistanceField/GlobalDistanceFieldUtils.ush:167-171`:
/// ```
/// Expand = VoxelExtent * saturate((RayTime - VoxelBias) / (2 * VoxelExtent)) * lerp(NotCovered, Covered, Coverage)
/// ```
/// A hit is then `Distance < Expand`, resolved back to `max(RayTime + Distance - Expand, 0)`. That pair is
/// exactly what makes a 45-degree grazing ray stop at a one-sided surface instead of slipping through it,
/// while the `saturate` caps the over-occlusion at one voxel so a near-surface query is not eaten alive.
[[nodiscard]] inline float VoxelSdfExpandSurfaceAmount(float RayTime, float VoxelBias, float VoxelExtent,
	float Coverage) noexcept
{
	if (!(VoxelExtent > 0.0f))
	{
		return 0.0f;
	}
	const float Falloff = 2.0f * VoxelExtent;
	const float Time    = (RayTime - VoxelBias) / Falloff;
	const float Sat     = (Time < 0.0f) ? 0.0f : ((Time > 1.0f) ? 1.0f : Time);
	const float Cov     = (Coverage < 0.0f) ? 0.0f : ((Coverage > 1.0f) ? 1.0f : Coverage);
	const float Scale   = KVoxelSdfNotCoveredExpandSurfaceScale
		+ (KVoxelSdfCoveredExpandSurfaceScale - KVoxelSdfNotCoveredExpandSurfaceScale) * Cov;
	return VoxelExtent * Sat * Scale;
}

/// @brief `FindBestAxisVectors` (UE 5.6 `DistanceFieldAOShared.ush:76-81`), the tangent frame an AO cone
///        set is rotated by.
///
/// The `abs(z) < 0.999` test picks a stable up vector, so the frame is CONTINUOUS in the normal except at
/// the poles, which is what keeps a moving object's AO cones from flipping (the 9-cone table is only
/// rotation-covariant through this frame).
inline void FindVoxelSdfBestAxisVectors(const FVec3& InZAxis, FVec3& OutXAxis, FVec3& OutYAxis) noexcept
{
	const FVec3 UpVector = (std::fabs(InZAxis.Z) < 0.999f) ? FVec3{ 0.0f, 0.0f, 1.0f }
														  : FVec3{ 1.0f, 0.0f, 0.0f };
	OutXAxis = FVec3{ UpVector.Y * InZAxis.Z - UpVector.Z * InZAxis.Y,
		UpVector.Z * InZAxis.X - UpVector.X * InZAxis.Z,
		UpVector.X * InZAxis.Y - UpVector.Y * InZAxis.X };
	const float Length = std::sqrt(OutXAxis.X * OutXAxis.X + OutXAxis.Y * OutXAxis.Y
		+ OutXAxis.Z * OutXAxis.Z);
	if (Length > 1.0e-8f)
	{
		OutXAxis = OutXAxis * (1.0f / Length);
	}
	else
	{
		OutXAxis = FVec3{ 1.0f, 0.0f, 0.0f };
	}
	OutYAxis = FVec3{ InZAxis.Y * OutXAxis.Z - InZAxis.Z * OutXAxis.Y,
		InZAxis.Z * OutXAxis.X - InZAxis.X * OutXAxis.Z,
		InZAxis.X * OutXAxis.Y - InZAxis.Y * OutXAxis.X };
}

/// @brief One cone of the 9-cone AO, rotated into the shading frame (the GLSL loop's CPU twin).
[[nodiscard]] inline FVec3 GetVoxelSdfRotatedConeDirection(std::uint32_t ConeIndex, const FVec3& TangentX,
	const FVec3& TangentY, const FVec3& Normal) noexcept
{
	const std::uint32_t Index = ConeIndex % KVoxelSdfConeDirectionCount;
	const float         X = KVoxelSdfConeDirections[Index][0];
	const float         Y = KVoxelSdfConeDirections[Index][1];
	const float         Z = KVoxelSdfConeDirections[Index][2];
	return FVec3{ X * TangentX.X + Y * TangentY.X + Z * Normal.X,
		X * TangentX.Y + Y * TangentY.Y + Z * Normal.Y,
		X * TangentX.Z + Y * TangentY.Z + Z * Normal.Z };
}

/// @brief ONE cone of `CalculateDistanceFieldApproxAO` (UE 5.6 `GlobalDistanceFieldShared.ush:378-394`).
///
/// The accumulation is UE's, verbatim:
/// ```
/// Occlusion = 0; W = 0.5; TotalW = 0;
/// for (StepIndex = 0; StepIndex < NumSteps; ++StepIndex) {
///     Current = StepDistance + DistanceBias;
///     Dist    = max(0, Sample(P + N * Current));
///     Occlusion += W * Dist / Current;
///     TotalW    += W;
///     W         *= 0.5;
///     StepDistance *= StepScale;
/// }
/// return saturate(Occlusion / TotalW);
/// ```
/// so the first (nearest) sample carries half the weight, the second a quarter, and so on: a far occluder
/// can never out-vote a near one, which is the property that makes 10 steps enough for a hemisphere.
///
/// @param Sample Callable `float(const FVec3&)` returning the field distance at a translated-world position.
/// @note The per-cone DIRECTION is the caller's; the 9-cone wrapper below is what supplies the UE table.
template <typename SampleFn>
[[nodiscard]] inline float VoxelSdfCalculateDistanceFieldApproxAOCpu(const FVec3& TranslatedWorldPosition,
	const FVec3& ConeDirection, float StepDistance, float StepScale, std::uint32_t NumSteps,
	SampleFn&& Sample) noexcept
{
	float Occlusion = 0.0f;
	float W         = 0.5f;
	float TotalW    = 0.0f;
	// `StepScale` is the ladder BASE `S`, not a per-step multiplier: `t_i = S * ((e * i)^2 + 1)`, which is
	// the quadratic march UE 5.6 `DistanceFieldAOShared.ush:36-39` documents (and this header's own
	// `ComputeVoxelSdfAOStepOffset` encodes). The previous `Current *= StepScale` shrank the ladder by ~30x
	// per step -- after two samples the march sat on the receiver, `max(d, 0) / t` saturated to 1, and every
	// AO query answered "fully unoccluded" (the VX-11 gate caught it). `StepDistance` is kept as the base
	// when the caller publishes no scale, which is the pre-Wave-3 call shape.
	const float Base = (StepScale > 0.0f) ? StepScale : ((StepDistance > 0.0f) ? StepDistance : 1.0f);

	for (std::uint32_t StepIndex = 0u; StepIndex < NumSteps; ++StepIndex)
	{
		const float Exponent = KVoxelSdfAOStepExponentScale * static_cast<float>(StepIndex);
		const float Current  = (std::max)(Base * (Exponent * Exponent + 1.0f), 1.0e-8f);
		const float Distance = Sample(TranslatedWorldPosition + ConeDirection * Current);
		const float Clamped  = (Distance > 0.0f) ? Distance : 0.0f;
		Occlusion += W * Clamped / Current;
		TotalW += W;
		W *= 0.5f;
	}
	if (!(TotalW > 0.0f))
	{
		return 0.0f;
	}
	const float Result = Occlusion / TotalW;
	return (Result < 0.0f) ? 0.0f : ((Result > 1.0f) ? 1.0f : Result);
}

/// @brief The 9-cone / 10-step ambient occlusion + bent normal (VX-R08), CPU twin of the GLSL below.
///
/// Nine cones (`KVoxelSdfConeDirections`, equal solid angle), ten steps each, rotated into the shading
/// frame by `FindVoxelSdfBestAxisVectors`, each cone accumulated by `CalculateDistanceFieldApproxAO`'s
/// weighted `max(d, 0) / t` sum. The AO is the mean occlusion of the nine cones; the bent normal is the
/// visibility-weighted sum of the cone directions, which is what a GI / sky-occlusion consumer wants
/// instead of a plain scalar.
///
/// @param Sample Callable `float(const FVec3&)` returning a conservative field distance.
/// @return `{AO, BentNormal}`: `AO` in `[0, 1]` (`1` == unoccluded), `BentNormal` unit length (or the
///         input normal when the field is unoccluded everywhere).
template <typename SampleFn>
[[nodiscard]] inline std::pair<float, FVec3> VoxelSdfCalculateApproxConeAOCpu(
	const FVec3& TranslatedWorldPos, const FVec3& WorldNormal, float MaxOcclusionDistance,
	SampleFn&& Sample) noexcept
{
	const FVec3 Normalized = WorldNormal.Normalized();
	const FVec3 Normal = (Normalized.LengthSq() > 0.5f) ? Normalized : FVec3{ 0.0f, 0.0f, 1.0f };

	FVec3 TangentX;
	FVec3 TangentY;
	FindVoxelSdfBestAxisVectors(Normal, TangentX, TangentY);

	// UE's `SetupAOShaderParameters` (`DistanceFieldAmbientOcclusion.cpp:275-287`): the cone ladder starts
	// at `AOStepScale` and the LAST step lands on `AOLargestSampleOffset`.
	const float StepScale = ComputeVoxelSdfAOStepScale(MaxOcclusionDistance);
	const float FirstStep = ComputeVoxelSdfAOStepOffset(StepScale, 0u);

	float OcclusionSum = 0.0f;
	FVec3 BentNormal{ 0.0f, 0.0f, 0.0f };
	for (std::uint32_t ConeIndex = 0; ConeIndex < KVoxelSdfConeDirectionCount; ++ConeIndex)
	{
		const FVec3 ConeDirection = GetVoxelSdfRotatedConeDirection(ConeIndex, TangentX, TangentY, Normal);
		const float ConeOcclusion = VoxelSdfCalculateDistanceFieldApproxAOCpu(TranslatedWorldPos,
			ConeDirection, FirstStep, StepScale, KVoxelSdfConeStepCount, Sample);
		OcclusionSum += ConeOcclusion;
		const float Visibility = 1.0f - ConeOcclusion;
		BentNormal += ConeDirection * Visibility;
	}

	const float AO = OcclusionSum / static_cast<float>(KVoxelSdfConeDirectionCount);
	const float BentLength = BentNormal.Length();
	const FVec3  Result    = (BentLength > 1.0e-8f) ? BentNormal * (1.0f / BentLength) : Normal;
	return { (AO > 1.0f) ? 1.0f : AO, Result };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The CPU sparse two-level volume (the AUTHORITATIVE content; the GPU is a mirror of it)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What `ComputeStats` reports: the proof that sparsity really removed storage.
struct FSparseVoxelVolumeStats
{
	std::uint64_t TotalIndirectionCells = 0; ///< `BricksX * BricksY * BricksZ`
	std::uint64_t EmptyCells            = 0; ///< air bricks: 0 physical bricks each
	std::uint64_t SolidCells            = 0; ///< interior bricks: 0 physical bricks each
	std::uint64_t AllocatedBricks       = 0; ///< bricks that really own a `8x8x8` pool block
	std::uint64_t PhysicalVoxels        = 0; ///< `AllocatedBricks * 512`
	std::uint64_t DenseVoxels           = 0; ///< what a DENSE volume of the same grid would need
	std::uint64_t UsedBytes             = 0; ///< the CPU pool's real byte count
	std::uint64_t DenseBytes            = 0; ///< `DenseVoxels` bytes (one byte per voxel)
	float         CompressionRatio      = 1.0f; ///< `DenseBytes / max(UsedBytes, 1)`
	float         MinDistance           = 0.0f; ///< smallest decoded distance in the VOLUME
	float         MaxDistance           = 0.0f; ///< largest decoded distance in the VOLUME

	/// @brief Pool blocks the high-water mark spans (`FSparseVoxelVolume::NextUnusedSlot`).
	///
	/// Published because the O(1) allocator's whole claim is a SHAPE: after a build the high-water must
	/// equal the number of `Allocated` bricks (no hole was ever left behind), and a regression can assert
	/// exactly that instead of trusting the free list.
	std::uint64_t PoolSlots = 0;

	/// @brief Reusable blocks inside the high-water mark (`PoolSlots - AllocatedBricks`).
	std::uint64_t FreePoolSlots = 0;
};

/// @brief Two-level sparse SDF volume: an indirection grid of bricks plus a compact physical pool.
///
/// Storage contract (this is what makes the compression real):
///   - `Indirection` is always `BricksX * BricksY * BricksZ` words (the level-1 table, 4 B per brick);
///   - `BrickPool` holds `AllocatedBricks * 512` bytes ONLY — an `Empty` / `Solid` brick contributes
///     nothing at all, and `BrickPoolIndex` maps a brick to its pool slot (or `KInvalidPoolSlot`);
///   - `BrickPool` is therefore COMPACT (allocation order), while a GPU upload expands it into the
///     fixed-budget dense pool texture whose brick address is `(Brick.xyz * 8)` — the same brick
///     coordinate, so the shader needs no second indirection level.
struct FSparseVoxelVolume
{
	/// @brief Sentinel stored in `BrickPoolIndex` for a brick that owns no physical block.
	static constexpr std::uint32_t KInvalidPoolSlot = 0xFFFFFFFFu;

	FVec3         WorldOrigin{ -6.0f, -6.0f, -6.0f }; ///< world position of usable voxel `(0,0,0)`
	float         VoxelSize = 0.25f;                 ///< world size of one usable voxel
	float         MaxDistance = 2.0f;                ///< the `R8_UNorm` decode range
	std::uint32_t GridDimX = 0;                      ///< usable voxels along X
	std::uint32_t GridDimY = 0;                      ///< usable voxels along Y
	std::uint32_t GridDimZ = 0;                      ///< usable voxels along Z
	std::uint32_t BricksX = 0;                       ///< `ceil(GridDimX / 6)`
	std::uint32_t BricksY = 0;                       ///< `ceil(GridDimY / 6)`
	std::uint32_t BricksZ = 0;                       ///< `ceil(GridDimZ / 6)`

	/// @brief The level-1 table (`BricksX * BricksY * BricksZ` packed entries).
	std::vector<std::uint32_t> Indirection;

	/// @brief The compact physical pool (`AllocatedBricks * 512` `R8_UNorm` bytes).
	std::vector<std::uint8_t> BrickPool;

	/// @brief Per-brick pool slot (`KInvalidPoolSlot` for `Empty` / `Solid`).
	std::vector<std::uint32_t> BrickPoolIndex;

	// ── The O(1) brick allocator (Wave 2 / VX-04a + VX-05) ───────────────────────────────────────
	//
	// Ported from UE 5.6: `Engine/Source/Runtime/Renderer/Private/DistanceFieldStreaming.cpp:460-489`
	// (`FDistanceFieldBlockAllocator::Allocate` / `::Free`). UE keeps one `FreeBlocks` array, pops its
	// TAIL for the first `NumFree` blocks and only then advances the `MaxNumBlocks` high-water mark;
	// `Free` is a single `Append`. The Maho form adds exactly ONE thing UE does not need (its brick
	// atlas has a fixed capacity, so it never shrinks): a per-slot occupancy BITMAP, which lets the
	// high-water mark shrink in amortised O(1) and keeps the physical pool compact exactly like the
	// pre-Wave-2 full-table scan did.
	//
	// What this replaces (the VX-05 defect): `AllocateBrick` used to scan the whole `BrickPoolIndex`
	// table once per slot to find "the lowest unreferenced pool slot" and `FreeBrick` scanned it again
	// for the highest referenced slot. `BuildSparseVolume` calls one of them per brick, so a
	// `64 x 64 x 64` build paid `O(Bricks^2)` ~ `3.4e10` comparisons; it now pays one pop or one push.
	//
	// Contract (three fields are the ONLY authority the allocator consults):
	//   - `FreeSlots` is a LIFO stack of REUSABLE slots. It MAY contain stale entries: an entry whose
	//     slot index is `>= NextUnusedSlot` was already reclaimed by an earlier high-water shrink, and
	//     `AllocateBrick` drops such an entry in O(1) instead of trusting it. That is what keeps the
	//     free list allocation-free (no compaction pass) without ever handing out a dead slot. Each
	//     entry is popped at most once, so the amortised cost stays O(1).
	//   - `NextUnusedSlot` is the HIGH-WATER mark == the number of 512-byte blocks `BrickPool` holds.
	//   - `SlotOccupancy` has one bit per slot; `UsedSlotCount` counts the set bits.
	//
	// Every mutation of `BrickPoolIndex` MUST go through `AllocateBrick` / `FreeBrick` / `Reset`, or be
	// followed by ONE `RebuildBrickAllocator()` call. `IsBrickAllocatorConsistent()` reports whether the
	// caller did, which is the assertion a regression (and the module's own build path) makes.
	//
	// Determinism: the pop order is a pure function of the (also deterministic) allocate / free
	// sequence, so two builds of the same input assign the same slots. A monotone build -- every
	// `BuildSparseVolume` is one -- never frees a live block while allocating, so the slots are handed
	// out as `0, 1, 2, ...`, i.e. EXACTLY the order the old "lowest free slot" scan produced. That is why
	// the non-narrow-band compatibility path stays byte-identical to the pre-Wave-2 implementation.
	std::vector<std::uint32_t> FreeSlots;

	/// @brief One bit per pool slot (`1` == allocated), the structure that makes the shrink O(1) amortised.
	std::vector<std::uint64_t> SlotOccupancy;

	/// @brief High-water mark: how many `KVoxelBrickTexels`-sized blocks `BrickPool` currently holds.
	std::uint32_t NextUnusedSlot = 0;

	/// @brief How many slots are allocated (`0 .. NextUnusedSlot`), i.e. the set-bit count.
	std::uint32_t UsedSlotCount = 0;

	// ── The dirty-brick set (Wave 3 / VX-03: the ONLY reason a per-brick upload exists) ─────────
	//
	// Before Wave 3 the only upload path was "expand the whole compact pool into a dense image and copy
	// it twice", i.e. a single-texel edit paid for the entire volume (`128 MiB` at the 64^3 ceiling). This
	// set is what makes the incremental path possible: `AllocateBrick` / `FreeBrick` / `SetBrickTexel`
	// push the LINEAR level-1 index they touched, and `UploadDirtyBricksToGpu` packs exactly those bricks
	// (`512 B` of pool each) plus their level-1 words (`4 B` each) into staging.
	//
	// Why a bitmap next to the list: the mutators run per TEXEL (`SetVoxel` writes up to eight bricks, and a
	// build writes 343 voxels per brick), so the push has to be O(1) AND idempotent. `DirtyBrickBits` is
	// that dedupe -- one bit per level-1 cell, set atomically-in-effect by the single writer, and the list
	// is append-only while the bit is clear. `ClearDirtyBricks` resets both, so the amortised cost of a
	// build is one bit test per written texel and one word per brick.
	//
	// Contract: `DirtyBrickIndices` is a SET (no duplicates while `DirtyBrickBits` is maintained), the
	// order is the deterministic first-touch order, and a caller that hand-builds `BrickPoolIndex` MUST
	// call `MarkBrickDirty` itself (or just use `UploadSparseVolumeToGpu`, which ignores the set).

	/// @brief Linear level-1 indices touched since the last `ClearDirtyBricks`, in first-touch order.
	std::vector<std::uint32_t> DirtyBrickIndices;

	/// @brief One bit per level-1 cell: `1` == already listed (the O(1) dedupe of the list above).
	std::vector<std::uint64_t> DirtyBrickBits;

	/// @brief `true` when every dimension / count is self-consistent (a decodable volume).
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (GridDimX == 0u || GridDimY == 0u || GridDimZ == 0u || !(VoxelSize > 0.0f)
			|| !(MaxDistance > 0.0f))
		{
			return false;
		}
		if (BricksX == 0u || BricksY == 0u || BricksZ == 0u)
		{
			return false;
		}
		const std::size_t BrickCount =
			static_cast<std::size_t>(BricksX) * BricksY * BricksZ;
		return Indirection.size() == BrickCount && BrickPoolIndex.size() == BrickCount
			&& (BrickPool.size() % KVoxelBrickTexels) == 0u;
	}

	/// @brief Number of level-1 cells (`BricksX * BricksY * BricksZ`).
	[[nodiscard]] std::uint64_t GetBrickCount() const noexcept
	{
		return static_cast<std::uint64_t>(BricksX) * BricksY * BricksZ;
	}

	/// @brief Linear level-1 index of `(BrickX, BrickY, BrickZ)`, or `0xFFFFFFFF` when out of range.
	[[nodiscard]] std::uint32_t BrickIndex(std::uint32_t BrickX, std::uint32_t BrickY,
		std::uint32_t BrickZ) const noexcept
	{
		if (BrickX >= BricksX || BrickY >= BricksY || BrickZ >= BricksZ)
		{
			return 0xFFFFFFFFu;
		}
		return (BrickZ * BricksY + BrickY) * BricksX + BrickX;
	}

	/// @brief The pool slot of a brick, or `KInvalidPoolSlot` (out of range / not allocated).
	[[nodiscard]] std::uint32_t GetBrickPoolSlot(std::uint32_t BrickX, std::uint32_t BrickY,
		std::uint32_t BrickZ) const noexcept
	{
		const std::uint32_t Index = BrickIndex(BrickX, BrickY, BrickZ);
		return (Index == 0xFFFFFFFFu) ? KInvalidPoolSlot : BrickPoolIndex[Index];
	}

	/// @brief The state of a brick (out-of-range answers `Empty`: nothing to trace there).
	[[nodiscard]] EVoxelBrickState GetBrickState(std::uint32_t BrickX, std::uint32_t BrickY,
		std::uint32_t BrickZ) const noexcept
	{
		const std::uint32_t Index = BrickIndex(BrickX, BrickY, BrickZ);
		return (Index == 0xFFFFFFFFu) ? EVoxelBrickState::Empty : GetVoxelBrickState(Indirection[Index]);
	}

	// ── The dirty set (Wave 3 / VX-03) ─────────────────────────────────────────────────────────

	/// @brief The `(BrickX, BrickY, BrickZ)` of a linear level-1 index (`false` when out of range).
	[[nodiscard]] bool DecodeBrickIndex(std::uint32_t Index, std::uint32_t& OutBrickX,
		std::uint32_t& OutBrickY, std::uint32_t& OutBrickZ) const noexcept
	{
		if (Index >= GetBrickCount())
		{
			return false;
		}
		const std::uint32_t Plane = BricksX * BricksY;
		OutBrickZ = (Plane != 0u) ? (Index / Plane) : 0u;
		const std::uint32_t Remaining = (Plane != 0u) ? (Index - OutBrickZ * Plane) : 0u;
		OutBrickY = (BricksX != 0u) ? (Remaining / BricksX) : 0u;
		OutBrickX = (BricksX != 0u) ? (Remaining - OutBrickY * BricksX) : 0u;
		return true;
	}

	/// @brief Adds a linear level-1 index to the dirty set in O(1) (idempotent).
	void MarkBrickDirty(std::uint32_t Index)
	{
		if (Index >= GetBrickCount())
		{
			return;
		}
		const std::size_t Word = static_cast<std::size_t>(Index) >> 6u;
		if (Word >= DirtyBrickBits.size())
		{
			DirtyBrickBits.resize(Word + 1u, std::uint64_t{ 0 });
		}
		const std::uint64_t Mask = 1ull << (Index & 63u);
		if ((DirtyBrickBits[Word] & Mask) != 0ull)
		{
			return; // already listed: the per-texel mutators call this once per written texel
		}
		DirtyBrickBits[Word] |= Mask;
		DirtyBrickIndices.push_back(Index);
	}

	/// @brief `true` when a linear level-1 index is in the dirty set.
	[[nodiscard]] bool IsBrickDirty(std::uint32_t Index) const noexcept
	{
		const std::size_t Word = static_cast<std::size_t>(Index) >> 6u;
		if (Word >= DirtyBrickBits.size())
		{
			return false;
		}
		return ((DirtyBrickBits[Word] >> (Index & 63u)) & 1ull) != 0ull;
	}

	/// @brief Empties the dirty set (after a full upload, or after a scatter consumed it).
	void ClearDirtyBricks() noexcept
	{
		DirtyBrickIndices.clear();
		std::fill(DirtyBrickBits.begin(), DirtyBrickBits.end(), std::uint64_t{ 0 });
	}

	/// @brief How many bricks are waiting to be uploaded.
	[[nodiscard]] std::uint32_t GetDirtyBrickCount() const noexcept
	{
		return static_cast<std::uint32_t>(DirtyBrickIndices.size());
	}

	/// @brief `true` when at least one brick changed since the last clear.
	[[nodiscard]] bool HasDirtyBricks() const noexcept { return !DirtyBrickIndices.empty(); }

	/// @brief The bytes one dirty brick costs on the wire (`512 B` pool block + `4 B` level-1 word).
	///
	/// Published because the VX-03 acceptance gate is written in these units ("a single-brick edit writes
	/// less than 1 KiB of staging"), and a magic `516` in a test would be indistinguishable from an
	/// off-by-one in the two copy regions it is compared against.
	[[nodiscard]] static constexpr std::uint64_t GetDirtyBrickUploadBytes() noexcept
	{
		return static_cast<std::uint64_t>(KVoxelBrickTexels) + sizeof(std::uint32_t);
	}

	// ── The allocator's observables (VX-04a: the shape is the proof, not a promise) ─────────────

	/// @brief Pool blocks the high-water mark spans (`BrickPool.size() / 512` by construction).
	[[nodiscard]] std::uint32_t GetPoolSlotCount() const noexcept { return NextUnusedSlot; }

	/// @brief How many pool blocks a live brick owns.
	[[nodiscard]] std::uint32_t GetUsedSlotCount() const noexcept { return UsedSlotCount; }

	/// @brief How many blocks inside the high-water mark are reusable right now.
	[[nodiscard]] std::uint32_t GetFreeSlotCount() const noexcept
	{
		return (NextUnusedSlot >= UsedSlotCount) ? (NextUnusedSlot - UsedSlotCount) : 0u;
	}

	/// @brief `true` when pool slot `Slot` currently backs a brick.
	[[nodiscard]] bool IsSlotOccupied(std::uint32_t Slot) const noexcept
	{
		if (Slot >= NextUnusedSlot)
		{
			return false;
		}
		const std::size_t Word = static_cast<std::size_t>(Slot) >> 6u;
		if (Word >= SlotOccupancy.size())
		{
			return false;
		}
		return ((SlotOccupancy[Word] >> (Slot & 63u)) & 1ull) != 0ull;
	}

	/// @brief Sets / clears one occupancy bit (`1` == allocated).
	void SetSlotOccupied(std::uint32_t Slot, bool bOccupied)
	{
		const std::size_t Word = static_cast<std::size_t>(Slot) >> 6u;
		if (Word >= SlotOccupancy.size())
		{
			SlotOccupancy.resize(Word + 1u, std::uint64_t{ 0 });
		}
		const std::uint64_t Mask = 1ull << (Slot & 63u);
		if (bOccupied)
		{
			SlotOccupancy[Word] |= Mask;
		}
		else
		{
			SlotOccupancy[Word] &= ~Mask;
		}
	}

	/// @brief Recomputes `FreeSlots` / `SlotOccupancy` / the high-water from `BrickPoolIndex` in `O(N)`.
	///
	/// `Reset` calls it (trivially: everything is invalid), and so must a caller that hand-fills
	/// `BrickPoolIndex` -- the three allocator fields are the only authority `AllocateBrick` consults, so
	/// filling the index behind their back would let a slot be handed out twice.
	void RebuildBrickAllocator()
	{
		const std::size_t BrickCount = BrickPoolIndex.size();
		NextUnusedSlot             = 0u;
		UsedSlotCount              = 0u;
		FreeSlots.clear();
		SlotOccupancy.assign((BrickCount + 63u) / 64u, std::uint64_t{ 0 });
		for (const std::uint32_t Slot : BrickPoolIndex)
		{
			if (Slot == KInvalidPoolSlot || static_cast<std::size_t>(Slot) >= BrickCount
				|| IsSlotOccupied(Slot))
			{
				continue;
			}
			SetSlotOccupied(Slot, true);
			++UsedSlotCount;
			NextUnusedSlot = (std::max)(NextUnusedSlot, Slot + 1u);
		}
		// Every slot BELOW the high-water that nobody owns is reusable, pushed in ascending order so the
		// LIFO pop hands the LOWEST one out first -- i.e. the old "lowest unreferenced slot" order.
		for (std::uint32_t Slot = 0u; Slot < NextUnusedSlot; ++Slot)
		{
			if (!IsSlotOccupied(Slot))
			{
				FreeSlots.push_back(Slot);
			}
		}
		// The LIFO pops the TAIL first, so reverse to make ascending the pop order.
		std::reverse(FreeSlots.begin(), FreeSlots.end());
	}

	/// @brief `true` when the allocator agrees with `BrickPoolIndex` and `BrickPool` (a test asset).
	///
	/// Deliberately NOT folded into `IsValid`: a hand-built volume that never touched the allocator is
	/// still a decodable volume (sphere tracing only needs `Indirection` + `BrickPool`), it just must not
	/// be mutated through `AllocateBrick` / `FreeBrick` before `RebuildBrickAllocator()`.
	[[nodiscard]] bool IsBrickAllocatorConsistent() const noexcept
	{
		if (BrickPool.size() != static_cast<std::size_t>(NextUnusedSlot) * KVoxelBrickTexels)
		{
			return false;
		}
		std::uint32_t Occupied = 0u;
		for (std::uint32_t Slot = 0u; Slot < NextUnusedSlot; ++Slot)
		{
			if (IsSlotOccupied(Slot))
			{
				++Occupied;
			}
		}
		if (Occupied != UsedSlotCount)
		{
			return false;
		}
		for (const std::uint32_t Slot : BrickPoolIndex)
		{
			if (Slot == KInvalidPoolSlot)
			{
				continue;
			}
			if (Slot >= NextUnusedSlot || !IsSlotOccupied(Slot))
			{
				return false; // a brick points at a block the allocator believes is free / outside
			}
		}
		return true;
	}

	/// @brief Resets every brick to `Empty` and drops the whole physical pool (idempotent).
	void Reset() noexcept
	{
		Indirection.assign(static_cast<std::size_t>(GetBrickCount()), 0u);
		BrickPoolIndex.assign(static_cast<std::size_t>(GetBrickCount()), KInvalidPoolSlot);
		BrickPool.clear();
		NextUnusedSlot = 0u;
		UsedSlotCount  = 0u;
		FreeSlots.clear();
		// One bit per potential pool slot: a pool can never hold more blocks than there are bricks.
		SlotOccupancy.assign((Indirection.size() + 63u) / 64u, std::uint64_t{ 0 });
		// A reset invalidates the whole level-1 table, so the dirty set starts empty and the next editor
		// change is what re-populates it (a fresh volume uploads in full anyway).
		DirtyBrickIndices.clear();
		DirtyBrickBits.assign((Indirection.size() + 63u) / 64u, std::uint64_t{ 0 });
	}

	/// @brief Allocates a physical brick in amortised O(1) (idempotent on an allocated brick).
	///
	/// The pool block of a FRESH slot is zero-filled, i.e. it decodes to `-MaxDistance` until something
	/// writes it; an allocated-but-unwritten brick is therefore "solid", never a hole in the field. A
	/// REUSED slot keeps whatever the previous owner left, which is safe because every writer
	/// (`BuildSparseVolume`, `SetBrickTexel`) fills the texels it needs and the old implementation
	/// behaved the same way.
	[[nodiscard]] bool AllocateBrick(std::uint32_t BrickX, std::uint32_t BrickY, std::uint32_t BrickZ)
	{
		const std::uint32_t Index = BrickIndex(BrickX, BrickY, BrickZ);
		if (Index == 0xFFFFFFFFu)
		{
			return false;
		}
		if (BrickPoolIndex[Index] != KInvalidPoolSlot)
		{
			return true;
		}

		// 1) Pop a REUSABLE slot (UE: `OutBlocks[i] = FreeBlocks[FreeBlocks.Num() - i - 1]`). A stale
		//    entry -- one the high-water shrink already reclaimed -- is dropped in O(1), not trusted.
		std::uint32_t Slot = KInvalidPoolSlot;
		while (!FreeSlots.empty())
		{
			const std::uint32_t Candidate = FreeSlots.back();
			FreeSlots.pop_back();
			if (Candidate < NextUnusedSlot && !IsSlotOccupied(Candidate))
			{
				Slot = Candidate;
				break;
			}
		}
		// 2) Otherwise advance the high-water mark (UE: `OutBlocks[i + NumFree] = MaxNumBlocks + i`).
		if (Slot == KInvalidPoolSlot)
		{
			Slot = NextUnusedSlot;
			++NextUnusedSlot;
			const std::size_t RequiredBytes =
				static_cast<std::size_t>(NextUnusedSlot) * KVoxelBrickTexels;
			if (BrickPool.size() < RequiredBytes)
			{
				BrickPool.resize(RequiredBytes, std::uint8_t{ 0 });
			}
		}
		SetSlotOccupied(Slot, true);
		++UsedSlotCount;
		BrickPoolIndex[Index] = Slot;
		Indirection[Index] = EncodeVoxelBrickEntry(BrickX, BrickY, BrickZ, EVoxelBrickState::Allocated);
		MarkBrickDirty(Index);
		return true;
	}

	/// @brief Frees a physical brick in amortised O(1) and marks the cell `State` (`Empty` by default).
	///
	/// The pool stays COMPACT: the high-water mark walks down over every trailing free slot, so freeing
	/// the last block shrinks the pool exactly like the old "highest referenced slot + 1" scan did --
	/// except that each shrink step is paid at most once per slot lifetime instead of on every free.
	[[nodiscard]] bool FreeBrick(std::uint32_t BrickX, std::uint32_t BrickY, std::uint32_t BrickZ,
		EVoxelBrickState State = EVoxelBrickState::Empty)
	{
		const std::uint32_t Index = BrickIndex(BrickX, BrickY, BrickZ);
		if (Index == 0xFFFFFFFFu || State == EVoxelBrickState::Allocated)
		{
			return false;
		}
		const std::uint32_t Slot = BrickPoolIndex[Index];
		Indirection[Index] = EncodeVoxelBrickEntry(BrickX, BrickY, BrickZ, State);
		BrickPoolIndex[Index] = KInvalidPoolSlot;
		MarkBrickDirty(Index);
		if (Slot == KInvalidPoolSlot)
		{
			return true; // never owned a block: nothing to release (and nothing to shrink)
		}
		if (IsSlotOccupied(Slot))
		{
			SetSlotOccupied(Slot, false);
			if (UsedSlotCount > 0u)
			{
				--UsedSlotCount;
			}
			FreeSlots.push_back(Slot);
		}
		// Amortised O(1): each decrement retires one slot permanently until it is allocated again.
		while (NextUnusedSlot > 0u && !IsSlotOccupied(NextUnusedSlot - 1u))
		{
			--NextUnusedSlot;
		}
		const std::size_t RequiredBytes = static_cast<std::size_t>(NextUnusedSlot) * KVoxelBrickTexels;
		if (BrickPool.size() > RequiredBytes)
		{
			BrickPool.resize(RequiredBytes);
		}
		return true;
	}

	/// @brief Writes one physical texel of one brick (`PhysX/Y/Z` in `0 .. 7`).
	///
	/// @note Deliberately NOT `noexcept`: since Wave 3 it also records the brick in `DirtyBrickIndices`,
	///       whose `push_back` can throw `std::bad_alloc`. A `noexcept` here would turn a recoverable
	///       allocation failure into `std::terminate`, which is a far worse failure mode than a throw the
	///       bake path already propagates.
	[[nodiscard]] bool SetBrickTexel(std::uint32_t BrickX, std::uint32_t BrickY, std::uint32_t BrickZ,
		std::uint32_t PhysX, std::uint32_t PhysY, std::uint32_t PhysZ, std::uint8_t Value)
	{
		const std::uint32_t Slot = GetBrickPoolSlot(BrickX, BrickY, BrickZ);
		if (Slot == KInvalidPoolSlot || PhysX >= KVoxelBrickPhysical || PhysY >= KVoxelBrickPhysical
			|| PhysZ >= KVoxelBrickPhysical)
		{
			return false;
		}
		const std::uint32_t Texel = (PhysZ * KVoxelBrickPhysical + PhysY) * KVoxelBrickPhysical + PhysX;
		BrickPool[static_cast<std::size_t>(Slot) * KVoxelBrickTexels + Texel] = Value;
		// VX-03: the ONE place a texel write happens, so the ONE place the dirty set is fed. O(1): the bit
		// test is what makes the 512 calls a `BuildSparseVolume` makes per brick cost 512 tests, not 512
		// list entries.
		MarkBrickDirty(BrickIndex(BrickX, BrickY, BrickZ));
		return true;
	}

	/// @brief Reads one physical texel of one brick (`0` when the brick owns no block).
	[[nodiscard]] std::uint8_t GetBrickTexel(std::uint32_t BrickX, std::uint32_t BrickY,
		std::uint32_t BrickZ, std::uint32_t PhysX, std::uint32_t PhysY, std::uint32_t PhysZ) const noexcept
	{
		const std::uint32_t Slot = GetBrickPoolSlot(BrickX, BrickY, BrickZ);
		if (Slot == KInvalidPoolSlot || PhysX >= KVoxelBrickPhysical || PhysY >= KVoxelBrickPhysical
			|| PhysZ >= KVoxelBrickPhysical)
		{
			return 0u;
		}
		const std::uint32_t Texel = (PhysZ * KVoxelBrickPhysical + PhysY) * KVoxelBrickPhysical + PhysX;
		return BrickPool[static_cast<std::size_t>(Slot) * KVoxelBrickTexels + Texel];
	}

	/// @brief Writes one USABLE voxel of the global grid, keeping every shared border coherent.
	///
	/// A voxel on a brick face is the SAME world sample as the neighbouring brick's border texel, so this
	/// writes up to eight places (a corner voxel belongs to eight bricks). That is what makes a
	/// trilinear fetch continuous across a brick edge with zero seam.
	[[nodiscard]] bool SetVoxel(std::uint32_t VoxelX, std::uint32_t VoxelY, std::uint32_t VoxelZ,
		float Distance)
	{
		if (VoxelX >= GridDimX || VoxelY >= GridDimY || VoxelZ >= GridDimZ)
		{
			return false;
		}
		const std::uint8_t Byte = QuantizeVoxelSdfDistance(Distance, MaxDistance);

		// Per axis: the owning brick's usable texel, plus (only on a face) the neighbour's border texel.
		struct FAxisPlacement
		{
			std::uint32_t Brick = 0;
			std::uint32_t Texel = 0;
		};
		FAxisPlacement XPlacements[2];
		FAxisPlacement YPlacements[2];
		FAxisPlacement ZPlacements[2];
		auto            BuildPlacements = [](std::uint32_t Voxel, std::uint32_t BrickCount,
						   FAxisPlacement (&Out)[2]) -> std::uint32_t
		{
			const std::uint32_t Brick = Voxel / KVoxelBrickUsable;
			const std::uint32_t Local = Voxel % KVoxelBrickUsable;
			std::uint32_t       Count = 0;
			Out[Count].Brick = Brick;
			Out[Count].Texel = Local + KVoxelBrickBorder;
			++Count;
			if (Local == 0u && Brick > 0u)
			{
				Out[Count].Brick = Brick - 1u;
				Out[Count].Texel = KVoxelBrickPhysical - 1u;
				++Count;
			}
			else if (Local + 1u == KVoxelBrickUsable && Brick + 1u < BrickCount)
			{
				Out[Count].Brick = Brick + 1u;
				Out[Count].Texel = 0u;
				++Count;
			}
			return Count;
		};

		const std::uint32_t XCount = BuildPlacements(VoxelX, BricksX, XPlacements);
		const std::uint32_t YCount = BuildPlacements(VoxelY, BricksY, YPlacements);
		const std::uint32_t ZCount = BuildPlacements(VoxelZ, BricksZ, ZPlacements);
		for (std::uint32_t SlotZ = 0; SlotZ < ZCount; ++SlotZ)
		{
			for (std::uint32_t SlotY = 0; SlotY < YCount; ++SlotY)
			{
				for (std::uint32_t SlotX = 0; SlotX < XCount; ++SlotX)
				{
					(void)SetBrickTexel(XPlacements[SlotX].Brick, YPlacements[SlotY].Brick,
						ZPlacements[SlotZ].Brick, XPlacements[SlotX].Texel,
						YPlacements[SlotY].Texel, ZPlacements[SlotZ].Texel, Byte);
				}
			}
		}
		return true;
	}

	/// @brief Reads one USABLE voxel of the global grid (through whichever brick owns it).
	[[nodiscard]] float GetVoxel(std::uint32_t VoxelX, std::uint32_t VoxelY, std::uint32_t VoxelZ) const
		noexcept
	{
		if (VoxelX >= GridDimX || VoxelY >= GridDimY || VoxelZ >= GridDimZ)
		{
			return MaxDistance;
		}
		const std::uint32_t BrickX = VoxelX / KVoxelBrickUsable;
		const std::uint32_t BrickY = VoxelY / KVoxelBrickUsable;
		const std::uint32_t BrickZ = VoxelZ / KVoxelBrickUsable;
		const std::uint32_t Index  = BrickIndex(BrickX, BrickY, BrickZ);
		if (Index == 0xFFFFFFFFu)
		{
			return MaxDistance;
		}
		const EVoxelBrickState State = GetVoxelBrickState(Indirection[Index]);
		if (State == EVoxelBrickState::Empty)
		{
			return MaxDistance;
		}
		if (State == EVoxelBrickState::Solid)
		{
			return -MaxDistance;
		}
		const std::uint8_t Byte = GetBrickTexel(BrickX, BrickY, BrickZ,
			VoxelX % KVoxelBrickUsable + KVoxelBrickBorder,
			VoxelY % KVoxelBrickUsable + KVoxelBrickBorder,
			VoxelZ % KVoxelBrickUsable + KVoxelBrickBorder);
		return DecodeVoxelSdfByte(Byte, MaxDistance);
	}

	/// @brief Trilinear sample of the volume at a WORLD position (bit-matches the GLSL brick fetch).
	///
	/// The mapping is the one the GPU uses, exactly:
	///   `Local = (P - Origin) / VoxelSize` -> clamp to the usable grid -> brick `floor(Local / 6)` ->
	///   in-brick continuous texel `Local - Brick * 6 + 0.5` -> pool UV `(Brick * 8 + texel + 0.5) / Pool`.
	///
	/// The `+0.5` is NOT a fudge: usable voxel `j` is STORED at integer texel `j + 1`, and its world
	/// centre sits at continuous voxel coordinate `Brick * 6 + j + 0.5`, so the texel-lattice coordinate
	/// of that centre is `j + 1`. In-brick coordinates therefore land in `[0.5, 6.5]`, i.e. the fetch
	/// taps BOTH protective borders (`0` and `7`) and a brick edge interpolates instead of clamping.
	[[nodiscard]] float SampleTrilinear(const FVec3& WorldPos) const noexcept
	{
		if (!IsValid())
		{
			return MaxDistance;
		}
		const float LocalX = (WorldPos.X - WorldOrigin.X) / VoxelSize;
		const float LocalY = (WorldPos.Y - WorldOrigin.Y) / VoxelSize;
		const float LocalZ = (WorldPos.Z - WorldOrigin.Z) / VoxelSize;

		auto ClampLocal = [](float Value, std::uint32_t Dim) -> float
		{
			const float MaxValue = static_cast<float>(Dim) - 1.0e-3f;
			if (!(Value > 0.0f))
			{
				return 0.0f;
			}
			return (Value < MaxValue) ? Value : ((MaxValue > 0.0f) ? MaxValue : 0.0f);
		};
		const float ClampedX = ClampLocal(LocalX, GridDimX);
		const float ClampedY = ClampLocal(LocalY, GridDimY);
		const float ClampedZ = ClampLocal(LocalZ, GridDimZ);

		const std::uint32_t BrickX = (std::min)(static_cast<std::uint32_t>(ClampedX / KVoxelBrickUsable),
			BricksX - 1u);
		const std::uint32_t BrickY = (std::min)(static_cast<std::uint32_t>(ClampedY / KVoxelBrickUsable),
			BricksY - 1u);
		const std::uint32_t BrickZ = (std::min)(static_cast<std::uint32_t>(ClampedZ / KVoxelBrickUsable),
			BricksZ - 1u);

		const std::uint32_t Index = BrickIndex(BrickX, BrickY, BrickZ);
		if (Index == 0xFFFFFFFFu)
		{
			return MaxDistance;
		}
		const std::uint32_t Entry = Indirection[Index];
		const EVoxelBrickState State = GetVoxelBrickState(Entry);
		if (State == EVoxelBrickState::Empty)
		{
			return MaxDistance;
		}
		if (State == EVoxelBrickState::Solid)
		{
			return -MaxDistance;
		}

		// The brick the ENTRY points at (equal to the brick coordinate by construction, and read back so
		// a hand-built volume that relocates a brick still samples correctly).
		const std::uint32_t PoolBrickX = GetVoxelBrickX(Entry);
		const std::uint32_t PoolBrickY = GetVoxelBrickY(Entry);
		const std::uint32_t PoolBrickZ = GetVoxelBrickZ(Entry);
		const std::uint32_t Slot       = GetBrickPoolSlot(PoolBrickX, PoolBrickY, PoolBrickZ);
		if (Slot == KInvalidPoolSlot)
		{
			return MaxDistance;
		}

		const float TexelX = ClampedX - static_cast<float>(BrickX * KVoxelBrickUsable) + 0.5f;
		const float TexelY = ClampedY - static_cast<float>(BrickY * KVoxelBrickUsable) + 0.5f;
		const float TexelZ = ClampedZ - static_cast<float>(BrickZ * KVoxelBrickUsable) + 0.5f;

		const std::int32_t BaseX = static_cast<std::int32_t>(TexelX);
		const std::int32_t BaseY = static_cast<std::int32_t>(TexelY);
		const std::int32_t BaseZ = static_cast<std::int32_t>(TexelZ);
		const float        FracX = TexelX - static_cast<float>(BaseX);
		const float        FracY = TexelY - static_cast<float>(BaseY);
		const float        FracZ = TexelZ - static_cast<float>(BaseZ);

		const std::uint8_t* Block = BrickPool.data() + static_cast<std::size_t>(Slot) * KVoxelBrickTexels;
		float               Accum = 0.0f;
		for (std::int32_t Corner = 0; Corner < 8; ++Corner)
		{
			const std::int32_t OffsetX = Corner & 1;
			const std::int32_t OffsetY = (Corner >> 1) & 1;
			const std::int32_t OffsetZ = (Corner >> 2) & 1;
			const std::int32_t TexelIndex = ((BaseZ + OffsetZ) * static_cast<std::int32_t>(KVoxelBrickPhysical)
												+ (BaseY + OffsetY))
					* static_cast<std::int32_t>(KVoxelBrickPhysical)
				+ (BaseX + OffsetX);
			const float Weight = ((OffsetX != 0) ? FracX : (1.0f - FracX))
				* ((OffsetY != 0) ? FracY : (1.0f - FracY))
				* ((OffsetZ != 0) ? FracZ : (1.0f - FracZ));
			const std::size_t ClampedIndex = static_cast<std::size_t>(
				(TexelIndex < 0) ? 0 : ((TexelIndex >= static_cast<std::int32_t>(KVoxelBrickTexels))
										   ? static_cast<std::int32_t>(KVoxelBrickTexels) - 1
										   : TexelIndex));
			Accum += Weight * (static_cast<float>(Block[ClampedIndex]) / 255.0f);
		}
		return DecodeVoxelSdfDistance(Accum, MaxDistance);
	}

	/// @brief Recomputes the sparsity / compression statistics (a `nullptr`-free pure CPU pass).
	[[nodiscard]] FSparseVoxelVolumeStats ComputeStats() const noexcept
	{
		FSparseVoxelVolumeStats Stats;
		Stats.TotalIndirectionCells = GetBrickCount();
		Stats.DenseVoxels = static_cast<std::uint64_t>(GridDimX) * GridDimY * GridDimZ;
		Stats.DenseBytes  = Stats.DenseVoxels;

		bool  bAny    = false;
		float MinDistance = 0.0f;
		float MaxDistanceSeen = 0.0f;
		for (std::uint64_t Index = 0; Index < Stats.TotalIndirectionCells; ++Index)
		{
			switch (GetVoxelBrickState(Indirection[static_cast<std::size_t>(Index)]))
			{
			case EVoxelBrickState::Empty: ++Stats.EmptyCells; break;
			case EVoxelBrickState::Solid: ++Stats.SolidCells; break;
			case EVoxelBrickState::Allocated: ++Stats.AllocatedBricks; break;
			}
		}
		Stats.PhysicalVoxels =
			Stats.AllocatedBricks * static_cast<std::uint64_t>(KVoxelBrickTexels);
		Stats.PoolSlots     = static_cast<std::uint64_t>(NextUnusedSlot);
		Stats.FreePoolSlots = static_cast<std::uint64_t>(GetFreeSlotCount());
		Stats.UsedBytes = static_cast<std::uint64_t>(Indirection.size()) * sizeof(std::uint32_t)
			+ static_cast<std::uint64_t>(BrickPool.size())
			+ static_cast<std::uint64_t>(BrickPoolIndex.size()) * sizeof(std::uint32_t)
			+ static_cast<std::uint64_t>(FreeSlots.size()) * sizeof(std::uint32_t)
			+ static_cast<std::uint64_t>(SlotOccupancy.size()) * sizeof(std::uint64_t)
			// VX-03: the dirty set is real bookkeeping memory, so the compression ratio must pay for it
			// instead of pretending a volume is smaller than the bytes it keeps.
			+ static_cast<std::uint64_t>(DirtyBrickIndices.size()) * sizeof(std::uint32_t)
			+ static_cast<std::uint64_t>(DirtyBrickBits.size()) * sizeof(std::uint64_t);

		for (const std::uint8_t Byte : BrickPool)
		{
			const float Distance = DecodeVoxelSdfByte(Byte, MaxDistance);
			if (!bAny)
			{
				MinDistance     = Distance;
				MaxDistanceSeen = Distance;
				bAny            = true;
			}
			else
			{
				MinDistance     = (std::min)(MinDistance, Distance);
				MaxDistanceSeen = (std::max)(MaxDistanceSeen, Distance);
			}
		}
		if (Stats.EmptyCells > 0u && (!bAny || MaxDistanceSeen < MaxDistance))
		{
			MaxDistanceSeen = MaxDistance;
			bAny            = true;
		}
		if (Stats.SolidCells > 0u && (!bAny || MinDistance > -MaxDistance))
		{
			MinDistance = -MaxDistance;
		}
		Stats.MinDistance = MinDistance;
		Stats.MaxDistance = MaxDistanceSeen;
		Stats.CompressionRatio = static_cast<float>(Stats.DenseBytes)
			/ static_cast<float>((std::max)(Stats.UsedBytes, std::uint64_t{ 1 }));
		return Stats;
	}
};

static_assert(std::is_trivially_copyable_v<FSparseVoxelVolumeStats>,
	"the stats struct crosses the DLL boundary as a plain value");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The pure-CPU mesh SDF value asset (zero RHI dependency; `.masset` payload of the optional codec)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What to bake: a triangle soup plus the voxel resolution, the AABB margin and the Wave 2 knobs.
///
/// `Positions` / `Indices` are borrowed spans (`Indices` is a triangle list, `Indices.size() % 3 == 0`),
/// so a caller can bake straight out of an imported mesh with zero copies.
///
/// ### Wave 2 defaults, and the one flip that selects the industrial path
///
/// The three new knobs default to the PRE-WAVE-2 answer -- `FullRange` + `WindingNumber` -- because that
/// is what the existing HARD acceptance assertions in `Samples/Sandbox` grade against:
///   - a narrow band deliberately makes everything farther than `voxelDiag * 4` read `+MaxDistance`
///     ("no data"), so an interior probe such as "the unit sphere's CENTRE samples < -0.5" is FALSE by
///     construction under a band (the sphere's centre is 1.0 m from its surface, the band is ~0.87 m);
///   - the 98-direction vote is capped at the same distance, so a probe deeper inside than that band
///     would be answered "outside" (UE behaves identically -- see `IsInsideByHemisphere98`).
/// Keeping the defaults byte-compatible means an existing caller sees no change at all, while the
/// Wave 2 path is ONE explicit configuration away:
/// @code
/// Input.EncoderType = EVoxelSdfEncoderType::NarrowBand;          // VX-09: voxelDiag * 4 band
/// Input.BandSizeInVoxels = KVoxelSdfBandSizeInVoxels;            // 4 (UE's cook default)
/// Input.SignMethod  = EVoxelSdfSignMethodType::Hemisphere98;     // VX-06: UE's 98-direction vote
/// Input.TaskSystem  = &HostTaskSystem;                           // VX-06: per-brick parallel bake
/// @endcode
/// That combination is the one the Wave 2 acceptance criteria are worded against ("10k triangles at
/// 128^3 in under 2 s on 8 cores, differing from the winding-number oracle only inside the `255` band").
/// `MipCount` defaults to AUTO (a full conservative chain) because it only ADDS data: no pre-Wave-2
/// assertion reads `MipLevels`, and a caller that wants the old asset shape sets it to `1`.
struct FMeshSdfInput
{
	std::span<const FVec3>        Positions;
	std::span<const std::uint32_t> Indices;
	std::uint32_t                 Resolution   = 16;   ///< voxels per axis of the baked block
	float                         BoundsMargin = 0.25f; ///< AABB expansion, as a fraction of its max extent
	const char*                   DebugName    = nullptr;

	/// @brief Which distance range to encode (`FullRange` by default: the byte-compatible answer).
	EVoxelSdfEncoderType EncoderType = EVoxelSdfEncoderType::FullRange;

	/// @brief How many voxels the narrow band spans (`KVoxelSdfBandSizeInVoxels` = UE's `4`).
	std::uint32_t BandSizeInVoxels = KVoxelSdfBandSizeInVoxels;

	/// @brief Which sign algorithm to use (`WindingNumber` by default: the exact oracle).
	///
	/// @note `Hemisphere98` needs a triangle BLAS. When `GetSpatialAccel()` answers `nullptr` (the plugin is
	///       not installed) the baker FALLS BACK to `WindingNumber` and records the method it actually used
	///       in `FMeshSdfAsset::SignMethod`, so the degradation is visible on the asset instead of silent.
	EVoxelSdfSignMethodType SignMethod = EVoxelSdfSignMethodType::WindingNumber;

	/// @brief How many mip levels the block carries; `0` == auto (halve to `1` voxel, up to the cap).
	///
	/// `1` means "level 0 only" (no chain), which is what the pre-Wave-2 asset shape was.
	std::uint32_t MipCount = 0u;

	/// @brief OPTIONAL host task system: per-brick parallel bake, `nullptr` == synchronous.
	///
	/// This plugin owns NO thread pool (a hard red line): a bake that wants parallelism is handed the
	/// host's `FTaskSystem` by the caller and submits through it. The instance is only ever BORROWED for
	/// the duration of the call, and a task system that has not advanced a frame yet (`Frame() == 0`)
	/// is ignored in favour of the synchronous path -- `ParallelFor` requires an open frame.
	FTaskSystem* TaskSystem = nullptr;
};

/// @brief Trilinear sample of ONE `R8_UNorm` voxel block in that block's own local bounds.
///
/// This is the ONE decoder the base level, every mip level and the GLSL twin
/// (`VoxelSdfSampleBlockTrilinear` in the snippet at the bottom of this header) are all written against,
/// so "the CPU and the GPU read the same field" is a property of the code rather than of a review.
///
/// @param Voxels      `ResolutionX * ResolutionY * ResolutionZ` bytes, X fastest.
/// @param BoundsMin   Local position of the block's `-infinity` corner (voxel `0` starts at `Min`).
/// @param BoundsMax   Local position of the block's `+infinity` corner.
/// @param MaxDistance This block's `R8_UNorm` decode range (each mip carries its own).
/// @return The decoded distance; every tap is CLAMPED to the block (see the conservativeness note above).
[[nodiscard]] inline float SampleVoxelBlockTrilinear(std::span<const std::uint8_t> Voxels,
	const FVec3& BoundsMin, const FVec3& BoundsMax, std::uint32_t ResolutionX,
	std::uint32_t ResolutionY, std::uint32_t ResolutionZ, float MaxDistance,
	const FVec3& LocalPos) noexcept
{
	if (ResolutionX == 0u || ResolutionY == 0u || ResolutionZ == 0u)
	{
		return MaxDistance;
	}
	const std::uint64_t Expected =
		static_cast<std::uint64_t>(ResolutionX) * ResolutionY * ResolutionZ;
	if (Voxels.size() < Expected)
	{
		return MaxDistance;
	}

	const float CellX = (BoundsMax.X - BoundsMin.X) / static_cast<float>(ResolutionX);
	const float CellY = (BoundsMax.Y - BoundsMin.Y) / static_cast<float>(ResolutionY);
	const float CellZ = (BoundsMax.Z - BoundsMin.Z) / static_cast<float>(ResolutionZ);

	auto ToVoxel = [](float Position, float Min, float Cell, std::uint32_t Resolution) -> float
	{
		const float Continuous = (Position - Min) / Cell - 0.5f;
		const float MaxIndex   = static_cast<float>(Resolution) - 1.0f;
		if (!(Continuous > 0.0f))
		{
			return 0.0f;
		}
		return (Continuous < MaxIndex) ? Continuous : MaxIndex;
	};

	const float VoxelX = ToVoxel(LocalPos.X, BoundsMin.X, CellX, ResolutionX);
	const float VoxelY = ToVoxel(LocalPos.Y, BoundsMin.Y, CellY, ResolutionY);
	const float VoxelZ = ToVoxel(LocalPos.Z, BoundsMin.Z, CellZ, ResolutionZ);

	const std::int32_t BaseX = static_cast<std::int32_t>(VoxelX);
	const std::int32_t BaseY = static_cast<std::int32_t>(VoxelY);
	const std::int32_t BaseZ = static_cast<std::int32_t>(VoxelZ);
	const float        FracX = VoxelX - static_cast<float>(BaseX);
	const float        FracY = VoxelY - static_cast<float>(BaseY);
	const float        FracZ = VoxelZ - static_cast<float>(BaseZ);

	const std::int32_t SizeX = static_cast<std::int32_t>(ResolutionX);
	const std::int32_t SizeY = static_cast<std::int32_t>(ResolutionY);
	const std::int32_t SizeZ = static_cast<std::int32_t>(ResolutionZ);

	float Accum = 0.0f;
	for (std::int32_t Corner = 0; Corner < 8; ++Corner)
	{
		const std::int32_t OffsetX = Corner & 1;
		const std::int32_t OffsetY = (Corner >> 1) & 1;
		const std::int32_t OffsetZ = (Corner >> 2) & 1;
		const std::int32_t SampleX = (std::min)((std::max)(BaseX + OffsetX, 0), SizeX - 1);
		const std::int32_t SampleY = (std::min)((std::max)(BaseY + OffsetY, 0), SizeY - 1);
		const std::int32_t SampleZ = (std::min)((std::max)(BaseZ + OffsetZ, 0), SizeZ - 1);
		const std::size_t  Index   = (static_cast<std::size_t>(SampleZ) * ResolutionY
									 + static_cast<std::uint32_t>(SampleY))
				* ResolutionX
			+ static_cast<std::uint32_t>(SampleX);
		const float Weight = ((OffsetX != 0) ? FracX : (1.0f - FracX))
			* ((OffsetY != 0) ? FracY : (1.0f - FracY))
			* ((OffsetZ != 0) ? FracZ : (1.0f - FracZ));
		Accum += Weight * (static_cast<float>(Voxels[Index]) / 255.0f);
	}
	return DecodeVoxelSdfDistance(Accum, MaxDistance);
}

/// @brief One coarse level of a baked block (the conservative `2x2x2` box downsample of the level above).
///
/// The operator is the SIGNED form of "box min", and that distinction is the correctness argument:
///   - all eight children non-negative (air)  -> `min` of them (the child closest to the surface);
///   - all eight children negative (solid)    -> `max` of them (the child closest to the surface);
///   - a sign change inside the block         -> `0`   (the surface IS inside this texel).
/// In every case `|coarse| <= min over the children of |child|`, so the coarse texel's magnitude is
/// never larger than the finest sample under it. A raw `min` would be wrong over a fully-solid block
/// (it picks the DEEPEST child and therefore OVER-estimates `|d|`, the one direction a conservative
/// field may not err in); `min` is only the right answer for a UNION field like UE's global distance
/// field, where `min` literally is the union operator.
///
/// `MaxDistance` is inherited UNCHANGED from level 0 (the plan's "2x2x2 box" formulation). UE recomputes
/// the range per mip (`MeshDistanceFieldUtilities.cpp:446-449`) because its bricks are addressed in a
/// normalised volume space; here sharing the range is what makes the byte comparison above exactly the
/// distance comparison (`Decode` is monotonically increasing in the byte), i.e. what makes the
/// conservativeness provable instead of approximate.
struct FMeshSdfMipLevel
{
	std::uint32_t ResolutionX = 0;
	std::uint32_t ResolutionY = 0;
	std::uint32_t ResolutionZ = 0;

	/// @brief This level's `R8_UNorm` decode range (equal to level 0's, see the note above).
	float MaxDistance = 1.0f;

	/// @brief `ResolutionX * ResolutionY * ResolutionZ` bytes, X fastest.
	std::vector<std::uint8_t> Voxels;

	/// @brief `true` when the level is decodable on its own.
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (ResolutionX == 0u || ResolutionY == 0u || ResolutionZ == 0u || !(MaxDistance > 0.0f))
		{
			return false;
		}
		return (static_cast<std::uint64_t>(ResolutionX) * ResolutionY * ResolutionZ)
			== Voxels.size();
	}

	/// @brief Total voxel count of this level.
	[[nodiscard]] std::uint64_t GetVoxelCount() const noexcept
	{
		return static_cast<std::uint64_t>(ResolutionX) * ResolutionY * ResolutionZ;
	}
};

/// @brief A baked, purely CPU signed-distance block: the value type the `.masset` codec persists.
///
/// Encoding contract (shared with the brick pool so one decoder serves both): `0 = -MaxDistance`,
/// `127/128 ~= 0` (the surface), `255 = +MaxDistance`. Reading is trilinear (so a shader and the CPU
/// agree), and every read is CLAMPED, which is the conservativeness sphere tracing depends on.
///
/// ### Wave 2 additions (VX-09): the band, the mip chain, and who signed it
///   - `EncoderType` / `BandSizeInVoxels` say how `MaxDistance` was chosen. `NarrowBand` puts the whole
///     `0 .. 255` range inside `voxelDiag * BandSizeInVoxels`, so the surface gets ~an order of magnitude
///     more precision than `FullRange` at the same 8 bits; everything outside the band is the byte `255`
///     ("no data", UE's convention) and classifies as `Empty` when the block is sparse-ized.
///   - `MipLevels` (`MipCount - 1` entries) is the conservative `2x2x2` box-min chain, level `0` being
///     `Voxels` itself. `SampleMipChainLocalDistance` walks it coarsest-to-finest and stops as soon as
///     `abs(d) > 0.25 * MaxEncoded` (UE `DistanceFieldLightingShared.ush:465`).
///   - `SignMethod` records the algorithm that ACTUALLY ran, which is how a fallback (no `SpatialAccel`
///     installed, so `Hemisphere98` degrades to the exact winding number) stays observable on the asset.
struct FMeshSdfAsset
{
	FVec3         BoundsMin{ 0.0f, 0.0f, 0.0f };
	FVec3         BoundsMax{ 0.0f, 0.0f, 0.0f };
	float         MaxDistance = 1.0f;
	std::uint32_t ResolutionX = 0;
	std::uint32_t ResolutionY = 0;
	std::uint32_t ResolutionZ = 0;
	/// @brief `ResolutionX * ResolutionY * ResolutionZ` `R8_UNorm` voxels, X fastest (mip level 0).
	std::vector<std::uint8_t> Voxels;

	// ── Wave 2: encoding / sign provenance + the conservative mip chain ─────────────────────────

	/// @brief Which range `MaxDistance` represents (`NarrowBand` writes `255` outside the band).
	EVoxelSdfEncoderType EncoderType = EVoxelSdfEncoderType::FullRange;

	/// @brief The band width that produced `MaxDistance` (`0` when `EncoderType == FullRange`).
	std::uint32_t BandSizeInVoxels = 0u;

	/// @brief The sign algorithm that ACTUALLY produced `Voxels` (a fallback is recorded here).
	EVoxelSdfSignMethodType SignMethod = EVoxelSdfSignMethodType::WindingNumber;

	/// @brief Total levels including level 0 (`1` == no chain).
	std::uint32_t MipCount = 1u;

	/// @brief Levels `1 .. MipCount-1` (level `0` IS `Voxels`, never duplicated here).
	std::vector<FMeshSdfMipLevel> MipLevels;

	/// @brief `true` when the block is decodable (dims / ranges / byte counts all consistent).
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (ResolutionX == 0u || ResolutionY == 0u || ResolutionZ == 0u || !(MaxDistance > 0.0f))
		{
			return false;
		}
		const std::uint64_t Expected =
			static_cast<std::uint64_t>(ResolutionX) * ResolutionY * ResolutionZ;
		if (Expected != Voxels.size())
		{
			return false;
		}
		if (!(BoundsMax.X > BoundsMin.X) || !(BoundsMax.Y > BoundsMin.Y) || !(BoundsMax.Z > BoundsMin.Z))
		{
			return false;
		}
		if (MipCount == 0u || MipCount > KVoxelSdfMaxMipCount || MipLevels.size() != (MipCount - 1u))
		{
			return false;
		}
		// Every level must be EXACTLY the halving (`ceil(prev / 2)`) of the level above it, so a corrupt
		// chain can never be mistaken for a valid one and a shader's LOD arithmetic stays exact.
		std::uint32_t PreviousX = ResolutionX;
		std::uint32_t PreviousY = ResolutionY;
		std::uint32_t PreviousZ = ResolutionZ;
		for (const FMeshSdfMipLevel& Level : MipLevels)
		{
			if (!Level.IsValid() || Level.MaxDistance != MaxDistance)
			{
				return false;
			}
			if (Level.ResolutionX != (PreviousX + 1u) / 2u
				|| Level.ResolutionY != (PreviousY + 1u) / 2u
				|| Level.ResolutionZ != (PreviousZ + 1u) / 2u)
			{
				return false;
			}
			PreviousX = Level.ResolutionX;
			PreviousY = Level.ResolutionY;
			PreviousZ = Level.ResolutionZ;
		}
		return true;
	}

	/// @brief Total voxel count of level 0.
	[[nodiscard]] std::uint64_t GetVoxelCount() const noexcept
	{
		return static_cast<std::uint64_t>(ResolutionX) * ResolutionY * ResolutionZ;
	}

	/// @brief `true` when a usable chain beyond level 0 is present.
	[[nodiscard]] bool HasMipChain() const noexcept
	{
		return MipCount > 1u && MipLevels.size() == (MipCount - 1u);
	}

	/// @brief Total levels (`1` when there is no chain).
	[[nodiscard]] std::uint32_t GetMipLevelCount() const noexcept { return HasMipChain() ? MipCount : 1u; }

	/// @brief The decode range of `Level` (`0` is the base level's `MaxDistance`).
	[[nodiscard]] float GetMipMaxDistance(std::uint32_t Level) const noexcept
	{
		if (Level == 0u || Level > MipLevels.size())
		{
			return MaxDistance;
		}
		return MipLevels[Level - 1u].MaxDistance;
	}

	/// @brief The trilinear sample of one level (level `0` is the base block).
	///
	/// @note Deliberately does NOT re-validate the asset: `SampleVoxelBlockTrilinear` already refuses a
	///       degenerate dimension / short buffer, and the mip-chain walk calls this once per level -- so a
	///       second `IsValid()` here would be paid on the hot path of every cull / AO query for a check the
	///       leaf decoder performs anyway.
	[[nodiscard]] float SampleLocalDistanceAtLevel(std::uint32_t Level, const FVec3& LocalPos) const noexcept
	{
		if (Level == 0u || Level > MipLevels.size())
		{
			return SampleVoxelBlockTrilinear(Voxels, BoundsMin, BoundsMax, ResolutionX, ResolutionY,
				ResolutionZ, MaxDistance, LocalPos);
		}
		const FMeshSdfMipLevel& Mip = MipLevels[Level - 1u];
		return SampleVoxelBlockTrilinear(Mip.Voxels, BoundsMin, BoundsMax, Mip.ResolutionX, Mip.ResolutionY,
			Mip.ResolutionZ, Mip.MaxDistance, LocalPos);
	}

	/// @brief The LOCAL-space trilinear sample at `LocalPos` (clamped to the block).
	[[nodiscard]] float SampleLocalDistance(const FVec3& LocalPos) const noexcept
	{
		if (!IsValid())
		{
			return MaxDistance;
		}
		return SampleVoxelBlockTrilinear(Voxels, BoundsMin, BoundsMax, ResolutionX, ResolutionY, ResolutionZ,
			MaxDistance, LocalPos);
	}

	/// @brief The SELF-COARSE-TO-FINE sample `DistanceToMeshSurfaceStandalone` performs (VX-09).
	///
	/// Ported from UE 5.6: `Engine/Shaders/Private/DistanceFieldLightingShared.ush:452-472`. UE's
	/// `ReversedMipIndex` runs `0 .. NumMips-1` against a `LoadDFAssetData(AssetIndex, ReversedMipIndex)`
	/// that returns the LOWEST resolution first, so the loop is "samplest coarse, stop when far". Here the
	/// mip array is stored finest-first (`MipLevels[0]` is level 1), so the same loop walks
	/// `MipCount - 1` down to `0`.
	///
	/// Why the early-out is CORRECT and not merely fast: a coarse level's value is a box MIN of the finer
	/// values beneath it, so `|d_coarse| <= |d_fine|`. When `|d_coarse|` already exceeds a quarter of the
	/// range the point is far from the surface everywhere under that coarse texel, and the finer levels
	/// could only report a SMALLER magnitude -- which is exactly the direction a distance query may be
	/// wrong in without becoming unsafe (smaller = more conservative for a sphere trace / a cull test).
	///
	/// @param LocalPos  The local-space sample position.
	/// @param OutLevel  Optional: the level the returned value came from.
	/// @return The signed distance; a caller that needs the exact answer must pass `MipCount == 1`.
	[[nodiscard]] float SampleMipChainLocalDistance(const FVec3& LocalPos,
		std::uint32_t* OutLevel = nullptr) const noexcept
	{
		const std::uint32_t Levels = GetMipLevelCount();
		if (!IsValid() || Levels <= 1u)
		{
			if (OutLevel != nullptr)
			{
				*OutLevel = 0u;
			}
			return SampleLocalDistance(LocalPos);
		}
		float         Distance = MaxDistance;
		std::uint32_t UsedLevel = 0u;
		for (std::uint32_t Reversed = 0u; Reversed < Levels; ++Reversed)
		{
			const std::uint32_t Level = Levels - 1u - Reversed; // coarsest -> finest
			Distance  = SampleLocalDistanceAtLevel(Level, LocalPos);
			UsedLevel = Level;
			if (!VoxelSdfMipChainWantsFiner(Distance, GetMipMaxDistance(Level), Level))
			{
				break;
			}
		}
		if (OutLevel != nullptr)
		{
			*OutLevel = UsedLevel;
		}
		return Distance;
	}

	/// @brief The WORLD-space sample of a NON-UNIFORMLY scaled instance (conservative by construction).
	///
	/// `InvModel` brings the world position into the block's local space; the local signed distance is
	/// then multiplied by `MinScale = min(scaleX, scaleY, scaleZ)`. That product is a strict LOWER BOUND
	/// on the true world distance (a local offset of length `d` becomes at least `d * MinScale` in world
	/// space), so a sphere trace driven by it can never step through the surface — the conservative
	/// property is the whole reason this is a separate entry point and not a matrix in the caller.
	[[nodiscard]] float SampleWorldDistance(const FVec3& WorldPos, const FMat4& InvModel,
		float MinScale) const noexcept
	{
		const FVec4 Local = InvModel * FVec4{ WorldPos.X, WorldPos.Y, WorldPos.Z, 1.0f };
		const float LocalDistance = SampleLocalDistance(FVec3{ Local.X, Local.Y, Local.Z });
		const float SafeScale = (MinScale > 0.0f) ? MinScale : 0.0f;
		return LocalDistance * SafeScale;
	}

	/// @brief The mip-chain equivalent of `SampleWorldDistance` (the cheap cull / AO query).
	[[nodiscard]] float SampleWorldDistanceMipChain(const FVec3& WorldPos, const FMat4& InvModel,
		float MinScale) const noexcept
	{
		const FVec4 Local = InvModel * FVec4{ WorldPos.X, WorldPos.Y, WorldPos.Z, 1.0f };
		const float LocalDistance = SampleMipChainLocalDistance(FVec3{ Local.X, Local.Y, Local.Z });
		const float SafeScale = (MinScale > 0.0f) ? MinScale : 0.0f;
		return LocalDistance * SafeScale;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) GPU-side configuration / statistics (the value ABI of the service)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What `Initialize` creates: the level-1 / level-2 budget and the four clipmap cascades.
struct FVoxelSdfConfig
{
	/// @brief Level-1 (and, by the `(Brick.xyz * 8)` address rule, level-2) bricks per axis.
	std::uint32_t BricksX = 8;
	std::uint32_t BricksY = 8;
	std::uint32_t BricksZ = 8;

	/// @brief World size of one usable voxel (`0.25 m` by default).
	float VoxelSize = 0.25f;

	/// @brief The `R8_UNorm` decode range of the brick pool (and of every clipmap cascade).
	float MaxDistance = 2.0f;

	/// @brief Texels per axis of EVERY clipmap cascade (a power of two keeps the torus modulo cheap).
	std::uint32_t ClipmapResolution = 32;

	/// @brief How many nested cascades to create (`<= KVoxelSdfClipmapCascades`).
	std::uint32_t ClipmapCascadeCount = KVoxelSdfClipmapCascades;

	/// @brief World half-extent of each cascade (`16 / 64 / 256 / 1024 m` for the default four).
	///
	/// Sized by the CAPACITY (`KVoxelSdfClipmapMaxCascades == 6`) so the plan's "4 levels, configurable to
	/// 6" needs no recompile; only the first `ClipmapCascadeCount` entries are created.
	float ClipmapRadius[KVoxelSdfClipmapMaxCascades] = { 16.0f, 64.0f, 256.0f, 1024.0f, 4096.0f, 16384.0f };

	// ── Wave 3 additions (appended with defaults: every pre-Wave-3 caller keeps its behaviour) ──

	/// @brief Byte budget of ONE dirty-brick upload (VX-03; `8 MiB`, UE's `CVarTextureUploadLimitKBytes`).
	///
	/// Bounds the STAGING bytes a single `UploadDirtyBricksToGpu` call may write. The remainder of the dirty
	/// set stays queued and is uploaded by the following frames (the cross-frame continuation), so a large
	/// edit is amortised instead of blocking a frame.
	std::uint64_t PerFrameUploadBytes = KVoxelSdfDefaultPerFrameUploadBytes;

	/// @brief Absolute cap on dirty bricks per upload (`4096`, one recorded copy each).
	std::uint32_t MaxDirtyBricksPerUpload = KVoxelSdfDefaultMaxDirtyBricksPerUpload;

	/// @brief Enables the L1 `VoxelSDF.CullObjectsToClipmap` + `VoxelSDF.CompositeObjects` compute passes.
	///
	/// `true` by default because the whole point of the L1 loop is that a registered asset instance
	/// VISIBLY changes the global field; a process without `Render.dll` simply never records the passes.
	bool bEnableGpuCompose = true;

	/// @brief Byte budget of the GPU asset-block arena the compose kernel samples (`64 MiB`).
	///
	/// One byte per voxel of every registered `FMeshSdfAsset` mip 0; a registration that would exceed it is
	/// REFUSED (counted + warned) rather than silently truncated, because a truncated block samples as air
	/// and would punch a hole in the global field.
	std::uint64_t SdfAssetArenaBytes = 64ull * 1024ull * 1024ull;

	/// @brief Enables the L3 per-asset mip residency loop (VX-07).
	bool bEnableSdfMipStreaming = true;

	/// @brief Physical pages the SDF mip residency pool owns (one page == one asset mip level).
	std::uint32_t SdfMipPageCount = 256u;

	/// @brief Byte budget the residency loop may consume per frame when promoting a finer mip.
	std::uint64_t SdfMipUploadBytesPerFrame = KVoxelSdfDefaultPerFrameUploadBytes;
};

/// @brief Why the last `UpdateClipmapCenter` had to RESET the whole ring instead of scrolling it.
///
/// A toroidal clipmap is only a *scroll* while the ring's texels still describe the same world lattice.
/// Three events break that: the very first placement, one camera step larger than half the ring (a
/// teleport -- the transposed slabs cannot be expressed as "the slices that just entered"), and a change
/// of `VoxelSize` (the old texels are then samples of a different lattice, not stale samples of this one).
/// Ported from UE 5.6: `GlobalDistanceField.cpp:351-365` (`EGlobalSDFFullRecaptureReason`) and
/// `:1205-1246` (the `TooManyUpdateBounds` / streaming full-recapture pushes).
enum class EVoxelClipmapRecaptureReason : std::uint8_t
{
	/// @brief The last advance was a partial scroll (or nothing moved at all): the ring is still valid.
	None = 0,
	/// @brief The cascade had no previous ring, so the first placement IS the initial bake.
	FirstPlacement = 1,
	/// @brief One step moved further than `Resolution / 2` voxels on some axis (a teleport / respawn).
	Teleport = 2,
	/// @brief `Radius` / `Resolution` changed: the stored texels are a different lattice, not stale data.
	VoxelSizeChanged = 3,
};

/// @brief World position of the ring's WRAP ANCHOR, i.e. the origin the torus is addressed against.
///
/// This is `FVoxelClipmapCascade::GetWrapAnchor()`; the free function form exists so a shader parameter
/// struct can be filled without a cascade value in hand.
[[nodiscard]] inline FVec3 ComputeVoxelClipmapAnchor(const std::int32_t (&AnchorVoxels)[3],
	float VoxelSize) noexcept
{
	return FVec3{ static_cast<float>(AnchorVoxels[0]) * VoxelSize,
		static_cast<float>(AnchorVoxels[1]) * VoxelSize,
		static_cast<float>(AnchorVoxels[2]) * VoxelSize };
}

/// @brief `Fract` exactly as GLSL defines it (`x - floor(x)`), with the same `[0, 1)` result.
///
/// A non-finite input answers `0` instead of propagating a NaN into a texel index.
[[nodiscard]] inline float VoxelClipmapFract(float Value) noexcept
{
	if (!std::isfinite(Value))
	{
		return 0.0f;
	}
	const float Result = Value - std::floor(Value);
	// `x - floor(x)` can round UP to exactly `1.0f` for a tiny negative `x` (`-1e-9f`), which is exactly
	// the defect the shader's second `fract` exists to kill. Doing it here too keeps the CPU oracle and
	// the GLSL identical on the pathological input instead of only on the convenient one.
	return (Result >= 1.0f || Result < 0.0f) ? 0.0f : Result;
}

/// @brief CPU mirror of the GLSL `VoxelSdfClipmapUv` (VX-02): absolute wrap + DOUBLE `fract`.
///
/// Ported from UE 5.6: `Engine/Shaders/Private/DistanceField/GlobalDistanceFieldShared.ush:193-200`
/// (`ComputeGlobalUV`, whose own comment spells out why `frac` is applied twice: `frac(-0.00...001f)`
/// is `1.0f`, which would sample the far end of the torus instead of the near end).
///
/// @param WorldPos    The sample position (world space).
/// @param WrapAnchor  The ring's ANCHOR (`FullBakeOriginVoxels * VoxelSize`), never the moving
///                    per-frame ring centre: a torus address is only stable against a fixed anchor.
/// @param VoxelSize   World size of one ring voxel.
/// @param Resolution  Texels per axis of the ring.
/// @return The wrapped UV in `[0, 1)` per axis, bit-identical to what the shader computes.
[[nodiscard]] inline FVec3 ComputeVoxelClipmapUv(const FVec3& WorldPos, const FVec3& WrapAnchor,
	float VoxelSize, std::uint32_t Resolution) noexcept
{
	// The SAME operation order the shader uses (`/ VoxelSize` then `/ Resolution`, never a pre-multiplied
	// reciprocal): a CPU/GPU pair that differ by one ULP would fail the "error < 1 quantization step" gate
	// on exactly the texel it is evaluated at.
	const float SafeVoxelSize = (VoxelSize > 0.0f) ? VoxelSize : 1.0f;
	const float RingExtent    = (Resolution > 0u) ? static_cast<float>(Resolution) : 1.0f;
	const float U = VoxelClipmapFract(
		VoxelClipmapFract(((WorldPos.X - WrapAnchor.X) / SafeVoxelSize) / RingExtent));
	const float V = VoxelClipmapFract(
		VoxelClipmapFract(((WorldPos.Y - WrapAnchor.Y) / SafeVoxelSize) / RingExtent));
	const float W = VoxelClipmapFract(
		VoxelClipmapFract(((WorldPos.Z - WrapAnchor.Z) / SafeVoxelSize) / RingExtent));
	return FVec3{ U, V, W };
}

/// @brief Wraps one integer torus coordinate into `0 .. Resolution-1` (CPU mirror of the GLSL `%`).
[[nodiscard]] inline std::int32_t WrapVoxelClipmapTexel(std::int32_t Texel,
	std::uint32_t Resolution) noexcept
{
	if (Resolution == 0u)
	{
		return 0;
	}
	const std::int32_t Ring = static_cast<std::int32_t>(Resolution);
	std::int32_t       Wrapped = Texel % Ring;
	if (Wrapped < 0)
	{
		Wrapped += Ring;
	}
	return (Wrapped >= Ring) ? 0 : Wrapped;
}

/// @brief One CPU-side trilinear ring coordinate: the base texel plus the three interpolation weights.
struct FVoxelClipmapSampleCoord
{
	std::int32_t BaseTexel[3] = { 0, 0, 0 }; ///< `floor(Uv * Resolution)`, NOT yet wrapped
	float        Frac[3]      = { 0.0f, 0.0f, 0.0f }; ///< the trilinear weights, each in `[0, 1)`
};

/// @brief CPU mirror of the 8-tap coordinate derivation in `VoxelSdfSampleClipmapTrilinear`.
///
/// A regression can therefore assert the exact texels the shader will fetch (and their weights) without
/// a device, which is what turns "the CPU and the GPU sample the same field" into a checkable property.
[[nodiscard]] inline FVoxelClipmapSampleCoord ComputeVoxelClipmapSampleCoord(const FVec3& WorldPos,
	const FVec3& WrapAnchor, float VoxelSize, std::uint32_t Resolution) noexcept
{
	const FVec3  Uv      = ComputeVoxelClipmapUv(WorldPos, WrapAnchor, VoxelSize, Resolution);
	const float  Scale   = static_cast<float>(Resolution);
	const float  Local[3] = { Uv.X * Scale, Uv.Y * Scale, Uv.Z * Scale };
	FVoxelClipmapSampleCoord Coord;
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		const float Base = std::floor(Local[Axis]);
		Coord.BaseTexel[Axis] = static_cast<std::int32_t>(Base);
		Coord.Frac[Axis]      = Local[Axis] - Base;
	}
	return Coord;
}

/// @brief CPU trilinear sample of a ring's texels: the exact twin of `VoxelSdfSampleClipmapTrilinear`.
///
/// This is the oracle the VX-02 acceptance criterion is written against ("moving the camera 3R keeps the
/// GPU within one quantization step of the CPU"): feed it a CPU copy of the ring (or a readback of the
/// real texture) and compare the two answers at the same world position. The math is the shader's, step
/// for step -- the same wrapped 8 taps, the same normalized accumulation, ONE decode at the end.
///
/// @param Texels       `Resolution^3` bytes, X fastest (the layout a 3D upload / readback uses).
/// @param MaxDistance  The cascade's `R8_UNorm` decode range.
/// @return The decoded distance (`MaxDistance` for a degenerate / too-small buffer: "no surface here").
[[nodiscard]] inline float SampleVoxelClipmapTrilinearCpu(std::span<const std::uint8_t> Texels,
	const FVec3& WorldPos, const FVec3& WrapAnchor, float VoxelSize, float MaxDistance,
	std::uint32_t Resolution) noexcept
{
	if (Resolution == 0u)
	{
		return MaxDistance;
	}
	const std::size_t TexelCount =
		static_cast<std::size_t>(Resolution) * Resolution * Resolution;
	if (Texels.size() < TexelCount)
	{
		return MaxDistance;
	}

	const FVoxelClipmapSampleCoord Coord =
		ComputeVoxelClipmapSampleCoord(WorldPos, WrapAnchor, VoxelSize, Resolution);
	float Accum = 0.0f;
	for (std::int32_t Corner = 0; Corner < 8; ++Corner)
	{
		const std::int32_t OffsetX = Corner & 1;
		const std::int32_t OffsetY = (Corner >> 1) & 1;
		const std::int32_t OffsetZ = (Corner >> 2) & 1;
		const std::int32_t WrappedX = WrapVoxelClipmapTexel(Coord.BaseTexel[0] + OffsetX, Resolution);
		const std::int32_t WrappedY = WrapVoxelClipmapTexel(Coord.BaseTexel[1] + OffsetY, Resolution);
		const std::int32_t WrappedZ = WrapVoxelClipmapTexel(Coord.BaseTexel[2] + OffsetZ, Resolution);
		const std::size_t  Index = (static_cast<std::size_t>(WrappedZ) * Resolution
									   + static_cast<std::uint32_t>(WrappedY))
				* Resolution
			+ static_cast<std::uint32_t>(WrappedX);
		const float Weight = ((OffsetX != 0) ? Coord.Frac[0] : (1.0f - Coord.Frac[0]))
			* ((OffsetY != 0) ? Coord.Frac[1] : (1.0f - Coord.Frac[1]))
			* ((OffsetZ != 0) ? Coord.Frac[2] : (1.0f - Coord.Frac[2]));
		Accum += Weight * (static_cast<float>(Texels[Index]) / 255.0f);
	}
	return DecodeVoxelSdfDistance(Accum, MaxDistance);
}

/// @brief One cascade's live state (radius, derived voxel size, camera-aligned ring origin).
///
/// Two origins live here on purpose, exactly like UE's `FGlobalDistanceFieldClipmapViewState`
/// (`FullUpdateOriginInPages` vs `LastPartialUpdateOriginInPages`, `GlobalDistanceField.cpp:1251-1269`):
///   - `OriginVoxels` / `Origin` are the ring's CURRENT centre. It moves with the camera every frame and
///     is what `UpdateClipmapCenter` scrolls.
///   - `FullBakeOriginVoxels` is the ANCHOR of the last whole-ring write. The torus addressing (and
///     therefore the GLSL `WrapAnchor` argument) must be expressed against THIS one, otherwise the
///     address of every already-written texel shifts by the camera delta and the field decouples from the
///     world (the VX-02 defect: occlusion that slides with the camera).
///   - `ScrollOffsetVoxels` is `(OriginVoxels - FullBakeOriginVoxels) mod Resolution`, the voxel-space
///     form of UE's `ScrollOffsetInPages %= ClipmapSizeInPages` (`GlobalDistanceField.cpp:1266-1269`).
struct FVoxelClipmapCascade
{
	float  Radius        = 0.0f;  ///< world half-extent this cascade covers
	float  VoxelSize     = 0.0f;  ///< `2 * Radius / Resolution`
	FVec3  Origin{};              ///< the ring's CURRENT centre, snapped to whole voxels
	std::int32_t OriginVoxels[3] = { 0, 0, 0 }; ///< the ring's CURRENT position in VOXELS

	/// @brief Anchor of the last whole-ring capture (`OriginVoxels` at that moment): the WRAP BASE.
	std::int32_t FullBakeOriginVoxels[3] = { 0, 0, 0 };

	/// @brief `(OriginVoxels - FullBakeOriginVoxels)` wrapped into `0 .. Resolution-1`, per axis.
	std::int32_t ScrollOffsetVoxels[3] = { 0, 0, 0 };

	/// @brief `true` when the LAST `UpdateClipmapCenter` had to reset the whole ring (see the reason).
	bool bFullRecapture = false;

	/// @brief Why that reset happened (`None` after a plain partial scroll).
	EVoxelClipmapRecaptureReason RecaptureReason = EVoxelClipmapRecaptureReason::None;

	/// @brief `false` until the ring's texels have been initialised (cleared to `+MaxDistance`).
	bool bClipmapValid = false;

	/// @brief The world-space WRAP ANCHOR: what a consumer passes as the GLSL `WrapAnchor` argument.
	[[nodiscard]] FVec3 GetWrapAnchor() const noexcept
	{
		return ComputeVoxelClipmapAnchor(FullBakeOriginVoxels, VoxelSize);
	}
};

/// @brief One WRAPPED texel-space region of a ring the compose pass has to rewrite (Wave 3 / VX-04bc).
///
/// A torus band never splits: `Begin` is already reduced into `0 .. Resolution-1` and `Count <= Resolution`,
/// so the shader walks `(Begin + i) mod Resolution` without a second branch. The three entries of
/// `FVoxelClipmapAdvance::UpdateBoxes` are ONE box per moved axis (a scroll can move all three at once);
/// a full recapture is a single box with `Begin == {0,0,0}` and `Count == {R,R,R}`.
struct FVoxelClipmapTexelBox
{
	std::uint32_t Begin[3] = { 0u, 0u, 0u }; ///< first texel per axis (already wrapped)
	std::uint32_t Count[3] = { 0u, 0u, 0u }; ///< how many texels per axis (`0` == empty box)

	/// @brief Texels the box covers (`0` for an empty box).
	[[nodiscard]] std::uint64_t GetTexelCount() const noexcept
	{
		return static_cast<std::uint64_t>(Count[0]) * Count[1] * Count[2];
	}

	/// @brief `true` when the box has at least one texel on every axis.
	[[nodiscard]] bool IsValid() const noexcept
	{
		return Count[0] != 0u && Count[1] != 0u && Count[2] != 0u;
	}
};

/// @brief What ONE cascade did when the camera advanced (`AdvanceVoxelClipmapCascade`'s verdict).
///
/// Four outcomes, and the distinction is the whole VX-02 fix:
///   - **nothing** (`bMoved == false`): the ring already covers this camera position (a sub-voxel move
///     changes no texel), so nothing is dirty;
///   - **first placement** (`bFirstPlacement`): the cascade had no previous ring, so the first advance IS
///     the initial bake. It re-anchors but contributes no boundary slices -- `Initialize` already wrote
///     `+MaxDistance` into every texel;
///   - **scroll** (`bMoved && !bRecapture`): only the slices that ENTER the ring are dirty, and the wrap
///     anchor does NOT move (the whole point: the torus addresses of already-written texels stay put);
///   - **recapture** (`bRecapture`): a teleport (`|delta| > Resolution / 2`) or a voxel-size change means
///     the ring can no longer be expressed as "the slices that just entered", so the whole `R^3` volume is
///     rebuilt and the caller must keep the texture handle gated until that reset has completed.
struct FVoxelClipmapAdvance
{
	/// @brief Slices THIS advance marked dirty (`0` / `|delta| * R^2` / `R^3`).
	std::uint32_t DirtySlices = 0;

	/// @brief `true` when the ring moved (a scroll, a first placement or a recapture).
	bool bMoved = false;

	/// @brief `true` when the whole ring had to be rebuilt (see the block comment).
	bool bRecapture = false;

	/// @brief `true` when this was the FIRST placement of the cascade (an initial bake, not a scroll).
	bool bFirstPlacement = false;

	/// @brief `true` when `Radius` / `Resolution` changed, so the stored texels are a different lattice.
	bool bLatticeChanged = false;

	/// @brief The wrapped texel boxes the compose pass must rewrite this frame (VX-04bc).
	///
	/// ONE box for a recapture / first placement (the whole ring), one per MOVED axis for a scroll, and
	/// none when the ring did not move. This is what makes "a one-voxel camera step rewrites three slabs
	/// instead of the whole ring" a property of the API rather than of a comment: the compose dispatch
	/// dimensions are derived from these counts.
	FVoxelClipmapTexelBox UpdateBoxes[3]{};

	/// @brief How many of `UpdateBoxes` are filled (`0 .. 3`).
	std::uint32_t UpdateBoxCount = 0;
};

/// @brief The VX-02 decision, as ONE pure-CPU advance of one cascade (the module calls this too).
///
/// This is the single implementation of "scroll vs recapture": `FVoxelSdfModule::UpdateClipmapCenter`
/// loops over the cascades and calls it, and the W0-2 acceptance test drives it directly with no device at
/// all (the CPU half of the plugin must stay usable in a cook / CLI process, and a rule this load-bearing
/// must be assertable there rather than only behind a Vulkan fence).
///
/// The wrap anchor (`FullBakeOriginVoxels`) is only ever written by a FULL capture: a scroll moves
/// `OriginVoxels` and leaves the anchor alone, which is what makes the torus addresses of already-written
/// texels stay put while the ring's centre moves over them. UE 5.6 expresses the same rule through
/// `Clipmap.ScrollOffset` when it fills `GlobalVolumeTranslatedWorldToUVAddAndMul`
/// (`GlobalDistanceField.cpp:595, 2209`), which resolves to the FULL-update origin.
///
/// @param Cascade       Advanced in place (origins / anchor / scroll offset / reason / validity).
/// @param Resolution    Texels per axis of the ring.
/// @param Radius        World half extent this cascade must cover.
/// @param CameraWorldPos The camera position the ring must be centred on.
/// @param bPlacedInOut  In/out "this cascade has a previous ring"; set to `true` on a first placement.
[[nodiscard]] inline FVoxelClipmapAdvance AdvanceVoxelClipmapCascade(FVoxelClipmapCascade& Cascade,
	std::uint32_t Resolution, float Radius, const FVec3& CameraWorldPos, bool& bPlacedInOut) noexcept
{
	FVoxelClipmapAdvance Advance;
	const std::int32_t Ring = static_cast<std::int32_t>(Resolution);
	if (Ring <= 0)
	{
		return Advance;
	}
	// The lattice this cascade MUST use (VX-02 "or the voxel size changed").
	const float DesiredVoxelSize = (2.0f * Radius) / static_cast<float>(Resolution);
	if (!(DesiredVoxelSize > 0.0f))
	{
		return Advance;
	}
	Advance.bLatticeChanged = !(Cascade.VoxelSize > 0.0f)
		|| (std::fabs(Cascade.VoxelSize - DesiredVoxelSize) > 1.0e-6f * DesiredVoxelSize);
	if (Advance.bLatticeChanged)
	{
		// A texel of the OLD lattice is not a stale sample of the new one: it is a sample of a different
		// lattice, so the whole ring must be rebuilt (this is the reason `bFullRecapture` has a
		// `VoxelSizeChanged` value instead of being silently absorbed into a scroll).
		Cascade.Radius    = Radius;
		Cascade.VoxelSize = DesiredVoxelSize;
	}

	// The ring is moved in WHOLE VOXEL units: `Desired` is the absolute voxel index the ring's texel `0`
	// must sit on, so a sub-voxel camera move changes nothing (which is exactly why a clipmap does not
	// shimmer, and why the dirty count stays at zero for a stationary camera).
	std::int32_t Desired[3] = { 0, 0, 0 };
	Desired[0] = static_cast<std::int32_t>(std::floor(CameraWorldPos.X / DesiredVoxelSize)) - Ring / 2;
	Desired[1] = static_cast<std::int32_t>(std::floor(CameraWorldPos.Y / DesiredVoxelSize)) - Ring / 2;
	Desired[2] = static_cast<std::int32_t>(std::floor(CameraWorldPos.Z / DesiredVoxelSize)) - Ring / 2;

	/// Re-anchors the ring on `Desired`: the anchor becomes the CURRENT position, so the wrap offset is `0`
	/// again and every torus address is relative to here.
	/// Ported from UE 5.6: `GlobalDistanceField.cpp:1137` (`FullUpdateOriginInPages = PageGridCenter`) and
	/// `:1205-1246` (the full-recapture pushes with an explicit reason).
	const auto ReAnchor = [&Cascade](const std::int32_t (&Target)[3])
	{
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			Cascade.OriginVoxels[Axis]         = Target[Axis];
			Cascade.FullBakeOriginVoxels[Axis] = Target[Axis];
			Cascade.ScrollOffsetVoxels[Axis]   = 0;
		}
		Cascade.Origin = FVec3{ static_cast<float>(Target[0]) * Cascade.VoxelSize,
			static_cast<float>(Target[1]) * Cascade.VoxelSize,
			static_cast<float>(Target[2]) * Cascade.VoxelSize };
		Cascade.bClipmapValid = false;
	};

	if (!bPlacedInOut)
	{
		// The FIRST placement has no previous ring to preserve, so it is the INITIAL BAKE, not a scroll:
		// the ring's texels were already cleared to `+MaxDistance`, so no reset copy is owed.
		ReAnchor(Desired);
		Cascade.bFullRecapture  = true;
		Cascade.RecaptureReason = EVoxelClipmapRecaptureReason::FirstPlacement;
		bPlacedInOut            = true;
		Advance.bMoved          = true;
		Advance.bRecapture      = true;
		Advance.bFirstPlacement = true;
		// VX-04bc: the ring is a DEFINED empty field, but if any asset instance overlaps it the compose pass
		// still owes the whole ring -- an instance registered before the first frame must be visible in it.
		Advance.UpdateBoxes[0].Begin[0] = 0u;
		Advance.UpdateBoxes[0].Begin[1] = 0u;
		Advance.UpdateBoxes[0].Begin[2] = 0u;
		Advance.UpdateBoxes[0].Count[0] = Resolution;
		Advance.UpdateBoxes[0].Count[1] = Resolution;
		Advance.UpdateBoxes[0].Count[2] = Resolution;
		Advance.UpdateBoxCount          = 1u;
		return Advance;
	}

	const std::uint64_t CellsPerRing =
		static_cast<std::uint64_t>(Resolution) * Resolution * Resolution;

	/// The whole ring is rebuilt: `DirtySlices` is the full `R^3`, and the caller must gate the texture.
	const auto FullRecapture = [&](EVoxelClipmapRecaptureReason Reason)
	{
		ReAnchor(Desired);
		Cascade.bFullRecapture  = true;
		Cascade.RecaptureReason = Reason;
		Advance.bRecapture      = true;
		Advance.bMoved          = true;
		Advance.DirtySlices     = static_cast<std::uint32_t>(CellsPerRing);
		// The ring's texels keep describing the OLD lattice (or the old position), so the compose pass must
		// overwrite all of them -- this is the "full recapture rewrites the whole ring" half of VX-04bc.
		Advance.UpdateBoxes[0].Begin[0] = 0u;
		Advance.UpdateBoxes[0].Begin[1] = 0u;
		Advance.UpdateBoxes[0].Begin[2] = 0u;
		Advance.UpdateBoxes[0].Count[0] = Resolution;
		Advance.UpdateBoxes[0].Count[1] = Resolution;
		Advance.UpdateBoxes[0].Count[2] = Resolution;
		Advance.UpdateBoxCount          = 1u;
	};

	if (Advance.bLatticeChanged)
	{
		FullRecapture(EVoxelClipmapRecaptureReason::VoxelSizeChanged);
		return Advance;
	}

	// ── Scroll vs recapture: the ONE decision VX-02 is about ─────────────────────────────────
	std::int32_t Delta[3]  = { 0, 0, 0 };
	bool         bTeleport = false;
	const std::int32_t HalfRing = Ring / 2;
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Delta[Axis] = Desired[Axis] - Cascade.OriginVoxels[Axis];
		const std::int32_t AbsDelta = (Delta[Axis] < 0) ? -Delta[Axis] : Delta[Axis];
		// Half a ring is the limit at which a "scroll" stops being describable: the slices that enter and
		// those that leave no longer form a thin band, and the torus would have to transpose content it
		// never wrote. Everything beyond it is a full recapture.
		if (AbsDelta > HalfRing)
		{
			bTeleport = true;
		}
	}
	if (bTeleport)
	{
		FullRecapture(EVoxelClipmapRecaptureReason::Teleport);
		return Advance;
	}

	// A plain scroll: only the slices that ENTER the ring are marked (one axis step == one `R^2` slab).
	// The anchor is UNCHANGED -- that is the whole VX-02 fix.
	bool bMoved = false;
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (Delta[Axis] == 0)
		{
			continue;
		}
		const std::int64_t AbsDelta = (Delta[Axis] < 0) ? -static_cast<std::int64_t>(Delta[Axis])
													   : static_cast<std::int64_t>(Delta[Axis]);
		Advance.DirtySlices += static_cast<std::uint32_t>(
			AbsDelta * static_cast<std::int64_t>(Resolution) * static_cast<std::int64_t>(Resolution));
		Cascade.OriginVoxels[Axis] += Delta[Axis];
		bMoved = true;
	}
	if (bMoved)
	{
		Cascade.Origin = FVec3{ static_cast<float>(Cascade.OriginVoxels[0]) * Cascade.VoxelSize,
			static_cast<float>(Cascade.OriginVoxels[1]) * Cascade.VoxelSize,
			static_cast<float>(Cascade.OriginVoxels[2]) * Cascade.VoxelSize };
		Cascade.bFullRecapture  = false;
		Cascade.RecaptureReason = EVoxelClipmapRecaptureReason::None;
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			Cascade.ScrollOffsetVoxels[Axis] = WrapVoxelClipmapTexel(
				Cascade.OriginVoxels[Axis] - Cascade.FullBakeOriginVoxels[Axis], Resolution);
		}
		Advance.bMoved = true;

		// ── VX-04bc: WHICH texels entered the ring ───────────────────────────────────────────
		//
		// The ring's texel lattice is anchored to the WORLD (see `GetWrapAnchor`), so a texel keeps its
		// world meaning until the ring's coverage moves past it. `ScrollOffsetVoxels[A]` is the texel index
		// of the ring's LOW corner, so the band that just entered is the low `|delta|` texels when the ring
		// moved towards negative world coordinates, and the HIGH `|delta|` texels otherwise. Both are
		// wrapped ONCE here, which is what lets the compose shader walk `(Begin + i) mod R` with no
		// per-texel branch.
		Advance.UpdateBoxCount = 0u;
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			if (Delta[Axis] == 0)
			{
				continue;
			}
			const std::uint32_t Band = static_cast<std::uint32_t>(
				(Delta[Axis] < 0) ? -Delta[Axis] : Delta[Axis]);
			// `ScrollOffsetVoxels` was just wrapped into `[0, R)`, so the HIGH band is one modulo away.
			const std::int32_t Scroll = Cascade.ScrollOffsetVoxels[Axis];
			const std::int32_t Begin  = (Delta[Axis] > 0)
				? ((Scroll + Ring - static_cast<std::int32_t>(Band)) % Ring)
				: Scroll;

			FVoxelClipmapTexelBox& Box = Advance.UpdateBoxes[Advance.UpdateBoxCount];
			Box.Begin[0] = 0u;
			Box.Begin[1] = 0u;
			Box.Begin[2] = 0u;
			Box.Count[0] = Resolution;
			Box.Count[1] = Resolution;
			Box.Count[2] = Resolution;
			Box.Begin[Axis] = static_cast<std::uint32_t>(WrapVoxelClipmapTexel(Begin, Resolution));
			Box.Count[Axis] = (Band < Resolution) ? Band : Resolution;
			++Advance.UpdateBoxCount;
		}
	}
	return Advance;
}

/// @brief The service's cumulative counters (the observables a regression asserts against).
struct FVoxelSdfStats
{
	std::uint64_t AllocatedBricks    = 0;
	std::uint64_t EmptyCells         = 0;
	std::uint64_t SolidCells         = 0;
	std::uint64_t TotalIndirectionCells = 0;
	std::uint64_t ClipmapUpdates     = 0; ///< how many `UpdateClipmapCenter` calls really moved the ring
	std::uint64_t TotalDirtySlices   = 0; ///< cumulative boundary slices re-marked since `Initialize`
	std::uint64_t InstanceCount      = 0;
	std::uint64_t UploadCount        = 0; ///< successful non-blocking sparse-volume uploads
	std::uint64_t GpuIndirectionTexels = 0;
	std::uint64_t GpuPoolTexels      = 0;
	std::uint64_t GpuClipmapTexels   = 0;
	std::uint32_t ClipmapCascadeCount = 0;
	std::int32_t  ClipmapOriginVoxels[3] = { 0, 0, 0 };

	/// @brief How many times a cascade had to be RESET instead of scrolled (VX-02 full recapture).
	std::uint64_t ClipmapFullRecaptures = 0;

	/// @brief How many `GetClipmapTexture` calls were answered with an EMPTY handle by the validity gate.
	///
	/// Non-zero is not automatically a bug (a consumer may probe before the first frame), but it must be
	/// observable: a clipmap that never becomes valid would otherwise look like "the field is empty".
	std::uint64_t ClipmapRejectedReads = 0;

	// ── Wave 3 additions (VX-03 / VX-04bc / VX-07) ─────────────────────────────────────────

	/// @brief Bricks pushed to the GPU by the dirty-scatter path so far (VX-03).
	std::uint64_t DirtyBrickUploads = 0;

	/// @brief Staging bytes the dirty path has written (`516 B` per brick: `512 B` pool + `4 B` L1).
	std::uint64_t DirtyBrickUploadBytes = 0;

	/// @brief Dirty bricks still queued because the per-frame budget was exhausted (must drain to `0`).
	std::uint64_t PendingDirtyBricks = 0;

	/// @brief `UploadDirtyBricksToGpu` calls that had to defer at least one brick (budget, not failure).
	std::uint64_t DeferredDirtyUploads = 0;

	/// @brief `VoxelSDF.CompositeObjects` dispatches recorded (L1 loop).
	std::uint64_t ComposePasses = 0;

	/// @brief `VoxelSDF.CullObjectsToClipmap` dispatches recorded (L1 loop).
	std::uint64_t CullPasses = 0;

	/// @brief Instances OFFERED to the per-cascade cull in the last compose frame (an upper bound).
	///
	/// The compacted count lives on the GPU; reading it back would be a blocking readback, which this plugin
	/// never performs. So the published gauge is the number submitted to the cull kernel -- exact whenever
	/// the ring covers every instance, and an upper bound otherwise.
	std::uint64_t CulledObjects = 0;

	/// @brief Clipmap voxels the compose kernel has written since `Initialize` (VX-04bc work gauge).
	std::uint64_t ComposedVoxels = 0;

	/// @brief Registered SDF assets in the GPU arena (L1 data source; gauge).
	std::uint64_t SdfAssetCount = 0;

	/// @brief Bytes of the GPU asset arena in use (gauge).
	std::uint64_t SdfAssetArenaBytesUsed = 0;

	/// @brief Mip levels currently resident across every streamed asset (VX-07: `ResidentMips`).
	std::uint64_t ResidentMips = 0;

	/// @brief Mip levels the distance-driven want set asked for (gauge; `> ResidentMips` == behind).
	std::uint64_t WantedMips = 0;

	/// @brief Mip levels evicted because the instance moved away (VX-07: `EvictedSdfBricks`).
	std::uint64_t EvictedSdfBricks = 0;

	/// @brief Mip promotions refused because the page pool or the byte budget was exhausted.
	std::uint64_t RefusedMipPromotions = 0;
};

static_assert(std::is_trivially_copyable_v<FVoxelClipmapCascade>,
	"the cascade state crosses the DLL boundary as a plain value (no owning pointer, no vtable)");
static_assert(std::is_trivially_copyable_v<FVoxelSdfStats>,
	"the stats cross the DLL boundary as a plain value");

/// @brief One registered SDF instance (a mesh whose baked block rides this global field).
struct FSdfInstanceDesc
{
	FMat4       LocalToWorld{};
	FVec3       LocalBoundsMin{};
	FVec3       LocalBoundsMax{};
	float       MaxDrawDistance = 0.0f;
	/// @brief Diagnostics name. BORROWED for the duration of the call only (the module copies it).
	const char* DebugName       = nullptr;

	// ── Wave 3 additions (L1 / L3 wiring; both default to "no asset", i.e. no compose) ───────────

	/// @brief The `RegisterSdfAsset` id this instance composes into the global field (L1).
	///
	/// `KSdfInvalidAssetId` (the default) means "this instance owns no baked block": it is still counted,
	/// still lands in the unified instance table, and is simply NOT composed -- an instance without an SDF
	/// must not fabricate geometry into the field. That is also what keeps a pre-Wave-3 caller (which never
	/// registers an asset) sampling exactly the empty ring the W0-2 contract promises.
	std::uint32_t SdfAssetId = KSdfInvalidAssetId;

	/// @brief `true` when the source mesh is mostly two-sided (drives the AO/trace surface expansion).
	bool bTwoSided = false;
};

/// @brief Builds a level-1 / level-2 sparse volume from a caller-supplied distance field.
///
/// `Sampler` is a PLAIN function pointer (not `std::function`): the build runs inside the plugin, so a
/// heap-allocated closure would have to be destroyed in the caller's module. `UserData` is passed back
/// verbatim, which is enough for every field a bake produces (an analytic primitive, a mesh block, a
/// collision query) without a single ABI allocation.
using FSdfVolumeSamplerFn = float (*)(const FVec3& WorldPos, void* UserData);

/// @brief Everything `BuildSparseVolume` needs (the "grid + sampler" bundle of the plan).
struct FSparseVolumeBuildDesc
{
	FVec3               WorldOrigin{ -6.0f, -6.0f, -6.0f };
	float               VoxelSize = 0.25f;
	std::uint32_t       GridDimX  = 48;
	std::uint32_t       GridDimY  = 48;
	std::uint32_t       GridDimZ  = 48;
	float               MaxDistance = 2.0f;
	FSdfVolumeSamplerFn Sampler     = nullptr;
	void*               UserData    = nullptr;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4b) The L1 compose ABI: the GPU object record, its packer and the CPU oracle (Wave 3 / VX-04bc)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `SdfAssetId` value meaning "this instance has no baked block" (`0xFFFFFFFF`).
///
/// (Declared in section 1c so `FSdfInstanceDesc` can default to it; this note is the cross-reference.)

/// @brief Capability bits of `FSdfComposeObjectGpu::ToWorldScaleFlags[3]`.
enum class ESdfComposeObjectFlags : std::uint32_t
{
	None      = 0u,
	/// @brief `AssetResolutionIndex` / `AssetParams[0]` name a real block in the GPU arena.
	HasBlock  = 1u << 0,
	/// @brief The source mesh was mostly two-sided: the field's negative side is unreliable.
	TwoSided  = 1u << 1,
	/// @brief The record is live this frame (a cleared record composes as "no object").
	Enabled   = 1u << 2,
};

[[nodiscard]] constexpr ESdfComposeObjectFlags operator|(ESdfComposeObjectFlags Lhs,
	ESdfComposeObjectFlags Rhs) noexcept
{
	return static_cast<ESdfComposeObjectFlags>(
		static_cast<std::uint32_t>(Lhs) | static_cast<std::uint32_t>(Rhs));
}

/// @brief One SDF object as the `VoxelSDF.CompositeObjects` kernel consumes it (`160 B`, 16 B aligned).
///
/// Shape follows UE 5.6 `Engine/Shaders/Private/DistanceFieldLightingShared.ush:232-301`
/// (`FDFObjectData` / `DF_OBJECT_BOUNDS_STRIDE` / `DF_OBJECT_DATA_STRIDE`) with two Maho simplifications
/// that are NOT lossy here:
///   - the transform is stored as the three rows of the CAMERA-RELATIVE world->local affine (UE stores
///     `PositionHigh` + a `float4x4` and rebuilds a double-precision `FDFMatrix`), which is exactly the LWC
///     form a `float32` engine needs: the `.w` lane already absorbed `A * CameraWorldPos`, so a 200 km
///     world position never enters the shader as a large float;
///   - the asset reference is one arena index plus the block resolution, because Maho's `FMeshSdfAsset` is
///     a single-level `R8` block whose mip chain is handled by the L3 residency loop instead of by the
///     compose kernel.
///
/// Layout (every row is one `vec4`, so a shader reads `Record[i]` with a plain multiply):
///   `[0]` translated-world bounds centre + sphere radius
///   `[1]` translated-world bounds extent + `asfloat(flags)`
///   `[2..4]` world->local rows 0..2 (`Local_i = dot(Row_i.xyz, P) + Row_i.w`)
///   `[5]` local half extent + surface bias (sign: negative == two-sided, UE `:280-281`)
///   `[6]` the block's local CENTRE + `MaxDistance` (the block's `R8` decode range)
///   `[7]` world units per local axis + `asfloat(flags)`
///   `[8]` the block's level-0 resolution + `asuint(assetIndex)`
///   `[9]` the asset arena WORD offset + min/max draw distance + self-shadow bias
///
/// The transform maps into a CENTRED local space (the block's own centre is the origin), which is what lets
/// rows `[5]` / `[6]` describe the block box with one extent and one centre instead of two corners: the
/// sampled box is `[-VolumeExtentBias.xyz, +VolumeExtentBias.xyz]` and `[6].xyz` is only needed by a
/// consumer that wants the raw local position. Ten `vec4` rows is UE's own `DF_OBJECT_DATA_STRIDE`, which
/// keeps a future field-for-field port a rename rather than a re-layout.
struct alignas(16) FSdfComposeObjectGpu
{
	float BoundsCenterRadius[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	float BoundsExtent[4]       = { 0.0f, 0.0f, 0.0f, 0.0f };
	float WorldToLocalRow0[4]   = { 1.0f, 0.0f, 0.0f, 0.0f };
	float WorldToLocalRow1[4]   = { 0.0f, 1.0f, 0.0f, 0.0f };
	float WorldToLocalRow2[4]   = { 0.0f, 0.0f, 1.0f, 0.0f };
	float VolumeExtentBias[4]   = { 0.0f, 0.0f, 0.0f, 0.0f };
	float LocalCenterRange[4]   = { 0.0f, 0.0f, 0.0f, 1.0f };
	float ToWorldScaleFlags[4]  = { 1.0f, 1.0f, 1.0f, 0.0f };
	float AssetResolutionIndex[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	float AssetParams[4]        = { 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief The capability bits (read back out of `[1].w`, exactly like the instance table does).
	[[nodiscard]] std::uint32_t GetFlags() const noexcept { return std::bit_cast<std::uint32_t>(BoundsExtent[3]); }

	/// @brief The asset arena index (`KSdfInvalidAssetId` when the object has no block).
	[[nodiscard]] std::uint32_t GetAssetIndex() const noexcept
	{
		return std::bit_cast<std::uint32_t>(AssetResolutionIndex[3]);
	}

	/// @brief The asset's level-0 block resolution (`X` fastest).
	void GetAssetResolution(std::uint32_t& OutX, std::uint32_t& OutY,
		std::uint32_t& OutZ) const noexcept
	{
		OutX = (AssetResolutionIndex[0] > 0.0f) ? static_cast<std::uint32_t>(AssetResolutionIndex[0]) : 0u;
		OutY = (AssetResolutionIndex[1] > 0.0f) ? static_cast<std::uint32_t>(AssetResolutionIndex[1]) : 0u;
		OutZ = (AssetResolutionIndex[2] > 0.0f) ? static_cast<std::uint32_t>(AssetResolutionIndex[2]) : 0u;
	}

	/// @brief The asset's first 32-bit WORD in the compose arena (`AssetParams[0]`).
	[[nodiscard]] std::uint32_t GetAssetWordOffset() const noexcept
	{
		const float Value = AssetParams[0];
		return (Value > 0.0f) ? static_cast<std::uint32_t>(Value) : 0u;
	}

	/// @brief `min` of the three world-per-local scales: the conservative factor of UE `:297`.
	[[nodiscard]] float GetVolumeScale() const noexcept
	{
		return (std::min)(ToWorldScaleFlags[0], (std::min)(ToWorldScaleFlags[1], ToWorldScaleFlags[2]));
	}

	/// @brief Sphere radius of the object's translated-world bounds.
	[[nodiscard]] float GetBoundsRadius() const noexcept { return BoundsCenterRadius[3]; }
};

static_assert(std::is_trivially_copyable_v<FSdfComposeObjectGpu>);
static_assert(sizeof(FSdfComposeObjectGpu) == 160,
	"the compose record is 10 x float4 (UE DF_OBJECT_DATA_STRIDE): bounds + 3 rows + 6 parameter rows");
static_assert(alignof(FSdfComposeObjectGpu) == 16, "std430 rows are 16 B aligned");
static_assert(offsetof(FSdfComposeObjectGpu, BoundsExtent) == 16, "ABI: row 1 starts at byte 16");
static_assert(offsetof(FSdfComposeObjectGpu, WorldToLocalRow0) == 32, "ABI: row 2 starts at byte 32");
static_assert(offsetof(FSdfComposeObjectGpu, VolumeExtentBias) == 80, "ABI: row 5 starts at byte 80");
static_assert(offsetof(FSdfComposeObjectGpu, LocalCenterRange) == 96, "ABI: row 6 starts at byte 96");
static_assert(offsetof(FSdfComposeObjectGpu, AssetResolutionIndex) == 128, "ABI: row 8 starts at byte 128");
static_assert(offsetof(FSdfComposeObjectGpu, AssetParams) == 144, "ABI: row 9 starts at byte 144");

/// @brief Inverts an AFFINE 4x4 (`LocalToWorld`) into `OutWorldToLocal` (cofactor form, `FMat4` layout).
///
/// `FMat4` is COLUMN-major with a column-vector convention (`M * V`), so the affine rows the compose
/// record needs are `OutWorldToLocal.At(0..2, Row)`. A non-invertible matrix (a zero scale) answers
/// `false` and leaves `Out` as the identity: a degenerate instance is then rejected instead of composing
/// a field that is `NaN` everywhere it is sampled.
[[nodiscard]] inline bool InvertVoxelSdfTransform(const FMat4& LocalToWorld, FMat4& OutWorldToLocal) noexcept
{
	OutWorldToLocal = FMat4::Identity();
	// Affine part (column-major: `At(Col, Row)`).
	const float A00 = LocalToWorld.At(0, 0);
	const float A01 = LocalToWorld.At(1, 0);
	const float A02 = LocalToWorld.At(2, 0);
	const float A10 = LocalToWorld.At(0, 1);
	const float A11 = LocalToWorld.At(1, 1);
	const float A12 = LocalToWorld.At(2, 1);
	const float A20 = LocalToWorld.At(0, 2);
	const float A21 = LocalToWorld.At(1, 2);
	const float A22 = LocalToWorld.At(2, 2);

	const float C00 = A11 * A22 - A12 * A21;
	const float C01 = A12 * A20 - A10 * A22;
	const float C02 = A10 * A21 - A11 * A20;
	const float Det = A00 * C00 + A01 * C01 + A02 * C02;
	if (!(std::fabs(Det) > 1.0e-12f))
	{
		return false;
	}
	const float InvDet = 1.0f / Det;

	// Inverse of the 3x3 (row-major rows R0/R1/R2) == (cofactor matrix)^T / det.
	const float R00 = C00 * InvDet;
	const float R01 = (A02 * A21 - A01 * A22) * InvDet;
	const float R02 = (A01 * A12 - A02 * A11) * InvDet;
	const float R10 = C01 * InvDet;
	const float R11 = (A00 * A22 - A02 * A20) * InvDet;
	const float R12 = (A02 * A10 - A00 * A12) * InvDet;
	const float R20 = C02 * InvDet;
	const float R21 = (A01 * A20 - A00 * A21) * InvDet;
	const float R22 = (A00 * A11 - A01 * A10) * InvDet;

	const float T0 = LocalToWorld.At(3, 0);
	const float T1 = LocalToWorld.At(3, 1);
	const float T2 = LocalToWorld.At(3, 2);
	const float B0 = -(R00 * T0 + R01 * T1 + R02 * T2);
	const float B1 = -(R10 * T0 + R11 * T1 + R12 * T2);
	const float B2 = -(R20 * T0 + R21 * T1 + R22 * T2);

	// Write back ROW-major into the column-major `FMat4` (`Out.At(Col, Row)`).
	OutWorldToLocal.At(0, 0) = R00;
	OutWorldToLocal.At(1, 0) = R01;
	OutWorldToLocal.At(2, 0) = R02;
	OutWorldToLocal.At(3, 0) = B0;
	OutWorldToLocal.At(0, 1) = R10;
	OutWorldToLocal.At(1, 1) = R11;
	OutWorldToLocal.At(2, 1) = R12;
	OutWorldToLocal.At(3, 1) = B1;
	OutWorldToLocal.At(0, 2) = R20;
	OutWorldToLocal.At(1, 2) = R21;
	OutWorldToLocal.At(2, 2) = R22;
	OutWorldToLocal.At(3, 2) = B2;
	OutWorldToLocal.At(0, 3) = 0.0f;
	OutWorldToLocal.At(1, 3) = 0.0f;
	OutWorldToLocal.At(2, 3) = 0.0f;
	OutWorldToLocal.At(3, 3) = 1.0f;
	return true;
}

/// @brief Everything `MakeSdfComposeObjectGpu` needs (world-space, before the LWC shift).
struct FSdfComposeObjectDesc
{
	FMat4         LocalToWorld{};
	FVec3         LocalBoundsMin{};
	FVec3         LocalBoundsMax{};
	FVec3         WorldBoundsCenter{};
	FVec3         WorldBoundsExtent{};
	float         WorldBoundsRadius = 0.0f;
	float         MaxDistance      = 1.0f;
	float         SurfaceBias      = 0.0f;
	float         MinDrawDistance  = 0.0f;
	float         MaxDrawDistance  = 0.0f;
	float         SelfShadowBias   = 0.05f;
	std::uint32_t AssetIndex       = KSdfInvalidAssetId;
	/// @brief The asset's first 32-bit WORD in the compose arena (`AssetByteOffset / 4`).
	std::uint32_t AssetWordOffset  = 0u;
	std::uint32_t AssetResolutionX = 0u;
	std::uint32_t AssetResolutionY = 0u;
	std::uint32_t AssetResolutionZ = 0u;
	bool          bHasBlock        = false;
	bool          bTwoSided        = false;
	bool          bEnabled         = true;
};

/// @brief Packs `Desc` into the 160-byte record, with EVERY position in camera-relative `TranslatedWorld`.
///
/// This is the single place the LWC shift happens (`Local_world = A * (P_t + Origin) + b` is folded into
/// `Row_i.w = dot(A_row_i, Origin) + b_i`), so the shader and the CPU oracle both consume the same bytes
/// and a 200 km world coordinate never appears as a large float in either.
///
/// @param Desc                 World-space description.
/// @param TranslatedWorldOrigin The world position `(0,0,0)` of translated space maps to (the camera).
[[nodiscard]] inline FSdfComposeObjectGpu MakeSdfComposeObjectGpu(const FSdfComposeObjectDesc& Desc,
	const FVec3& TranslatedWorldOrigin) noexcept
{
	FSdfComposeObjectGpu Record;

	FMat4 WorldToLocal;
	if (!InvertVoxelSdfTransform(Desc.LocalToWorld, WorldToLocal))
	{
		// Degenerate transform: emit a DISABLED record instead of a NaN field.
		Record.BoundsExtent[3] = std::bit_cast<float>(
			static_cast<std::uint32_t>(ESdfComposeObjectFlags::None));
		return Record;
	}

	const FVec3 Origin = TranslatedWorldOrigin;
	const FVec3 LocalCenter = FVec3{ (Desc.LocalBoundsMin.X + Desc.LocalBoundsMax.X) * 0.5f,
		(Desc.LocalBoundsMin.Y + Desc.LocalBoundsMax.Y) * 0.5f,
		(Desc.LocalBoundsMin.Z + Desc.LocalBoundsMax.Z) * 0.5f };
	// The record's local space is CENTRED on the block, so its `.w` lane subtracts the local centre before
	// adding the LWC shift: `Local_i = dot(A_row_i, P_t) + (b_i - dot(A_row_i, Center) + dot(A_row_i, Origin))`.
	Record.WorldToLocalRow0[0] = WorldToLocal.At(0, 0);
	Record.WorldToLocalRow0[1] = WorldToLocal.At(1, 0);
	Record.WorldToLocalRow0[2] = WorldToLocal.At(2, 0);
	Record.WorldToLocalRow0[3] = WorldToLocal.At(3, 0)
		+ (WorldToLocal.At(0, 0) * (Origin.X - LocalCenter.X)
			+ WorldToLocal.At(1, 0) * (Origin.Y - LocalCenter.Y)
			+ WorldToLocal.At(2, 0) * (Origin.Z - LocalCenter.Z));
	Record.WorldToLocalRow1[0] = WorldToLocal.At(0, 1);
	Record.WorldToLocalRow1[1] = WorldToLocal.At(1, 1);
	Record.WorldToLocalRow1[2] = WorldToLocal.At(2, 1);
	Record.WorldToLocalRow1[3] = WorldToLocal.At(3, 1)
		+ (WorldToLocal.At(0, 1) * (Origin.X - LocalCenter.X)
			+ WorldToLocal.At(1, 1) * (Origin.Y - LocalCenter.Y)
			+ WorldToLocal.At(2, 1) * (Origin.Z - LocalCenter.Z));
	Record.WorldToLocalRow2[0] = WorldToLocal.At(0, 2);
	Record.WorldToLocalRow2[1] = WorldToLocal.At(1, 2);
	Record.WorldToLocalRow2[2] = WorldToLocal.At(2, 2);
	Record.WorldToLocalRow2[3] = WorldToLocal.At(3, 2)
		+ (WorldToLocal.At(0, 2) * (Origin.X - LocalCenter.X)
			+ WorldToLocal.At(1, 2) * (Origin.Y - LocalCenter.Y)
			+ WorldToLocal.At(2, 2) * (Origin.Z - LocalCenter.Z));

	Record.BoundsCenterRadius[0] = Desc.WorldBoundsCenter.X - Origin.X;
	Record.BoundsCenterRadius[1] = Desc.WorldBoundsCenter.Y - Origin.Y;
	Record.BoundsCenterRadius[2] = Desc.WorldBoundsCenter.Z - Origin.Z;
	Record.BoundsCenterRadius[3] = (Desc.WorldBoundsRadius > 0.0f) ? Desc.WorldBoundsRadius
		: Desc.WorldBoundsExtent.Length();
	Record.BoundsExtent[0] = Desc.WorldBoundsExtent.X;
	Record.BoundsExtent[1] = Desc.WorldBoundsExtent.Y;
	Record.BoundsExtent[2] = Desc.WorldBoundsExtent.Z;

	Record.VolumeExtentBias[0] = (std::max)((Desc.LocalBoundsMax.X - Desc.LocalBoundsMin.X) * 0.5f, 1.0e-6f);
	Record.VolumeExtentBias[1] = (std::max)((Desc.LocalBoundsMax.Y - Desc.LocalBoundsMin.Y) * 0.5f, 1.0e-6f);
	Record.VolumeExtentBias[2] = (std::max)((Desc.LocalBoundsMax.Z - Desc.LocalBoundsMin.Z) * 0.5f, 1.0e-6f);
	// `.w` carries the surface bias SIGNED: a negative value means "mostly two-sided" (UE `:280-281`).
	const float Bias = (Desc.SurfaceBias >= 0.0f) ? Desc.SurfaceBias : 0.0f;
	Record.VolumeExtentBias[3] = Desc.bTwoSided ? -Bias : Bias;

	// World units per local axis: the LENGTH of the corresponding local->world basis row.
	const auto RowLength = [&Desc](int Row) -> float
	{
		const float X = Desc.LocalToWorld.At(0, Row);
		const float Y = Desc.LocalToWorld.At(1, Row);
		const float Z = Desc.LocalToWorld.At(2, Row);
		const float Length = std::sqrt(X * X + Y * Y + Z * Z);
		return (Length > 1.0e-8f) ? Length : 1.0e-8f;
	};
	Record.ToWorldScaleFlags[0] = RowLength(0);
	Record.ToWorldScaleFlags[1] = RowLength(1);
	Record.ToWorldScaleFlags[2] = RowLength(2);

	Record.AssetParams[0] = static_cast<float>(Desc.AssetWordOffset);
	Record.AssetParams[1] = (Desc.MinDrawDistance > 0.0f) ? Desc.MinDrawDistance : 0.0f;
	Record.AssetParams[2] = (Desc.MaxDrawDistance > 0.0f) ? Desc.MaxDrawDistance : 0.0f;
	Record.AssetParams[3] = (Desc.SelfShadowBias > 0.0f) ? Desc.SelfShadowBias : 0.0f;

	Record.AssetResolutionIndex[0] = static_cast<float>(Desc.AssetResolutionX);
	Record.AssetResolutionIndex[1] = static_cast<float>(Desc.AssetResolutionY);
	Record.AssetResolutionIndex[2] = static_cast<float>(Desc.AssetResolutionZ);
	Record.AssetResolutionIndex[3] = std::bit_cast<float>(
		Desc.bHasBlock ? Desc.AssetIndex : KSdfInvalidAssetId);

	Record.LocalCenterRange[0] = LocalCenter.X;
	Record.LocalCenterRange[1] = LocalCenter.Y;
	Record.LocalCenterRange[2] = LocalCenter.Z;
	Record.LocalCenterRange[3] = (Desc.MaxDistance > 0.0f) ? Desc.MaxDistance : 1.0f;

	std::uint32_t Flags = static_cast<std::uint32_t>(ESdfComposeObjectFlags::None);
	if (Desc.bHasBlock && Desc.AssetResolutionX > 0u && Desc.AssetResolutionY > 0u
		&& Desc.AssetResolutionZ > 0u)
	{
		Flags |= static_cast<std::uint32_t>(ESdfComposeObjectFlags::HasBlock);
	}
	if (Desc.bTwoSided)
	{
		Flags |= static_cast<std::uint32_t>(ESdfComposeObjectFlags::TwoSided);
	}
	if (Desc.bEnabled)
	{
		Flags |= static_cast<std::uint32_t>(ESdfComposeObjectFlags::Enabled);
	}
	Record.BoundsExtent[3] = std::bit_cast<float>(Flags);
	Record.ToWorldScaleFlags[3] = std::bit_cast<float>(Flags);
	return Record;
}

/// @brief One object as the CPU oracle needs it: the exact GPU bytes plus the block the shader samples.
///
/// The oracle deliberately consumes the SAME `FSdfComposeObjectGpu` the GPU reads (not the desc it was
/// built from), so a packing bug cannot hide behind an oracle that re-derives the transform.
struct FSdfComposeObjectCpu
{
	FSdfComposeObjectGpu Record{};

	/// @brief Mip-0 block bytes (`Record` resolution), or `nullptr` for a box-proxy object.
	const std::uint8_t* BlockVoxels = nullptr;

	/// @brief The block's level-0 resolution (`X` fastest), matching `Record.AssetResolutionIndex`.
	std::uint32_t Resolution[3] = { 0u, 0u, 0u };
};

/// @brief Builds the CPU oracle entry for a baked asset: the record AND its block, from ONE source.
///
/// This is the only constructor a regression should use: it derives `Record.AssetResolutionIndex` and the
/// oracle's `Resolution` from the SAME `Asset`, so the two can never disagree about the block the shader
/// samples. `Desc` must already describe the asset's local bounds (see `FSdfComposeObjectDesc`).
[[nodiscard]] inline FSdfComposeObjectCpu MakeSdfComposeObjectCpu(const FMeshSdfAsset& Asset,
	const FSdfComposeObjectDesc& Desc, const FVec3& TranslatedWorldOrigin) noexcept
{
	FSdfComposeObjectCpu Object;
	FSdfComposeObjectDesc Effective = Desc;
	Effective.bHasBlock   = Asset.IsValid();
	Effective.MaxDistance = Asset.MaxDistance;
	Effective.AssetResolutionX = Asset.ResolutionX;
	Effective.AssetResolutionY = Asset.ResolutionY;
	Effective.AssetResolutionZ = Asset.ResolutionZ;
	Object.Record      = MakeSdfComposeObjectGpu(Effective, TranslatedWorldOrigin);
	Object.BlockVoxels = Asset.IsValid() ? Asset.Voxels.data() : nullptr;
	Object.Resolution[0] = Asset.ResolutionX;
	Object.Resolution[1] = Asset.ResolutionY;
	Object.Resolution[2] = Asset.ResolutionZ;
	return Object;
}

/// @brief The conservative per-object distance (CPU twin of the compose kernel's inner function).
///
/// Ported from UE 5.6 `Engine/Shaders/Private/MeshDistanceFieldCommon.ush:9-32`
/// (`DistanceToNearestSurfaceForObject`):
/// ```
/// VolumePosition = WorldToVolume * P;
/// Clamped        = clamp(VolumePosition, -Extent, +Extent);
/// ToBox          = (abs(VolumePosition) - Extent) * VolumeToWorldScale;
/// DistanceToBox  = length(max(0, ToBox)) + min(0, max3(ToBox));
/// DistanceToOccluder = MaxDistance;                       // the caller's budget
/// if (DistanceToBox < MaxDistance) {
///     Dist = SampleBlock(Clamped) * VolumeScale + max(0, DistanceToBox);
///     Dist = max(Dist, DistanceToBox);                     // never stick out of the box
/// }
/// ```
/// which is why an object whose block is missing degrades to its BOX distance instead of vanishing.
[[nodiscard]] inline float VoxelSdfComposeObjectDistanceCpu(const FSdfComposeObjectCpu& Object,
	const FVec3& TranslatedWorldPos, float MaxQueryDistance) noexcept
{
	const FSdfComposeObjectGpu& Record = Object.Record;
	const float Budget = (MaxQueryDistance > 0.0f) ? MaxQueryDistance : 0.0f;

	const auto Row = [&TranslatedWorldPos](const float (&R)[4]) -> float
	{
		return R[0] * TranslatedWorldPos.X + R[1] * TranslatedWorldPos.Y + R[2] * TranslatedWorldPos.Z + R[3];
	};
	const FVec3 LocalPos{ Row(Record.WorldToLocalRow0), Row(Record.WorldToLocalRow1),
		Row(Record.WorldToLocalRow2) };

	const FVec3 Extent{ Record.VolumeExtentBias[0], Record.VolumeExtentBias[1], Record.VolumeExtentBias[2] };
	const FVec3 Clamped{ (LocalPos.X > Extent.X) ? Extent.X : ((LocalPos.X < -Extent.X) ? -Extent.X : LocalPos.X),
		(LocalPos.Y > Extent.Y) ? Extent.Y : ((LocalPos.Y < -Extent.Y) ? -Extent.Y : LocalPos.Y),
		(LocalPos.Z > Extent.Z) ? Extent.Z : ((LocalPos.Z < -Extent.Z) ? -Extent.Z : LocalPos.Z) };

	const FVec3 ToBox{ (std::fabs(LocalPos.X) - Extent.X) * Record.ToWorldScaleFlags[0],
		(std::fabs(LocalPos.Y) - Extent.Y) * Record.ToWorldScaleFlags[1],
		(std::fabs(LocalPos.Z) - Extent.Z) * Record.ToWorldScaleFlags[2] };
	const float Outside = std::sqrt((std::max)(ToBox.X, 0.0f) * (std::max)(ToBox.X, 0.0f)
		+ (std::max)(ToBox.Y, 0.0f) * (std::max)(ToBox.Y, 0.0f)
		+ (std::max)(ToBox.Z, 0.0f) * (std::max)(ToBox.Z, 0.0f));
	const float Inside  = (std::min)(0.0f, (std::max)(ToBox.X, (std::max)(ToBox.Y, ToBox.Z)));
	const float DistanceToBox = Outside + Inside;

	if (!(DistanceToBox < Budget))
	{
		return Budget;
	}

	float Distance = DistanceToBox;
	const std::uint32_t Flags = Record.GetFlags();
	const bool bHasBlock = (Flags & static_cast<std::uint32_t>(ESdfComposeObjectFlags::HasBlock)) != 0u
		&& Object.BlockVoxels != nullptr && Object.Resolution[0] > 0u && Object.Resolution[1] > 0u
		&& Object.Resolution[2] > 0u;
	if (bHasBlock)
	{
		// The record's local space is CENTRED on the block, so the sampled box is symmetric and the block's
		// own `BoundsMin/BoundsMax` are `-extent/+extent` -- the identical normalisation
		// `SampleVoxelBlockTrilinear` applies (it maps `[BoundsMin, BoundsMax]` onto `[0, Resolution)`).
		const FVec3 BoundsMin{ -Record.VolumeExtentBias[0], -Record.VolumeExtentBias[1],
			-Record.VolumeExtentBias[2] };
		const FVec3 BoundsMax{ Record.VolumeExtentBias[0], Record.VolumeExtentBias[1],
			Record.VolumeExtentBias[2] };
		const float BlockDistance = SampleVoxelBlockTrilinear(
			std::span<const std::uint8_t>(Object.BlockVoxels,
				static_cast<std::size_t>(Object.Resolution[0]) * Object.Resolution[1] * Object.Resolution[2]),
			BoundsMin, BoundsMax, Object.Resolution[0], Object.Resolution[1], Object.Resolution[2],
			Record.LocalCenterRange[3], Clamped);
		Distance = BlockDistance * Record.GetVolumeScale() + (std::max)(0.0f, DistanceToBox);
		Distance = (std::max)(Distance, DistanceToBox);
	}
	return (Distance < Budget) ? Distance : Budget;
}

/// @brief The per-voxel compose step (CPU twin of `CompositeMeshSDF`, incl. `MaxEarlyOutDistance`).
///
/// Ported from UE 5.6 `Engine/Shaders/Private/DistanceField/GlobalDistanceFieldCompositeObjects.usf:46-59`
/// (`CompositeMeshSDF`): the query distance for object `i` is
/// ```
/// MaxQueryDistance = min(InfluenceRadius, max(MinDistanceSoFar, ClipmapVoxelExtent * ONE_SIDED_BAND_SIZE))
/// ```
/// i.e. once a nearby object already proved the voxel is at most `d` from a surface, every farther object
/// can be skipped with a `DistanceToBox` test against `d` alone. That is the difference between
/// `O(objects)` full SDF lookups per voxel and `O(objects)` box tests with roughly one real lookup.
///
/// @return The composed signed distance, clamped to `[-DecodeMaxDistance, +DecodeMaxDistance]`.
[[nodiscard]] inline float VoxelSdfComposeVoxelCpu(std::span<const FSdfComposeObjectCpu> Objects,
	const FVec3& TranslatedWorldPos, float ClipmapVoxelExtent, float InfluenceRadius,
	float DecodeMaxDistance) noexcept
{
	// `MinDistance` starts at the influence radius (UE `:120`), NOT at `+inf`: an object farther than the
	// clipmap can influence must not be allowed to raise the floor.
	float MinDistance = (InfluenceRadius > 0.0f) ? InfluenceRadius : 0.0f;
	const float EarlyOut = ClipmapVoxelExtent * KVoxelSdfOneSidedBandSize;
	for (const FSdfComposeObjectCpu& Object : Objects)
	{
		if ((Object.Record.GetFlags() & static_cast<std::uint32_t>(ESdfComposeObjectFlags::Enabled)) == 0u)
		{
			continue;
		}
		const float MaxQueryDistance = (std::min)(InfluenceRadius,
			(std::max)(MinDistance, EarlyOut));
		MinDistance = (std::min)(MinDistance,
			VoxelSdfComposeObjectDistanceCpu(Object, TranslatedWorldPos, MaxQueryDistance));
	}
	const float Clamped = (MinDistance < -DecodeMaxDistance) ? -DecodeMaxDistance
		: ((MinDistance > DecodeMaxDistance) ? DecodeMaxDistance : MinDistance);
	return Clamped;
}

/// @brief Fills `OutTexels` for the WRAPPED texel box `Box` with the CPU-composed field.
///
/// This is the byte-for-byte reference the VX-04bc acceptance gate compares the GPU ring against
/// ("two overlapping SDF instances compose to the per-voxel `min`"). Every texel is evaluated at its
/// LATTICE position `WrapAnchor + Texel * VoxelSize` -- the same convention `SampleVoxelClipmapTrilinearCpu`
/// interpolates against, so the reference and the sampler cannot disagree about where texel `t` lives.
///
/// @param OutTexels          `Resolution^3` bytes, X fastest (the ring's own layout).
/// @param Box                The wrapped region to (re)write; texels outside it keep their value.
/// @param InfluenceRadius    The cascade's compose radius (usually the cascade radius).
/// @return How many texels were written.
[[nodiscard]] inline std::uint64_t ComposeClipmapCpuOracle(std::span<std::uint8_t> OutTexels,
	const FVec3& WrapAnchor, float VoxelSize, float DecodeMaxDistance, std::uint32_t Resolution,
	const FVoxelClipmapTexelBox& Box, std::span<const FSdfComposeObjectCpu> Objects,
	float InfluenceRadius) noexcept
{
	if (Resolution == 0u || OutTexels.size() < static_cast<std::size_t>(Resolution) * Resolution * Resolution
		|| !Box.IsValid() || !(VoxelSize > 0.0f))
	{
		return 0u;
	}
	std::uint64_t Written = 0u;
	for (std::uint32_t Z = 0; Z < Box.Count[2]; ++Z)
	{
		const std::int32_t TexelZ = WrapVoxelClipmapTexel(static_cast<std::int32_t>(Box.Begin[2])
				+ static_cast<std::int32_t>(Z), Resolution);
		for (std::uint32_t Y = 0; Y < Box.Count[1]; ++Y)
		{
			const std::int32_t TexelY = WrapVoxelClipmapTexel(static_cast<std::int32_t>(Box.Begin[1])
					+ static_cast<std::int32_t>(Y), Resolution);
			for (std::uint32_t X = 0; X < Box.Count[0]; ++X)
			{
				const std::int32_t TexelX = WrapVoxelClipmapTexel(static_cast<std::int32_t>(Box.Begin[0])
						+ static_cast<std::int32_t>(X), Resolution);
				const FVec3 WorldPos{ WrapAnchor.X + static_cast<float>(TexelX) * VoxelSize,
					WrapAnchor.Y + static_cast<float>(TexelY) * VoxelSize,
					WrapAnchor.Z + static_cast<float>(TexelZ) * VoxelSize };
				// The CPU path is already in "world" units: the oracle's records are built with
				// `TranslatedWorldOrigin == {0,0,0}`, which is what makes it a pure `min` reference.
				const float Distance = VoxelSdfComposeVoxelCpu(Objects, WorldPos, VoxelSize, InfluenceRadius,
					DecodeMaxDistance);
				const std::size_t Index = (static_cast<std::size_t>(TexelZ) * Resolution
											  + static_cast<std::uint32_t>(TexelY))
						* Resolution
					+ static_cast<std::uint32_t>(TexelX);
				OutTexels[Index] = QuantizeVoxelSdfDistance(Distance, DecodeMaxDistance);
				++Written;
			}
		}
	}
	return Written;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The voxel / SDF service (implemented by the anonymous `VoxelSDF.dll` plugin).
///
/// Two halves, and the split is load-bearing:
///   - the CPU half (`BakeMeshSdf` / `BuildSparseVolume` / `SampleSparseVolume`) needs NO device, so a
///     CLI / server / cook process gets the whole surface from the DLL alone;
///   - the GPU half (`Initialize` / `UploadSparseVolumeToGpu` / `UpdateClipmapCenter` / the getters)
///     requires an `IRHI`, and the upload is recorded into the CALLER's command list — never a
///     `WaitIdle`, never a `GetBlockingUploadCount()` increment.
class IVoxelSDFService
{
public:
	virtual ~IVoxelSDFService() = default;

	// ── CPU surface (works with no RHI installed at all) ───────────────────────────────────────

	/// @brief Bakes `Input` into an exact signed-distance block (deterministic, byte for byte).
	[[nodiscard]] virtual bool BakeMeshSdf(const FMeshSdfInput& Input, FMeshSdfAsset& OutAsset) = 0;

	/// @brief Builds a two-level sparse volume by sampling `Desc.Sampler` over the grid.
	[[nodiscard]] virtual bool BuildSparseVolume(const FSparseVolumeBuildDesc& Desc,
		FSparseVoxelVolume& OutVolume) = 0;

	/// @brief Trilinear sample of an already-built volume at a world position.
	[[nodiscard]] virtual float SampleSparseVolume(const FSparseVoxelVolume& Volume,
		const FVec3& WorldPos) const = 0;

	// ── GPU lifetime ──────────────────────────────────────────────────────────────────────────

	/// @brief Creates the level-1 / level-2 / clipmap textures from `Config` (needs an `IRHI`).
	[[nodiscard]] virtual bool Initialize(const FVoxelSdfConfig& Config) = 0;

	/// @brief Idempotent teardown: destroys every 3D texture and staging buffer this service owns.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	// ── GPU sparse volume ─────────────────────────────────────────────────────────────────────

	/// @brief Records a NON-BLOCKING upload of `Volume` into the 3D textures through `List`.
	///
	/// Staging is a persistently mapped `CpuToGpu` buffer (`UploadBuffer` == a memcpy, never counted), and
	/// the transfer is one `CopyBufferToTexture` per texture into the caller's command list, so
	/// `IRHI::GetBlockingUploadCount()` never moves and the caller never sees a `WaitIdle`.
	/// @return `false` when the service is not initialized or `Volume` does not fit the configured budget.
	[[nodiscard]] virtual bool UploadSparseVolumeToGpu(IRHI& RHI, const FSparseVoxelVolume& Volume,
		IRHICommandList& List) = 0;

	/// @brief Registers an SDF instance (`false` when the budget is exhausted or the desc is degenerate).
	///
	/// Wave 3: a registration ALSO lands in the unified instance table (`FUnifiedInstanceTable`, with
	/// `EUnifiedInstanceFlags::HasSdfAsset` and its `SdfAssetId`) and marks the packed compose-object array
	/// dirty, so the very next `Setup` records a `VoxelSDF.CullObjectsToClipmap` /
	/// `VoxelSDF.CompositeObjects` pair that folds the instance into the global field. An instance whose
	/// `SdfAssetId` is `KSdfInvalidAssetId` is counted and published, but composes NOTHING (it owns no
	/// baked block, and inventing one would put geometry in the field that no mesh ever produced).
	[[nodiscard]] virtual bool RegisterSdfInstance(const FSdfInstanceDesc& Desc) = 0;

	// ── Wave 3 / VX-03: incremental (dirty-brick) upload ──────────────────────────────────────

	/// @brief Records ONLY the bricks `Volume` marked dirty since the last upload (`< 1 KiB` for one brick).
	///
	/// What it does, in order:
	///   1. takes the staging slot whose previous copy has provably completed (VX-08 gate);
	///   2. packs `DirtyBrickIndices` -- `MaxDirtyBricksPerUpload` bricks at most, and only while the staging
	///      bytes stay under `Config.PerFrameUploadBytes` -- into ONE small `CpuToGpu` staging buffer as
	///      `[512 B pool block][4 B level-1 word]` pairs;
	///   3. records ONE `CopyBufferToTexture` region per brick (`DstOffset = Brick.xyz * 8`, extent `8^3`)
	///      plus ONE 1-texel region for its level-1 word, with the exact
	///      `TransferDst -> ShaderRead` transitions the two 3D textures already use;
	///   4. removes exactly the uploaded bricks from `Volume.DirtyBrickIndices` (the set is the cross-frame
	///      queue: whatever the budget cut stays pending and is uploaded by the next call).
	///
	/// @return `false` only on a REAL failure (no device, no staging slot, a stale volume). A budget-limited
	///         call returns `true` with `PendingDirtyBricks > 0` and `DeferredDirtyUploads` incremented --
	///         "deferred" is not "failed", and the caller can keep calling until the queue drains.
	[[nodiscard]] virtual bool UploadDirtyBricksToGpu(IRHI& RHI, FSparseVoxelVolume& Volume,
		IRHICommandList& List) = 0;

	// ── Wave 3 / VX-04bc: the L1 asset registry (the data source of the compose kernel) ───────

	/// @brief Copies `Asset`'s level-0 block into the GPU asset arena and returns its index.
	///
	/// The module stores its OWN copy (no borrow, no dangling pointer) and appends the bytes to a
	/// persistently mapped `Storage` arena the compose kernel reads as a `Buffer<uint>`. The index is stable
	/// for the lifetime of the service: releasing an asset retires the slot but never moves the bytes, so a
	/// compose-object record that still names it samples real (if stale) distances instead of garbage.
	///
	/// @return The asset id, or `KSdfInvalidAssetId` when the asset is invalid / the arena is full (both are
	///         counted and warned -- never silently dropped).
	[[nodiscard]] virtual std::uint32_t RegisterSdfAsset(const FMeshSdfAsset& Asset) = 0;

	/// @brief Retires an asset id (its arena bytes stay allocated; the id is never handed out again).
	virtual void ReleaseSdfAsset(std::uint32_t AssetId) = 0;

	/// @brief Advances the four-cascade toroidal ring so cascade 0 is centred on `CameraWorldPos`.
	///
	/// The ring only re-marks the BOUNDARY slices the movement exposes (`|delta|` slices per axis per
	/// cascade); a camera that moves one voxel touches `3 * Resolution^2` slices per cascade instead of
	/// the whole volume, which is the entire point of a clipmap. Returns the number of slices marked by
	/// THIS call (also accumulated into `GetStats().TotalDirtySlices`).
	///
	/// A step whose `|delta|` exceeds `Resolution / 2` on any axis (a teleport) or a voxel-size change is
	/// NOT a scroll: the cascade is re-anchored, the whole ring (`Resolution^3` slices) is counted as
	/// dirty and the texture is reset to `+MaxDistance` through a recorded, non-blocking copy.
	/// `GetClipmapTexture()` answers an EMPTY handle until that reset is complete, so a consumer can never
	/// sample the previous position's texels (VX-02). The very first placement is the INITIAL BAKE: it
	/// re-anchors and reports `bFullRecapture == true` / `FirstPlacement`, but it contributes no boundary
	/// slices -- the ring's texels are already the empty field `Initialize` wrote.
	[[nodiscard]] virtual std::uint32_t UpdateClipmapCenter(const FVec3& CameraWorldPos) = 0;

	// ── GPU accessors ─────────────────────────────────────────────────────────────────────────

	[[nodiscard]] virtual FRHITextureHandle GetIndirectionTexture() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetBrickPoolTexture() const noexcept = 0;

	/// @brief The cascade's 3D texture, or an EMPTY handle while the ring is not sampleable.
	///
	/// A `CascadeIndex` out of range, a cascade whose texture creation failed, and a cascade that is
	/// waiting for its clear-to-`+MaxDistance` to complete ALL answer `{}`. Consumers must therefore treat
	/// an empty handle as "+MaxDistance everywhere" (an empty field) instead of binding a stale / dirty
	/// image: VX-01 was exactly the bug where the handle was handed out before a single texel was written.
	[[nodiscard]] virtual FRHITextureHandle GetClipmapTexture(std::uint32_t CascadeIndex) const noexcept = 0;

	/// @brief The cascade's live state (origins / recapture reason / validity).
	/// @note The `WrapAnchor` argument of the GLSL clipmap samplers is `OutCascade.GetWrapAnchor()`
	///       (`FullBakeOriginVoxels * VoxelSize`) -- never `OutCascade.Origin`, which moves with the camera.
	[[nodiscard]] virtual bool GetClipmapCascade(std::uint32_t CascadeIndex,
		FVoxelClipmapCascade& OutCascade) const noexcept = 0;

	[[nodiscard]] virtual FVoxelSdfStats GetStats() const noexcept = 0;
	[[nodiscard]] virtual FVoxelSdfConfig GetConfig() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the voxel / SDF service (`nullptr` when not installed).
[[nodiscard]] inline IVoxelSDFService* GetVoxelSDF() noexcept
{
	return GetService<IVoxelSDFService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The standard GLSL snippet every consumer of the sparse volume / clipmap includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The canonical GLSL declarations + samplers + trace a compute / fragment pass prepends.
///
/// It is a pure TEXT constant (no shader compiler, no SPIR-V, no third-party header): the renderer's
/// `CompileGlslStageToSpirv` turns it into bytecode at run time, exactly like `KSpatialBvhGlsl`.
///
/// What it encodes (every rule of the CPU format, so GPU and CPU can never disagree):
///   - the level-1 entry unpack (`BrickX(10) | BrickY(10) | BrickZ(10) | State(2)`);
///   - the `Empty` / `Solid` short-circuit (return `+/-MaxDistance` after ONE `texelFetch`);
///   - the 1-texel-border pool mapping `(Brick * 8 + Local + 0.5 + 0.5) / PoolDim`, which is what makes
///     a hardware trilinear `sampler3D` fetch continuous across a brick edge;
///   - the wrap-aware toroidal clipmap sample: the ring is addressed modulo its resolution against the
///     `WrapAnchor` of the last whole-ring capture, with `fract` applied twice (VX-02 / UE
///     `GlobalDistanceFieldShared.ush:193-200`), so a camera crossing the ring's far edge reads the
///     freshly re-baked slice with no second texture and no `frac(-1e-9) == 1.0` seam;
///   - `VoxelSdfTraceSparse`: a conservative sphere trace that SKIPS a whole empty brick AABB per step
///     and reports how many skips it took (the counter a regression asserts is `> 0`).
///   - **Wave 2 / VX-09**: `VoxelSdfSampleBlockTrilinear` (the GPU twin of the CPU
///     `SampleVoxelBlockTrilinear`, one level of a baked asset block), `VoxelSdfMipChainWantsFiner` (the
///     `abs(d) > 0.25 * MaxEncoded` self-coarse-to-fine early-out of UE
///     `DistanceFieldLightingShared.ush:452-472`) and `VoxelSdfIsOutsideBand` (the narrow band's
///     "no data" test). None of the three declares a binding -- the sampler and the per-level dimensions
///     are function parameters -- so appending this snippet can never steal a Set 0 slot.
#include "Shaders/KVoxelSdfGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) Wave 3 consumer snippet: LWC multi-cascade trace + 9-cone AO + cross-brick normal (VX-11 / VX-12)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The LARGE-WORLD-COORDINATE consumer snippet: translated-world trace, expansion, AO, normals.
///
/// Shipped as TWO constants (`KVoxelSdfTraceGlsl` == the trace half, `KVoxelSdfTraceAoGlsl` == the AO /
/// normal half) for two reasons: MSVC's `C2026` string limit (a single raw literal above ~16 KB is rejected
/// outright, and the trace half alone exceeds 12 KB with its citations) and the fact that a consumer that
/// only wants a shadow ray can append half of it. Both are SEPARATE from `KVoxelSdfGlsl` (not an append) so
/// a shader can take the clipmap sampler alone; neither declares a sampler, a uniform or a binding.
///
/// What it encodes (every one of them a UE 5.6 constant or formula, cited in place):
///   - **`TranslatedWorldPos` everywhere** (VX-11): every entry point takes a camera-relative position, so
///     a world at 200 km is sampled with the same precision as the origin. The CPU twin is
///     `ComputeVoxelClipmapUv` / `SampleVoxelClipmapTrilinearCpu`, which take the same anchor + VoxelSize.
///   - **multi-cascade `MinRayTime` advance** (VX-R06): `VoxelSdfTxTraceGlobalField` walks cascades
///     coarse-to-fine ordered by the caller, carries `MinRayTime` forward and never re-traces a segment a
///     previous cascade already covered (UE `GlobalDistanceFieldUtils.ush:104-197`).
///   - **surface expansion** (VX-R07): `d < Expand` is a hit, and the hit time is pulled back by `Expand`;
///     that is what stops a 45-degree grazing ray from leaking through a one-sided quad, with the
///     expansion saturated at one voxel so a near-surface query is not swallowed.
///   - **`InterleavedGradientNoise` jitter** (VX-R06/R12): one dither per ray and one per step, exactly UE
///     `GlobalDistanceFieldUtils.ush:98, 173`, which is what breaks the AO / trace banding.
///   - **9-cone / 10-step `CalculateDistanceFieldApproxAO`** (VX-R08): the `SpacedVectors9` table of UE
///     `DistanceFieldAmbientOcclusion.cpp:189-200`, the equal-solid-angle half angle (`1 - 1/9`), the
///     quadratic cone ladder `t_i = S * ((e * i)^2 + 1)` and the `W *= 0.5` weighted
///     `max(d, 0) / t` accumulation of `GlobalDistanceFieldShared.ush:378-394`.
///   - **cross-brick central-difference normal** (VX-R09): six trilinear taps at `+/- 0.5` voxel, which by
///     construction reach across the 1-texel brick border instead of clamping inside one brick
///     (`GlobalDistanceFieldShared.ush:291-312`). A zero gradient falls back to the caller's normal.
///
/// The CPU twins of ALL of these live in this header (`VoxelSdfExpandSurfaceAmount`,
/// `VoxelSdfCalculateDistanceFieldApproxAOCpu`, `VoxelSdfCalculateApproxConeAOCpu`,
/// `VoxelSdfInterleavedGradientNoise`, `SampleVoxelClipmapTrilinearCpu`), so a Sandbox test can assert the
/// shader's numeric contract with no device.
#include "Shaders/KVoxelSdfTraceGlsl.glsl.h"

/// @brief The AO / normal half of `KVoxelSdfTraceGlsl` (split to stay under the MSVC `C2026` literal limit).
///
/// Append it AFTER `KVoxelSdfTraceGlsl` (it calls `VoxelSdfTxSampleField` / `VoxelSdfTxPickCascade`) and
/// BEFORE any consumer code. It is the 9-cone `CalculateDistanceFieldApproxAO` (VX-R08) and the cross-brick
/// centre-difference normal (VX-R09) -- see that constant's documentation for the citations. It declares
/// no binding either: every entry point takes the four cascade samplers as parameters.
#include "Shaders/KVoxelSdfTraceAoGlsl.glsl.h"

} // namespace Maho
