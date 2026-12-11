/// @file
/// @brief The INDEPENDENT GPU grass-sea mechanism (`IFoliageService`): compute-generated blades with zero
///        CPU storage, one `DrawIndexedIndirect`,
///        a multi-frequency rolling wind, a `128x128` `R16G16_SFloat` interaction bend field with elastic
///        recovery, a ground-colour seam and a back-lit subsurface term.
///
/// The six ideas this header has to get right, and why each one is not negotiable:
///
///   1. **No CPU blade array, ever.** The plan is a set of DENSITY LAYERS (near / mid / far rings around
///      the camera), not a list of plants. `FoliagePlanLayers` turns a configuration into at most three
///      `FFoliageLayerPlan` values whose `CountX * CountZ` products are bounded by
///      `FFoliageConfig::MaxVisibleBlades`, and `Foliage.Generate` walks those cells ON THE GPU: one
///      invocation per cell, a deterministic jitter, the filters, then an `atomicAdd` into a compact
///      32 B record array. A million-blade meadow therefore costs the same host memory as an empty one.
///      The bound is enforced at PLAN time (the dispatch itself can never emit more survivors than the
///      buffer holds), which is what makes the atomic counter safe without a second clamp pass.
///
///   2. **The CPU placement kernel is a reference, not a rendering path.** `FoliageEvaluateBladePlacementCpu`
///      applies the SAME hash, the SAME jitter and the SAME filters as the compute kernel, so an offline
///      test can grade the GPU result blade by blade. The plugin itself only ever renders through GPU
///      Compute + `DrawIndexedIndirect`: there is no CPU-emitted draw path to fall back to.
///
///   3. **The wind is `bend * h*h`, and the root is pinned to the ground.** The quadratic is applied as
///      the LAST operation of `FoliageWindBendCpu`, so `h == 0` returns exactly `(0, 0, 0)` in floating
///      point -- not "approximately zero". `FoliageWindBendCpu(.., 0.5, ..)` is exactly
///      `0.25 * FoliageWindBendCpu(.., 1.0, ..)`, which is the property the Sandbox grades.
///
///   4. **The interaction field is a world-space vector field, not a screen-space decal.** It stores the
///      bend VECTOR `(x, z)` per texel of a `Resolution x Resolution` `R16G16_SFloat` square, so its
///      LENGTH is the bend magnitude and its direction is the push direction: one half-float pair
///      carries both quantities the plan asks for. When the camera moves, the field is re-projected by a
///      whole-texel offset (`FieldScroll`) instead of being resampled, so a footprint stays where it was
///      put and the field never crawls.
///
///   5. **Elastic recovery is `exp(-dt * RecoverySpeed)` per frame.** That is the discrete solution of
///      `dy/dt = -k * y`, so twenty 0.1 s frames at `RecoverySpeed = 3.5` leave `exp(-7) ~ 9e-4` of the
///      original dent -- the "grass springs back" feel, expressed as arithmetic a test can assert.
///
///   6. **The ground seam and the translucency are one-liners with a physical reason.** The blade root
///      mixes towards the sampled ground colour (`mix(Ground, Tint, 1 - GroundBlend)`), and the pixel
///      stage adds `pow(max(dot(-ViewDir, SunDir), 0), 4) * Translucency`, which is the standard
///      cheap back-scatter approximation: a low sun BEHIND the meadow makes the tips glow.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` + the header-only
///       `Render.Interfaces` (its TWO shader-assembly entry points are written in terms of
///       `FShaderProgramDesc` / `AssembleShaderProgram`, `Render/ShaderProgramDesc.h`). It names no `Terrain` /
///       `Water` / `Atmosphere` / `PostProcess` / `NanoMesh` / `GPUDriven` / `VirtualTexture` / `VoxelSDF`
///       / `SurfaceCache` / `Projects/*` symbol -- the height map, the density mask and the optional
///       ground colour are bare `FRHITextureHandle`s supplied by the caller. `Foliage.dll` therefore
///       imports nothing but `MahoCore.dll + CRT + KERNEL32.dll` and installs in a CLI / cook process
///       with no device at all.
#pragma once

#include <Core/Base/Fatal.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <Render/ShaderProgramDesc.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 0a) THE GENERATED SOURCE OF TRUTH of the six meadow parameter blocks (+ the ONE marker splice)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// A foliage parameter block used to be declared by hand in BOTH halves -- the C++ mirror struct below
// and the `layout(...)` declaration inside a `.glsl` -- plus a written-in byte count (`1408` / `80` / `64`
// / `32`, or `sizeof(...)`) in the module. Nothing compared them, so a field inserted in the middle of one
// copy shifted the other two silently: a frame block that is silently 16 B longer than the shader
// believes moves every blade in the meadow with no validation error pointing at it.
//
// The declarative `Private/Shaders/Blocks/<Name>.block` files are the ONE source of truth now:
// `maho_generate_ubo_layout(TARGET Foliage BLOCKS ...)` (cmake/MahoUboLayout.cmake) runs ONE std140 pass
// (std430 for the two SSBOs and the three push constants) at BUILD time and emits, into the build tree,
//
//   K<Prefix>BlockBytes       the whole block -- for a `pushconstant` block exactly the
//                             `VkPushConstantRange::size` / `IRHICommandList::PushConstants` SizeBytes; for
//                             an SSBO ending in a runtime-sized array, the fixed header size (the array
//                             itself is unbounded, so `FoliageBlades` reports 0)
//   K<Prefix>Offset_<Field>   per-field byte offset
//   K<Prefix>Span_<Field>     per-field byte span (0 for the runtime-sized array)
//   K<Prefix>Binding / Set    the `binding` / `set` a LITERAL declaration carries
//   K<Prefix>BlockGlsl        the GLSL declaration, every member carrying `layout(offset = N)`
//
// The `layout(offset = N)` of the GLSL text and the C++ constants below are the SAME arithmetic from the
// SAME process, so the CPU and the GPU halves cannot disagree about a byte; the `static_assert`s next to
// each mirror struct pin the compiler's own `offsetof` against them, which turns a reorder into a BUILD
// failure in every translation unit that includes this header -- instead of sliding blades at run time.
//
// The generated headers carry no `#include` of their own on purpose (a standard header pulled in inside
// `namespace Maho` would be namespace pollution), so the `<cstdint>` / `<cstddef>` above are what they
// need. They are reached through the build-side `GeneratedUboLayout/` directory that
// `maho_generate_ubo_layout` exports on `Foliage.Interfaces` -- exactly the mechanism the
// `Shaders/*.glsl.h` literals below already use.
//
// `FoliageDetail` is the plugin's ONE `Detail` namespace, not a new one: the CPU reference math in
// `Private/FoliageMath.h` opens the same namespace (that header includes THIS one first), so the
// generated offsets and the math helpers a test grades them with are named alike and live together.
namespace FoliageDetail
{
#include "FoliageFrame.generated.h"
#include "FoliageBlades.generated.h"
#include "FoliageArgs.generated.h"
#include "FoliageGeneratePush.generated.h"
#include "FoliageInteractionPush.generated.h"
#include "FoliageBladePush.generated.h"

/// @brief The ONE line a `.glsl` leaves where it used to declare a parameter block by hand.
///
/// A block declaration is not text that may be appended "somewhere convenient": the position it is
/// declared at is load-bearing (it must sit at FILE SCOPE, before every function that reads its
/// instance), so each `.glsl` keeps this marker at exactly the position its hand-written
/// `layout(...) <Block> { ... } <instance>;` used to occupy and the assembler splices the generated text
/// there.
inline constexpr std::string_view KUboBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief The macro `FoliageArgs.block` spells where a literal `binding` would be.
///
/// `FoliageArgs` is declared by TWO kernels at DIFFERENT Set 0 storage slots (slot 0 in
/// `Foliage.Interaction`, slot 1 in `Foliage.Generate`, after the blade list), so a literal would be wrong
/// in one of the two and a second `.block` would be the second source of truth this mechanism removes.
/// One declaration + one macro, defined by the assembler from the slot each kernel declares, keeps the
/// descriptor number derived (`KStorageBufferBindingBase + slot`) instead of copied.
inline constexpr std::string_view KFoliageArgsBindingMacro = "FOLIAGE_ARGS_BINDING";

/// @brief `FFoliageKernelBlock::ArgsStorageSlot` value meaning "this block spells a literal binding".
inline constexpr std::uint32_t KFoliageNoArgsSlot = 0xFFFFFFFFu;

/// @brief ONE generated block of a stage's marker sequence.
struct FFoliageKernelBlock
{
	/// @brief The generated `K<Prefix>BlockGlsl` -- the whole declaration, spliced verbatim.
	std::string_view Glsl = {};

	/// @brief The Set 0 STORAGE-BUFFER slot this block occupies in the pass, when its declaration names
	///        its binding through `KFoliageArgsBindingMacro`; `KFoliageNoArgsSlot` for a literal binding.
	///
	/// The slot is the very index `IRHICommandList::BindStorageBuffer` is called with, and the splice turns
	/// it into the GLSL binding through the RHI's own base (`KStorageBufferBindingBase`), so neither the
	/// shader text nor this table carries a Vulkan binding number.
	std::uint32_t ArgsStorageSlot = KFoliageNoArgsSlot;
};

/// @brief How many `KUboBlockMarker` occurrences `Source` carries.
///
/// `constexpr` on purpose: the marker count of an embedded stage is a BUILD-time fact, so the
/// `static_assert`s in `FoliageShaders.h` pin it instead of leaving it to a run-time scan.
[[nodiscard]] constexpr std::size_t CountUboBlockMarkers(std::string_view Source) noexcept
{
	std::size_t Count = 0u;
	for (std::size_t At = Source.find(KUboBlockMarker); At != std::string_view::npos;
		At = Source.find(KUboBlockMarker, At + KUboBlockMarker.size()))
	{
		++Count;
	}
	return Count;
}

/// @brief **DIAGNOSTIC-ONLY** -- Replaces a stage's `KUboBlockMarker` lines, in source order, with
///        generated declarations.
///
/// It is the marker splice the pre-F2 assembly used, kept BYTE FOR BYTE because it is now the ORACLE of
/// `Samples/Sandbox/Private/B4_FoliageTests.h`: every production entry point of this plugin appends
/// `BlockDeclaration` parts through `AssembleShaderProgram`, and this function is what those bytes are
/// reconciled against. It is called by `BuildFoliageGlslLegacy` and by nothing else -- there is no
/// production call site left, and no `Source.find("//@MAHO_UBO_BLOCK@")` in any path a frame runs.
///
/// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes it together with
/// them, at which point there is no text left to reconcile against.
///
/// One marker per parameter block the stage declares, and the i-th marker receives the i-th text. Both
/// directions of a mismatch are FATAL here, at source-assembly time: a marker left over means a `.glsl`
/// declares a block no builder splices, an exhausted list means a block declaration went missing from the
/// list -- in either case the shader would otherwise fail inside `glslang` with an error that reads like a
/// GLSL bug on the first frame that needs the stage.
///
/// A block whose `ArgsStorageSlot` is set additionally emits `#undef` / `#define
/// FOLIAGE_ARGS_BINDING <KStorageBufferBindingBase + slot>` right before its text: the preprocessor
/// expands each `binding = FOLIAGE_ARGS_BINDING` in textual order, so two kernels that occupy different
/// slots get their own number from ONE declaration.
///
/// @param Source the assembled GLSL, mutated in place.
/// @param Blocks the generated blocks of that stage, in marker order.
inline void SubstituteBlockMarkers(std::string& Source, std::span<const FFoliageKernelBlock> Blocks)
{
	std::string Replacement;
	for (const FFoliageKernelBlock& Block : Blocks)
	{
		const std::size_t At = Source.find(KUboBlockMarker);
		MAHO_CHECKF(At != std::string::npos,
			"a foliage stage declares MORE parameter blocks than its generated-block list has texts: a "
			"'.glsl' carries a '//@MAHO_UBO_BLOCK@' marker that no builder splices");
		if (At == std::string::npos)
		{
			return;
		}

		Replacement.clear();
		if (Block.ArgsStorageSlot != KFoliageNoArgsSlot)
		{
			Replacement.append("#undef ");
			Replacement.append(KFoliageArgsBindingMacro);
			Replacement.append("\n#define ");
			Replacement.append(KFoliageArgsBindingMacro);
			Replacement.append(" ");
			Replacement.append(std::to_string(KStorageBufferBindingBase + Block.ArgsStorageSlot));
			Replacement.append("\n");
		}
		Replacement.append(Block.Glsl.data(), Block.Glsl.size());
		Source.replace(At, KUboBlockMarker.size(), Replacement);
	}
	MAHO_CHECKF(Source.find(KUboBlockMarker) == std::string::npos,
		"a foliage stage carries MORE '//@MAHO_UBO_BLOCK@' markers than its generated-block list splices: "
		"every marker must be matched by exactly one generated text");
}

} // namespace FoliageDetail

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Frozen constants
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many density layers one meadow may stack (`3`: near / mid / far rings).
///
/// Three is the number that keeps the per-frame push-constant block one cache line per layer and the
/// generator's dispatch count at three, while still giving a 0..15 m / 15..45 m / 45..110 m ladder that
/// reads as continuous from a 1.7 m eye height.
inline constexpr std::uint32_t KFoliageMaxLayers = 3;

/// @brief How many dynamic interactors one frame may push into the bend field (`32`, the plan's number).
inline constexpr std::uint32_t KFoliageMaxInteractors = 32;

/// @brief The interaction field's edge length in texels (`128`, the plan's number).
inline constexpr std::uint32_t KFoliageInteractionResolution = 128;

/// @brief Bytes of one GPU blade record (`WorldPos(12) + Yaw/Scale(4) + RootTint(12) + BendFactor(4)`).
///
/// DEFINED further down this header, immediately after `FFoliageBladeGpu`: the number is
/// `sizeof(FFoliageBladeGpu)`, and a `sizeof` cannot be written here because the record is declared in
/// section 3. Keeping the definition beside the record is what makes the struct the ONLY spelling.
// (deliberately no constant here -- see `KFoliageBladeGpuBytes` below the struct)

/// @brief The six frustum planes every cull uses (`left, right, bottom, top, near, far`).
inline constexpr std::uint32_t KFoliageFrustumPlaneCount = 6;

/// @brief Rows of a blade strip minus one: four segments, so `h*h` reads as a real arc, not a hinge.
inline constexpr std::uint32_t KFoliageBladeSegments = 4;

/// @brief Vertices of the static blade strip (`(Segments + 1) * 2`).
inline constexpr std::uint32_t KFoliageBladeVertexCount = (KFoliageBladeSegments + 1u) * 2u;

/// @brief Indices of the static blade strip (`Segments * 6`).
inline constexpr std::uint32_t KFoliageBladeIndexCount = KFoliageBladeSegments * 6u;

/// @brief The world height a packed `Scale` byte pair maps to (`Scale = 0 .. KFoliageMaxBladeScale`).
inline constexpr float KFoliageMaxBladeScale = 4.0f;

/// @brief Hard ceiling on `MaxVisibleBlades` (`1 << 20` = a million blades = 32 MiB of records).
inline constexpr std::uint32_t KFoliageMaxBladeCapacity = 1u << 20;

/// @brief Bytes of the indirect argument buffer: ONE `FRHIDrawIndexedIndirectCommand`, `sizeof`.
///
/// The buffer holds exactly the one command the draw path reads (`List.DrawIndexedIndirect(IndirectArgs, 0,
/// 1)`), so its size IS the RHI struct -- the old `64` was a hand-written "command + slack" that no code
/// read: the upload copies `sizeof(FRHIDrawIndexedIndirectCommand)` bytes and the draw consumes one command.
/// The generated `FoliageArgs.block` declares the same five words, which is the GPU-side pin.
inline constexpr std::uint32_t KFoliageIndirectArgsBytes =
	static_cast<std::uint32_t>(sizeof(FRHIDrawIndexedIndirectCommand));
static_assert(KFoliageIndirectArgsBytes == FoliageDetail::KFoliageArgsBlockBytes,
	"the argument buffer's size must be EXACTLY the generated `FoliageArgs` block (one indexed-indirect "
	"command): a different stride would make the shader write a command the draw never reads");

/// @brief Rejection reasons a placement can report (the Sandbox grades each one by name).
enum class EFoliageReject : std::uint8_t
{
	None = 0,
	SteepSlope,   ///< `1 - Normal.y > SlopeThreshold`: a cliff face grows no grass.
	Underwater,   ///< `Height < WaterLevel + WaterClearance`: a lake bed grows no grass.
	DensityMask,  ///< the external density / ecology mask said no at this cell.
	OutsideRing,  ///< the cell is outside the layer's `[InnerRadius, OuterRadius]` annulus.
	DistanceFade, ///< the deterministic fade-out hash rejected this cell.
	Frustum,      ///< the blade's bounding sphere is outside one of the six planes.

	/// @brief The cell is outside the caller's terrain rectangle `[-WorldSizeX/2, +WorldSizeX/2] x
	///        [-WorldSizeZ/2, +WorldSizeZ/2]`.
	///
	/// APPENDED, so every existing value keeps its number. `SampleHeight` CLAMPS an out-of-range query to
	/// the edge texel, which is the right answer for a gameplay probe -- and a disaster for a meadow,
	/// because past the terrain's edge the clamped height is whatever the last row was, so a camera flying
	/// off the map keeps growing grass in mid-air / over a cliff face. This rejection is what confines the
	/// meadow to the ground that actually exists.
	OutsideWorld,
};

/// @brief Human-readable name of a rejection reason (diagnostics / test labels).
[[nodiscard]] constexpr const char* ToString(EFoliageReject Reason) noexcept
{
	switch (Reason)
	{
	case EFoliageReject::None:         return "None";
	case EFoliageReject::SteepSlope:   return "SteepSlope";
	case EFoliageReject::Underwater:   return "Underwater";
	case EFoliageReject::DensityMask:  return "DensityMask";
	case EFoliageReject::OutsideRing:  return "OutsideRing";
	case EFoliageReject::DistanceFade: return "DistanceFade";
	case EFoliageReject::Frustum:      return "Frustum";
	case EFoliageReject::OutsideWorld: return "OutsideWorld";
	}
	return "Unknown";
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The configuration block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One density layer: an annulus of cells around the camera at a fixed spacing.
///
/// The spacing ladder is what makes a meadow readable: a 0.25 m cell at the player's feet and a 2 m cell
/// at the horizon both resolve to roughly one blade per pixel, so the GPU spends its invocations where
/// the pixels are instead of on a uniform grid that is 100x too dense at 80 m and 10x too sparse at 2 m.
struct FFoliageLayer
{
	/// @brief Inner edge of the annulus (metres, measured from the camera in the XZ plane).
	float InnerRadius = 0.0f;

	/// @brief Outer edge of the annulus (metres). Cells beyond it are rejected.
	float OuterRadius = 40.0f;

	/// @brief Cell size (metres). One blade per cell at most.
	float Spacing = 0.25f;

	/// @brief Fraction of `OuterRadius` where the deterministic fade-out starts (`0..1`).
	float FadeStartRatio = 0.78f;

	/// @brief Multiplier on the external density mask for this layer (`0` disables the layer).
	float DensityScale = 1.0f;

	/// @brief Per-layer hash seed: two layers at the same cell coordinate must not jitter identically.
	std::uint32_t Seed = 1;
};

/// @brief The three default layers of the plan (`0..15 m @ 0.25`, `15..45 m @ 0.75`, `45..110 m @ 2.0`).
///
/// `sum(CountX * CountZ)` for this plan is ~156 000 cells at a 110 m horizon, i.e. the "million-blade"
/// regime once the density mask and the frustum cull have had their say -- and it is still zero bytes of
/// host-side blade storage.
[[nodiscard]] inline std::array<FFoliageLayer, KFoliageMaxLayers> MakeDefaultFoliageLayers() noexcept
{
	std::array<FFoliageLayer, KFoliageMaxLayers> Layers{};
	Layers[0] = FFoliageLayer{ 0.0f, 15.0f, 0.25f, 0.82f, 1.00f, 0x9E3779B9u };
	Layers[1] = FFoliageLayer{ 15.0f, 45.0f, 0.75f, 0.80f, 0.95f, 0x85EBCA6Bu };
	Layers[2] = FFoliageLayer{ 45.0f, 110.0f, 2.00f, 0.75f, 0.80f, 0xC2B2AE35u };
	return Layers;
}

/// @brief The multi-frequency wind: a travelling gust wave, a flutter octave and a lateral sway.
///
/// `GustFrequency` is in radians per metre along `Direction` (0.35 => an ~18 m wavelength, the "wheat
/// wave rolling over the hill" scale), and `GustSpeed` is in radians per second (1.15 => a crest crosses
/// a 10 m blade field in about nine seconds). The second octave (`0.37x` the phase, amplitude 0.40)
/// exists so the pattern never visibly repeats.
struct FFoliageWind
{
	/// @brief Travel direction in world XZ (normalised on use; a zero vector becomes `+X`).
	FVec2 Direction{ 0.82f, 0.57f };

	/// @brief Amplitude of the large gust wave at `h == 1` (metres of lateral bend).
	float GustAmplitude = 0.30f;

	/// @brief Spatial frequency of the gust wave (radians per metre).
	float GustFrequency = 0.35f;

	/// @brief Temporal frequency of the gust wave (radians per second).
	float GustSpeed = 1.15f;

	/// @brief Amplitude of the small flutter at `h == 1` (metres).
	float SwayAmplitude = 0.055f;

	/// @brief Spatial frequency of the lateral sway (radians per metre).
	float SwayFrequency = 0.90f;

	/// @brief Temporal frequency of the lateral sway (radians per second).
	float SwaySpeed = 3.10f;

	/// @brief How much of the bend is spent DROPPING the tip instead of pushing it (`0..1`).
	float Droop = 0.42f;
};

/// @brief The world-space interaction bend field.
///
/// `WorldSize` is the edge of the square the `Resolution x Resolution` field covers; the field follows the
/// camera but only in WHOLE TEXEL steps, which is why a footprint does not smear as the player walks.
struct FFoliageInteractionConfig
{
	/// @brief Edge length in texels (the plan fixes it at 128; the field is stored as `R16G16_SFloat`).
	std::uint32_t Resolution = KFoliageInteractionResolution;

	/// @brief World edge of the square the field covers (metres). 64 m at 128 texels = 0.5 m per texel.
	float WorldSize = 64.0f;

	/// @brief Elastic recovery rate (`exp(-dt * RecoverySpeed)` per frame).
	float RecoverySpeed = 3.5f;

	/// @brief Multiplier on every interactor's `Strength` before it lands in the field.
	float Strength = 1.0f;

	/// @brief Clamp on the stored bend magnitude (the direction is preserved, only the length is capped).
	float MaxBend = 1.0f;

	/// @brief When false the field is never written (the grass still draws, just without footprints).
	bool bEnabled = true;
};

/// @brief One dynamic interactor: a footstep, a galloping mount, a wind-ball skill.
///
/// 20 bytes of plain value math (`WorldPos(12) + Radius + Strength`), exactly the plan's shape, and mirrored
/// in the frame block as `(x, y, z, Radius)` + `(Strength, 0, 0, 0)` so the shader reads two `vec4`s.
struct FFoliageInteractor
{
	/// @brief World position of the thing pushing the grass.
	FVec3 WorldPos{ 0.0f, 0.0f, 0.0f };

	/// @brief Radius of influence (metres); a zero / negative radius is ignored.
	float Radius = 3.0f;

	/// @brief How hard it pushes (`1` == the field's own clamp, i.e. fully flattened).
	float Strength = 1.0f;
};

static_assert(sizeof(FFoliageInteractor) == 20u,
	"an interactor is the plan's {WorldPos, Radius, Strength} triple with no padding");

/// @brief Everything the meadow, the wind, the field and the two pipelines are configured with.
struct FFoliageConfig
{
	/// @brief The density ladder; only the first `LayerCount` entries are live.
	std::array<FFoliageLayer, KFoliageMaxLayers> Layers = MakeDefaultFoliageLayers();

	/// @brief Live layer count (clamped to `[1, KFoliageMaxLayers]`).
	std::uint32_t LayerCount = KFoliageMaxLayers;

	/// @brief Capacity of the compact blade buffer -- also the ceiling on the plan's total cell count.
	std::uint32_t MaxVisibleBlades = 65536u;

	/// @brief World extent of the caller's height map (metres); must match the texture it supplies.
	float WorldSizeX = 256.0f;
	float WorldSizeZ = 256.0f;

	/// @brief Edge length of the caller's height map (`uHeightmap`'s texels); one texel of it is the step
	///        the slope normal is taken with, on BOTH the GPU and the CPU fallback.
	std::uint32_t HeightmapResolution = 256u;

	/// @brief Blade height at `Scale == 1` (metres).
	float BladeHeight = 0.85f;

	/// @brief Blade width at the root (metres); the tip tapers to `1 - 0.7` of it.
	float BladeWidth = 0.075f;

	/// @brief Multiplier on the total bend (wind + field) before it is applied as `bend * h*h`.
	float BendStrength = 1.0f;

	/// @brief Exponent of the root -> tip colour ramp (`mix(Root, Tip, pow(h, TipSharpness))`).
	float TipSharpness = 1.5f;

	/// @brief Root colour of a blade (`RootTint`; blended towards the ground colour, see below).
	FVec3 RootTint{ 0.135f, 0.235f, 0.085f };

	/// @brief Tip colour of a blade.
	FVec3 TipTint{ 0.470f, 0.735f, 0.255f };

	/// @brief Colour of the transmitted (back-lit) light.
	FVec3 TranslucencyColor{ 0.560f, 0.800f, 0.300f };

	/// @brief Strength of the back-lit term (`0` disables it).
	float TranslucencyStrength = 0.85f;

	/// @brief Exponent of the back-lit lobe (`4` == the standard cheap subsurface falloff).
	float TranslucencyPower = 4.0f;

	/// @brief How much of the sampled GROUND colour reaches the blade root (`0` = pure tint, `1` = pure
	///        ground). This is the "grass is not a sticker" seam.
	float GroundColorBlend = 0.55f;

	/// @brief Tiling of the ground-colour sample (a 1.0 UV sample over `WorldSizeX/Z` == 1).
	float GroundColorUvScale = 1.0f;

	/// @brief `1 - Normal.y` above which a cell grows no grass (0.42 ~ 50 degrees).
	float SlopeThreshold = 0.42f;

	/// @brief World Y below which the ground counts as a lake bed (default: effectively disabled).
	float WaterLevel = -1000.0f;

	/// @brief Metres of clearance above `WaterLevel` a blade needs.
	float WaterClearance = 0.05f;

	/// @brief Global multiplier on the external density mask.
	float DensityScale = 1.0f;

	/// @brief Cell jitter as a fraction of the spacing (`0.45` = the classic blue-noise-ish lattice).
	float Jitter = 0.45f;

	/// @brief Per-cell scale range (multiplied by `BladeHeight`).
	float BladeScaleMin = 0.80f;
	float BladeScaleMax = 1.25f;

	/// @brief The rolling wind.
	FFoliageWind Wind{};

	/// @brief The interaction bend field.
	FFoliageInteractionConfig Interaction{};

	/// @brief Colour format the draw pipeline is built for (must match the consumer's target).
	ERHIFormat ColorFormat = ERHIFormat::R8G8B8A8_UNorm;

	/// @brief Depth format the draw pipeline is built for (`Reverse-Z`: near == 1.0, far == 0.0).
	ERHIFormat DepthFormat = ERHIFormat::D32_SFloat;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The GPU-facing value types (frozen layouts: static_assert'ed here AND mirrored in GLSL)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One compact GPU blade record (`32 B`, std430-safe as TWO `vec4` rows).
///
/// The layout is deliberately expressed as two 16-byte rows rather than a `vec3` + scalars: a `vec3`
/// inside an std430 STRUCT has 16-byte alignment, so a naive `{vec3, uint, vec3, float}` would be 48
/// bytes on the GPU and 32 in C++. `alignas(16)` plus "row 0 = position + packed yaw/scale, row 1 = tint +
/// bend" makes both sides agree field for field, and the shader decodes it as
/// `vec4 A = uBlades[Index * 2u]; vec4 B = uBlades[Index * 2u + 1u];`.
struct alignas(16) FFoliageBladeGpu
{
	/// @brief Root position in world space (the blade grows from here; `Y` is the terrain height).
	FVec3 WorldPos{ 0.0f, 0.0f, 0.0f };

	/// @brief `Yaw` (16 bits, `0..65535` == `0..2pi`) in the HIGH half, `Scale` in the LOW half.
	///
	/// Packing the pair into one 4-byte word is what buys the "32 bytes per blade" budget the plan asks
	/// for: `Scale` only needs `WorldHeight / 4 m` precision (6e-5), and `Yaw` only needs 1/65536 of a
	/// turn (0.0055 degrees), so neither loses anything a pixel could see.
	std::uint32_t PackedYawScale = 0u;

	/// @brief Per-blade colour multiplier (the hash tint), applied on top of `RootTint`.
	float TintR = 1.0f;
	float TintG = 1.0f;
	float TintB = 1.0f;

	/// @brief Per-blade wind phase offset (`0..1`), so a field of blades is not one rigid sheet.
	float BendFactor = 0.0f;
};

/// @brief Bytes of ONE `FFoliageBladeGpu` -- `sizeof`, so the record is the only spelling (32 B).
///
/// Declared HERE and not in the frozen-constants section on purpose: `sizeof` needs a complete type, and
/// keeping the constant beside the record is what stops the pair from drifting apart in an edit.
inline constexpr std::uint32_t KFoliageBladeGpuBytes =
	static_cast<std::uint32_t>(sizeof(FFoliageBladeGpu));
static_assert(KFoliageBladeGpuBytes == 32u,
	"the GPU blade record is exactly 32 bytes (two std430 vec4 rows)");
static_assert(KFoliageBladeGpuBytes == 8u * sizeof(std::uint32_t),
	"one blade is EIGHT `uint` words in the generated `FoliageBlades` block -- the record is two vec4 rows "
	"of integer words, never a float register round-trip");
static_assert(FoliageDetail::KFoliageBladesOffset_Blades == 0u
		&& FoliageDetail::KFoliageBladesSpan_Blades == 0u
		&& FoliageDetail::KFoliageBladesBlockBytes == 0u,
	"`FoliageBlades` is a runtime-sized array at byte 0: the block has no fixed header (`BlockBytes` 0) "
	"and the array itself is unbounded (`Span` 0 -- the bound is the bound buffer's size)");
static_assert(offsetof(FFoliageBladeGpu, WorldPos) == 0 && offsetof(FFoliageBladeGpu, PackedYawScale) == 12
		&& offsetof(FFoliageBladeGpu, TintR) == 16 && offsetof(FFoliageBladeGpu, BendFactor) == 28,
	"the GLSL decodes uBlades[i * 2] / uBlades[i * 2 + 1] at exactly these offsets");

/// @brief The `FoliageArgs` block (20 B) IS `FRHIDrawIndexedIndirectCommand`, field for field.
///
/// The module writes the block with a `memcpy` of that RHI struct, and the shader reads the SAME bytes
/// through the generated `layout(offset = N)` declaration -- so the two names must be pinned to the same
/// offsets, not merely "look alike".
static_assert(sizeof(FRHIDrawIndexedIndirectCommand) == FoliageDetail::KFoliageArgsBlockBytes,
	"the indirect-arguments block is exactly one `VkDrawIndexedIndirectCommand` (20 B)");
static_assert(offsetof(FRHIDrawIndexedIndirectCommand, IndexCount)
		== FoliageDetail::KFoliageArgsOffset_IndexCount
		&& offsetof(FRHIDrawIndexedIndirectCommand, InstanceCount)
		== FoliageDetail::KFoliageArgsOffset_InstanceCount
		&& offsetof(FRHIDrawIndexedIndirectCommand, FirstIndex)
		== FoliageDetail::KFoliageArgsOffset_FirstIndex
		&& offsetof(FRHIDrawIndexedIndirectCommand, VertexOffset)
		== FoliageDetail::KFoliageArgsOffset_VertexOffset
		&& offsetof(FRHIDrawIndexedIndirectCommand, FirstInstance)
		== FoliageDetail::KFoliageArgsOffset_FirstInstance,
	"every `FRHIDrawIndexedIndirectCommand` field must sit at the offset `FoliageArgs.block` generated");

/// @brief The whole per-frame block (std140-compatible, field for field, with the GLSL mirror).
///
/// Layout: one `mat4` (64) + fourteen `vec4` (224) + `vec4 FrustumPlanes[6]` (96) +
/// `vec4 InteractorPositions[32]` (512) + `vec4 InteractorStrengths[32]` (512) = 1408... see the
/// static_assert: the block is 1392 bytes because the interactor tables are the LAST two groups and the
/// header is 272 bytes.
struct FFoliageGpuFrame
{
	/// @brief The frame's Reverse-Z `ViewProj`.
	FMat4 ViewProj;

	/// @brief `xyz` == eye position, `w` == time in seconds.
	FVec4 CameraPosition{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `xyz` == unit vector TOWARDS the sun, `w` == sun intensity.
	FVec4 SunDirection{ 0.0f, 1.0f, 0.0f, 1.0f };

	/// @brief `x` / `y` == the height map's world extent, `z` / `w` == their reciprocals.
	FVec4 WorldParams{ 256.0f, 256.0f, 1.0f / 256.0f, 1.0f / 256.0f };

	/// @brief `x` / `y` == the interaction field's world centre, `z` == its edge, `w` == `1 / Resolution`.
	FVec4 FieldParams{ 0.0f, 0.0f, 64.0f, 1.0f / 128.0f };

	/// @brief `x` / `y` == the whole-texel scroll of this frame, `z` == `dt`, `w` == `RecoverySpeed`.
	FVec4 FieldScroll{ 0.0f, 0.0f, 0.0f, 3.5f };

	/// @brief `x` == blade height, `y` == blade width, `z` == tip exponent, `w` == field strength.
	FVec4 BladeParams{ 0.85f, 0.075f, 1.5f, 1.0f };

	/// @brief `x` == gust amplitude, `y` == gust frequency, `z` == gust speed, `w` == sway amplitude.
	FVec4 WindParams{ 0.30f, 0.35f, 1.15f, 0.055f };

	/// @brief `x` / `y` == wind direction, `z` == sway frequency, `w` == sway speed.
	FVec4 WindDirection{ 0.82f, 0.57f, 0.90f, 3.10f };

	/// @brief `rgb` == the root colour, `w` == translucency strength.
	FVec4 TintRoot{ 0.135f, 0.235f, 0.085f, 0.85f };

	/// @brief `rgb` == the tip colour, `w` == the tip droop.
	FVec4 TintTip{ 0.470f, 0.735f, 0.255f, 0.42f };

	/// @brief `rgb` == the back-lit (transmitted) colour, `w` == reserved.
	FVec4 Translucency{ 0.560f, 0.800f, 0.300f, 0.0f };

	/// @brief `x` == ground-colour blend, `y` == ground UV scale, `z` == translucency power,
	///        `w` == the field's bend clamp.
	FVec4 GroundBlend{ 0.55f, 1.0f, 4.0f, 1.0f };

	/// @brief `x` == live interactor count, `y` == the blade capacity, `z` == slope threshold,
	///        `w` == density scale.
	FVec4 Counts{ 0.0f, 65536.0f, 0.42f, 1.0f };

	/// @brief `x` == water level, `y` == water clearance, `z` == one height-map texel in metres,
	///        `w` == the bend multiplier.
	FVec4 TerrainParams{ -1000.0f, 0.05f, 1.0f, 1.0f };

	/// @brief The six frustum planes (`dot(normal, p) + d >= 0` == inside).
	std::array<FVec4, KFoliageFrustumPlaneCount> FrustumPlanes{};

	/// @brief Per interactor: `xyz` == world position, `w` == radius.
	std::array<FVec4, KFoliageMaxInteractors> InteractorPositions{};

	/// @brief Per interactor: `x` == strength (the rest is padding).
	std::array<FVec4, KFoliageMaxInteractors> InteractorStrengths{};
};

static_assert(sizeof(FFoliageGpuFrame) == FoliageDetail::KFoliageBlockBytes,
	"the foliage frame block must be the generated std140 size of `FoliageFrame.block` (1408 B)");
static_assert(offsetof(FFoliageGpuFrame, ViewProj) == FoliageDetail::KFoliageOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, CameraPosition) == FoliageDetail::KFoliageOffset_CameraPosition,
	"CameraPosition: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, SunDirection) == FoliageDetail::KFoliageOffset_SunDirection,
	"SunDirection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, WorldParams) == FoliageDetail::KFoliageOffset_WorldParams,
	"WorldParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, FieldParams) == FoliageDetail::KFoliageOffset_FieldParams,
	"FieldParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, FieldScroll) == FoliageDetail::KFoliageOffset_FieldScroll,
	"FieldScroll: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, BladeParams) == FoliageDetail::KFoliageOffset_BladeParams,
	"BladeParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, WindParams) == FoliageDetail::KFoliageOffset_WindParams,
	"WindParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, WindDirection) == FoliageDetail::KFoliageOffset_WindDirection,
	"WindDirection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, TintRoot) == FoliageDetail::KFoliageOffset_TintRoot,
	"TintRoot: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, TintTip) == FoliageDetail::KFoliageOffset_TintTip,
	"TintTip: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, Translucency) == FoliageDetail::KFoliageOffset_Translucency,
	"Translucency: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, GroundBlend) == FoliageDetail::KFoliageOffset_GroundBlend,
	"GroundBlend: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, Counts) == FoliageDetail::KFoliageOffset_Counts,
	"Counts: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, TerrainParams) == FoliageDetail::KFoliageOffset_TerrainParams,
	"TerrainParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, FrustumPlanes) == FoliageDetail::KFoliageOffset_FrustumPlanes,
	"FrustumPlanes: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, InteractorPositions)
		== FoliageDetail::KFoliageOffset_InteractorPositions,
	"InteractorPositions: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FFoliageGpuFrame, InteractorStrengths)
		== FoliageDetail::KFoliageOffset_InteractorStrengths,
	"InteractorStrengths: the C++ offsetof must equal the generated std140 offset");
static_assert(sizeof(FFoliageGpuFrame::FrustumPlanes) == FoliageDetail::KFoliageSpan_FrustumPlanes
		&& sizeof(FFoliageGpuFrame::InteractorPositions)
		== FoliageDetail::KFoliageSpan_InteractorPositions
		&& sizeof(FFoliageGpuFrame::InteractorStrengths)
		== FoliageDetail::KFoliageSpan_InteractorStrengths,
	"the three std140 arrays span exactly what the generated spans declare (96 / 512 / 512 B)");

/// @brief The 80 B push block `Foliage.Generate` reads (one dispatch per density layer).
///
/// Five std430 rows: `ivec4` + three `vec4` + `ivec4`. The capacity travels in the LAST row so the four
/// numeric rows above it are a single flat record a capture tool can read without decoding a bit field.
struct FFoliageGeneratePush
{
	/// @brief `x` == layer index, `y` / `z` == the grid's cell counts, `w` == the layer's hash seed.
	std::int32_t LayerIndex = 0;
	std::int32_t CountX = 0;
	std::int32_t CountZ = 0;
	std::uint32_t Seed = 0u;

	/// @brief `x` / `y` == the grid centre (the camera's XZ), `z` == the cell size, `w` == the jitter.
	float CenterX = 0.0f;
	float CenterZ = 0.0f;
	float Spacing = 0.25f;
	float Jitter = 0.45f;

	/// @brief `x` / `y` == the annulus, `z` / `w` == the fade-out window (metres).
	float InnerRadius = 0.0f;
	float OuterRadius = 40.0f;
	float FadeStart = 0.0f;
	float FadeEnd = 40.0f;

	/// @brief `x` == this layer's density multiplier, `y` / `z` == the per-cell scale range, `w` reserved.
	float LayerDensity = 1.0f;
	float BladeScaleMin = 0.80f;
	float BladeScaleMax = 1.25f;
	float Reserved0 = 0.0f;

	/// @brief `x` == the blade capacity (the plan guarantees it is never exceeded), the rest reserved.
	std::int32_t MaxBlades = 0;
	std::int32_t Reserved1 = 0;
	std::int32_t Reserved2 = 0;
	std::int32_t Reserved3 = 0;
};

// The C++ mirror stays FLAT (the module fills twenty scalars one by one) while the kernel reads five
// `ivec4` / `vec4` rows: `FoliageGeneratePush.block` owns the layout, and every scalar is pinned against
// the generated row offset, so "flat scalar N" and "row N / 4, component N % 4" are the SAME byte.
static_assert(sizeof(FFoliageGeneratePush) == FoliageDetail::KFoliageGeneratePushBlockBytes,
	"the generate push block must be the generated std430 range (80 B)");
static_assert(offsetof(FFoliageGeneratePush, LayerIndex) == FoliageDetail::KFoliageGeneratePushOffset_Layer
		&& offsetof(FFoliageGeneratePush, CountX) == FoliageDetail::KFoliageGeneratePushOffset_Layer + 4u
		&& offsetof(FFoliageGeneratePush, CountZ) == FoliageDetail::KFoliageGeneratePushOffset_Layer + 8u
		&& offsetof(FFoliageGeneratePush, Seed) == FoliageDetail::KFoliageGeneratePushOffset_Layer + 12u,
	"the four `uLayer` scalars must fill the generated ivec4 row");
static_assert(offsetof(FFoliageGeneratePush, CenterX) == FoliageDetail::KFoliageGeneratePushOffset_Grid
		&& offsetof(FFoliageGeneratePush, CenterZ) == FoliageDetail::KFoliageGeneratePushOffset_Grid + 4u
		&& offsetof(FFoliageGeneratePush, Spacing) == FoliageDetail::KFoliageGeneratePushOffset_Grid + 8u
		&& offsetof(FFoliageGeneratePush, Jitter) == FoliageDetail::KFoliageGeneratePushOffset_Grid + 12u,
	"the four `uGrid` scalars must fill the generated vec4 row");
static_assert(offsetof(FFoliageGeneratePush, InnerRadius) == FoliageDetail::KFoliageGeneratePushOffset_Ring
		&& offsetof(FFoliageGeneratePush, OuterRadius) == FoliageDetail::KFoliageGeneratePushOffset_Ring + 4u
		&& offsetof(FFoliageGeneratePush, FadeStart) == FoliageDetail::KFoliageGeneratePushOffset_Ring + 8u
		&& offsetof(FFoliageGeneratePush, FadeEnd) == FoliageDetail::KFoliageGeneratePushOffset_Ring + 12u,
	"the four `uRing` scalars must fill the generated vec4 row");
static_assert(offsetof(FFoliageGeneratePush, LayerDensity) == FoliageDetail::KFoliageGeneratePushOffset_Blade
		&& offsetof(FFoliageGeneratePush, BladeScaleMin)
		== FoliageDetail::KFoliageGeneratePushOffset_Blade + 4u
		&& offsetof(FFoliageGeneratePush, BladeScaleMax)
		== FoliageDetail::KFoliageGeneratePushOffset_Blade + 8u
		&& offsetof(FFoliageGeneratePush, Reserved0) == FoliageDetail::KFoliageGeneratePushOffset_Blade + 12u,
	"the four `uBlade` scalars must fill the generated vec4 row");
static_assert(offsetof(FFoliageGeneratePush, MaxBlades) == FoliageDetail::KFoliageGeneratePushOffset_Budget
		&& offsetof(FFoliageGeneratePush, Reserved1) == FoliageDetail::KFoliageGeneratePushOffset_Budget + 4u
		&& offsetof(FFoliageGeneratePush, Reserved2) == FoliageDetail::KFoliageGeneratePushOffset_Budget + 8u
		&& offsetof(FFoliageGeneratePush, Reserved3) == FoliageDetail::KFoliageGeneratePushOffset_Budget + 12u,
	"the four `uBudget` scalars must fill the generated ivec4 row (the capacity travels in the LAST row)");

/// @brief The 64 B push block `Foliage.Interaction` reads.
///
/// Every field is here (rather than in the frame block) because the whole pass is a pure function of
/// these scalars plus the previous field contents: a demo can therefore re-run twenty decay frames without
/// touching a uniform buffer.
struct FFoliageInteractionPush
{
	/// @brief `x` == field edge in texels, `y` == interactor count, `z` == "also reset the draw args".
	std::int32_t Resolution = static_cast<std::int32_t>(KFoliageInteractionResolution);
	std::int32_t InteractorCount = 0;
	std::int32_t ResetArgs = 1;
	std::int32_t Reserved0 = 0;

	/// @brief `x` == seconds since the last step, `y` == the elastic recovery rate,
	///        `z` == the field's world edge, `w` == the magnitude clamp.
	float DeltaSeconds = 0.0f;
	float RecoverySpeed = 3.5f;
	float FieldWorldSize = 64.0f;
	float MaxBend = 1.0f;

	/// @brief `x` / `y` == the snapped field centre, `z` / `w` == the whole-texel scroll.
	float CenterX = 0.0f;
	float CenterZ = 0.0f;
	float TexelOffsetX = 0.0f;
	float TexelOffsetZ = 0.0f;

	/// @brief `x` == the multiplier on every interactor's strength, the rest reserved.
	float Strength = 1.0f;
	float Reserved1 = 0.0f;
	float Reserved2 = 0.0f;
	float Reserved3 = 0.0f;
};

static_assert(sizeof(FFoliageInteractionPush) == FoliageDetail::KFoliageInteractionPushBlockBytes,
	"the interaction push block must be the generated std430 range (64 B)");
static_assert(offsetof(FFoliageInteractionPush, Resolution)
		== FoliageDetail::KFoliageInteractionPushOffset_State
		&& offsetof(FFoliageInteractionPush, InteractorCount)
		== FoliageDetail::KFoliageInteractionPushOffset_State + 4u
		&& offsetof(FFoliageInteractionPush, ResetArgs)
		== FoliageDetail::KFoliageInteractionPushOffset_State + 8u
		&& offsetof(FFoliageInteractionPush, Reserved0)
		== FoliageDetail::KFoliageInteractionPushOffset_State + 12u,
	"the four `uState` scalars must fill the generated ivec4 row");
static_assert(offsetof(FFoliageInteractionPush, DeltaSeconds)
		== FoliageDetail::KFoliageInteractionPushOffset_Step
		&& offsetof(FFoliageInteractionPush, RecoverySpeed)
		== FoliageDetail::KFoliageInteractionPushOffset_Step + 4u
		&& offsetof(FFoliageInteractionPush, FieldWorldSize)
		== FoliageDetail::KFoliageInteractionPushOffset_Step + 8u
		&& offsetof(FFoliageInteractionPush, MaxBend)
		== FoliageDetail::KFoliageInteractionPushOffset_Step + 12u,
	"the four `uStep` scalars must fill the generated vec4 row");
static_assert(offsetof(FFoliageInteractionPush, CenterX) == FoliageDetail::KFoliageInteractionPushOffset_Grid
		&& offsetof(FFoliageInteractionPush, CenterZ)
		== FoliageDetail::KFoliageInteractionPushOffset_Grid + 4u
		&& offsetof(FFoliageInteractionPush, TexelOffsetX)
		== FoliageDetail::KFoliageInteractionPushOffset_Grid + 8u
		&& offsetof(FFoliageInteractionPush, TexelOffsetZ)
		== FoliageDetail::KFoliageInteractionPushOffset_Grid + 12u,
	"the four `uGrid` scalars must fill the generated vec4 row");
static_assert(offsetof(FFoliageInteractionPush, Strength) == FoliageDetail::KFoliageInteractionPushOffset_Misc
		&& offsetof(FFoliageInteractionPush, Reserved1)
		== FoliageDetail::KFoliageInteractionPushOffset_Misc + 4u
		&& offsetof(FFoliageInteractionPush, Reserved2)
		== FoliageDetail::KFoliageInteractionPushOffset_Misc + 8u
		&& offsetof(FFoliageInteractionPush, Reserved3)
		== FoliageDetail::KFoliageInteractionPushOffset_Misc + 12u,
	"the four `uMisc` scalars must fill the generated vec4 row");

/// @brief The 32 B push block the blade draw stages read (`Foliage.Blades` / `Foliage.Blades+Ground`).
///
/// WHY A PUSH BLOCK AND NOT MORE FRAME-BLOCK FIELDS: `FFoliageGpuFrame` is a FROZEN 1408-byte ABI (a
/// `static_assert` in `Samples/Sandbox` pins it, and every already-compiled consumer copies it verbatim), so
/// the two ambient quantities live where a per-pass property belongs instead of silently re-cutting that
/// block. They are caller-authored VALUES, not engine constants -- see `FFoliageDrawDesc::SkyIrradiance` /
/// `GroundAlbedo`.
struct FFoliageBladePush
{
	/// @brief `rgb` == the sky's irradiance on an up-facing horizontal surface; `w` unused (std140 row).
	FVec4 SkyIrradiance{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `x` == the ground's diffuse albedo (the bounce term); `y` / `z` / `w` unused.
	FVec4 GroundParams{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FFoliageBladePush) == FoliageDetail::KFoliageBladePushBlockBytes,
	"the blade push block must be the generated std430 range (32 B)");
static_assert(offsetof(FFoliageBladePush, SkyIrradiance) == FoliageDetail::KFoliageBladePushOffset_SkyIrradiance,
	"SkyIrradiance: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FFoliageBladePush, GroundParams) == FoliageDetail::KFoliageBladePushOffset_GroundParams,
	"GroundParams: the C++ offsetof must equal the generated std430 offset (the second 16-byte row)");

/// @brief One resolved layer: the configuration turned into a concrete grid the GPU can dispatch.
struct FFoliageLayerPlan
{
	/// @brief Index of the source layer.
	std::uint32_t Layer = 0;

	/// @brief Grid centre in world XZ (the camera position).
	float CenterX = 0.0f;
	float CenterZ = 0.0f;

	/// @brief Cell size in metres.
	float Spacing = 0.25f;

	/// @brief Cells per axis (a centred square grid).
	std::uint32_t CountX = 0;
	std::uint32_t CountZ = 0;

	/// @brief The annulus this layer keeps.
	float InnerRadius = 0.0f;
	float OuterRadius = 0.0f;

	/// @brief The fade-out window in metres.
	float FadeStart = 0.0f;
	float FadeEnd = 0.0f;

	/// @brief This layer's density multiplier.
	float DensityScale = 1.0f;

	/// @brief This layer's hash seed.
	std::uint32_t Seed = 0;
};

/// @brief Live counters; every field is an observable a regression can assert on.
struct FFoliageStats
{
	/// @brief `RecordFoliagePass` calls that reached the draw.
	std::uint64_t FoliagePasses = 0;

	/// @brief `Foliage.Interaction` dispatches recorded.
	std::uint64_t InteractionPasses = 0;

	/// @brief `Foliage.Generate` dispatches recorded (one per live layer per frame).
	std::uint64_t GeneratePasses = 0;

	/// @brief `DrawIndexedIndirect` calls issued (HighEnd).
	std::uint64_t IndirectDraws = 0;

	/// @brief `DrawIndexed` calls issued by a CPU fallback. Always `0` on the GPU-only baseline; the field
	///        is kept so a consumer that inspects the stats does not have to special-case its absence.
	std::uint64_t CpuDraws = 0;

	/// @brief Blades a CPU fallback placed on the last frame (always `0`).
	std::uint32_t CpuGeneratedBlades = 0;

	/// @brief Blades the CPU CROSS-CHECK plan placed when `bCpuPlanCrossCheck` was set.
	std::uint32_t CpuPlannedBlades = 0;

	/// @brief Capacity of the compact blade buffer.
	std::uint32_t MaxVisibleBlades = 0;

	/// @brief `sum(CountX * CountZ)` over the live layers (`Stats::TotalCells <= MaxVisibleBlades`).
	std::uint32_t TotalCells = 0;

	/// @brief Live interactors the last interaction pass consumed.
	std::uint32_t InteractorsApplied = 0;

	/// @brief `true` == the GPU compute generator is the authority; `false` == the CPU fallback is.
	bool bGpuGeneration = false;

	/// @brief `true` == the interaction field is written by a compute pass into the `R16G16_SFloat` RT.
	bool bGpuInteraction = false;

	/// @brief `Initialize` calls that produced a live GPU half.
	std::uint64_t GpuInitializations = 0;

	// ── Stage 3A counters (appended: every pre-existing field keeps its offset) ────────────────────

	/// @brief Passes recorded through the `Plugins/Rendering/Material` route (live PSO + bound instance).
	std::uint64_t MaterialPasses = 0;

	/// @brief Passes that ASKED for the material route and fell back to the native draw.
	std::uint64_t MaterialFallbacks = 0;

	/// @brief `true` == the last material PSO resolution succeeded (mirrors `IsUsingMaterialPipeline`).
	bool bUsingMaterialPipeline = false;

	// ── R0 counter (appended: every pre-existing field keeps its offset) ─────────────────────────

	/// @brief Material-route passes recorded with NO sun light (`SunColor` black or `SunIntensity <= 0`).
	///
	/// Such a pass is still recorded and shades at zero. That is the honest degradation: the light is the
	/// CALLER's data, and this counter is where "the caller forgot it" becomes observable. The alternative --
	/// substituting a plugin-local intensity / tint -- is the fallback this field replaces, and it made the
	/// material path disagree with the native path about how bright the same sun is.
	std::uint64_t MaterialMissingLightPasses = 0;
};

/// @brief How many blades the plan can present (`sum` of the layers' cells, bounded by the capacity).
[[nodiscard]] inline std::uint32_t FoliageTotalCells(
	std::span<const FFoliageLayerPlan> Plans) noexcept
{
	std::uint64_t Total = 0;
	for (const FFoliageLayerPlan& Plan : Plans)
	{
		Total += static_cast<std::uint64_t>(Plan.CountX) * static_cast<std::uint64_t>(Plan.CountZ);
	}
	return static_cast<std::uint32_t>((Total > 0xFFFFFFFFull) ? 0xFFFFFFFFull : Total);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Pure CPU reference helpers (the SAME expression tree as the GLSL -- the Sandbox grades them)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `x - floor(x)`: the GLSL `fract`, identical for negative inputs.
[[nodiscard]] inline float FoliageFract(float Value) noexcept
{
	return Value - std::floor(Value);
}

/// @brief A deterministic, `sin`-free 3D -> 3D hash (Dave Hoskins' `hash33`, float only).
///
/// `sin` is deliberately avoided: a GPU's `sin` is a hardware approximation whose last bits differ
/// between vendors, so a hashed placement built on it would not be reproducible across machines. Every
/// operation below is `fract` / `+` / `*`, which IEEE-754 pins exactly on both sides of the DLL boundary.
[[nodiscard]] inline FVec3 FoliageHash3(FVec3 P) noexcept
{
	const float X = FoliageFract(P.X * 0.1031f);
	const float Y = FoliageFract(P.Y * 0.1030f);
	const float Z = FoliageFract(P.Z * 0.0973f);
	const float D = X * (Y + 33.33f) + Y * (Z + 33.33f) + Z * (X + 33.33f);
	const float Hx = X + D;
	const float Hy = Y + D;
	const float Hz = Z + D;
	return FVec3{ FoliageFract((Hx + Hy) * Hz), FoliageFract((Hx + Hz) * Hy),
		FoliageFract((Hy + Hz) * Hx) };
}

/// @brief Packs `(Yaw, Scale)` into the blade record's 4-byte word (see `FFoliageBladeGpu`).
[[nodiscard]] inline std::uint32_t FoliagePackYawScale(float YawRadians, float HeightScale) noexcept
{
	const float Turn = (2.0f * KPi);
	float Yaw01 = FoliageFract(YawRadians / Turn);
	if (!(Yaw01 >= 0.0f) || !(Yaw01 < 1.0f))
	{
		Yaw01 = 0.0f;
	}
	const float Scale01 = (HeightScale > 0.0f)
		? ((HeightScale < KFoliageMaxBladeScale) ? (HeightScale / KFoliageMaxBladeScale) : 1.0f)
		: 0.0f;
	const std::uint32_t YawBits = static_cast<std::uint32_t>(Yaw01 * 65535.0f + 0.5f);
	const std::uint32_t ScaleBits = static_cast<std::uint32_t>(Scale01 * 65535.0f + 0.5f);
	return (YawBits << 16) | (ScaleBits & 0xFFFFu);
}

/// @brief The yaw a packed word carries, in radians (`0 .. 2pi`).
[[nodiscard]] inline float FoliageUnpackYaw(std::uint32_t Packed) noexcept
{
	return (static_cast<float>((Packed >> 16) & 0xFFFFu) / 65535.0f) * (2.0f * KPi);
}

/// @brief The height scale a packed word carries (`0 .. KFoliageMaxBladeScale`).
[[nodiscard]] inline float FoliageUnpackScale(std::uint32_t Packed) noexcept
{
	return (static_cast<float>(Packed & 0xFFFFu) / 65535.0f) * KFoliageMaxBladeScale;
}

/// @brief `1 - Normal.y`: the slope measure the cull compares against `SlopeThreshold`.
[[nodiscard]] inline float FoliageSlopeFromNormal(FVec3 Normal) noexcept
{
	const float LengthSq = Normal.LengthSq();
	if (!(LengthSq > 1.0e-12f))
	{
		return 1.0f; // a degenerate normal is treated as a wall: a NaN must not grow grass
	}
	const float Inv = 1.0f / std::sqrt(LengthSq);
	return 1.0f - (Normal.Y * Inv);
}

/// @brief The travelling gust wave + flutter + lateral sway, scaled by `h * h`.
///
/// The exact arithmetic both sides run (`d` = wind direction, `p` = its perpendicular,
/// `f` = `dot(d, xz) * GustFrequency - Time * GustSpeed`):
/// @code
///   gust  = 0.5 + 0.5*sin(f)
///   oct   = 0.5 + 0.5*sin(f * 0.37 + 1.7)      // the second octave, so the pattern never repeats
///   gust *= 0.60 + 0.40*oct
///   sway  = 0.5 + 0.5*sin(dot(p, xz) * SwayFrequency + Time * SwaySpeed)
///   A     = GustAmplitude*gust + SwayAmplitude*sway
///   bend  = vec2(d.x*A + p.x*0.35*SwayAmplitude*sway, -A*Droop) scaled, and finally multiplied by h*h
/// @endcode
/// The `h * h` multiply is the LAST operation, which is what makes `h == 0` exactly zero and
/// `h == 0.5` exactly a quarter of `h == 1`.
[[nodiscard]] inline FVec3 FoliageWindBendCpu(FVec2 WorldXZ, float HeightFraction, float TimeSeconds,
	FVec2 Direction, float GustAmplitude, float GustFrequency, float GustSpeed, float SwayAmplitude,
	float SwayFrequency, float SwaySpeed, float Droop) noexcept
{
	FVec2 Dir = Direction;
	const float DirectionLengthSq = Dir.X * Dir.X + Dir.Y * Dir.Y;
	if (!(DirectionLengthSq > 1.0e-12f))
	{
		Dir = FVec2{ 1.0f, 0.0f };
	}
	else
	{
		const float Inv = 1.0f / std::sqrt(DirectionLengthSq);
		Dir = FVec2{ Dir.X * Inv, Dir.Y * Inv };
	}
	const FVec2 Perp{ -Dir.Y, Dir.X };

	const float Phase = (Dir.X * WorldXZ.X + Dir.Y * WorldXZ.Y) * GustFrequency - TimeSeconds * GustSpeed;
	float       Gust = 0.5f + 0.5f * std::sin(Phase);
	const float Octave = 0.5f + 0.5f * std::sin(Phase * 0.37f + 1.7f);
	Gust *= 0.60f + 0.40f * Octave;

	const float SwayPhase =
		(Perp.X * WorldXZ.X + Perp.Y * WorldXZ.Y) * SwayFrequency + TimeSeconds * SwaySpeed;
	const float Sway = 0.5f + 0.5f * std::sin(SwayPhase);

	const float Amplitude = GustAmplitude * Gust + SwayAmplitude * Sway;
	const float Lateral = 0.35f * SwayAmplitude * Sway;

	const float H2 = HeightFraction * HeightFraction;
	return FVec3{ (Dir.X * Amplitude + Perp.X * Lateral) * H2, (-Amplitude * Droop) * H2,
		(Dir.Y * Amplitude + Perp.Y * Lateral) * H2 };
}

/// @brief `FoliageWindBendCpu` with the wind taken from a configuration block.
[[nodiscard]] inline FVec3 FoliageWindBendCpu(FVec2 WorldXZ, float HeightFraction, float TimeSeconds,
	const FFoliageWind& Wind) noexcept
{
	return FoliageWindBendCpu(WorldXZ, HeightFraction, TimeSeconds, Wind.Direction, Wind.GustAmplitude,
		Wind.GustFrequency, Wind.GustSpeed, Wind.SwayAmplitude, Wind.SwayFrequency, Wind.SwaySpeed,
		Wind.Droop);
}

/// @brief Sphere vs the six planes: `false` as soon as one plane puts the sphere entirely outside.
[[nodiscard]] inline bool FoliageSphereInFrustum(std::span<const FVec4> Planes, FVec3 Center,
	float Radius) noexcept
{
	if (Planes.size() < KFoliageFrustumPlaneCount)
	{
		return true; // no frustum supplied == cull nothing, rather than cull everything
	}
	for (std::uint32_t Index = 0; Index < KFoliageFrustumPlaneCount; ++Index)
	{
		const FVec4& Plane = Planes[Index];
		const float Distance = Plane.X * Center.X + Plane.Y * Center.Y + Plane.Z * Center.Z + Plane.W;
		if (Distance < -Radius)
		{
			return false;
		}
	}
	return true;
}

/// @brief Extracts the six frustum planes of a `ViewProj` matrix as `(normal.xyz, d)`.
///
/// Inside test: `dot(normal, Point) + d >= 0`. Order: left, right, bottom, top, near, far -- matching the
/// `Reverse-Z` clip volume (`0 <= z_clip <= w`, so the NEAR plane is `z_clip >= 0`).
inline void FoliageExtractFrustumPlanes(const FMat4& ViewProj, std::span<FVec4> OutPlanes) noexcept
{
	if (OutPlanes.size() < KFoliageFrustumPlaneCount)
	{
		return;
	}
	const auto Row = [&ViewProj](int Index) noexcept
	{
		return FVec4{ ViewProj.At(0, Index), ViewProj.At(1, Index), ViewProj.At(2, Index),
			ViewProj.At(3, Index) };
	};

	const FVec4 R0 = Row(0);
	const FVec4 R1 = Row(1);
	const FVec4 R2 = Row(2);
	const FVec4 R3 = Row(3);

	OutPlanes[0] = FVec4{ R0.X + R3.X, R0.Y + R3.Y, R0.Z + R3.Z, R0.W + R3.W }; // left  ( x >= -w )
	OutPlanes[1] = FVec4{ R3.X - R0.X, R3.Y - R0.Y, R3.Z - R0.Z, R3.W - R0.W }; // right ( x <=  w )
	OutPlanes[2] = FVec4{ R1.X + R3.X, R1.Y + R3.Y, R1.Z + R3.Z, R1.W + R3.W }; // bottom( y >= -w )
	OutPlanes[3] = FVec4{ R3.X - R1.X, R3.Y - R1.Y, R3.Z - R1.Z, R3.W - R1.W }; // top   ( y <=  w )
	OutPlanes[4] = FVec4{ R2.X, R2.Y, R2.Z, R2.W };                            // near  ( z >=  0 )
	OutPlanes[5] = FVec4{ R3.X - R2.X, R3.Y - R2.Y, R3.Z - R2.Z, R3.W - R2.W }; // far   ( z <=  w )

	for (std::uint32_t Index = 0; Index < KFoliageFrustumPlaneCount; ++Index)
	{
		FVec4&      Plane = OutPlanes[Index];
		const float Length = std::sqrt(Plane.X * Plane.X + Plane.Y * Plane.Y + Plane.Z * Plane.Z);
		if (Length > 1.0e-6f)
		{
			const float Inv = 1.0f / Length;
			Plane.X *= Inv;
			Plane.Y *= Inv;
			Plane.Z *= Inv;
			Plane.W *= Inv;
		}
	}
}

/// @brief What the caller's height map / density mask / analytic probe says about one cell.
struct FFoliagePlacementInput
{
	/// @brief Terrain height at the JITTERED cell position (metres).
	float Height = 0.0f;

	/// @brief Terrain normal at the jittered position (normalised on use).
	FVec3 Normal{ 0.0f, 1.0f, 0.0f };

	/// @brief External density / ecology mask at the jittered position (`0..1`).
	float Density = 1.0f;
};

/// @brief What `FoliageEvaluateBladePlacementCpu` answers for one grid cell.
struct FFoliageBladeCpu
{
	/// @brief The compact GPU record this cell produces (valid only when `bValid`).
	FFoliageBladeGpu Blade{};

	/// @brief The jittered world position (always filled, even when rejected: diagnostics).
	FVec3 WorldPosition{ 0.0f, 0.0f, 0.0f };

	/// @brief `true` when the cell produced a blade.
	bool bValid = false;

	/// @brief Why it did not, when `bValid == false`.
	EFoliageReject Reject = EFoliageReject::None;
};

/// @brief The integer WORLD lattice cell one grid cell of a layer maps to.
///
/// `X` / `Z` are GLOBAL integers (not the layer-local `0 .. Count-1` thread index), which is the whole
/// anchor: `floor(center / spacing)` changes only when the eye crosses a whole cell, so the world lattice
/// a camera sees is a STABLE set of world points, and a blade's jitter / yaw / scale / tint (which are all
/// hashed from these integers) can never slide or pop as the camera moves.
struct FFoliageWorldCell
{
	std::int32_t X = 0;
	std::int32_t Z = 0;
};

/// @brief The world lattice cell of grid cell `(CellX, CellZ)` of a plan centred on `Center`.
///
/// `CenterCell = floor(Center / Spacing)`, `WorldCell = CenterCell + Cell - Count / 2`. Both the CPU kernel
/// and the `Foliage.Generate` kernel evaluate exactly this (`FoliageWorldCellOf` in `KFoliageGlsl`), so a
/// cell has ONE world identity no matter which side of the DLL boundary computes it.
[[nodiscard]] inline FFoliageWorldCell FoliageWorldCellOf(FVec2 Center, std::uint32_t CellX,
	std::uint32_t CellZ, std::uint32_t CountX, std::uint32_t CountZ, float Spacing) noexcept
{
	const float SafeSpacing = (Spacing > 0.0f) ? Spacing : 0.25f;
	const std::int32_t CenterCellX = static_cast<std::int32_t>(std::floor(Center.X / SafeSpacing));
	const std::int32_t CenterCellZ = static_cast<std::int32_t>(std::floor(Center.Y / SafeSpacing));
	FFoliageWorldCell World{};
	World.X = CenterCellX + static_cast<std::int32_t>(CellX)
		- static_cast<std::int32_t>(((CountX > 0u) ? CountX : 1u) / 2u);
	World.Z = CenterCellZ + static_cast<std::int32_t>(CellZ)
		- static_cast<std::int32_t>(((CountZ > 0u) ? CountZ : 1u) / 2u);
	return World;
}

/// @brief The hash input of a world cell: `(worldX, worldZ, seed & 0xFFFF)`, the SAME triple the GLSL hashes.
///
/// Hashing the WORLD cell (never the local thread index) is what makes every blade's jitter, yaw, scale,
/// tint and density decision a pure function of world position -- i.e. what pins a blade to the ground.
[[nodiscard]] inline FVec3 FoliageCellSeed(FFoliageWorldCell World, std::uint32_t Seed) noexcept
{
	return FVec3{ static_cast<float>(World.X), static_cast<float>(World.Z),
		static_cast<float>(Seed & 0xFFFFu) };
}

/// @brief The WORLD position of one cell's lattice centre: `(WorldCell + 0.5) * Spacing`.
///
/// Both the CPU kernel and `Foliage.Generate` evaluate exactly this, so a cell has ONE world position no
/// matter which side of the DLL boundary computes it. It depends on the camera only through the whole-cell
/// snap of `FoliageWorldCellOf`: a 0.13 m step of the eye moves NO blade unless it crosses a cell edge,
/// and when it does the grid shifts by exactly one whole cell (a blade never slides part of the way).
[[nodiscard]] inline FVec2 FoliageCellCenter(FVec2 Center, std::uint32_t CellX, std::uint32_t CellZ,
	std::uint32_t CountX, std::uint32_t CountZ, float Spacing) noexcept
{
	const float SafeSpacing = (Spacing > 0.0f) ? Spacing : 0.0f;
	const FFoliageWorldCell World = FoliageWorldCellOf(Center, CellX, CellZ, CountX, CountZ, Spacing);
	return FVec2{ (static_cast<float>(World.X) + 0.5f) * SafeSpacing,
		(static_cast<float>(World.Z) + 0.5f) * SafeSpacing };
}

/// @brief `true` when `WorldXZ` is inside the caller's terrain rectangle (`Config.WorldSizeX / Z`).
///
/// The GLSL mirror is `FoliageInsideWorldExtent` in `KFoliageGlsl`. A NON-POSITIVE extent disables the test
/// (a caller that never published a world size keeps the old, unbounded meadow), and the boundary itself is
/// INCLUSIVE, so a blade exactly on the edge still grows.
[[nodiscard]] inline bool FoliageInsideWorldRect(const FFoliageConfig& Config, float WorldX,
	float WorldZ) noexcept
{
	const float HalfX = Config.WorldSizeX * 0.5f;
	const float HalfZ = Config.WorldSizeZ * 0.5f;
	if (!(HalfX > 0.0f) || !(HalfZ > 0.0f))
	{
		return true;
	}
	return (WorldX >= -HalfX) && (WorldX <= HalfX) && (WorldZ >= -HalfZ) && (WorldZ <= HalfZ);
}

/// @brief The shared placement kernel: jitter, ring test, slope / water / density filters, fade, frustum.
///
/// This is the CPU half of `Foliage.Generate`, and it runs the identical arithmetic:
/// @code
///   worldCell = floor(Center / Spacing) + cell - Count / 2      // the camera positions the WINDOW only
///   cellWorld = (worldCell + 0.5) * Spacing                     // ... the blade lives at a WORLD point
///   jitter    = (hash3(worldCell, seed).xy - 0.5) * 2 * Jitter * Spacing
///   reject if  |cellWorld - Center| outside [Inner, Outer]
///   reject if  1 - Normal.y > SlopeThreshold              (a cliff)
///   reject if  Height < WaterLevel + WaterClearance        (a lake bed)
///   reject if  hash3(worldCell + k2, seed + k3).x > Density * DensityScale
///   reject if  hash3(worldCell + k4, seed + k5).y > fade        (the distance fade)
///   reject if  !FoliageSphereInFrustum(root, 0.5 * height * scale)
///   keep:      yaw = hash.z * 2pi, scale = lerp(Min, Max, hash2.y), tint from hash2.z
/// @endcode
/// Every hash above takes the WORLD cell, never the layer-local index, which is exactly why the meadow is
/// anchored: the camera only decides which window of the world lattice is drawn, never where a blade is.
/// @param Config The meadow configuration.
/// @param Plan The resolved layer this cell belongs to.
/// @param CellX / CellZ The cell coordinate inside the layer's square grid.
/// @param Input The height / normal / density the caller sampled AT the jittered position.
/// @param FrustumPlanes The six planes (an empty span culls nothing).
/// @param CameraXZ The camera's world XZ (the ring / fade centre; it is NOT the lattice origin).
[[nodiscard]] inline FFoliageBladeCpu FoliageEvaluateBladePlacementCpu(const FFoliageConfig& Config,
	const FFoliageLayerPlan& Plan, std::uint32_t CellX, std::uint32_t CellZ,
	const FFoliagePlacementInput& Input, std::span<const FVec4> FrustumPlanes, FVec2 CameraXZ) noexcept
{
	FFoliageBladeCpu Out{};
	Out.Reject = EFoliageReject::None;

	const float Spacing = (Plan.Spacing > 0.0f) ? Plan.Spacing : 0.25f;
	const float Jitter = (Config.Jitter > 0.0f) ? ((Config.Jitter < 1.0f) ? Config.Jitter : 1.0f) : 0.0f;

	const FVec2 PlanCenter{ Plan.CenterX, Plan.CenterZ };
	const FFoliageWorldCell World = FoliageWorldCellOf(PlanCenter, CellX, CellZ, Plan.CountX,
		Plan.CountZ, Spacing);
	const FVec3 Cell = FoliageCellSeed(World, Plan.Seed);

	// The un-jittered lattice point of this cell (its centre), then the deterministic jitter.
	const FVec2 Lattice = FoliageCellCenter(PlanCenter, CellX, CellZ, Plan.CountX, Plan.CountZ, Spacing);

	const FVec3 JitterHash = FoliageHash3(Cell);
	const float WorldX = Lattice.X + (JitterHash.X - 0.5f) * 2.0f * Jitter * Spacing;
	const float WorldZ = Lattice.Y + (JitterHash.Y - 0.5f) * 2.0f * Jitter * Spacing;
	Out.WorldPosition = FVec3{ WorldX, Input.Height, WorldZ };

	const float DeltaX = WorldX - CameraXZ.X;
	const float DeltaZ = WorldZ - CameraXZ.Y;
	const float Distance = std::sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);
	if (Distance < Plan.InnerRadius || Distance > Plan.OuterRadius)
	{
		Out.Reject = EFoliageReject::OutsideRing;
		return Out;
	}

	// The terrain rectangle. `SampleHeight` clamps an out-of-range query to the edge texel (the right answer
	// for a gameplay probe, a disaster for a meadow): past the map's edge that clamped height makes the
	// lattice look like continuous ground, so a camera flying beyond `+-WorldSize/2` kept growing grass in
	// mid-air and over the cliff that ends the world. This is the rejection that confines the meadow to the
	// ground that actually exists -- it runs BEFORE the slope test because the clamped height there is
	// meaningless, so reporting a slope would be inventing a reason.
	if (!FoliageInsideWorldRect(Config, WorldX, WorldZ))
	{
		Out.Reject = EFoliageReject::OutsideWorld;
		return Out;
	}

	if (FoliageSlopeFromNormal(Input.Normal) > Config.SlopeThreshold)
	{
		Out.Reject = EFoliageReject::SteepSlope;
		return Out;
	}
	if (Input.Height < Config.WaterLevel + Config.WaterClearance)
	{
		Out.Reject = EFoliageReject::Underwater;
		return Out;
	}

	// The density / ecology mask: a per-cell hash compares against the sampled weight so a mask with a
	// soft edge thins out gradually instead of terminating in a hard line.
	const FVec3 DensityHash = FoliageHash3(FVec3{ Cell.X + 17.3f, Cell.Y - 9.1f, Cell.Z + 71.7f });
	const float Density = (Input.Density > 0.0f) ? ((Input.Density < 1.0f) ? Input.Density : 1.0f) : 0.0f;
	const float DensityWeight = Density * Plan.DensityScale * Config.DensityScale;
	if (DensityHash.X > DensityWeight)
	{
		Out.Reject = EFoliageReject::DensityMask;
		return Out;
	}

	// The distance fade: probability 1 inside `FadeStart`, falling linearly to 0 at `FadeEnd`.
	float Fade = 1.0f;
	const float FadeRange = Plan.FadeEnd - Plan.FadeStart;
	if (FadeRange > 1.0e-4f)
	{
		const float Raw = (Distance - Plan.FadeStart) / FadeRange;
		Fade = 1.0f - ((Raw > 0.0f) ? ((Raw < 1.0f) ? Raw : 1.0f) : 0.0f);
	}
	if (DensityHash.Y > Fade)
	{
		Out.Reject = EFoliageReject::DistanceFade;
		return Out;
	}

	const float ScaleSpan = (Config.BladeScaleMax > Config.BladeScaleMin)
		? (Config.BladeScaleMax - Config.BladeScaleMin)
		: 0.0f;
	const float Scale = Config.BladeScaleMin + ScaleSpan * DensityHash.Z;
	const float Height = Config.BladeHeight * Scale;
	const float Yaw = DensityHash.Y * (2.0f * KPi);

	// The bounding sphere: the root pushed half a blade up, with a radius that covers the bend too.
	const FVec3 Center{ WorldX, Input.Height + Height * 0.5f, WorldZ };
	const float Radius = Height * 0.75f + Config.BladeWidth;
	if (!FoliageSphereInFrustum(FrustumPlanes, Center, Radius))
	{
		Out.Reject = EFoliageReject::Frustum;
		return Out;
	}

	// The hash tint: a +-18 % per-blade colour variation, which is what stops a meadow reading as a
	// single flat green sheet at a distance.
	const float TintSpan = 0.18f;
	const float TintScale = 1.0f + (DensityHash.Z - 0.5f) * 2.0f * TintSpan;

	Out.Blade.WorldPos = FVec3{ WorldX, Input.Height, WorldZ };
	Out.Blade.PackedYawScale = FoliagePackYawScale(Yaw, Scale);
	Out.Blade.TintR = TintScale;
	Out.Blade.TintG = 1.0f + (DensityHash.X - 0.5f) * 2.0f * (TintSpan * 0.75f);
	Out.Blade.TintB = 1.0f - (DensityHash.Z - 0.5f) * 2.0f * (TintSpan * 0.55f);
	Out.Blade.BendFactor = DensityHash.X;
	Out.bValid = true;
	return Out;
}

/// @brief The interaction field's bookkeeping: the resolution, the world edge and the SNAPPED centre.
struct FFoliageInteractionState
{
	/// @brief Edge length in texels.
	std::uint32_t Resolution = KFoliageInteractionResolution;

	/// @brief World edge of the square the field covers (metres).
	float WorldSize = 64.0f;

	/// @brief The SNAPPED centre the current field contents belong to.
	FVec2 Center{ 0.0f, 0.0f };

	/// @brief The integer texel index of the grid's lower corner (`Center` follows from it).
	std::int32_t OriginX = 0;
	std::int32_t OriginZ = 0;
};

/// @brief Snaps a target centre onto the field's whole-texel lattice and returns the state for it.
///
/// Snapping is the whole "scrolls with the world" argument: every texel keeps a fixed world position
/// until the camera has moved a whole texel, so a footprint written at world `p` keeps sitting at `p`
/// across thousands of frames instead of being resampled (and blurred) every frame.
///
/// `OriginX` is the GLOBAL texel index of the square's lower-left corner, and texel `i` covers the world
/// interval `[i * Texel, (i + 1) * Texel)` -- which is why the centre is `(Origin + Resolution / 2) *
/// Texel` and why a re-projection is an integer index difference.
[[nodiscard]] inline FFoliageInteractionState FoliageSnapInteractionState(FVec2 TargetCenter,
	float WorldSize, std::uint32_t Resolution) noexcept
{
	FFoliageInteractionState State{};
	State.Resolution = (Resolution > 0u) ? Resolution : KFoliageInteractionResolution;
	State.WorldSize = (WorldSize > 0.01f) ? WorldSize : 64.0f;

	const float Texel = State.WorldSize / static_cast<float>(State.Resolution);
	const float Half = static_cast<float>(State.Resolution) * 0.5f;
	const float OriginXf = std::floor(TargetCenter.X / Texel - Half);
	const float OriginZf = std::floor(TargetCenter.Y / Texel - Half);
	State.OriginX = static_cast<std::int32_t>(OriginXf);
	State.OriginZ = static_cast<std::int32_t>(OriginZf);
	State.Center = FVec2{ (OriginXf + Half) * Texel, (OriginZf + Half) * Texel };
	return State;
}

/// @brief Zeroes a field (`Resolution * Resolution` `FVec2`s).
inline void FoliageResetInteractionField(std::span<FVec2> Field) noexcept
{
	for (FVec2& Value : Field)
	{
		Value = FVec2{ 0.0f, 0.0f };
	}
}

/// @brief One elastic step of the interaction field, in place, re-projecting it by a whole-texel scroll.
///
/// The exact arithmetic `Foliage.Interaction` runs, per texel:
/// @code
///   prev = Field[(x + offsetX, y + offsetZ)]          // 0 outside the previous square
///   bend = prev * exp(-dt * RecoverySpeed)
///   for each interactor: bend += radialPush(texelWorld, interactor)
///   Field[x, y] = clampLength(bend, MaxBend)
/// @endcode
/// The offset is `newOrigin - previousOrigin` in TEXELS, i.e. exactly the amount the square moved.
/// @return `false` when the spans disagree with the state (nothing is written).
[[nodiscard]] inline bool FoliageStepInteractionFieldCpu(std::span<FVec2> InOutField,
	FFoliageInteractionState& InOutState, FVec2 TargetCenter, float DeltaSeconds,
	const FFoliageInteractionConfig& Config, std::span<const FFoliageInteractor> Interactors) noexcept
{
	const std::uint32_t Resolution =
		(InOutState.Resolution > 0u) ? InOutState.Resolution : KFoliageInteractionResolution;
	if (InOutField.size() < static_cast<std::size_t>(Resolution) * Resolution)
	{
		return false;
	}

	// The previous square, so the texeel scroll can be expressed as an integer re-projection.
	const std::int32_t PreviousOriginX = InOutState.OriginX;
	const std::int32_t PreviousOriginZ = InOutState.OriginZ;
	const FFoliageInteractionState Next = FoliageSnapInteractionState(TargetCenter,
		(InOutState.WorldSize > 0.01f) ? InOutState.WorldSize : Config.WorldSize, Resolution);
	const std::int32_t OffsetX = Next.OriginX - PreviousOriginX;
	const std::int32_t OffsetZ = Next.OriginZ - PreviousOriginZ;

	const float Texel = Next.WorldSize / static_cast<float>(Resolution);
	const float Decay = std::exp(-((DeltaSeconds > 0.0f) ? DeltaSeconds : 0.0f)
		* ((Config.RecoverySpeed > 0.0f) ? Config.RecoverySpeed : 0.0f));
	const float MaxBend = (Config.MaxBend > 0.0f) ? Config.MaxBend : 1.0f;
	const float Strength = (Config.Strength > 0.0f) ? Config.Strength : 0.0f;

	const std::size_t Res = static_cast<std::size_t>(Resolution);
	const float       Resf = static_cast<float>(Resolution);

	// The in-place update is a shift: texel `(x, y)` reads `(x + o, y + o)` (a fixed WORLD point sits at a
	// SMALLER local index once the square has moved towards it). Scanning AWAY from the source means the
	// source is only ever read BEFORE the destination that would overwrite it -- which is why this needs no
	// 128 KB scratch buffer and no second pass.
	for (std::uint32_t Row = 0; Row < Resolution; ++Row)
	{
		const std::uint32_t Y = (OffsetZ < 0) ? (Resolution - 1u - Row) : Row;
		for (std::uint32_t Column = 0; Column < Resolution; ++Column)
		{
			const std::uint32_t X = (OffsetX < 0) ? (Resolution - 1u - Column) : Column;

			const std::int32_t SourceX = static_cast<std::int32_t>(X) + OffsetX;
			const std::int32_t SourceZ = static_cast<std::int32_t>(Y) + OffsetZ;
			FVec2 Bend{ 0.0f, 0.0f };
			if (SourceX >= 0 && SourceZ >= 0 && SourceX < static_cast<std::int32_t>(Resolution)
				&& SourceZ < static_cast<std::int32_t>(Resolution))
			{
				const FVec2 Previous = InOutField[static_cast<std::size_t>(SourceZ) * Res
					+ static_cast<std::size_t>(SourceX)];
				Bend = FVec2{ Previous.X * Decay, Previous.Y * Decay };
			}

			// The texel's own world position (the snapped centre plus its lattice offset).
			const float WorldX = Next.Center.X
				+ (static_cast<float>(X) + 0.5f - Resf * 0.5f) * Texel;
			const float WorldZ = Next.Center.Y
				+ (static_cast<float>(Y) + 0.5f - Resf * 0.5f) * Texel;

			for (const FFoliageInteractor& Interactor : Interactors)
			{
				if (!(Interactor.Radius > 1.0e-4f) || !(Interactor.Strength > 0.0f))
				{
					continue;
				}
				const float DeltaX = WorldX - Interactor.WorldPos.X;
				const float DeltaZ = WorldZ - Interactor.WorldPos.Z;
				const float Distance = std::sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);
				if (!(Distance < Interactor.Radius))
				{
					continue;
				}
				// `smoothstep(0, Radius, d)` inverted: 1 at the centre, 0 exactly at the rim.
				const float T = Distance / Interactor.Radius;
				const float Smooth = T * T * (3.0f - 2.0f * T);
				const float Weight = (1.0f - Smooth) * Interactor.Strength;
				const float Inv = (Distance > 1.0e-4f) ? (1.0f / Distance) : 0.0f;
				const float DirX = (Distance > 1.0e-4f) ? (DeltaX * Inv) : 1.0f;
				const float DirZ = (Distance > 1.0e-4f) ? (DeltaZ * Inv) : 0.0f;
				Bend.X += DirX * Weight;
				Bend.Y += DirZ * Weight;
			}

			Bend = FVec2{ Bend.X * Strength, Bend.Y * Strength };
			const float Length = std::sqrt(Bend.X * Bend.X + Bend.Y * Bend.Y);
			if (Length > MaxBend && Length > 1.0e-6f)
			{
				const float Scale = MaxBend / Length;
				Bend = FVec2{ Bend.X * Scale, Bend.Y * Scale };
			}
			InOutField[static_cast<std::size_t>(Y) * Res + static_cast<std::size_t>(X)] = Bend;
		}
	}

	InOutState.Resolution = Resolution;
	InOutState.WorldSize = Next.WorldSize;
	InOutState.Center = Next.Center;
	InOutState.OriginX = Next.OriginX;
	InOutState.OriginZ = Next.OriginZ;
	return true;
}

/// @brief Bilinear sample of the interaction field at a world XZ (the arithmetic the vertex stage runs).
///
/// Outside the square the value is `0`, exactly like the `ClampToBorder`-style behaviour the shader
/// emulates by clamping the uv and zeroing a sample whose uv left `[0, 1]`.
[[nodiscard]] inline FVec2 FoliageSampleBendFieldCpu(std::span<const FVec2> Field,
	const FFoliageInteractionState& State, FVec2 WorldXZ) noexcept
{
	const std::uint32_t Resolution = (State.Resolution > 0u) ? State.Resolution : 1u;
	if (Field.size() < static_cast<std::size_t>(Resolution) * Resolution)
	{
		return FVec2{ 0.0f, 0.0f };
	}
	const float Half = State.WorldSize * 0.5f;
	const float U = ((WorldXZ.X - State.Center.X) + Half) / State.WorldSize;
	const float V = ((WorldXZ.Y - State.Center.Y) + Half) / State.WorldSize;
	if (!(U >= 0.0f) || !(U <= 1.0f) || !(V >= 0.0f) || !(V <= 1.0f))
	{
		return FVec2{ 0.0f, 0.0f };
	}
	const float Res = static_cast<float>(Resolution);
	const float X = U * Res - 0.5f;
	const float Y = V * Res - 0.5f;
	const float X0 = std::floor(X);
	const float Y0 = std::floor(Y);
	const float Fx = X - X0;
	const float Fy = Y - Y0;

	const auto Fetch = [&Field, Resolution](std::int32_t Ix, std::int32_t Iy) noexcept
	{
		const std::int32_t Max = static_cast<std::int32_t>(Resolution) - 1;
		const std::int32_t Cx = (Ix < 0) ? 0 : ((Ix > Max) ? Max : Ix);
		const std::int32_t Cy = (Iy < 0) ? 0 : ((Iy > Max) ? Max : Iy);
		return Field[static_cast<std::size_t>(Cy) * Resolution + static_cast<std::size_t>(Cx)];
	};

	const std::int32_t Ix0 = static_cast<std::int32_t>(X0);
	const std::int32_t Iy0 = static_cast<std::int32_t>(Y0);
	const FVec2 A = Fetch(Ix0, Iy0);
	const FVec2 B = Fetch(Ix0 + 1, Iy0);
	const FVec2 C = Fetch(Ix0, Iy0 + 1);
	const FVec2 D = Fetch(Ix0 + 1, Iy0 + 1);
	const FVec2 Top{ A.X + (B.X - A.X) * Fx, A.Y + (B.Y - A.Y) * Fx };
	const FVec2 Bottom{ C.X + (D.X - C.X) * Fx, C.Y + (D.Y - C.Y) * Fx };
	return FVec2{ Top.X + (Bottom.X - Top.X) * Fy, Top.Y + (Bottom.Y - Top.Y) * Fy };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The GPU pass description
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One frame of the meadow: the simulation inputs, the external textures and the draw targets.
///
/// Every external texture is a PLAIN HANDLE: the mechanism knows nothing about who produced the height
/// map, the density mask or the ground colour. The caller owns their states on entry (`ShaderRead`) and
/// their barriers; the meadow only writes its own attachment pair.
struct FFoliageDrawDesc
{
	/// @brief The frame's Reverse-Z `ViewProj` (also the source of the six cull planes).
	FMat4 ViewProj;

	/// @brief Eye position in world space (the density grids are centred on its XZ).
	FVec3 CameraPos{ 0.0f, 0.0f, 0.0f };

	/// @brief Unit vector TOWARDS the sun.
	FVec3 SunDirection{ 0.35f, 0.80f, 0.25f };

	/// @brief Sun radiance multiplier of the diffuse / back-lit terms.
	float SunIntensity = 3.0f;

	/// @brief The irradiance the SKY delivers to an UP-facing horizontal surface: the ambient source.
	///
	/// A real radiometric quantity a project derives from its own physical sky (Atmosphere's `SkyViewLut`
	/// integrated over the upper hemisphere, `E_sky = integral(L_sky * cos(theta) dOmega)`), passed in as a
	/// VALUE so this plugin never names the sky producer. It is the ONLY ambient term the blade shading uses:
	/// `Albedo * SkyIrradiance * (1 + N.y) / 2` plus the ground bounce below replaces the retired
	/// `0.45 + 0.55 * NdotL + 0.20 * max(-N.y, 0)` and `0.30 + sun * 0.35` gains, which were four
	/// plugin-local constants standing in for light that nothing was computing.
	///
	/// @note `{0, 0, 0}` is the honest default: no sky producer installed means no ambient light, which is a
	///       CORRECT degradation rather than a fallback. A caller that wants ambient installs the producer
	///       and passes its irradiance.
	FVec3 SkyIrradiance{ 0.0f, 0.0f, 0.0f };

	/// @brief Diffuse albedo of the ground the meadow stands on (the bounce term's albedo, `0..1`).
	///
	/// The ground receives `SkyIrradiance` and reflects `GroundAlbedo * SkyIrradiance` into the lower
	/// hemisphere, which is the physically correct bounce for a surface with no GI probe. `0` is the honest
	/// default: with no caller-supplied albedo there is no bounce.
	float GroundAlbedo = 0.0f;

	/// @brief Animation time in seconds (the wind phase).
	float TimeSeconds = 0.0f;

	/// @brief Seconds since the previous interaction step (`exp(-dt * RecoverySpeed)`).
	float DeltaSeconds = 0.0f;

	/// @brief The colour target the meadow is written into.
	FRHITextureHandle ColorTarget{};

	/// @brief The meadow's Reverse-Z depth target.
	FRHITextureHandle DepthTarget{};

	/// @brief Render area of the pass.
	FRHIExtent2D Extent{ 0, 0 };

	/// @brief Colour the target is cleared to (`Reverse-Z` depth is always cleared to `ClearDepth`).
	FRHIClearColor ClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

	/// @brief Reverse-Z clear: `0.0` == the far plane.
	float ClearDepth = 0.0f;

	bool bClearColor = true;
	bool bClearDepth = true;

	/// @brief The caller's height map (`R32_SFloat`, `ShaderRead`): the root height AND the slope normal.
	FRHITextureHandle HeightmapTexture{};

	/// @brief The caller's density / ecology mask (`R8_UNorm`, `ShaderRead`; the red channel is used).
	FRHITextureHandle DensityMaskTexture{};

	/// @brief OPTIONAL external ground colour (`R8G8B8A8_UNorm`: a terrain colour map or an RVT atlas).
	///
	/// Its presence selects the `+Ground` pipeline variant; the blade root mixes towards it, which is the
	/// whole "the grass belongs to this soil" seam.
	FRHITextureHandle GroundColorTexture{};

	/// @brief The dynamic interactors of this frame (at most `KFoliageMaxInteractors` are consumed).
	std::span<const FFoliageInteractor> Interactors{};

	/// @brief Asks the module to ALSO place the meadow on the CPU and publish `Stats::CpuPlannedBlades`.
	///
	/// A GPU-vs-CPU cross-check: the two generators share the hash, the filters and the packing, so the
	/// counts must agree to within a few cells (float bilinear sampling can flip a borderline slope).
	bool bCpuPlanCrossCheck = false;

	/// @brief State the colour target is in on entry.
	ERHITextureState ColorCurrentState = ERHITextureState::Undefined;

	/// @brief State the depth target is in on entry.
	ERHITextureState DepthCurrentState = ERHITextureState::Undefined;

	/// @brief Culls back faces (`false` == both sides: a blade seen from behind must not vanish).
	bool bCullBackFaces = false;

	// ── APPENDED ABI (Stage 3A): the `Plugins/Rendering/Material` frame-slot selector ─────────────────────────

	/// @brief Which frame slot of the Material service's `MaterialParamSSBO` ring a material draw reads.
	///
	/// Ignored entirely unless a material instance is bound; the native scatter + wind draw reads no
	/// material parameter at all, so the default `0` is byte-for-byte the pre-existing behaviour.
	std::size_t MaterialFrameSlot = 0;

	// ── APPENDED ABI (R0): the sun's COLOUR, the material route's `SunColorLinear` ──────────────────

	/// @brief Linear HDR sun colour the `Plugins/Rendering/Material` route publishes (`FMaterialLightContext`).
	///
	/// The split against `SunIntensity` is UE's own: a directional light is a colour times an intensity, and
	/// the generated material shaders shade with
	/// `Light.ColorLinear = SunColorLinear.rgb * SunDirectionIntensity.w`
	/// (`Plugins/Rendering/Material/Private/MaterialGlslEmitter.cpp:700`). So this field is NOT a second source of
	/// truth for the sun's magnitude -- `SunIntensity` is that -- it is the chromaticity (and any per-channel
	/// irradiance balance) the caller authored.
	///
	/// The native scatter + wind draw never reads it: its own frame block carries the irradiance directly, so
	/// a frame that binds no material instance is byte-for-byte unaffected. `{0, 0, 0}` is the honest
	/// default: a caller that supplies no sun colour gets a material-shaded meadow with NO sun, and the pass
	/// is counted in `FFoliageStats::MaterialMissingLightPasses` instead of borrowing a plugin-local tint.
	FVec3 SunColor{ 0.0f, 0.0f, 0.0f };
};

/// @brief The caller's CPU copy of the height field, used by the offline CPU reference plan.
///
/// The GPU path never needs it -- the height map arrives as a texture handle. The CPU reference kernel,
/// however, has to SAMPLE the same field to be a usable oracle, and a `R32_SFloat` texture cannot be read
/// back through `IRHI::ReadbackTexture` (which is deliberately limited to the four RGBA8 formats). Handing
/// the reference kernel the host-side copy the caller already owns is therefore the only honest way to
/// cross-check the GPU result against a CPU run of the same meadow.
struct FFoliageCpuTerrainSource
{
	/// @brief `Resolution * Resolution` heights, row-major (Z rows of X texels), in metres.
	std::span<const float> Heightmap{};

	/// @brief `Resolution * Resolution` density samples (`R8`); empty == "fully dense everywhere".
	std::span<const std::uint8_t> DensityMask{};

	/// @brief Edge length of both arrays in texels.
	std::uint32_t Resolution = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5b) The `Plugins/Rendering/Material` bridge: a PACKED 4-BYTE instance id, zero new header dependency
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Same argument as `Terrain/ITerrain.h`: this header must stay include-able by a consumer that never sees
// `Material/MaterialTypes.h`, so the material instance travels as the two numbers a
// `FMaterialInstanceHandle` carries -- `{Index, Generation}` -- packed into one `uint32`:
//
//     id = (Generation << 16) | (Index & 0xFFFF)          Generation == 0  <=>  unbound

/// @brief How many low bits of a packed foliage material id carry the instance index (`16`).
inline constexpr std::uint32_t KFoliageMaterialInstanceIndexBits = 16u;

/// @brief The index field mask of a packed foliage material id (`0xFFFF`).
inline constexpr std::uint32_t KFoliageMaterialIndexMask = 0xFFFFu;

/// @brief The value that means "no material is bound": the native scatter + wind draw keeps rendering.
inline constexpr std::uint32_t KFoliageNoMaterialInstance = 0u;

/// @brief Packs an `{Index, Generation}` pair (a `FMaterialInstanceHandle`'s two fields) into one id.
[[nodiscard]] constexpr std::uint32_t MakeFoliageMaterialInstanceId(std::uint32_t Index,
	std::uint32_t Generation) noexcept
{
	return ((Generation & KFoliageMaterialIndexMask) << KFoliageMaterialInstanceIndexBits)
		| (Index & KFoliageMaterialIndexMask);
}

/// @brief The instance index of a packed id.
[[nodiscard]] constexpr std::uint32_t FoliageMaterialInstanceIndex(std::uint32_t Id) noexcept
{
	return Id & KFoliageMaterialIndexMask;
}

/// @brief The generation of a packed id (`0` == unbound).
[[nodiscard]] constexpr std::uint32_t FoliageMaterialInstanceGeneration(std::uint32_t Id) noexcept
{
	return (Id >> KFoliageMaterialInstanceIndexBits) & KFoliageMaterialIndexMask;
}

/// @brief `true` when the id names a live binding (its generation is non-zero).
[[nodiscard]] constexpr bool IsFoliageMaterialInstanceIdBound(std::uint32_t Id) noexcept
{
	return FoliageMaterialInstanceGeneration(Id) != 0u;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5c) Per-instance LOD (LOD0 / LOD1 / octahedral Impostor / Culled) + PivotPainter two-level wind
//     (W3.3 / M35: a scatter layer becomes a REAL tree line, not a field of identical cards)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Why this exists, in one paragraph: the meadow above is a GPU grass sea and has no per-instance
// identity, but a FOREST does. Every scattered tree / rock / arch needs its own answer to three
// questions, and each answer must be a pure function of the instance and the camera so two runs agree:
//
//   1. **Which of the four states is this instance in?** `EFoliageLodLevelType` is that four-way answer.
//      The ladder is DISTANCE driven (`Lod0MaxDistance` / `Lod1MaxDistance` / `ImpostorMaxDistance`)
//      with an optional screen-coverage PROMOTION (a 12 m tree keeps LOD0 further out than a 0.4 m
//      shrub, because the pixels say so) and a per-archetype HARD cull distance.
//   2. **If it is inside a transition band, which pixels survive?** The dither: `Fade01` rises linearly
//      across the band and is compared against a per-instance hash threshold, so a fraction
//      `1 - Fade01` of the instances is kept -- the UE 5.6 "dithered LOD transition" that turns a hard
//      pop into noise the TAA eats.
//   3. **Where does its geometry actually go?** That is the PivotPainter wind: a LEVEL 1 trunk term
//      (low-frequency, whole-tree lateral sway + droop) and a LEVEL 2 branch term (high-frequency
//      rotation of every vertex around its own LOCAL PIVOT). The vertex's `PivotDepth` says which level
//      it belongs to, and the per-vertex `PivotPhase` keeps two branches of one tree out of lockstep.
//
// The math is deliberately the same shape as the meadow wind in section 4: a `h * h` weight applied LAST,
// so `h == 0` is exact zero -- the root of a tree never slides along the ground, which is the one artefact
// a vegetation system is judged by.

/// @brief The four states one foliage INSTANCE can be in for a frame (the LOD ladder's answer).
///
/// The ordinals are FROZEN: they are written into per-instance GPU buffers and read by the vertex /
/// impostor stages, so `Lod0 == 0` through `Culled == 3` is part of the ABI.
enum class EFoliageLodLevelType : std::uint8_t
{
	Lod0     = 0, ///< The full mesh: what the player walks past.
	Lod1     = 1, ///< The simplified mesh (roughly half the triangles, same silhouette).
	Impostor = 2, ///< The octahedral billboard proxy (one textured quad out of an atlas).
	Culled   = 3, ///< Not drawn at all (beyond the per-archetype cull distance).
};

/// @brief Human-readable name of an LOD level (diagnostics / test labels).
[[nodiscard]] constexpr const char* ToString(EFoliageLodLevelType Level) noexcept
{
	switch (Level)
	{
	case EFoliageLodLevelType::Lod0:     return "Lod0";
	case EFoliageLodLevelType::Lod1:     return "Lod1";
	case EFoliageLodLevelType::Impostor: return "Impostor";
	case EFoliageLodLevelType::Culled:   return "Culled";
	}
	return "Unknown";
}

/// @brief How many states the ladder has (`Lod0`, `Lod1`, `Impostor`, `Culled`).
inline constexpr std::uint32_t KFoliageLodLevelCount = 4;

/// @brief How many archetype-specific cull distances one `FFoliageLodConfig` can hold (trees / rocks /
///        arches / towers / four game-specific extras; `0` in a slot means "inherit").
inline constexpr std::uint32_t KFoliageLodMaxArchetypes = 8;

/// @brief Impostor atlas resolution, in frames per side (`8` => a 64-tile octahedral atlas).
///
/// 8x8 is a sane default for a merged impostor atlas: the octahedral map is NOT uniform, so a tile near
/// the sphere's poles covers ~11 degrees while one on the octahedron's diagonal edge covers ~29 degrees --
/// still inside the range where a billboard's silhouette reads as geometry rather than as a card, and the
/// acceptance suite pins both the tile round-trip and the angular error.
inline constexpr std::uint32_t KFoliageImpostorFramesPerAxis = 8;

/// @brief Clamps `V` into `[0, 1]` (a NaN becomes `0`, so a hostile configuration cannot poison a
///        comparison).
[[nodiscard]] inline float FoliageSaturate(float V) noexcept
{
	if (!(V > 0.0f))
	{
		return 0.0f;
	}
	return (V < 1.0f) ? V : 1.0f;
}

/// @brief The GLSL `smoothstep`: `0` below `Edge0`, `1` above `Edge1`, the Hermite blend between.
[[nodiscard]] inline float FoliageSmoothStep(float Edge0, float Edge1, float Value) noexcept
{
	if (!(Edge1 > Edge0))
	{
		return (Value >= Edge1) ? 1.0f : 0.0f;
	}
	const float T = FoliageSaturate((Value - Edge0) / (Edge1 - Edge0));
	return T * T * (3.0f - 2.0f * T);
}

/// @brief The per-instance LOD ladder: distance thresholds, dither bands and the per-type cull.
///
/// Every distance is measured to the instance's ORIGIN in world space (not to its bounding sphere), so
/// the ladder is independent of the asset: a tree that leans does not change level as it sways.
struct FFoliageLodConfig
{
	/// @brief Distance (metres) up to which `Lod0` is drawn. `0` collapses LOD0 away entirely.
	float Lod0MaxDistance = 35.0f;

	/// @brief Distance up to which `Lod1` is drawn; anything beyond it is an impostor.
	float Lod1MaxDistance = 95.0f;

	/// @brief Distance up to which the octahedral impostor is drawn (the fallback cull distance).
	float ImpostorMaxDistance = 240.0f;

	/// @brief Fraction of `Lod0MaxDistance` where the dither band into `Lod1` starts (`0.05 .. 1`).
	float Lod0FadeStartRatio = 0.82f;

	/// @brief Fraction of `Lod1MaxDistance` where the dither band into the impostor starts.
	float Lod1FadeStartRatio = 0.80f;

	/// @brief Fraction of an instance's cull distance where the dither band into `Culled` starts.
	float ImpostorFadeStartRatio = 0.72f;

	/// @brief `0` == a hard switch (no dither at all), `1` == fade the whole band.
	float DitherStrength = 1.0f;

	/// @brief Per-archetype HARD cull distance in metres (`0` == inherit `ImpostorMaxDistance`).
	///
	/// A tree at index 0 and a bush at index 1 can therefore retire at 400 m and 60 m respectively while
	/// sharing one distance ladder -- the "per-type CullDistance" the plan asks for.
	std::array<float, KFoliageLodMaxArchetypes> ArchetypeCullDistances{ 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 0.0f };

	/// @brief Enables the screen-coverage PROMOTION (a big asset keeps a finer level further out).
	bool bUseScreenCoverage = false;

	/// @brief Projected coverage (`BoundingRadius / Distance`) at or above which `Lod0` is kept.
	float Lod0MinCoverage = 0.20f;

	/// @brief Projected coverage at or above which `Lod1` is kept (a finer level than distance alone).
	float Lod1MinCoverage = 0.05f;
};

/// @brief One instance the ladder grades (plain values: this crosses the DLL boundary by pointer).
struct FFoliageLodInstanceInput
{
	/// @brief World position of the instance's origin (metres).
	FVec3 Position{ 0.0f, 0.0f, 0.0f };

	/// @brief World-space bounding radius of the asset (metres; `0` disables the coverage promotion).
	float BoundingRadius = 1.0f;

	/// @brief Archetype index into `FFoliageLodConfig::ArchetypeCullDistances` (`>= 8` inherits).
	std::uint32_t ArchetypeId = 0;

	/// @brief The deterministic per-instance hash (also the dither threshold's seed).
	std::uint32_t SeedHash = 0;
};

/// @brief What the ladder decided about one instance.
///
/// The three floats come FIRST so the record is exactly 16 B (`12 + level + flag + 2 slack`): it is handed
/// to the GPU as a tight per-instance array, and a 20 B record would break the 16-byte row it lands in.
struct FFoliageLodInstanceResult
{
	/// @brief Distance from the camera to the instance origin, in metres.
	float Distance = 0.0f;

	/// @brief Position inside the transition band in `[0, 1]` (`0` == just entered, `1` == leaving).
	float Fade01 = 0.0f;

	/// @brief The per-instance dither threshold in `[0, 1)` (a pure function of `SeedHash`).
	float DitherThreshold = 0.0f;

	/// @brief The level the instance draws with this frame.
	EFoliageLodLevelType Level = EFoliageLodLevelType::Culled;

	/// @brief `true` while the instance survives the dither (always true outside a fade band).
	bool bDitherVisible = false;
};

/// @brief The hard cull distance of an archetype (`ImpostorMaxDistance` when the slot is `0`).
[[nodiscard]] inline float FoliageLodCullDistance(const FFoliageLodConfig& Config,
	std::uint32_t ArchetypeId) noexcept
{
	float Value = 0.0f;
	if (ArchetypeId < KFoliageLodMaxArchetypes)
	{
		Value = Config.ArchetypeCullDistances[ArchetypeId];
	}
	if (!(Value > 0.0f))
	{
		Value = Config.ImpostorMaxDistance;
	}
	return (Value > 0.0f) ? Value : 0.0f;
}

/// @brief The distance the ladder grades an instance against (3D distance, `+inf`-safe).
[[nodiscard]] inline float FoliageLodDistance(FVec3 InstancePos, FVec3 CameraPos) noexcept
{
	const float Dx = InstancePos.X - CameraPos.X;
	const float Dy = InstancePos.Y - CameraPos.Y;
	const float Dz = InstancePos.Z - CameraPos.Z;
	return std::sqrt(Dx * Dx + Dy * Dy + Dz * Dz);
}

/// @brief Selects `EFoliageLodLevelType` for one instance: distance ladder, coverage promotion, cull.
///
/// The rules, in order, and the order is the contract:
///   1. `Distance > FoliageLodCullDistance(Config, ArchetypeId)` => `Culled` (a NaN distance culls too);
///   2. distance `<= Lod0MaxDistance` => `Lod0`, `<= Lod1MaxDistance` => `Lod1`, else `Impostor`;
///   3. with `bUseScreenCoverage`, `Coverage = BoundingRadius / max(Distance, 1e-3)` may only ever
///      PROMOTE (a 12 m tree at 40 m has `0.3` coverage and stays `Lod0` even past the 35 m threshold);
///      it can never demote, so the distance ladder stays the floor of the quality.
[[nodiscard]] inline EFoliageLodLevelType FoliageSelectLodLevel(FVec3 InstancePos, FVec3 CameraPos,
	float BoundingRadius, std::uint32_t ArchetypeId, const FFoliageLodConfig& Config) noexcept
{
	const float Distance = FoliageLodDistance(InstancePos, CameraPos);
	const float Cull = FoliageLodCullDistance(Config, ArchetypeId);
	if (!(Distance <= Cull))
	{
		return EFoliageLodLevelType::Culled;
	}

	EFoliageLodLevelType Level = (Distance <= Config.Lod0MaxDistance) ? EFoliageLodLevelType::Lod0
		: ((Distance <= Config.Lod1MaxDistance) ? EFoliageLodLevelType::Lod1
											   : EFoliageLodLevelType::Impostor);

	if (Config.bUseScreenCoverage && (BoundingRadius > 0.0f) && (Distance > 1.0e-3f))
	{
		const float Coverage = BoundingRadius / Distance;
		const auto  Rank = static_cast<std::uint8_t>(Level);
		if (Coverage >= Config.Lod0MinCoverage)
		{
			Level = EFoliageLodLevelType::Lod0;
		}
		else if (Coverage >= Config.Lod1MinCoverage
			&& Rank > static_cast<std::uint8_t>(EFoliageLodLevelType::Lod1))
		{
			Level = EFoliageLodLevelType::Lod1;
		}
	}
	return Level;
}

/// @brief The `[Start, End]` distance window of a level's dither band, in metres.
///
/// `Start == End` means "no band" (the level switches hard at `End`), which is what `DitherStrength == 0`
/// degenerates to.
[[nodiscard]] inline void FoliageLodFadeWindow(EFoliageLodLevelType Level, std::uint32_t ArchetypeId,
	const FFoliageLodConfig& Config, float& OutStart, float& OutEnd) noexcept
{
	switch (Level)
	{
	case EFoliageLodLevelType::Lod0:
		OutEnd = Config.Lod0MaxDistance;
		OutStart = OutEnd * Config.Lod0FadeStartRatio;
		break;
	case EFoliageLodLevelType::Lod1:
		OutEnd = Config.Lod1MaxDistance;
		OutStart = OutEnd * Config.Lod1FadeStartRatio;
		break;
	case EFoliageLodLevelType::Impostor:
		OutEnd = FoliageLodCullDistance(Config, ArchetypeId);
		OutStart = OutEnd * Config.ImpostorFadeStartRatio;
		break;
	case EFoliageLodLevelType::Culled:
	default:
		OutStart = 0.0f;
		OutEnd = 0.0f;
		break;
	}
	if (!(OutStart >= 0.0f))
	{
		OutStart = 0.0f;
	}
	if (!(OutEnd >= OutStart))
	{
		OutEnd = OutStart;
	}
}

/// @brief The position of a distance inside a level's fade band, in `[0, 1]`.
[[nodiscard]] inline float FoliageLodFade01(EFoliageLodLevelType Level, std::uint32_t ArchetypeId,
	float Distance, const FFoliageLodConfig& Config) noexcept
{
	if (Level == EFoliageLodLevelType::Culled)
	{
		return 1.0f;
	}
	float Start = 0.0f;
	float End = 0.0f;
	FoliageLodFadeWindow(Level, ArchetypeId, Config, Start, End);
	if (!(End > Start))
	{
		return (Distance > End) ? 1.0f : 0.0f;
	}
	return FoliageSaturate((Distance - Start) / (End - Start));
}

/// @brief The per-instance dither threshold in `[0, 1)` (a stable hash of the instance's `SeedHash`).
///
/// A hash, not a random stream: the threshold of a given tree is fixed for the lifetime of the world, so
/// the dither pattern is stable across frames and the TAA can converge on it instead of shimmering.
[[nodiscard]] inline float FoliageLodDitherThreshold(std::uint32_t SeedHash) noexcept
{
	std::uint32_t Hash = SeedHash * 0x9E3779B9u + 0x85EBCA6Bu;
	Hash ^= Hash >> 15u;
	Hash *= 0x2545F491u;
	Hash ^= Hash >> 13u;
	Hash *= 0x9E3779B1u;
	Hash ^= Hash >> 16u;
	return static_cast<float>(Hash >> 8u) * (1.0f / 16777216.0f);
}

/// @brief `true` while the instance survives the dither (`Fade01 * DitherStrength <= Threshold`).
///
/// The keep probability is therefore `1 - Fade01`, so a freshly entered band keeps every instance and a
/// fully faded one keeps none -- the hand-over to the next level is exact, never a double draw.
[[nodiscard]] inline bool FoliageLodDitherVisible(float Fade01, float DitherThreshold,
	float DitherStrength) noexcept
{
	const float Strength = FoliageSaturate(DitherStrength);
	return (Fade01 * Strength) <= DitherThreshold;
}

/// @brief The whole per-instance LOD decision: level + distance + fade + dither in one value.
[[nodiscard]] inline FFoliageLodInstanceResult FoliageEvaluateLodCpu(
	const FFoliageLodInstanceInput& Input, FVec3 CameraPos, const FFoliageLodConfig& Config) noexcept
{
	FFoliageLodInstanceResult Result;
	Result.Distance = FoliageLodDistance(Input.Position, CameraPos);
	Result.Level = FoliageSelectLodLevel(Input.Position, CameraPos, Input.BoundingRadius,
		Input.ArchetypeId, Config);
	Result.DitherThreshold = FoliageLodDitherThreshold(Input.SeedHash);
	Result.Fade01 = FoliageLodFade01(Result.Level, Input.ArchetypeId, Result.Distance, Config);
	Result.bDitherVisible = (Result.Level != EFoliageLodLevelType::Culled)
		&& FoliageLodDitherVisible(Result.Fade01, Result.DitherThreshold, Config.DitherStrength);
	return Result;
}

// ── Octahedral impostor view selection ────────────────────────────────────────────────────────────
//
// An octahedral impostor atlas is ONE texture holding `N x N` views of the asset, addressed by the
// octahedral projection of the view direction: the sphere is mapped to the unit square, the square is
// cut into `N x N` tiles and each tile's centre is the view that tile was rendered from. Encoding /
// decoding is Crano's octahedron map, chosen over longitude/latitude because it has no pole singularity
// (a tree seen from directly above is a perfectly ordinary texel, not a degenerate row).

/// @brief Encodes a unit view direction into the octahedral square (`[-1, 1]^2`).
[[nodiscard]] inline FVec2 FoliageOctahedralEncode(FVec3 Direction) noexcept
{
	const FVec3 Unit = (Direction.LengthSq() > KMathEpsilonSq) ? Direction.Normalized()
															   : FVec3{ 0.0f, 1.0f, 0.0f };
	const float Sum = std::fabs(Unit.X) + std::fabs(Unit.Y) + std::fabs(Unit.Z);
	const float Inv = (Sum > 1.0e-9f) ? (1.0f / Sum) : 0.0f;
	FVec2       Oct{ Unit.X * Inv, Unit.Z * Inv };
	if (Unit.Y < 0.0f)
	{
		const float SignX = (Oct.X >= 0.0f) ? 1.0f : -1.0f;
		const float SignZ = (Oct.Y >= 0.0f) ? 1.0f : -1.0f;
		const float FoldedX = (1.0f - std::fabs(Oct.Y)) * SignX;
		const float FoldedZ = (1.0f - std::fabs(Oct.X)) * SignZ;
		Oct = FVec2{ FoldedX, FoldedZ };
	}
	return Oct;
}

/// @brief Decodes an octahedral square position back to a unit view direction.
[[nodiscard]] inline FVec3 FoliageOctahedralDecode(FVec2 Oct) noexcept
{
	const float AbsX = std::fabs(Oct.X);
	const float AbsZ = std::fabs(Oct.Y);
	FVec3       Unit{ Oct.X, 1.0f - AbsX - AbsZ, Oct.Y };
	if (Unit.Y < 0.0f)
	{
		const float SignX = (Oct.X >= 0.0f) ? 1.0f : -1.0f;
		const float SignZ = (Oct.Y >= 0.0f) ? 1.0f : -1.0f;
		Unit.X = (1.0f - AbsZ) * SignX;
		Unit.Z = (1.0f - AbsX) * SignZ;
	}
	return (Unit.LengthSq() > KMathEpsilonSq) ? Unit.Normalized() : FVec3{ 0.0f, 1.0f, 0.0f };
}

/// @brief The atlas tile index a view direction selects (`0 .. N*N-1`).
///
/// @param FramesPerAxis Tiles per side (`0` / `1` degenerate to a single tile).
[[nodiscard]] inline std::uint32_t FoliageImpostorFrameIndex(FVec3 ViewDirection,
	std::uint32_t FramesPerAxis) noexcept
{
	const std::uint32_t Axis = (FramesPerAxis < 1u) ? 1u
		: ((FramesPerAxis > 32u) ? 32u : FramesPerAxis);
	const FVec2         Oct = FoliageOctahedralEncode(ViewDirection);
	const float         Scale = static_cast<float>(Axis);
	const float         U = FoliageSaturate(Oct.X * 0.5f + 0.5f);
	const float         V = FoliageSaturate(Oct.Y * 0.5f + 0.5f);
	const std::uint32_t CellX = (std::min)(Axis - 1u, static_cast<std::uint32_t>(U * Scale));
	const std::uint32_t CellZ = (std::min)(Axis - 1u, static_cast<std::uint32_t>(V * Scale));
	return CellZ * Axis + CellX;
}

/// @brief The UV of an atlas tile (`v` runs down the atlas, `+0.5` picks the tile CENTRE).
[[nodiscard]] inline FVec2 FoliageImpostorFrameUv(std::uint32_t FrameIndex,
	std::uint32_t FramesPerAxis) noexcept
{
	const std::uint32_t Axis = (FramesPerAxis < 1u) ? 1u
		: ((FramesPerAxis > 32u) ? 32u : FramesPerAxis);
	const std::uint32_t Tiles = Axis * Axis;
	const std::uint32_t Index = (Tiles > 0u) ? (FrameIndex % Tiles) : 0u;
	const float         Scale = static_cast<float>(Axis);
	const float         CellX = static_cast<float>(Index % Axis);
	const float         CellZ = static_cast<float>(Index / Axis);
	return FVec2{ (CellX + 0.5f) / Scale, (CellZ + 0.5f) / Scale };
}

/// @brief The view direction a tile was rendered from (the inverse of `FoliageImpostorFrameIndex`).
[[nodiscard]] inline FVec3 FoliageImpostorFrameDirection(std::uint32_t FrameIndex,
	std::uint32_t FramesPerAxis) noexcept
{
	const FVec2 Uv = FoliageImpostorFrameUv(FrameIndex, FramesPerAxis);
	return FoliageOctahedralDecode(FVec2{ Uv.X * 2.0f - 1.0f, Uv.Y * 2.0f - 1.0f });
}

// ── PivotPainter two-level hierarchical wind ─────────────────────────────────────────────────────

/// @brief The PivotPainter wind: LEVEL 1 trunk sway + LEVEL 2 per-pivot branch rocking.
///
/// The two levels are deliberately different in character, because a tree reads wrong without both:
/// a trunk bends as one slow arc driven by a travelling gust, while branches are short, stiff and
/// chatter -- they rotate around their own pivot at a frequency several times the gust's and with a
/// per-pivot phase, which is exactly what "leaves shimmering in the wind" is, physically.
struct FFoliagePivotWindConfig
{
	/// @brief Travel direction of the gust in world XZ (normalised on use; zero becomes `+X`).
	FVec2 Direction{ 0.82f, 0.57f };

	/// @brief LEVEL 1 lateral displacement of the trunk at `h == 1`, in metres.
	float TrunkAmplitude = 0.22f;

	/// @brief LEVEL 1 spatial frequency of the gust (radians per metre).
	float TrunkFrequency = 0.16f;

	/// @brief LEVEL 1 temporal frequency of the gust (radians per second).
	float TrunkSpeed = 0.75f;

	/// @brief Fraction of the trunk sway that also DROPS the tip instead of pushing it sideways.
	float TrunkDroop = 0.22f;

	/// @brief LEVEL 2 rotation of a branch around its local pivot at full engagement, in RADIANS.
	float BranchAmplitude = 0.26f;

	/// @brief LEVEL 2 spatial frequency (radians per metre): much higher than the trunk's, on purpose.
	float BranchFrequency = 3.10f;

	/// @brief LEVEL 2 temporal frequency (radians per second).
	float BranchSpeed = 6.40f;

	/// @brief Multiplier on the per-pivot `PivotPhase`, so two branches never share a phase.
	float BranchPhaseScale = 1.0f;

	/// @brief Height fraction at which the branch level starts to engage (`0..1`).
	float BranchHeightStart = 0.30f;
};

/// @brief The world-space displacement a PivotPainter vertex receives this frame, in object space.
///
/// @param InstanceWorldXZ  The tree's world root (the gust's phase reference -- one wave over the forest,
///                        not one per tree).
/// @param LocalPosition    The vertex in OBJECT space (root at the origin, `+Y` up).
/// @param HeightFraction   `0` at the root, `1` at the tip (the PivotPainter `x` / height channel).
/// @param TimeSeconds      Animation time.
/// @param LocalPivot       The vertex's PivotPainter pivot, in object space (level 2 rotates around it).
/// @param PivotPhase       The vertex's per-pivot phase in radians (level 2's uncorrelated chatter).
/// @param PivotDepth       PivotPainter depth: `0`/`1` = trunk (level 1 only), `>= 2` = branch (both).
/// @param Config           The clamped wind configuration.
///
/// The root is pinned EXACTLY: `HeightFraction <= 0` returns `FVec3{0, 0, 0}` immediately, and the trunk
/// term is `sway * h * h` with the multiply LAST, so `h == 0.5` is exactly one quarter of `h == 1` and a
/// level-2 rotation by angle `0` reproduces the arm bit for bit (Rodrigues with `sin(0) == 0`,
/// `cos(0) == 1`). No `-0.0` / near-zero "almost pinned" root is ever possible.
[[nodiscard]] inline FVec3 FoliageEvaluatePivotWindCpu(FVec2 InstanceWorldXZ, FVec3 LocalPosition,
	float HeightFraction, float TimeSeconds, FVec3 LocalPivot, float PivotPhase, std::uint32_t PivotDepth,
	const FFoliagePivotWindConfig& Config) noexcept
{
	const float Height = FoliageSaturate(HeightFraction);
	if (!(Height > 0.0f))
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}

	FVec2       Direction = Config.Direction;
	const float LengthSq = Direction.X * Direction.X + Direction.Y * Direction.Y;
	if (!(LengthSq > 1.0e-12f))
	{
		Direction = FVec2{ 1.0f, 0.0f };
	}
	else
	{
		const float Inv = 1.0f / std::sqrt(LengthSq);
		Direction = FVec2{ Direction.X * Inv, Direction.Y * Inv };
	}
	const FVec2 Perpendicular{ -Direction.Y, Direction.X };

	// ── LEVEL 1: the trunk's slow travelling gust, evaluated at the INSTANCE's world root ───────────
	const float Phase = (Direction.X * InstanceWorldXZ.X + Direction.Y * InstanceWorldXZ.Y)
			* Config.TrunkFrequency
		- TimeSeconds * Config.TrunkSpeed;
	const float Gust = 0.5f + 0.5f * std::sin(Phase);
	const float Octave = 0.5f + 0.5f * std::sin(Phase * 0.37f + 1.7f);
	const float TrunkSway = Config.TrunkAmplitude * (Gust * (0.60f + 0.40f * Octave));

	const float H2 = Height * Height; // the LAST factor: exact at `Height == 0.5` and at `Height == 0`
	FVec3 Displacement{ (Direction.X * TrunkSway) * H2, (-TrunkSway * Config.TrunkDroop) * H2,
		(Direction.Y * TrunkSway) * H2 };

	// ── LEVEL 2: every branch vertex rocks around its own pivot, at a much higher frequency ────────
	if (PivotDepth >= 2u)
	{
		const float Engage = FoliageSmoothStep(Config.BranchHeightStart, 1.0f, Height);
		if (Engage > 0.0f)
		{
			const float BranchPhase = (Direction.X * InstanceWorldXZ.X + Direction.Y * InstanceWorldXZ.Y)
					* Config.BranchFrequency
				+ TimeSeconds * Config.BranchSpeed + PivotPhase * Config.BranchPhaseScale
				+ (LocalPivot.Y * Config.BranchPhaseScale) + (Perpendicular.X * LocalPivot.X
															   + Perpendicular.Y * LocalPivot.Z);
			const float Rock = 0.5f * std::sin(BranchPhase)
				+ 0.5f * std::sin(BranchPhase * 0.53f + 2.1f);
			const float Angle = Config.BranchAmplitude * Rock * Engage * H2;

			// Rodrigues' rotation of the arm `LocalPosition - LocalPivot` about the horizontal axis
			// perpendicular to the wind. `sin(0) == 0` / `cos(0) == 1` make a zero angle exact.
			const FVec3 Arm = LocalPosition - LocalPivot;
			const FVec3 AxisRaw{ Direction.Y, 0.0f, -Direction.X };
			const FVec3 Axis = (AxisRaw.LengthSq() > KMathEpsilonSq) ? AxisRaw.Normalized()
																	 : FVec3{ 0.0f, 0.0f, 1.0f };
			const float CosA = std::cos(Angle);
			const float SinA = std::sin(Angle);
			const FVec3 Rotated = Arm * CosA + Axis.Cross(Arm) * SinA
				+ Axis * (Axis.Dot(Arm) * (1.0f - CosA));
			Displacement += Rotated - Arm;
		}
	}
	return Displacement;
}

/// @brief `FoliageEvaluatePivotWindCpu` for a level-1 (trunk) vertex: `PivotDepth == 1`.
[[nodiscard]] inline FVec3 FoliageEvaluatePivotWindCpu(FVec2 InstanceWorldXZ, FVec3 LocalPosition,
	float HeightFraction, float TimeSeconds, const FFoliagePivotWindConfig& Config) noexcept
{
	return FoliageEvaluatePivotWindCpu(InstanceWorldXZ, LocalPosition, HeightFraction, TimeSeconds,
		FVec3{ 0.0f, 0.0f, 0.0f }, 0.0f, 1u, Config);
}

static_assert(std::is_trivially_copyable_v<FFoliageLodConfig>
		&& std::is_trivially_copyable_v<FFoliageLodInstanceInput>
		&& std::is_trivially_copyable_v<FFoliageLodInstanceResult>
		&& std::is_trivially_copyable_v<FFoliagePivotWindConfig>,
	"the LOD ladder and the wind configuration cross the DLL boundary as plain values: a host may copy "
	"one into its own per-instance job");
static_assert(sizeof(FFoliageLodInstanceResult) == 16u,
	"an LOD result is {distance, fade, threshold, level, flag} padded to 16 B: it rides in a per-instance "
	"GPU/CPU array, so its size is part of the contract");
static_assert(static_cast<std::uint8_t>(EFoliageLodLevelType::Lod0) == 0u
		&& static_cast<std::uint8_t>(EFoliageLodLevelType::Lod1) == 1u
		&& static_cast<std::uint8_t>(EFoliageLodLevelType::Impostor) == 2u
		&& static_cast<std::uint8_t>(EFoliageLodLevelType::Culled) == 3u,
	"the LOD level ordinals are frozen: they travel inside per-instance GPU buffers");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The grass-sea mechanism (implemented by the anonymous `Foliage.dll`).
///
/// Everything in the "CPU half" works with NO device: the placement kernel, the wind, the interaction
/// field stepper, the packing and the frustum test are pure value math, so a cook / server / headless
/// process installs the DLL and grades a whole meadow with no `IRHI` at all. The "GPU half" is explicit
/// recording, never a hidden frame hook: the three recorders write into the CALLER's command list.
///
/// @note Threading: the frame block ring and the interaction state are reused across recorded passes, so
///       two meadow passes must not be recorded concurrently (record them from one thread, one pass at a
///       time). Everything else is `const` and safe to call from any thread.
class IFoliageService
{
public:
	virtual ~IFoliageService() = default;

	// ── CPU half ──────────────────────────────────────────────────────────────────────────────

	/// @brief Clamps the configuration, resolves the layer plan and, when an RHI + renderer are live,
	///        builds the blade mesh, the field texture, the two compute pipelines and the draw variants.
	///
	/// A cook process (no RHI) gets `true` with a fully live CPU half and `IsGpuReady() == false`.
	virtual bool Initialize(const FFoliageConfig& Config) = 0;

	/// @brief Installs the host-side copy of the height field the CPU fallback samples (it is COPIED).
	virtual void SetCpuTerrainSource(const FFoliageCpuTerrainSource& Source) = 0;

	/// @brief Releases every GPU object (idempotent) and keeps the clamped configuration alive.
	///
	/// Deliberately separate from `Shutdown`: a host may drop the device (or hot-reload the renderer) and
	/// keep planning a meadow / stepping the interaction field.
	virtual void ReleaseResources() = 0;

	/// @brief Releases everything (idempotent).
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief `true` when the GPU half (mesh, field, pipelines, buffers) is live.
	[[nodiscard]] virtual bool IsGpuReady() const noexcept = 0;

	/// @brief `true` when `Foliage.Generate` (compute + `DrawIndexedIndirect`) is the authority.
	///
	/// GPU Compute + `DrawIndexedIndirect` is the ONLY generation/rendering path, so this is `true` as
	/// soon as `IsGpuReady()` returns `true`.
	[[nodiscard]] virtual bool IsGpuGenerationActive() const noexcept = 0;

	/// @brief The CLAMPED configuration the meadow runs with.
	[[nodiscard]] virtual FFoliageConfig GetConfig() const noexcept = 0;

	/// @brief The resolved layer plan for the LAST recorded frame's camera (empty before any frame).
	[[nodiscard]] virtual std::span<const FFoliageLayerPlan> GetLayerPlan() const noexcept = 0;

	/// @brief `sum(CountX * CountZ)` of the live plan (`<= MaxVisibleBlades` by construction).
	[[nodiscard]] virtual std::uint32_t GetTotalCells() const noexcept = 0;

	/// @brief The live interactors (the span the next interaction pass will consume).
	[[nodiscard]] virtual std::span<const FFoliageInteractor> GetInteractors() const noexcept = 0;

	/// @brief Replaces the interactor set (`KFoliageMaxInteractors` entries are kept at most).
	virtual void SetInteractors(std::span<const FFoliageInteractor> Interactors) = 0;

	/// @brief The snapped centre of the current interaction field.
	[[nodiscard]] virtual FVec2 GetInteractionCenter() const noexcept = 0;

	/// @brief Fills the std140 frame block a consumer (or its own recorder) uploads.
	[[nodiscard]] virtual bool BuildGpuFrame(const FFoliageDrawDesc& Desc,
		FFoliageGpuFrame& OutFrame) = 0;

	/// @brief Plans `Desc.CameraPos`'s layers WITHOUT recording anything (a pure CPU query).
	[[nodiscard]] virtual std::uint32_t PlanLayers(FVec3 CameraPos,
		std::span<FFoliageLayerPlan> OutPlans) const = 0;

	/// @brief Places the whole meadow on the CPU into `Out` and returns the blade count.
	///
	/// This is the pure-math ORACLE the GPU path is cross-checked against (the Sandbox grades it
	/// offline): it uses `FoliageEvaluateBladePlacementCpu` cell for cell, so the only difference to
	/// `Foliage.Generate` is where the arithmetic runs.
	[[nodiscard]] virtual std::uint32_t PlaceBladesCpu(const FFoliageDrawDesc& Desc,
		std::span<FFoliageBladeGpu> Out) const = 0;

	// ── GPU half ─────────────────────────────────────────────────────────────────────────────

	/// @brief Records `Foliage.Interaction`: the elastic decay, the radial pushes, the whole-texel
	///        re-projection and the indirect-argument reset.
	///
	/// Must be the frame's FIRST meadow dispatch; the reset lives here precisely so it can never race the
	/// atomic append that `RecordFoliagePass` performs afterwards.
	[[nodiscard]] virtual bool RecordInteractionPass(IRHI& Rhi, IRHICommandList& List,
		const FFoliageDrawDesc& Desc) = 0;

	/// @brief Records `Foliage.Generate` (one compute dispatch per live layer).
	[[nodiscard]] virtual bool RecordGeneratePass(IRHI& Rhi, IRHICommandList& List,
		const FFoliageDrawDesc& Desc) = 0;

	/// @brief Records the ONE `DrawIndexedIndirect` into `Desc`'s targets.
	///
	/// When the interaction pass has not been recorded for this frame, it is recorded FIRST by this call,
	/// so a host that only ever calls `RecordFoliagePass` still gets a correctly reset accumulator.
	[[nodiscard]] virtual bool RecordFoliagePass(IRHI& Rhi, IRHICommandList& List,
		const FFoliageDrawDesc& Desc) = 0;

	/// @brief The interaction field texture (`R16G16_SFloat`, `Storage | Sampled`, left in
	///        `StorageWrite` after an interaction pass and in `ShaderRead` after a draw).
	[[nodiscard]] virtual FRHITextureHandle GetInteractionTexture() const noexcept = 0;

	/// @brief The compact blade buffer (`Storage`; read by the vertex stage at Set 0 binding 12).
	[[nodiscard]] virtual FRHIBufferHandle GetBladeBuffer() const noexcept = 0;

	/// @brief The indirect argument buffer (`Storage | Indirect`; one `DrawIndexedIndirectCommand`).
	[[nodiscard]] virtual FRHIBufferHandle GetIndirectArgsBuffer() const noexcept = 0;

	[[nodiscard]] virtual FFoliageStats GetStats() const noexcept = 0;

	// ── The `Plugins/Rendering/Material` bridge (Stage 3A; APPENDED -- no existing vtable slot moved) ────

	/// @brief Binds (or clears) the `Plugins/Rendering/Material` instance this meadow shades with.
	///
	/// With a live binding the meadow becomes a standard `FFoliageInstancedVertexFactory` consumer: the
	/// blade strip rasterises through the material's generated stage as
	/// `EVertexFactoryType::FoliageInstanced x EMaterialPassType::VisBufferRaster` -- a `R32G32_UInt`
	/// visibility buffer of `{InstanceId + 1, MaterialFlags}`, with the wind sway applied by the material's
	/// `vertexOffsetCode` -- and the material's tile-binned COMPUTE resolve shades it into PURE LINEAR HDR
	/// `SceneColor` from the unified `MaterialParamSSBO`. The leaf response (`SubsurfaceFoliage`'s two-sided
	/// wrapped diffuse + GGX back-scatter, or `StylizedToon`'s step ramp) is selected by the `.mmat`'s
	/// `ShadingModel`, so this plugin contributes no lighting of its own and nothing is gamma-encoded or
	/// tonemapped twice.
	///
	/// `MaterialShading` is a compute-only pass and `ForwardTranslucent` is pruned for foliage, so the
	/// visibility buffer is the meadow's only raster door: a caller that renders into a colour target keeps
	/// the native draw (there is no `FoliageInstanced` raster permutation for it).
	///
	/// The id is the PACKED `{Index, Generation}` pair (`MakeFoliageMaterialInstanceId`), never a `Material`
	/// type: this header keeps zero external header dependency and the plugin keeps zero `Material.lib`.
	///
	/// The GPU scatter stays authoritative in BOTH modes: the instance count is still the compute
	/// generator's indirect argument, so binding a material never changes HOW MANY blades exist. (The
	/// standard vertex contract carries one transform per draw, so the per-blade placement itself remains
	/// the native path's job -- see the note on `IsUsingMaterialPipeline`.)
	///
	/// Degradation is automatic and counted: no `Material.dll`, no GPU half, a stale generation or a
	/// `UsageFlags`-pruned `FoliageInstanced` permutation all fall back to the pre-existing native draw and
	/// increment `FFoliageStats::MaterialFallbacks`.
	virtual void SetMaterialInstance(std::uint32_t MaterialInstanceId) = 0;

	/// @brief The packed id last handed to `SetMaterialInstance` (`0` == nothing bound).
	[[nodiscard]] virtual std::uint32_t GetMaterialInstanceId() const noexcept = 0;

	/// @brief `true` once a material PSO was actually resolved for the bound instance and this plugin.
	///
	/// `false` means the last pass went down the native scatter + wind draw. Note the deliberate
	/// consequence of the frozen `KMaterialVertexStride` contract: the material route has ONE model matrix
	/// per draw and no per-instance stream, so it is the *shading* that moves to `Plugins/Rendering/Material`, while
	/// per-blade placement stays with the native instanced path (which the host keeps calling until the
	/// material ABI grows an instanced vertex-factory input).
	[[nodiscard]] virtual bool IsUsingMaterialPipeline() const noexcept = 0;

	// ── Per-instance LOD + PivotPainter two-level wind (W3.3 / M35; APPENDED -- no slot moved) ─
	//
	// Every method below is a PURE function of its arguments plus one small configuration value, so a
	// cook / server / headless process installs `Foliage.dll` with no device and grades the whole LOD
	// ladder and the hierarchical wind with the exact arithmetic the GPU runs. The CPU reference lives in
	// section 5c of this header (`FoliageEvaluateLodCpu` / `FoliageEvaluatePivotWindCpu`), and the service
	// implementation calls it verbatim -- there is no second source of truth to drift.

	/// @brief Installs the per-instance LOD ladder (distance thresholds, dither bands, per-type culls).
	///
	/// The configuration is CLAMPED on the way in (`Lod0MaxDistance <= Lod1MaxDistance <=
	/// ImpostorMaxDistance`, ratios in `[0.05, 1]`, negative per-archetype cull distances read as
	/// "inherit"), so `GetLodConfig()` is the value the ladder really runs with.
	virtual void SetLodConfig(const FFoliageLodConfig& Config) = 0;

	/// @brief The CLAMPED LOD ladder (`FFoliageLodConfig` defaults until `SetLodConfig` is called).
	[[nodiscard]] virtual FFoliageLodConfig GetLodConfig() const noexcept = 0;

	/// @brief Resolves `EFoliageLodLevelType` + the dither band for a batch of instances.
	///
	/// `OutResults` is filled for `min(Instances.size(), OutResults.size())` entries and the number of
	/// results written is returned. Each entry is `FoliageEvaluateLodCpu(..)` expression for expression
	/// (distance -> level -> per-archetype cull -> fade -> per-instance dither threshold), so a regression
	/// can compare the DLL answer against the header helper and require 100% agreement.
	[[nodiscard]] virtual std::uint32_t SelectLodLevels(FVec3 CameraPos,
		std::span<const FFoliageLodInstanceInput> Instances,
		std::span<FFoliageLodInstanceResult> OutResults) const = 0;

	/// @brief Installs the PivotPainter two-level wind configuration (clamped like the LOD ladder).
	virtual void SetPivotWindConfig(const FFoliagePivotWindConfig& Config) = 0;

	/// @brief The CLAMPED PivotPainter wind configuration.
	[[nodiscard]] virtual FFoliagePivotWindConfig GetPivotWindConfig() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup (`nullptr` when `Foliage.dll` is not installed).
[[nodiscard]] inline IFoliageService* GetFoliage() noexcept
{
	return GetService<IFoliageService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The standard GLSL snippet (`KFoliageGlsl`) every consumer stage includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The meadow model as GLSL, expression-for-expression identical to the CPU helpers above.
///
/// What a consuming stage must declare BEFORE this snippet: nothing. The snippet carries the
/// `//@MAHO_UBO_BLOCK@` marker of the Set 0 frame block (`binding = 0`, see `FFoliageGpuFrame`), which
/// `KFoliageSnippetParts` below converts ONCE, at COMPILE time, into a `BlockDeclaration` part carrying
/// the generated `FoliageFrame` declaration. The two resources it does
/// NOT own -- the external height map / density mask / ground colour and the interaction field -- are
/// declared by the stage at bindings 4 upward, the same slots `BindSampledTexture` fills, and stay in the
/// stage: a sampler is an image binding, not a parameter block, so no `.block` describes it.
///
/// It provides:
///   - `FoliageBladeRecord` / `FoliageUnpackYaw` / `FoliageUnpackScale` (the 32 B record decode);
///   - `FoliageHash3` / `FoliageFract` (the placement hash);
///   - `FoliageTerrainHeight` / `FoliageTerrainNormal` (the height map + central differences);
///   - `FoliageWindBend` (the travelling gust + flutter + sway, scaled by `h*h`);
///   - `FoliageSampleBendField` (the bilinear interaction-field tap);
///   - `FoliageSphereVisible` (the six-plane test the generator runs).
#include "Shaders/KFoliageGlsl.glsl.h"

/// @brief The ONE `#version` line every foliage stage starts with (`13` bytes, one directive).
///
/// A `constexpr std::string_view` because it is now the TEXT OF A `Preamble` PART, not a `std::string +`
/// operand: the assembler requires the ONE `#version` to be the `Preamble`'s FIRST line, and this is the
/// one place that line is spelled in this plugin.
inline constexpr std::string_view KFoliageVersionLine = "#version 450\n";

static_assert(CountVersionDirectives(KFoliageVersionLine) == 1u
		&& FirstLineOf(KFoliageVersionLine) == "#version 450",
	"`KFoliageVersionLine` must stay exactly '#version 450\\n': glslang accepts the directive only as the "
	"first token of the stage, and a `Preamble` whose first line is not the directive is refused by "
	"`CheckShaderProgramDesc` as `PreambleVersionNotFirstLine`");

/// @brief The parts of the PUBLIC snippet `KFoliageGlsl`: `[head][FRAME BLOCK][tail]`, from its ONE marker.
///
/// This is the F2 conversion for the shared snippet: the `//@MAHO_UBO_BLOCK@` line the `.glsl` still
/// carries (the bodies are byte-frozen, plan §1.4) becomes a `BlockDeclaration` at part index 1 ONCE, at
/// COMPILE time, so no frame ever searches for it. The frame block's `.block` spells a LITERAL
/// `binding 0`, so the part is a `BlockPart` with an EMPTY `Binding` -- only `FoliageArgs` needs a slot
/// token (two kernels declare it at two different Set 0 storage slots).
///
/// A part table and not an `FoliageDetail::FFoliageKernelBlock` manifest: the manifests in
/// `FoliageShaders.h` are the input of the DIAGNOSTIC-ONLY `...Legacy()` oracle, and the production path
/// must not consult them, i.e. a declaration's position may never be a second copy of a slot number.
inline constexpr auto KFoliageSnippetParts = MakeMarkedProgramParts(KFoliageGlsl,
	std::array<FShaderProgramPart, 1u>{ BlockPart(FoliageDetail::KFoliageBlockGlsl) });

static_assert(CountShaderBlockMarkers(KFoliageGlsl) == 1u,
	"`KFoliageGlsl.glsl` keeps exactly ONE '//@MAHO_UBO_BLOCK@' marker -- the generated frame block at "
	"`binding 0` -- so its part table is [head][FRAME BLOCK][tail]: the marker count IS the number of "
	"declarations the part list has to account for");
static_assert(KFoliageSnippetParts.size() == 3u
		&& KFoliageSnippetParts[0].Type == EShaderProgramPartType::SourceText
		&& KFoliageSnippetParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KFoliageSnippetParts[1].Text == std::string_view(FoliageDetail::KFoliageBlockGlsl)
		&& KFoliageSnippetParts[1].Binding.empty()
		&& KFoliageSnippetParts[2].Type == EShaderProgramPartType::SourceText,
	"part 1 of the snippet table IS the generated `FoliageFrame` declaration (a `BlockPart` with no token: "
	"its `.block` spells the literal `binding 0`), and the text on both sides of it survives byte for "
	"byte -- the splice position is a LIST INDEX, never a searched marker");
static_assert(CountVersionDirectives(KFoliageGlsl) == 0u,
	"`KFoliageGlsl.glsl` is a SNIPPET, not a stage: the ONE `#version` belongs to the `Preamble` part of "
	"the program that consumes it, never to the snippet");

/// @brief `#version 450` + `ExtraDefines` + `KFoliageGlsl` + `Body`, with every parameter block spliced in
///        -- through the renderer's ONE assembler.
///
/// The one canonical way to assemble a foliage-consuming stage: the CPU reference and every shader share
/// the snippet by text, so a placement test and a rendered blade can never disagree about the wind, the
/// hash or the field.
///
/// HOW IT IS ASSEMBLED (after F2). `Parts` is ONE ordered list, and `AssembleShaderProgram` walks it:
///
///     [Preamble: "#version 450\n" + ExtraDefines]
///     [KFoliageSnippetParts]      = [snippet head][FRAME BLOCK][snippet tail]
///     [Body's manifest]           = [body head][BLOCK 0]..[BLOCK n-1][body tail]
///
///   - the prologue is ONE `Preamble` part and it holds `ExtraDefines` too: a second `Preamble` is
///     refused (`MultiplePreambles`), and a `#define` placed BEFORE the directive would be
///     `PreambleVersionNotFirstLine` -- so `#version 450\n` + the caller's defines is the only shape this
///     entry point can produce;
///   - the generated block texts replace the `//@MAHO_UBO_BLOCK@` markers IN ORDER: the snippet's own
///     marker (the frame block) first, then `BodyBlocks` in the order the body declares them
///     (`{ FoliageBlades, FoliageArgs, FoliageGeneratePush }` for the generate kernel,
///     `{ FoliageArgs, FoliageInteractionPush }` for the interaction kernel, `{ FoliageBlades }` for the
///     blade vertex stage and `{ FoliageBladePush }` for the blade pixel stage). `FoliageShaders.h` pins
///     every stage's marker count with a `static_assert`;
///   - `Body` is appended EXACTLY ONCE, at the END (`AppendMarkedProgramParts` pushes one part per marker
///     plus one tail -- nothing re-appends the body, the defect the previous migration round shipped).
///
/// THE SLOT TOKENS. A block whose `ArgsStorageSlot` is set names its binding through
/// `FoliageDetail::KFoliageArgsBindingMacro`, so its part is `BlockPartWithMacro(Glsl, macro, token)` and
/// the token is the DECIMAL TEXT of `KStorageBufferBindingBase + slot` ("13" in `Foliage.Generate`, "12"
/// in `Foliage.Interaction`). The conversion needs a `std::string`, so the tokens live in the LOCAL
/// `BindingTokens` array declared before `Parts`: `BlockPartWithMacro` stores `std::string_view`s, and the
/// parts must not point at a temporary that died before `AssembleShaderProgram` read them.
///
/// @param Body         the stage body (its own markers included).
/// @param ExtraDefines Optional `#define` block appended to the `Preamble` after the version line (the
///        plugin uses it to build the `+Ground` shading variant from ONE source).
/// @param BodyBlocks   the generated blocks of `Body`'s markers, in source order.
[[nodiscard]] inline std::string BuildFoliageGlsl(std::string_view Body,
	std::string_view ExtraDefines = {},
	std::span<const FoliageDetail::FFoliageKernelBlock> BodyBlocks = {})
{
	// ONE `Preamble`: the directive AND the caller's defines. `data()` / `size()` on purpose -- this
	// header builds with the same standard as every plugin and never relies on a `std::string` ctor that
	// takes a `string_view`.
	std::string Preamble(KFoliageVersionLine.data(), KFoliageVersionLine.size());
	Preamble.append(ExtraDefines);

	// The storage the `BlockPartWithMacro` tokens point into. Function scope, so it outlives the
	// `AssembleShaderProgram` call below by construction; three entries because a foliage body may declare
	// at most three blocks of its own (the generate kernel is the widest at three).
	std::array<std::string, 3> BindingTokens{};

	std::vector<FShaderProgramPart> Parts;
	Parts.reserve(1u + KFoliageSnippetParts.size() + 2u * BodyBlocks.size() + 1u);
	Parts.push_back(PreamblePart(Preamble));
	for (const FShaderProgramPart& SnippetPart : KFoliageSnippetParts)
	{
		Parts.push_back(SnippetPart);
	}

	const std::size_t BlockCount =
		(BodyBlocks.size() < BindingTokens.size()) ? BodyBlocks.size() : BindingTokens.size();
	MAHO_CHECKF(BodyBlocks.size() <= BindingTokens.size(),
		"BuildFoliageGlsl: a foliage stage may declare at most three blocks besides the frame block");

	std::vector<FShaderProgramPart> BlockParts;
	BlockParts.reserve(BlockCount);
	for (std::size_t Index = 0; Index < BlockCount; ++Index)
	{
		const FoliageDetail::FFoliageKernelBlock& Block = BodyBlocks[Index];
		if (Block.ArgsStorageSlot == FoliageDetail::KFoliageNoArgsSlot)
		{
			// A literal `binding` in the `.block` (or a push constant): no token, no `#define`.
			BlockParts.push_back(BlockPart(Block.Glsl));
			continue;
		}
		BindingTokens[Index] = std::to_string(KStorageBufferBindingBase + Block.ArgsStorageSlot);
		BlockParts.push_back(BlockPartWithMacro(Block.Glsl, FoliageDetail::KFoliageArgsBindingMacro,
			BindingTokens[Index]));
	}

	// `Body`'s own markers, converted into parts IN PLACE (and its marker count checked against
	// `BlockParts`): `[head][BLOCK 0]..[BLOCK n-1][tail]`, appended AFTER the snippet's three parts.
	AppendMarkedProgramParts(Parts, Body, BlockParts);

	return AssembleShaderProgram(
		FShaderProgramDesc{ "Foliage.DynamicStage", EShaderStageType::Compute, Parts });
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of `BuildFoliageGlsl`, kept VERBATIM as the
///        byte-level ORACLE of `Samples/Sandbox/Private/B4_FoliageTests.h`.
///
/// It is the code the desc replaced, down to the `reserve`, the append order and the marker splice
/// (`FoliageDetail::SubstituteBlockMarkers`, the plugin's last runtime marker search -- and it lives in a
/// diagnostic path now, never in one a frame runs). The Sandbox asserts that `BuildFoliageGlsl(..)` and
/// this function produce the same LENGTH, the same BYTES and the same SHA-256 for the same arguments,
/// which is how "moving the assembly onto a `FShaderProgramDesc` changed no shader text" is a CI result
/// instead of a claim.
///
/// @param Body         the stage body (its own markers included).
/// @param ExtraDefines Optional `#define` block inserted between the version line and the snippet.
/// @param BodyBlocks   the generated blocks of `Body`'s markers, in source order.
[[nodiscard]] inline std::string BuildFoliageGlslLegacy(std::string_view Body,
	std::string_view ExtraDefines = {},
	std::span<const FoliageDetail::FFoliageKernelBlock> BodyBlocks = {})
{
	std::string Source;
	Source.reserve(std::strlen(KFoliageGlsl) + Body.size() + ExtraDefines.size()
		+ std::strlen(FoliageDetail::KFoliageBlockGlsl) + 64u);
	Source += "#version 450\n";
	Source += ExtraDefines;
	Source += KFoliageGlsl;
	Source += Body;

	// The frame block always comes first: its marker is the snippet's, i.e. it precedes every body marker
	// in the assembled text. The generate kernel declares three blocks of its own, so four entries is the
	// exact upper bound; the check keeps the fixed-size list honest if a stage ever needs a fifth.
	std::array<FoliageDetail::FFoliageKernelBlock, 4> Blocks{
		FoliageDetail::FFoliageKernelBlock{ std::string_view{ FoliageDetail::KFoliageBlockGlsl },
			FoliageDetail::KFoliageNoArgsSlot },
		{}, {}, {} };
	MAHO_CHECKF(BodyBlocks.size() < Blocks.size(),
		"BuildFoliageGlsl: a foliage stage may declare at most three blocks besides the frame block");
	for (std::size_t Index = 0; Index < BodyBlocks.size(); ++Index)
	{
		Blocks[Index + 1u] = BodyBlocks[Index];
	}
	FoliageDetail::SubstituteBlockMarkers(Source,
		std::span<const FoliageDetail::FFoliageKernelBlock>(Blocks.data(), 1u + BodyBlocks.size()));
	return Source;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8) The LOD / octahedral-impostor / PivotPainter-wind GLSL snippet (`KFoliageLodPivotWindGlsl`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The per-instance LOD ladder, the octahedral impostor atlas addressing and the two-level
///        PivotPainter wind, as GLSL -- expression for expression the CPU reference of section 5c.
///
/// The snippet is SELF-CONTAINED on purpose: it declares NO uniform block, NO sampler and NO binding, so a
/// consuming stage may include it without inheriting the meadow's Set 0 layout (the LOD ladder is a host
/// decision that arrives as an `int` per instance; the atlas UV and the wind parameters arrive as ordinary
/// push constants or per-instance attributes). That is also why this file adds NO Set 0 binding: the
/// frozen slot map (Uniform `0..3`, SampledTexture `4..11`, StorageBuffer `12..19`, StorageImage `20..23`)
/// is untouched by W3.3.
///
/// It provides:
///   - `FoliageLodSmoothStep` / `FoliageOctahedralEncode` / `FoliageOctahedralDecode`;
///   - `FoliageImpostorFrameIndex` / `FoliageImpostorFrameUv` / `FoliageImpostorFrameDirection`;
///   - `FoliageSelectLodLevel` / `FoliageLodFade01` / `FoliageLodDitherThreshold` /
///     `FoliageLodDitherVisible`;
///   - `FoliagePivotWind` (trunk level 1 + branch level 2 around the local pivot).
#include "Shaders/KFoliageLodPivotWindGlsl.glsl.h"

/// @brief `#version 450` + `ExtraDefines` + `KFoliageLodPivotWindGlsl` + `Body`, ready to compile --
///        through the renderer's ONE assembler.
///
/// The companion of `BuildFoliageGlsl`: a stage that renders per-instance LOD trees includes this one
/// (and may include the meadow snippet too -- the two declare no conflicting symbol, and the LOD snippet
/// adds no binding).
///
/// The snippet declares NO parameter block at all (`CountShaderBlockMarkers(KFoliageLodPivotWindGlsl) ==
/// 0`), so the program is exactly THREE parts and there is nothing to splice:
///
///     [Preamble: "#version 450\n" + ExtraDefines]
///     [SourceText: KFoliageLodPivotWindGlsl]
///     [SourceText: Body]
///
/// The prologue is ONE `Preamble` part for the same reason as `BuildFoliageGlsl`: a `#define` emitted as
/// its own `Preamble` would be `MultiplePreambles`, and a `#define` before the directive would be
/// `PreambleVersionNotFirstLine`. `Body` is appended ONCE, at the END, and `AssembleShaderProgram`
/// validates the list (`Preamble` first, exactly one `#version`, no text twice).
///
/// @note NOT `noexcept`, unlike the pre-F2 version. `AssembleShaderProgram` reports a malformed desc
///       (`MAHO_CHECKF`) and allocates its result, so the old `noexcept` was already a promise the
///       implementation could not keep (`std::bad_alloc` would have terminated the process); nothing in
///       the tree called this function, and a throwing signature is the honest one. `Samples/Sandbox`'s
///       `B4` suite grades the bytes, not the exception specification.
[[nodiscard]] inline std::string BuildFoliageLodPivotWindGlsl(std::string_view Body,
	std::string_view ExtraDefines = {})
{
	std::string Preamble(KFoliageVersionLine.data(), KFoliageVersionLine.size());
	Preamble.append(ExtraDefines);

	const std::array<FShaderProgramPart, 3u> Parts = { {
		PreamblePart(Preamble),
		SourcePart(KFoliageLodPivotWindGlsl),
		SourcePart(Body),
	} };
	return AssembleShaderProgram(
		FShaderProgramDesc{ "Foliage.LodPivotWindStage", EShaderStageType::Compute, Parts });
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of `BuildFoliageLodPivotWindGlsl`, kept VERBATIM
///        as its byte-level ORACLE in `Samples/Sandbox/Private/B4_FoliageTests.h`.
///
/// The code the desc replaced: four appends and no block splice (the LOD snippet declares none). It keeps
/// the original `noexcept` because it is the OLD code, byte for byte -- an oracle that had been "tidied
/// up" would prove nothing.
/// @param Body         the same body `BuildFoliageLodPivotWindGlsl` appends.
/// @param ExtraDefines the same `#define` block it puts after the version line.
[[nodiscard]] inline std::string BuildFoliageLodPivotWindGlslLegacy(std::string_view Body,
	std::string_view ExtraDefines = {}) noexcept
{
	std::string Source;
	Source.reserve(std::strlen(KFoliageLodPivotWindGlsl) + Body.size() + ExtraDefines.size() + 32u);
	Source += "#version 450\n";
	Source += ExtraDefines;
	Source += KFoliageLodPivotWindGlsl;
	Source += Body;
	return Source;
}

} // namespace Maho
