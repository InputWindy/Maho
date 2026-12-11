/// @file
/// @brief The INDEPENDENT volumetric-cloud mechanism (`IVolumetricCloudService`): native `Texture3D`
///        Perlin-Worley / Worley-FBM cloud noise baked on the GPU, the Schneider Beer-Powder + Wrenninge
///        three-octave multiple-scattering light model, the two-lobe Henyey-Greenstein silver lining, a
///        height-envelope shaped by `CloudType`, a 4x4 Bayer amortized raymarch with a reprojected
///        history (`PrevViewProj` + 3x3 neighbourhood clamp) and a ground `CloudShadowMap`.
///
/// The five ideas this header has to get right, and why each one is not negotiable:
///
///   1. **The noise is a PERIODIC 3D tile, not a texture with a seam.** `CloudPerlin3D(P, Period)` and
///      `CloudWorley3D(P, Period)` hash the lattice coordinate AFTER `mod(cell, Period)`, so the 64^3 base
///      shape and the 32^3 detail volume tile infinitely in every direction with **zero seam**. That is
///      what lets one 64^3 `Texture3D` cover a 6 km sky: the shader samples `worldPos / TileMetres` with
///      `repeat` addressing and the neighbouring tiles are the same field, continued.
///
///   2. **Beer-Powder is an energy curve, not a knob.** `EvaluateBeerPowderCpu(d)` returns
///      `2 * exp(-d) * (1 - exp(-2 d))`: exactly `0` at `d == 0`, peaking at `d == ln(3)/2` and decaying
///      after, which is why a thin cloud EDGE glows while a thick core turns to "sugar powder". The GPU
///      calls the same expression tree, so a pixel and the CPU reference cannot disagree.
///
///   3. **Multiple scattering is what removes the black cloud base.** `EvaluateMultiScatteringCpu` sums
///      `a^n * exp(-d * b^n) * DualLobeHG(cos, g0 * c^n, g1 * c^n)` over three octaves. Because every
///      term is positive and the n = 0 term IS single scattering, the sum is strictly greater than single
///      scattering at every optical depth -- the cream-warm base and the silver rim are the same integral.
///
///   4. **The layer is a spherical shell, and the intersection is numerically stable.** A planet radius of
///      100 km would make the textbook quadratic lose ~700 m to cancellation at cloud altitude, so both
///      sides compute `perp = |cross(centre - origin, dir)|` and
///      `halfChord = sqrt((R - perp) * (R + perp))` instead: no subtraction of two huge squares anywhere.
///
///   5. **The 4x4 Bayer schedule is a bijection.** `ComputeBayer4x4OffsetCpu(frame)` maps the 16 frames of
///      a cycle onto the 16 ranks of the Bayer matrix, so the 16 frames cover all 16 pixels of a tile
///      EXACTLY once: a reprojected pixel always inherits a value that was marched one cycle ago at most.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` + the header-only
///       `Render.Interfaces` (the F2 assembly contract, exactly like `Atmosphere` / `PostProcess`). It
///       names no `Atmosphere` / `PostProcess` / `Terrain` / `Water` / `Foliage` / `VoxelSDF` /
///       `NanoMesh` / `GPUDriven` / `VirtualTexture` / `Projects/*` symbol -- every external texture the
///       pass consumes (the opaque scene's Reverse-Z depth) is a bare `FRHITextureHandle` supplied by the
///       caller. `VolumetricCloud.dll` therefore imports nothing but `MahoCore.dll + CRT + KERNEL32.dll`
///       and installs in a CLI / cook process with no device at all.
#pragma once

#include <Core/Base/Fatal.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

// The F2 assembly contract. This public header IS an assembly entry point (`BuildVolumetricCloudGlsl`), so
// it names `FShaderProgramDesc` / the part factories / `AssembleShaderProgram` -- the same reason
// `Atmosphere/IAtmosphere.h` and `PostProcess/IPostProcess.h` name it. Header-only: it propagates an
// include directory through `VolumetricCloud.Interfaces` and never a link edge onto `Render.dll`.
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 0) THE GENERATED TRUTH of the four parameter blocks (+ the ONE marker splice)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// A GPU parameter block used to be declared THREE times by hand -- the C++ mirror struct below, the
// `layout(...)` block declaration inside a `.glsl`, and a written-in byte count (`400` / `16u` / `32u`
// and `sizeof(FCloudBakePush)` in the pipeline AND at every push call). Nothing compared them.
//
// The declarative `Shaders/Blocks/<Name>.block` files are the ONE source of truth now:
// `maho_generate_ubo_layout(TARGET VolumetricCloud BLOCKS ...)` (cmake/MahoUboLayout.cmake) runs ONE
// pass per block at BUILD time and emits, into the build tree,
//
//   K<Prefix>BlockBytes       the whole block (for a `pushconstant` block: the push range size)
//   K<Prefix>Offset_<Field>   per-field byte offset
//   K<Prefix>Span_<Field>     per-field byte span
//   K<Prefix>Binding / Set    the descriptor slot of a descriptor-backed block
//   K<Prefix>BlockGlsl        the GLSL declaration, every member carrying `layout(offset = N)`
//
// The FOUR blocks:
//   CloudFrame         std140, slot 0, 400 B -- read by every stage that marchers / composites
//   CloudBakePush      std430 push constant, 16 B -- base shape AND detail erosion share it
//   CloudWeatherPush   std430 push constant, 16 B -- the weather-map bake
//   CloudShadowPush    std430 push constant, 32 B -- the ground shadow dispatch
//
// The generated headers carry no `#include` of their own on purpose (a standard header pulled in inside
// `namespace Maho` would be namespace pollution), so the `<cstdint>` / `<cstddef>` above are what they
// need. They are reached through the build-side `GeneratedUboLayout/` directory that
// `maho_generate_ubo_layout` exports on `VolumetricCloud.Interfaces` -- exactly the mechanism the
// `Shaders/*.glsl.h` literals below already use.
//
// `CloudDetail` is the plugin's ONE `Detail` namespace, not a new one: the CPU reference math in
// `Private/VolumetricCloudMath.h` opens the same namespace (that header includes THIS one first), so the
// generated offsets and the math helpers a test grades them with are named alike and live together.
namespace CloudDetail
{
#include "CloudBakePush.generated.h"
#include "CloudFrame.generated.h"
#include "CloudShadowPush.generated.h"
#include "CloudWeatherPush.generated.h"

/// @brief The ONE line a `.glsl` leaves where it used to declare a parameter block by hand.
inline constexpr std::string_view KUboBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief How many `KUboBlockMarker` occurrences `Source` carries.
///
/// `constexpr` on purpose: the marker count of an embedded `.glsl` is a BUILD-time fact, so the
/// `static_assert`s in `Private/VolumetricCloudShaders.h` pin it instead of leaving it to a run-time scan.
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

/// @brief ONE generated block of a source's `//@MAHO_UBO_BLOCK@` sequence: its text, spliced verbatim.
struct FUboBlock
{
	std::string_view Glsl = {};
};

/// @brief Replaces a source's `//@MAHO_UBO_BLOCK@` markers, in source order, with generated blocks.
///
/// **DIAGNOSTIC-ONLY (F2).** This is the PRE-DESC splice, kept VERBATIM as the byte-level ORACLE of
/// `Samples/Sandbox/Private/B4_VolumetricCloudTests.h`: every production assembler of this plugin -- the
/// six stage descs of `Private/VolumetricCloudShaders.h` and the public `BuildVolumetricCloudGlsl` --
/// turns the marker into a part INDEX instead (`Render/ShaderProgramDesc.h`: `MakeMarkedProgramParts` /
/// `AppendMarkedProgramParts`), so NO production path searches text any more. The only callers left are
/// the `...Legacy()` oracles, which is what lets the Sandbox assert that the migration changed no shader
/// byte.
///
/// Each generated text names its own slot (a uniform block spells `binding = N`, a push constant spells
/// neither `set` nor `binding`), so this function never has to know one; and a PERMUTATION cannot move a
/// descriptor either, because the declarations are independent file-scope globals and the only ordering
/// constraint is "a block precedes its first use" -- true of every marker position, since each marker sits
/// exactly where the hand-written declaration used to be.
///
/// A marker left over (more `.glsl` markers than the list has texts) or exhausted (fewer) is FATAL here,
/// at source-assembly time, instead of a `glslang` error that reads like a GLSL bug on the first frame
/// that needs the stage: the marker is the ONLY thing that fixes WHERE a declaration sits.
///
/// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes this function
/// together with them, at which point there is no text left to reconcile against.
///
/// @param Source the assembled GLSL, mutated in place.
/// @param Blocks the generated blocks that source declares, in marker order.
inline void SpliceUboBlocks(std::string& Source, std::span<const FUboBlock> Blocks)
{
	for (const FUboBlock& Block : Blocks)
	{
		const std::size_t At = Source.find(KUboBlockMarker);
		MAHO_CHECKF(At != std::string::npos,
			"an assembled cloud GLSL source declares MORE parameter blocks than its generated-block list "
			"has texts: a .glsl carries a '//@MAHO_UBO_BLOCK@' marker that no builder splices");
		if (At == std::string::npos)
		{
			// Unreachable in a checked build; returning the half-assembled source keeps this total in a
			// shipping build, where the shader then fails to compile loudly instead of the process
			// reading a string that silently lacks a declaration.
			return;
		}
		Source.replace(At, KUboBlockMarker.size(), Block.Glsl);
	}
	MAHO_CHECKF(Source.find(KUboBlockMarker) == std::string::npos,
		"a cloud GLSL source carries MORE '//@MAHO_UBO_BLOCK@' markers than its generated-block list "
		"splices: every marker must be matched by exactly one generated text");
}

} // namespace CloudDetail

// ── The descriptor slot and the three push ranges, read from the `.block` files ─────────────────
//
// Every number below is a generated constant (or a difference of two), so the shader declaration, the
// descriptor-set layout and the push call read ONE source. The `static_assert`s pin the FROZEN values the
// module and every authored stage depend on.

/// @brief The `set 0` uniform slot the frame block (`CloudFrame as uCloud`) occupies -- slot 0.
inline constexpr std::uint32_t KCloudFrameUniformBinding = CloudDetail::KCloudFrameBinding;

/// @brief How many `set 0` uniform slots a cloud stage declares (`binding + 1`).
inline constexpr std::uint32_t KCloudFrameUniformBindingCount = KCloudFrameUniformBinding + 1u;

/// @brief The push constant range of `Cloud.BakeVolume` -- `K...BlockBytes` IS
///        the `VkPushConstantRange::size` the pipeline declares.
inline constexpr std::uint32_t KCloudBakePushConstantBytes = CloudDetail::KCloudBakePushBlockBytes;

/// @brief The push constant range of `Cloud.BakeWeather`.
inline constexpr std::uint32_t KCloudWeatherPushConstantBytes = CloudDetail::KCloudWeatherPushBlockBytes;

/// @brief The push constant range of `Cloud.CloudShadow`.
inline constexpr std::uint32_t KCloudShadowPushConstantBytes = CloudDetail::KCloudShadowPushBlockBytes;

static_assert(KCloudFrameUniformBinding == 0u,
	"the frame block is FROZEN at slot 0: every cloud stage splices it and `BindUniformBuffer(0, Block)` is "
	"what fills it, so the generated `KCloudFrameBinding` is the ONE place that number lives");
static_assert(KCloudBakePushConstantBytes == 16u && KCloudWeatherPushConstantBytes == 16u
		&& KCloudShadowPushConstantBytes == 32u,
	"the three push ranges are FROZEN at 16 / 16 / 32 B: the bake row is one `uvec4`, the weather row is "
	"one `uvec4` and the shadow block is two (`vec4 uSquare` + `uvec4 uInfo`), all far inside the 128 B "
	"`VK_KHR_push_constant` guarantee");
static_assert(CloudDetail::KCloudBakePushBlockBytes == CloudDetail::KCloudWeatherPushBlockBytes,
	"the two noise-bake pushes are separate BLOCKS but the same SIZE: one `uvec4` row each, which is what "
	"lets one pipeline-layout helper serve both dispatches");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Frozen constants
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Edge of the base-shape `Texture3D` (`64^3` = 256 KiB of `R8G8B8A8_UNorm`).
inline constexpr std::uint32_t KCloudBaseShapeResolution = 64;

/// @brief Edge of the detail-erosion `Texture3D` (`32^3` = 32 KiB).
inline constexpr std::uint32_t KCloudDetailResolution = 32;

/// @brief Edge of the `WeatherMap2D` (`256^2` = 256 KiB of `R8G8B8A8_UNorm`).
inline constexpr std::uint32_t KCloudWeatherMapResolution = 256;

/// @brief Edge of the ground `CloudShadowMap` (`256^2` `R8_UNorm` = 64 KiB).
inline constexpr std::uint32_t KCloudShadowMapResolution = 256;

/// @brief The temporal tile edge (the plan's 4x4 Bayer schedule).
inline constexpr std::uint32_t KCloudBayerSize = 4;

/// @brief Pixels of one temporal tile (`4 * 4 == 16`, i.e. a 16-frame cycle).
inline constexpr std::uint32_t KCloudBayerTiles = KCloudBayerSize * KCloudBayerSize;

/// @brief The Wrenninge multiple-scattering octave ceiling.
inline constexpr std::uint32_t KCloudMaxMultiScatterOctaves = 3;

/// @brief How many weather channels the map carries (`Coverage` / `Absorption` / `CloudType` + spare).
inline constexpr std::uint32_t KCloudWeatherChannelCount = 4;

/// @brief Bytes of one texel of a noise volume (`R8G8B8A8_UNorm` == four 8-bit channels).
///
/// DELIBERATELY NOT a `sizeof` of a C++ record: this is an RHI IMAGE FORMAT's byte stride, and no C++ type
/// describes it (`GetFormatBytesPerPixel` lives in `Plugins/Rendering/RHI/Private/VulkanTypes.h`, private to `RHI.dll`
/// and not `constexpr`). Four 1-byte channels is what the `*_UNorm` volume's format declares, so the
/// expression says that and the pin below keeps the 4 B the format description spells.
inline constexpr std::uint32_t KCloudNoiseTexelBytes =
	static_cast<std::uint32_t>(4u * sizeof(std::uint8_t));
static_assert(KCloudNoiseTexelBytes == 4u, "R8G8B8A8_UNorm is four 8-bit channels per texel");

/// @brief How many pixels of the history the neighbourhood clamp reads (`3 x 3`).
inline constexpr std::uint32_t KCloudClampRadius = 1;

/// @brief The Bayer 4x4 rank matrix, row-major. Every value `0..15` appears exactly once.
inline constexpr std::uint32_t KCloudBayerMatrix[KCloudBayerTiles] = {
	0u, 8u, 2u, 10u,
	12u, 4u, 14u, 6u,
	3u, 11u, 1u, 9u,
	15u, 7u, 13u, 5u,
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The configuration block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The Wrenninge / Oz multiple-scattering approximation, one octave per term.
///
/// `ScatteredLight = sum_{n=0}^{N-1} A^n * exp(-d * B^n) * DualLobeHG(cos, G0 * C^n, G1 * C^n)`.
/// `A` is the per-octave energy, `B` the per-octave extinction reduction (a lower optical depth is what
/// lets octave 2 and 3 reach through a thick core) and `C` the per-octave phase blunting.
struct FCloudMultiScatterParams
{
	/// @brief Per-octave energy falloff `A` (clamped to `[0, 1]`; the plan's `0.5`).
	float A = 0.5f;

	/// @brief Per-octave optical-depth scale `B` (clamped to `(0, 1]`; the plan's `0.5`).
	float B = 0.5f;

	/// @brief Per-octave phase-anisotropy scale `C` (clamped to `[0, 1]`; the plan's `0.5`).
	float C = 0.5f;

	/// @brief Live octave count (`1` is single scattering, `3` is the plan's approximation).
	std::uint32_t Octaves = KCloudMaxMultiScatterOctaves;

	/// @brief Forward lobe anisotropy `g0` (+0.8: the silver lining).
	float ForwardG = 0.8f;

	/// @brief Back lobe anisotropy `g1` (-0.3: the soft wrap-around of a back-lit cloud).
	float BackG = -0.3f;

	/// @brief Weight of the forward lobe (`0..1`; the plan's `0.65`).
	float ForwardWeight = 0.65f;
};

/// @brief Everything the layer, the lighting, the march and the shadow map are configured with.
///
/// The defaults are the plan's fantasy defaults: a 1.2 km..2.4 km cumulus deck over a 100 km planet
/// (a subtle curvature, a stable shell intersection), `6 km` base-shape tiles, `700 m` detail tiles,
/// a 30 km weather tile advected at 6 m/s, the Schneider powder curve at full strength and the
/// Wrenninge three-octave multiple scattering.
struct FCloudConfig
{
	// ── The layer ─────────────────────────────────────────────────────────────────────────────
	/// @brief World Y of the cloud base, in metres.
	float LayerBottomY = 1200.0f;

	/// @brief World Y of the cloud top, in metres (`> LayerBottomY`; the thickness is the difference).
	float LayerTopY = 2400.0f;

	/// @brief Planet radius (metres). The layer is the spherical shell `[R + bottom, R + top]`.
	///
	/// 100 km rather than Earth's 6360 km on purpose: the shell intersection below is formulated so that
	/// it stays accurate at ANY radius, but a 100 km world also keeps the fantasy horizon in view.
	float PlanetRadius = 100000.0f;

	// ── The noise ─────────────────────────────────────────────────────────────────────────────
	/// @brief World size of ONE base-shape tile, in metres (64^3 texels over 6 km == 93 m per texel).
	float BaseShapeTileMetres = 6000.0f;

	/// @brief World size of ONE detail-erosion tile, in metres (32^3 over 700 m == 22 m per texel).
	float DetailTileMetres = 700.0f;

	/// @brief World size of the weather map (30 km of sky per tile).
	float WeatherTileMetres = 30000.0f;

	/// @brief How strongly the detail volume erodes the base shape (`0..1`).
	float DetailErosionStrength = 0.55f;

	/// @brief Added to the weather map's red channel before the coverage remap.
	float CoverageBias = 0.0f;

	/// @brief Extinction per metre at full density (`1 / metres`).
	float DensityScale = 0.055f;

	/// @brief Beer-Lambert absorption applied to the optical depth (metres^-1).
	float Absorption = 0.055f;

	// ── The weather animation ─────────────────────────────────────────────────────────────────
	/// @brief Horizontal wind direction in world XZ (normalised on use).
	FVec2 WindDirection{ 1.0f, 0.35f };

	/// @brief Wind speed in metres per second (advects the weather map, never the noise volume).
	float WindSpeed = 6.0f;

	// ── The lighting ──────────────────────────────────────────────────────────────────────────
	/// @brief The cloud's single-scattering albedo (a slightly blue-white fantasy cumulus).
	FVec3 ScatterColor{ 0.98f, 0.99f, 1.00f };

	/// @brief The sky ambient a cloud base receives from the hemisphere below it.
	FVec3 AmbientColor{ 0.34f, 0.44f, 0.62f };

	/// @brief How much of `AmbientColor` the shadowed side keeps (`0..1`).
	float AmbientStrength = 0.42f;

	/// @brief The Schneider powder mix (`0` = plain Beer, `1` = the full sugar-powder curve).
	float PowderStrength = 1.0f;

	/// @brief The Wrenninge / Oz multiple-scattering parameters.
	FCloudMultiScatterParams MultiScatter{};

	/// @brief Radiance multiplier applied before the LDR write (`0` disables the clouds entirely).
	float Exposure = 0.42f;

	// ── The march ─────────────────────────────────────────────────────────────────────────────
	/// @brief High-quality march steps across the shell intersect (`16..256`).
	std::uint32_t StepCount = 64;

	/// @brief Light-cone steps towards the sun per lit sample (`2..16`, the plan's 6).
	std::uint32_t LightStepCount = 6;

	/// @brief Furthest distance a cloud ray is marched (metres).
	float MaxMarchDistance = 22000.0f;

	/// @brief Amortize 1/16 of the pixels per frame (the 4x4 Bayer schedule + history reprojection).
	bool bTemporalReconstruction = true;

	/// @brief How much of the 3x3 neighbourhood clamp is applied to the reprojected history.
	///
	/// `1` = the history can never leave its own 3x3 colour box (the strongest anti-ghost protection, and what
	/// the plan asks for); `0` = a raw reprojection that trusts a moving pixel's stale value. Any value in
	/// between trades responsiveness against smear.
	float HistoryClampStrength = 1.0f;

	// ── The shadow map ────────────────────────────────────────────────────────────────────────
	/// @brief Bake / refresh the ground `CloudShadowMap` (`256^2` `R8_UNorm`).
	bool bEnableShadowMap = true;

	/// @brief World extent (metres) of the square the shadow map covers, centred on the camera.
	float ShadowWorldSize = 9000.0f;

	/// @brief Shadow-map march steps along the sun direction (`4..64`).
	std::uint32_t ShadowStepCount = 20;

	// ── The targets ───────────────────────────────────────────────────────────────────────────
	/// @brief Colour format the composite pipeline is built for (must match the consumer's target).
	ERHIFormat ColorFormat = ERHIFormat::R8G8B8A8_UNorm;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The GPU-facing value types (frozen layouts: static_assert'ed here AND mirrored in GLSL)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The whole per-frame cloud block (`400 B`, std140-compatible field for field).
///
/// Layout: `3 mat4` (192) + thirteen `vec4` (208) = 400. Every member after the matrices is a `vec4`, so
/// the std140 offsets are the C++ offsets -- which is what lets `KVolumetricCloudGlsl` declare the same
/// members in the same order.
struct FCloudGpuFrame
{
	/// @brief The frame's Reverse-Z `ViewProj` (the per-pixel ray is built from `InvViewProj`).
	FMat4 ViewProj;

	/// @brief `inverse(ViewProj)`: the Reverse-Z depth reconstruction the march needs.
	FMat4 InvViewProj;

	/// @brief The PREVIOUS frame's `ViewProj`: what the history is re-projected through.
	FMat4 PrevViewProj;

	/// @brief `xyz` == eye position, `w` == time in seconds.
	FVec4 CameraPosition{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `xyz` == unit vector TOWARDS the sun, `w` == sun intensity.
	FVec4 SunDirection{ 0.0f, 1.0f, 0.0f, 1.0f };

	/// @brief `x` == bottom Y, `y` == top Y, `z` == weather tile (m), `w` == density scale.
	FVec4 LayerParams{ 1200.0f, 2400.0f, 30000.0f, 0.055f };

	/// @brief `x` == planet centre Y (`-PlanetRadius`), `y` == inner radius, `z` == outer, `w` == 1/thickness.
	FVec4 PlanetParams{ -100000.0f, 101200.0f, 102400.0f, 1000.0f / 1200.0f };

	/// @brief `x` == base tile (m), `y` == detail tile (m), `z` == erosion strength, `w` == coverage bias.
	FVec4 NoiseParams{ 6000.0f, 700.0f, 0.55f, 0.0f };

	/// @brief `rgb` == cloud albedo, `w` == absorption per metre.
	FVec4 ScatterParams{ 0.98f, 0.99f, 1.00f, 0.055f };

	/// @brief `x` == A, `y` == B, `z` == C, `w` == octave count.
	FVec4 MultiScatter{ 0.5f, 0.5f, 0.5f, 3.0f };

	/// @brief `x` == g0, `y` == g1, `z` == forward weight, `w` == powder strength.
	FVec4 PhaseParams{ 0.8f, -0.3f, 0.65f, 1.0f };

	/// @brief `x` == step count, `y` == light steps, `z` == max march distance, `w` == ambient strength.
	FVec4 MarchParams{ 64.0f, 6.0f, 22000.0f, 0.42f };

	/// @brief `x` / `y` == target extent, `z` / `w` == its reciprocal (the pixel -> uv mapping).
	FVec4 ScreenParams{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief `x` == frame index, `y` == bayer tiles, `z` == full-resolution flag, `w` == clamp strength.
	FVec4 ReprojectParams{ 0.0f, 16.0f, 0.0f, 1.0f };

	/// @brief `rgb` == ambient colour, `w` == radiance exposure.
	FVec4 AmbientParams{ 0.34f, 0.44f, 0.62f, 0.42f };

	/// @brief `x` / `y` == weather uv offset, `z` == wind speed, `w` == shadow-map enable.
	FVec4 WindParams{ 0.0f, 0.0f, 6.0f, 1.0f };
};

static_assert(sizeof(FCloudGpuFrame) == CloudDetail::KCloudFrameBlockBytes,
	"`FCloudGpuFrame` is `KCloudFrameBlockBytes` bytes: 3 mat4 (192) + 13 vec4 (208) = 400, the std140 rows "
	"`Public/VolumetricCloud/Shaders/Blocks/CloudFrame.block` declares");
static_assert(offsetof(FCloudGpuFrame, ViewProj) == CloudDetail::KCloudFrameOffset_ViewProj
		&& offsetof(FCloudGpuFrame, InvViewProj) == CloudDetail::KCloudFrameOffset_InvViewProj
		&& offsetof(FCloudGpuFrame, PrevViewProj) == CloudDetail::KCloudFrameOffset_PrevViewProj
		&& offsetof(FCloudGpuFrame, CameraPosition) == CloudDetail::KCloudFrameOffset_CameraPosition
		&& offsetof(FCloudGpuFrame, SunDirection) == CloudDetail::KCloudFrameOffset_SunDirection
		&& offsetof(FCloudGpuFrame, LayerParams) == CloudDetail::KCloudFrameOffset_LayerParams
		&& offsetof(FCloudGpuFrame, PlanetParams) == CloudDetail::KCloudFrameOffset_PlanetParams
		&& offsetof(FCloudGpuFrame, NoiseParams) == CloudDetail::KCloudFrameOffset_NoiseParams
		&& offsetof(FCloudGpuFrame, ScatterParams) == CloudDetail::KCloudFrameOffset_ScatterParams
		&& offsetof(FCloudGpuFrame, MultiScatter) == CloudDetail::KCloudFrameOffset_MultiScatter
		&& offsetof(FCloudGpuFrame, PhaseParams) == CloudDetail::KCloudFrameOffset_PhaseParams
		&& offsetof(FCloudGpuFrame, MarchParams) == CloudDetail::KCloudFrameOffset_MarchParams
		&& offsetof(FCloudGpuFrame, ScreenParams) == CloudDetail::KCloudFrameOffset_ScreenParams
		&& offsetof(FCloudGpuFrame, ReprojectParams) == CloudDetail::KCloudFrameOffset_ReprojectParams
		&& offsetof(FCloudGpuFrame, AmbientParams) == CloudDetail::KCloudFrameOffset_AmbientParams
		&& offsetof(FCloudGpuFrame, WindParams) == CloudDetail::KCloudFrameOffset_WindParams,
	"every row of `CloudFrame` must sit at the generated std140 offset (192 / 208 / 224 .. 384). A field "
	"inserted in the MIDDLE of `Public/VolumetricCloud/Shaders/Blocks/CloudFrame.block` fails HERE, in "
	"every translation unit that includes this header -- instead of marching the wrong shell at run time");

/// @brief The 16 B push block of one noise-bake dispatch (`Cloud.BakeVolume`).
struct FCloudBakePush
{
	/// @brief Edge of the volume being written (`64` for the base shape, `32` for the detail volume).
	std::uint32_t Resolution = KCloudBaseShapeResolution;

	/// @brief `0` == Perlin-Worley base shape, `1` == Worley-FBM detail erosion.
	std::uint32_t Mode = 0u;

	/// @brief The first Worley frequency (the three octaves double from here).
	float BaseFrequency = 4.0f;

	/// @brief Reserved (`0`); keeps the block one std430 `uvec4` row.
	std::uint32_t Reserved = 0u;
};

static_assert(sizeof(FCloudBakePush) == CloudDetail::KCloudBakePushBlockBytes,
	"`FCloudBakePush` is `KCloudBakePushBlockBytes` bytes (16, one std430 `uvec4` row); that same number is "
	"the `VkPushConstantRange::size` the bake pipeline declares and every push call passes");
static_assert(offsetof(FCloudBakePush, Resolution) == CloudDetail::KCloudBakePushOffset_Resolution
		&& offsetof(FCloudBakePush, Mode) == CloudDetail::KCloudBakePushOffset_Mode
		&& offsetof(FCloudBakePush, BaseFrequency) == CloudDetail::KCloudBakePushOffset_BaseFrequency
		&& offsetof(FCloudBakePush, Reserved) == CloudDetail::KCloudBakePushOffset_Reserved,
	"the four `CloudBakePush` words must sit at 0 / 4 / 8 / 12: `uMode` selects the base shape and "
	"`uFrequency` seeds the Worley field, so a swap bakes a permanently wrong volume at scene load");

/// @brief The 16 B push block of one weather-map bake dispatch (`Cloud.BakeWeather`).
struct FCloudWeatherPush
{
	/// @brief Edge of the weather map.
	std::uint32_t Resolution = KCloudWeatherMapResolution;

	/// @brief Reserved / deterministic seed of the coverage field.
	std::uint32_t Seed = 0x9E3779B9u;

	/// @brief Reserved (`0`).
	std::uint32_t Reserved0 = 0u;

	/// @brief Reserved (`0`).
	std::uint32_t Reserved1 = 0u;
};

static_assert(sizeof(FCloudWeatherPush) == CloudDetail::KCloudWeatherPushBlockBytes,
	"`FCloudWeatherPush` is `KCloudWeatherPushBlockBytes` bytes (16) -- the push range the weather bake "
	"declares");
static_assert(offsetof(FCloudWeatherPush, Resolution) == CloudDetail::KCloudWeatherPushOffset_Resolution
		&& offsetof(FCloudWeatherPush, Seed) == CloudDetail::KCloudWeatherPushOffset_Seed
		&& offsetof(FCloudWeatherPush, Reserved0) == CloudDetail::KCloudWeatherPushOffset_Reserved0
		&& offsetof(FCloudWeatherPush, Reserved1) == CloudDetail::KCloudWeatherPushOffset_Reserved1,
	"the four `CloudWeatherPush` words must sit at 0 / 4 / 8 / 12");

/// @brief The 32 B push block of the ground shadow-map dispatch (`Cloud.CloudShadow`).
///
/// std430-mirrored as `vec4 uSquare` + `uvec4 uInfo`: `Center` + `WorldSize` fill the first three words of
/// `uSquare`, `StepCount` and `Resolution` fill the first two of `uInfo`.
struct FCloudShadowPush
{
	/// @brief `x` / `y` == world XZ the 256x256 square is centred on, in metres.
	FVec2 Center{ 0.0f, 0.0f };

	/// @brief World extent of that square, in metres.
	float WorldSize = 9000.0f;

	/// @brief Reserved (`0`); the fourth word of `uSquare`.
	float Reserved0 = 0.0f;

	/// @brief Live march steps along the sun direction.
	std::uint32_t StepCount = 20u;

	/// @brief Edge of the shadow map being written (`uInfo.y`).
	std::uint32_t Resolution = KCloudShadowMapResolution;

	/// @brief Reserved (`0`).
	std::uint32_t Reserved1 = 0u;

	/// @brief Reserved (`0`).
	std::uint32_t Reserved2 = 0u;
};

static_assert(sizeof(FCloudShadowPush) == CloudDetail::KCloudShadowPushBlockBytes,
	"`FCloudShadowPush` is `KCloudShadowPushBlockBytes` bytes (32, two std430 `vec4` rows) -- the push "
	"range the shadow dispatch declares and every push call passes");
static_assert(offsetof(FCloudShadowPush, Center) == CloudDetail::KCloudShadowPushOffset_Square,
	"`uSquare` starts at byte 0 and IS `Center` + `WorldSize` + `Reserved0` packed");
static_assert(offsetof(FCloudShadowPush, StepCount) == CloudDetail::KCloudShadowPushOffset_Info,
	"`uInfo` starts at byte 16 and IS `StepCount` + `Resolution` + the two reserved words");
static_assert(offsetof(FCloudShadowPush, WorldSize) == 8u && offsetof(FCloudShadowPush, Reserved0) == 12u
		&& offsetof(FCloudShadowPush, Resolution) == 20u && offsetof(FCloudShadowPush, Reserved1) == 24u
		&& offsetof(FCloudShadowPush, Reserved2) == 28u,
	"the intra-group packing (`uSquare.z` = world size, `uInfo.y` = resolution) is the one thing the two "
	"generated group offsets do not spell -- pinned here, by hand, exactly once");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Pure CPU reference helpers (the SAME expression tree as the GLSL -- MahoSandbox grades them)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `clamp(x, 0, 1)` (spelled out so the GLSL `clamp` and this are one expression).
[[nodiscard]] inline float CloudSaturate(float Value) noexcept
{
	return (Value > 0.0f) ? ((Value < 1.0f) ? Value : 1.0f) : 0.0f;
}

/// @brief The GLSL `smoothstep(Edge0, Edge1, X)` with the degenerate-window guard the shader also uses.
[[nodiscard]] inline float CloudSmoothstep(float Edge0, float Edge1, float X) noexcept
{
	const float Window = Edge1 - Edge0;
	if (!(std::fabs(Window) > 1.0e-6f))
	{
		return (X < Edge0) ? 0.0f : 1.0f;
	}
	const float T = CloudSaturate((X - Edge0) / Window);
	return T * T * (3.0f - 2.0f * T);
}

/// @brief The GLSL `mix(A, B, T)` (T is clamped, so a caller cannot extrapolate).
[[nodiscard]] inline float CloudMix(float A, float B, float T) noexcept
{
	return A + (B - A) * CloudSaturate(T);
}

/// @brief The Schneider `remap`: `Out = (Value - InMin) / (InMax - InMin)` clamped to `[0, 1]`, mapped onto
///        `[OutMin, OutMax]`.
///
/// This is the "dilate the Worley by the Perlin" remap both the bake kernel and the density function use. A
/// degenerate window collapses to the clamp of `Value`.
[[nodiscard]] inline float CloudRemapCpu(float Value, float InMin, float InMax, float OutMin,
	float OutMax) noexcept
{
	const float Window = InMax - InMin;
	if (!(std::fabs(Window) > 1.0e-6f))
	{
		return CloudMix(OutMin, OutMax, (Value > 0.0f) ? 1.0f : 0.0f);
	}
	const float T = CloudSaturate((Value - InMin) / Window);
	return OutMin + (OutMax - OutMin) * T;
}

/// @brief The threshold remap the density function is built on: `saturate((Value - Threshold) / (1 - Threshold))`.
///
/// The divisor is what makes BOTH ends behave: at `Threshold == 0` it is the identity (a fully covered sky
/// keeps the whole shape) and at `Threshold -> 1` it erodes everything away instead of dividing by zero. The
/// density chain uses it twice -- once with `1 - Coverage` and once with the erosion threshold -- so a clear
/// weather texel really produces exactly zero density rather than a degenerate 1.0.
[[nodiscard]] inline float CloudThresholdRemapCpu(float Value, float Threshold) noexcept
{
	const float SafeThreshold = CloudSaturate(Threshold);
	const float Denominator = (SafeThreshold < 1.0f - 1.0e-4f) ? (1.0f - SafeThreshold) : 1.0e-4f;
	return CloudSaturate((Value - SafeThreshold) / Denominator);
}

/// @brief The Schneider 2015 Beer-Powder curve: `Energy = 2 * exp(-d) * (1 - exp(-2 d))`.
///
/// Exactly `0` at `d == 0` (a cloud with no density cannot glow), rising monotonically to its peak
/// `4 / (3 sqrt(3))` at `d == ln(3) / 2` and decaying towards `0` after it. That peak-then-decay shape is
/// the whole optical effect: the thin rim of a cumulus catches the sun, the thick core turns to powder.
/// @param Density Optical depth of the sample (`< 0` is treated as `0`).
/// @param Strength Mix against the plain Beer term (`0` = no powder, `1` = the full curve).
[[nodiscard]] inline float EvaluateBeerPowderCpu(float Density, float Strength = 1.0f) noexcept
{
	const float D = (Density > 0.0f) ? Density : 0.0f;
	const float Beer = std::exp(-D);
	const float Powder = 1.0f - std::exp(-2.0f * D);
	return CloudSaturate(Strength) * (2.0f * Beer * Powder);
}

/// @brief The (normalised) Henyey-Greenstein phase: `(1 - g^2) / (4 pi (1 + g^2 - 2 g cos)^1.5)`.
///
/// Normalised so the integral over the sphere is exactly 1, which is what makes the two-lobe mix a
/// probability density rather than an arbitrary weighting.
[[nodiscard]] inline float CloudHenyeyGreensteinCpu(float CosTheta, float G) noexcept
{
	const float Anisotropy = (G > 0.99f) ? 0.99f : ((G < -0.99f) ? -0.99f : G);
	const float Cos = (CosTheta > 1.0f) ? 1.0f : ((CosTheta < -1.0f) ? -1.0f : CosTheta);
	const float Denominator = 1.0f + Anisotropy * Anisotropy - 2.0f * Anisotropy * Cos;
	const float Safe = (Denominator > 1.0e-6f) ? Denominator : 1.0e-6f;
	return (1.0f - Anisotropy * Anisotropy) / (4.0f * KPi * Safe * std::sqrt(Safe));
}

/// @brief The two-lobe HG phase the silver lining needs: a sharp forward lobe plus a soft back lobe.
///
/// `W * HG(cos, G0) + (1 - W) * HG(cos, G1)` with the plan's `G0 = +0.8`, `G1 = -0.3` and `W = 0.65`.
/// At `cos == 1` (looking down the sun ray) the forward lobe evaluates to `0.36 / (4 pi * 0.04^1.5)`, i.e.
/// ~90x the `cos == 0` side value -- that ratio IS the silver lining.
[[nodiscard]] inline float EvaluateDualLobeHgCpu(float CosTheta, float ForwardG, float BackG,
	float ForwardWeight) noexcept
{
	const float Weight = CloudSaturate(ForwardWeight);
	return CloudHenyeyGreensteinCpu(CosTheta, ForwardG) * Weight
		+ CloudHenyeyGreensteinCpu(CosTheta, BackG) * (1.0f - Weight);
}

/// @brief The Wrenninge / Oz multiple-scattering sum over the configured octaves.
///
/// `sum_{n=0}^{N-1} A^n * exp(-d * B^n) * DualLobeHG(cos, G0 * C^n, G1 * C^n)`.
/// Octave 0 is EXACTLY single scattering (`A^0 == B^0 == C^0 == 1`), every term is positive, so the sum
/// is strictly greater than single scattering for every `d > 0` -- which is precisely the property that
/// removes the dead-black cloud base ("奶油暖云底").
/// @param Density Optical depth along the sun ray for this sample (`< 0` is treated as `0`).
/// @param CosTheta `dot(viewDirection, sunDirection)` for the sample.
[[nodiscard]] inline float EvaluateMultiScatteringCpu(float Density, float CosTheta,
	const FCloudMultiScatterParams& Params) noexcept
{
	const float D = (Density > 0.0f) ? Density : 0.0f;
	const float A = CloudSaturate(Params.A);
	const float B = CloudSaturate(Params.B);
	const float C = CloudSaturate(Params.C);
	const std::uint32_t Octaves = (Params.Octaves < 1u)
		? 1u
		: ((Params.Octaves > KCloudMaxMultiScatterOctaves) ? KCloudMaxMultiScatterOctaves
														  : Params.Octaves);

	float Sum = 0.0f;
	float Amplitude = 1.0f;
	float DepthScale = 1.0f;
	float PhaseScale = 1.0f;
	for (std::uint32_t Octave = 0; Octave < Octaves; ++Octave)
	{
		Sum += Amplitude * std::exp(-D * DepthScale)
			* EvaluateDualLobeHgCpu(CosTheta, Params.ForwardG * PhaseScale, Params.BackG * PhaseScale,
				Params.ForwardWeight);
		Amplitude *= A;
		DepthScale *= B;
		PhaseScale *= C;
	}
	return (Sum > 0.0f) ? Sum : 0.0f;
}

/// @brief The three height-envelope shapes, blended by the weather map's `CloudType` channel.
///
/// `x` = the bottom ramp (a SMALL value is a flat, sharply defined base), `y` = where the top starts to
/// round off, `z` = the round-off width. Every row sums `y + z == 1`, i.e. the profile is exactly `0` at
/// the layer top and exactly `0` at its base -- the envelope never leaks past the shell.
struct FCloudHeightRamps
{
	float BottomRamp = 0.06f;
	float TopStart = 0.85f;
	float TopWidth = 0.15f;
};

/// @brief `CloudType` -> the three ramps (`0` = stratus, `0.5` = cumulus, `1` = cumulonimbus).
[[nodiscard]] inline FCloudHeightRamps CloudHeightRampsCpu(float CloudType) noexcept
{
	// Stratus: a wide flat slab (thin base ramp, the top rounds off in its last 15 %).
	constexpr FCloudHeightRamps KStratus{ 0.06f, 0.85f, 0.15f };
	// Cumulus: a dome -- the base is flat, the top rounds off over the upper 60 %.
	constexpr FCloudHeightRamps KCumulus{ 0.10f, 0.40f, 0.60f };
	// Cumulonimbus: a tower -- the base is razor flat and the anvil keeps its column to the top.
	constexpr FCloudHeightRamps KTower{ 0.04f, 0.88f, 0.12f };

	const float Type = CloudSaturate(CloudType);
	FCloudHeightRamps Out{};
	if (Type < 0.5f)
	{
		const float T = Type * 2.0f;
		Out.BottomRamp = CloudMix(KStratus.BottomRamp, KCumulus.BottomRamp, T);
		Out.TopStart = CloudMix(KStratus.TopStart, KCumulus.TopStart, T);
		Out.TopWidth = CloudMix(KStratus.TopWidth, KCumulus.TopWidth, T);
	}
	else
	{
		const float T = (Type - 0.5f) * 2.0f;
		Out.BottomRamp = CloudMix(KCumulus.BottomRamp, KTower.BottomRamp, T);
		Out.TopStart = CloudMix(KCumulus.TopStart, KTower.TopStart, T);
		Out.TopWidth = CloudMix(KCumulus.TopWidth, KTower.TopWidth, T);
	}
	return Out;
}

/// @brief The vertical density envelope at a normalised height (`0` == base, `1` == top).
///
/// `smoothstep(0, BottomRamp, h) * (1 - smoothstep(TopStart, TopStart + TopWidth, h))`. The first factor
/// is the flat base ("底部平实"), the second the rounded top ("顶部蓬松圆润"); both are exactly `0` at the
/// two boundaries, so the layer never bleeds outside its shell.
[[nodiscard]] inline float EvaluateCloudHeightProfileCpu(float HeightFraction, float CloudType) noexcept
{
	const FCloudHeightRamps Ramps = CloudHeightRampsCpu(CloudType);
	const float H = (HeightFraction > 0.0f) ? HeightFraction : 0.0f;
	const float Rise = CloudSmoothstep(0.0f, (Ramps.BottomRamp > 1.0e-4f) ? Ramps.BottomRamp : 1.0e-4f, H);
	const float TopEdge = Ramps.TopStart + Ramps.TopWidth;
	const float Fall = 1.0f - CloudSmoothstep(Ramps.TopStart,
		((TopEdge > Ramps.TopStart) ? TopEdge : Ramps.TopStart + 1.0e-4f), H);
	return Rise * Fall;
}

/// @brief The stable ray/sphere intersection: `near` / `far` of the two roots, `false` on a miss.
///
/// Uses `perp = |cross(centre - origin, dir)|` and `half = sqrt((R - perp) * (R + perp))` instead of the
/// textbook `b^2 - c` quadratic: at a 100 km planet radius the discriminant form loses hundreds of metres
/// to cancellation, while this form never subtracts two large squares. The GLSL `CloudRaySphere` is the
/// same expression tree, operation for operation.
[[nodiscard]] inline bool CloudRaySphereCpu(FVec3 Origin, FVec3 Direction, FVec3 Center, float Radius,
	float& OutNear, float& OutFar) noexcept
{
	const FVec3 ToCenter{ Center.X - Origin.X, Center.Y - Origin.Y, Center.Z - Origin.Z };
	const float Along = ToCenter.Dot(Direction);
	const FVec3 PerpVector = ToCenter.Cross(Direction);
	const float Perp = PerpVector.Length();
	if (!(Perp <= Radius))
	{
		OutNear = 0.0f;
		OutFar = 0.0f;
		return false;
	}
	const float HalfChord = std::sqrt(((Radius - Perp) > 0.0f ? (Radius - Perp) : 0.0f) * (Radius + Perp));
	OutNear = Along - HalfChord;
	OutFar = Along + HalfChord;
	return true;
}

/// @brief The interval a ray spends INSIDE a spherical shell (`[InnerRadius, OuterRadius]`).
///
/// Handles all four cases the cloud march must survive: the eye outside the shell looking in, the eye
/// inside the shell (the normal case -- a camera at 1.5 km inside a 1.2..2.4 km deck), the eye inside the
/// INNER sphere (below the deck, looking up) and a total miss.
/// @param OutT0 / OutT1 The parametric interval; `false` when it is empty or behind the origin.
[[nodiscard]] inline bool ComputeRaySphereShellIntersectionCpu(FVec3 Origin, FVec3 Direction, FVec3 Center,
	float InnerRadius, float OuterRadius, float& OutT0, float& OutT1) noexcept
{
	OutT0 = 0.0f;
	OutT1 = 0.0f;

	float OuterNear = 0.0f;
	float OuterFar = 0.0f;
	if (!CloudRaySphereCpu(Origin, Direction, Center, OuterRadius, OuterNear, OuterFar))
	{
		return false;
	}
	float InnerNear = 0.0f;
	float InnerFar = 0.0f;
	const bool bHitsInner = CloudRaySphereCpu(Origin, Direction, Center, InnerRadius, InnerNear, InnerFar);

	const FVec3 Offset{ Origin.X - Center.X, Origin.Y - Center.Y, Origin.Z - Center.Z };
	const float Distance = Offset.Length();

	if (Distance < InnerRadius)
	{
		// Below the deck: the shell starts where the ray LEAVES the inner sphere.
		if (!bHitsInner)
		{
			return false;
		}
		OutT0 = (InnerFar > 0.0f) ? InnerFar : 0.0f;
		OutT1 = OuterFar;
	}
	else
	{
		OutT0 = (OuterNear > 0.0f) ? OuterNear : 0.0f;
		OutT1 = OuterFar;
		if (bHitsInner && InnerNear > OutT0 && InnerNear < OutT1)
		{
			// Looking out through the inner sphere (a hole in the deck, e.g. a gap at the horizon).
			OutT1 = InnerNear;
		}
	}
	return (OutT1 > OutT0 + 1.0e-3f);
}

/// @brief The rank of one pixel of the 4x4 Bayer matrix (`0..15`, every value exactly once).
[[nodiscard]] inline constexpr std::uint32_t CloudBayerRankCpu(std::uint32_t X, std::uint32_t Y) noexcept
{
	return KCloudBayerMatrix[(Y & 3u) * KCloudBayerSize + (X & 3u)];
}

/// @brief The pixel of a 4x4 tile the given frame marches.
struct FCloudBayerOffset
{
	/// @brief Column inside the tile (`0..3`).
	std::uint32_t X = 0;

	/// @brief Row inside the tile (`0..3`).
	std::uint32_t Y = 0;
};

/// @brief `frameIndex % 16` -> the tile pixel the 4x4 Bayer schedule marches.
///
/// The inverse of `CloudBayerRankCpu`, and the reason the schedule is a bijection: over the 16 frames of a
/// cycle every one of the 16 pixels of a tile is marched EXACTLY once, so no pixel is ever skipped and no
/// pixel is ever marched twice before the whole tile has been refreshed.
[[nodiscard]] inline constexpr FCloudBayerOffset ComputeBayer4x4OffsetCpu(
	std::uint32_t FrameIndex) noexcept
{
	const std::uint32_t Rank = FrameIndex % KCloudBayerTiles;
	for (std::uint32_t Y = 0; Y < KCloudBayerSize; ++Y)
	{
		for (std::uint32_t X = 0; X < KCloudBayerSize; ++X)
		{
			if (KCloudBayerMatrix[Y * KCloudBayerSize + X] == Rank)
			{
				return FCloudBayerOffset{ X, Y };
			}
		}
	}
	return FCloudBayerOffset{ 0u, 0u };
}

/// @brief The inverse of a 4x4 matrix (column-major, MESA's cofactor formulation).
///
/// The march needs `inverse(ViewProj)` to undo a Reverse-Z projection and `FMat4` ships no inverse: an
/// engine-wide one would invite every consumer to invert a matrix per frame. Inverting ONCE per pass and
/// handing the result in `FCloudGpuFrame::InvViewProj` is the honest cost model.
/// @return `false` for a singular matrix (the outputs are then left untouched).
[[nodiscard]] inline bool CloudInvertMat4(const FMat4& In, FMat4& Out) noexcept
{
	const float* m = In.M;
	float        Inv[16];

	Inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14]
		+ m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
	Inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14]
		- m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
	Inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13]
		+ m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
	Inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13]
		- m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
	Inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14]
		- m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
	Inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14]
		+ m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
	Inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13]
		- m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
	Inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13]
		+ m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
	Inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14]
		+ m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
	Inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14]
		- m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
	Inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13]
		+ m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
	Inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13]
		- m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
	Inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10]
		- m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
	Inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10]
		+ m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
	Inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9]
		- m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
	Inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9]
		+ m[8] * m[1] * m[6] - m[8] * m[2] * m[5];

	const float Determinant = m[0] * Inv[0] + m[1] * Inv[4] + m[2] * Inv[8] + m[3] * Inv[12];
	if (!(std::fabs(Determinant) > 1.0e-12f))
	{
		return false;
	}
	const float Reciprocal = 1.0f / Determinant;
	for (int Index = 0; Index < 16; ++Index)
	{
		Out.M[Index] = Inv[Index] * Reciprocal;
	}
	return true;
}

/// @brief Reconstructs the world position of a pixel from the Reverse-Z depth, on the CPU.
///
/// `clip = (uv * 2 - 1, depth, 1)` then `world = InvViewProj * clip / w`. `depth` is the STORED value:
/// `1.0` at the near plane and `0.0` at the far plane, which is what `FMat4::Perspective` writes.
/// @return `false` for a degenerate `w` (a depth outside the projection's range).
[[nodiscard]] inline bool CloudReconstructWorldPositionCpu(const FMat4& InvViewProj, float UvX, float UvY,
	float DepthValue, FVec3& OutWorld) noexcept
{
	const FVec4 Clip{ UvX * 2.0f - 1.0f, UvY * 2.0f - 1.0f, DepthValue, 1.0f };
	const FVec4 World = InvViewProj * Clip;
	if (!(std::fabs(World.W) > 1.0e-6f))
	{
		return false;
	}
	const float Reciprocal = 1.0f / World.W;
	OutWorld = FVec3{ World.X * Reciprocal, World.Y * Reciprocal, World.Z * Reciprocal };
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The pass descriptions
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One cloud frame: the camera, the sun, the Reverse-Z depth it must respect and its target.
///
/// Every external texture is a PLAIN HANDLE: the cloud mechanism knows nothing about who produced the
/// scene depth. The caller owns that texture's state on entry (`ShaderRead`) and its barriers; the pass
/// only writes its own attachments.
struct FCloudRenderDesc
{
	/// @brief The frame's Reverse-Z `ViewProj`.
	FMat4 ViewProj;

	/// @brief `inverse(ViewProj)` (see `CloudInvertMat4`).
	FMat4 InvViewProj;

	/// @brief The previous frame's `ViewProj` (the history reprojection).
	FMat4 PrevViewProj;

	/// @brief Eye position in world space.
	FVec3 CameraPos{ 0.0f, 0.0f, 0.0f };

	/// @brief Unit vector TOWARDS the sun (normalised on use).
	FVec3 SunDirection{ 0.30f, 0.35f, 0.88f };

	/// @brief Sun radiance multiplier.
	float SunIntensity = 4.0f;

	/// @brief Animation time in seconds (advects the weather map only).
	float TimeSeconds = 0.0f;

	/// @brief The temporal cycle position (`% 16` selects the Bayer pixel of every 4x4 tile).
	std::uint32_t FrameIndex = 0;

	/// @brief Forces EVERY pixel to march this frame (static captures / deterministic regressions).
	bool bFullResolutionThisFrame = false;

	/// @brief The colour target the clouds are composited into (premultiplied alpha).
	FRHITextureHandle ColorTarget{};

	/// @brief The opaque scene's Reverse-Z depth (`D32_SFloat`, sampled, `ShaderRead`, `0.0` == sky).
	FRHITextureHandle SceneDepthTexture{};

	/// @brief Render area of the pass.
	FRHIExtent2D Extent{ 0, 0 };

	/// @brief Colour the target is cleared to when `bClearColor` is set.
	FRHIClearColor ClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

	/// @brief State the colour target is in on entry.
	ERHITextureState ColorCurrentState = ERHITextureState::Undefined;

	/// @brief Clear the target before compositing.
	bool bClearColor = true;

	/// @brief World XZ centre of the ground shadow map (forgotten / zero means "the camera's XZ").
	FVec2 ShadowCenter{ 0.0f, 0.0f };

	/// @brief Overrides `FCloudConfig::ShadowWorldSize` when `> 0`.
	float ShadowWorldSize = 0.0f;
};

/// @brief Live counters; every field is an observable a regression can assert on.
struct FCloudStats
{
	/// @brief Total cloud pass recordings.
	std::uint64_t CloudPasses = 0;

	/// @brief Total ground shadow-map recordings.
	std::uint64_t ShadowPasses = 0;

	/// @brief Total noise-bake recordings (one per `RecordNoiseBake`).
	std::uint64_t NoiseBakes = 0;

	/// @brief Frames recorded in the amortized (1/16 per frame) mode.
	std::uint64_t AmortizedFrames = 0;

	/// @brief Frames recorded at full resolution this frame.
	std::uint64_t FullResolutionFrames = 0;

	/// @brief Pixels the temporal schedule marched on the last pass (`width * height / 16`).
	std::uint64_t MarchPixelsLastFrame = 0;

	/// @brief Bytes of noise the bake wrote (`64^3 + 32^3 + 256^2` texels x 4 B).
	std::uint64_t NoiseBytes = 0;

	/// @brief Total `Initialize` calls that produced a live GPU half.
	std::uint64_t GpuInitializations = 0;

	/// @brief `true` when the noise volumes hold the output of a real bake.
	bool bNoiseBaked = false;

	/// @brief `true` when the device can write an `R8_UNorm` storage image (the shadow map's path).
	bool bShadowMapSupported = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The volumetric-cloud mechanism (implemented by the anonymous `VolumetricCloud.dll`).
///
/// Everything in the "CPU half" works with NO device: `EvaluateBeerPowderCpu`, the dual-lobe HG, the
/// multiple-scattering sum, the height envelope, the shell intersection, the Bayer schedule and the
/// Reverse-Z reconstruction are pure value math, so a cook / server / headless process installs the DLL
/// and grades the whole physical model with no `IRHI` at all. The GPU half is explicit recording, never a
/// hidden frame hook: `RecordNoiseBake` / `RecordCloudShadowPass` / `RecordCloudPass` write into the
/// CALLER's command list.
///
/// @note Threading: the uniform ring is reused across recorded passes, so two cloud passes must not be
///       recorded concurrently (record them from one thread, one pass at a time). Everything else is
///       `const` and safe to call from any thread.
class IVolumetricCloudService
{
public:
	virtual ~IVolumetricCloudService() = default;

	// ── CPU half ──────────────────────────────────────────────────────────────────────────────

	/// @brief Clamps the configuration and, when an RHI and a renderer are installed, creates the three
	///        noise volumes, the shadow map, the history pair, the pipelines and the uniform ring.
	///
	/// A cook process (no RHI) gets `true` with a fully live CPU half and `IsGpuReady() == false`.
	virtual bool Initialize(const FCloudConfig& Config) = 0;

	/// @brief Releases every GPU object (idempotent) and keeps the clamped configuration alive.
	virtual void ReleaseResources() = 0;

	/// @brief Releases everything (idempotent).
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief `true` when the GPU half (volumes, shadow map, history, pipelines, ring) is live.
	[[nodiscard]] virtual bool IsGpuReady() const noexcept = 0;

	/// @brief `true` once `RecordNoiseBake` has actually run a dispatch this session.
	[[nodiscard]] virtual bool IsNoiseBaked() const noexcept = 0;

	/// @brief The CLAMPED configuration the cloud layer runs with.
	[[nodiscard]] virtual FCloudConfig GetConfig() const noexcept = 0;

	/// @brief The CPU oracle of the bake: one BAKED texel of `Asset` (`0` base, `1` detail, `2` weather).
	///
	/// The value the GPU dispatch stores at that texel, quantised to UNORM8 the same way, so a probe that
	/// fetches texels back off the device can be graded against it.
	[[nodiscard]] virtual FVec4 EvaluateNoiseTexelCpu(std::uint32_t Asset, std::uint32_t X, std::uint32_t Y,
		std::uint32_t Z) const = 0;

	/// @brief The CPU oracle of the bake at an ARBITRARY tile coordinate (`Uv` in `[0, 1)^3` before wrapping).
	///
	/// `Uv` and `Uv + (1, 0, 0)` must return the same value -- that identity is the seam-free periodicity the
	/// whole 6 km tile depends on, and it is exactly what a regression can assert.
	[[nodiscard]] virtual FVec4 EvaluateNoiseFieldCpu(std::uint32_t Asset, FVec3 TileUv) const = 0;

	/// @brief Bakes one whole asset on the CPU into `Out` (tightly packed `R8G8B8A8`, `Resolution^3 * 4` B).
	/// @return `false` when `Out` is too small or `Asset` is unknown.
	[[nodiscard]] virtual bool BakeNoiseCpu(std::uint32_t Asset, std::span<std::uint8_t> Out) const = 0;

	/// @brief The extinction (1 / metre) of the cloud field at a world position, on the CPU.
	///
	/// The full chain the shader runs -- height envelope, coverage remap, detail erosion, rain thickening --
	/// against the plugin's own procedural noise, so a cook-time probe, an occlusion test or a regression can
	/// ask "how thick is the cloud HERE" without a device. `0` anywhere outside the shell.
	[[nodiscard]] virtual float EvaluateDensityCpu(FVec3 WorldPos, float TimeSeconds = 0.0f) const = 0;

	// ── GPU half ─────────────────────────────────────────────────────────────────────────────

	/// @brief Records the one-shot GPU compute bake of all three noise assets (`64^3`, `32^3`, `256^2`).
	///
	/// Three dispatches, ZERO blocking uploads: the volumes are written by `image3D` / `image2D` stores and
	/// left in `ShaderRead`. Idempotent in the sense that a second call simply bakes again (a seed change
	/// re-bakes deterministically); the pass is expected at scene load, never per frame.
	[[nodiscard]] virtual bool RecordNoiseBake(IRHI& Rhi, IRHICommandList& List) = 0;

	/// @brief Records the ground `CloudShadowMap` dispatch (sun-ray optical depth -> `R8_UNorm`).
	[[nodiscard]] virtual bool RecordCloudShadowPass(IRHI& Rhi, IRHICommandList& List,
		const FCloudRenderDesc& Desc) = 0;

	/// @brief Records the whole cloud frame: the raymarch into the history pair, then the composite.
	[[nodiscard]] virtual bool RecordCloudPass(IRHI& Rhi, IRHICommandList& List,
		const FCloudRenderDesc& Desc) = 0;

	/// @brief The baked base-shape `Texture3D` (`64^3` `R8G8B8A8_UNorm`, `ShaderRead`).
	[[nodiscard]] virtual FRHITextureHandle GetBaseShapeTexture() const noexcept = 0;

	/// @brief The baked detail-erosion `Texture3D` (`32^3` `R8G8B8A8_UNorm`, `ShaderRead`).
	[[nodiscard]] virtual FRHITextureHandle GetDetailErosionTexture() const noexcept = 0;

	/// @brief The baked `WeatherMap2D` (`256^2` `R8G8B8A8_UNorm`, `ShaderRead`).
	[[nodiscard]] virtual FRHITextureHandle GetWeatherMapTexture() const noexcept = 0;

	/// @brief The ground cloud-shadow map (`256^2` `R8_UNorm`, `ShaderRead`; `R == transmittance`).
	///
	/// 1.0 means "full sun reached the ground", 0.0 means "the cloud layer absorbed everything". A terrain /
	/// water / foliage shader samples it with the world XZ mapped through the same square the shadow pass
	/// used (`GetShadowCenter()` / `GetShadowWorldSize()`).
	[[nodiscard]] virtual FRHITextureHandle GetCloudShadowTexture() const noexcept = 0;

	/// @brief The ground square's centre the shadow map covers (world XZ, metres).
	[[nodiscard]] virtual FVec2 GetShadowCenter() const noexcept = 0;

	/// @brief The ground square's world extent the shadow map covers (metres).
	[[nodiscard]] virtual float GetShadowWorldSize() const noexcept = 0;

	/// @brief The ping-pong history texture the last pass wrote (`R16G16B16A16_SFloat`).
	[[nodiscard]] virtual FRHITextureHandle GetCloudHistoryTexture() const noexcept = 0;

	/// @brief Fills the std140 frame block a consumer (or its own recorder) uploads.
	[[nodiscard]] virtual bool BuildGpuFrame(const FCloudRenderDesc& Desc,
		FCloudGpuFrame& OutFrame) const = 0;

	[[nodiscard]] virtual FCloudStats GetStats() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup (`nullptr` when `VolumetricCloud.dll` is not installed).
[[nodiscard]] inline IVolumetricCloudService* GetVolumetricCloud() noexcept
{
	return GetService<IVolumetricCloudService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The standard GLSL snippet (`KVolumetricCloudGlsl`) every consumer stage includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The cloud model as GLSL, expression-for-expression identical to the CPU helpers above.
///
/// What a consuming stage must declare BEFORE this snippet: nothing. The snippet carries ONE
/// `//@MAHO_UBO_BLOCK@` where its hand-written `layout(set = 0, binding = 0) uniform CloudFrame { ... }
/// uCloud;` used to be, and `BuildVolumetricCloudGlsl` splices
/// `CloudDetail::KCloudFrameBlockGlsl` there (the `set 0, binding 0` block, see `FCloudGpuFrame`). The
/// per-stage resources it does NOT own -- `uBaseShape` / `uDetailNoise` / `uWeatherMap` / `uSceneDepth` /
/// `uPrevHistory` -- are declared by the stage at bindings 4 upward, the same slots
/// `BindSampledTexture` fills.
///
/// It provides:
///   - `CloudPlanetCenter` / `CloudLayerBase` / `CloudHeightFraction` (the spherical shell);
///   - `CloudRaySphere` / `CloudShellInterval` (the numerically stable intersection);
///   - `CloudHeightRamps` / `CloudHeightProfile` (the `CloudType` envelope);
///   - `CloudHenyeyGreenstein` / `CloudDualLobeHg` / `CloudMultiScattering` (the light model);
///   - `CloudBeerPowder` (the Schneider powder curve);
///   - `CloudRemap` / `CloudBayerRank` / `CloudReconstructWorldPosition`.
#include "Shaders/KVolumetricCloudGlsl.glsl.h"

/// @brief The ONE `#version` line every complete cloud program starts with (the F2 `Preamble`).
///
/// glslang accepts the directive only as the FIRST token of a stage, so it is spelled ONCE, here, and
/// becomes the text of the single `Preamble` part of every desc: the six `constexpr` stage descs of
/// `Private/VolumetricCloudShaders.h` and the per-call desc of `BuildVolumetricCloudGlsl` below. A body or
/// a snippet that carried its own directive would be REFUSED by `CheckShaderProgramDesc`
/// (`MultipleVersionDirectives` / `VersionOutsidePreamble`) instead of reaching the compiler.
inline constexpr std::string_view KCloudVersionLine = "#version 450\n";

static_assert(KCloudVersionLine.size() == 13u
		&& FirstLineOf(KCloudVersionLine) == "#version 450"
		&& CountVersionDirectives(KCloudVersionLine) == 1u,
	"the cloud preamble literal must stay '#version 450\\n': the ONE directive, on the FIRST line, at byte "
	"0 of every complete cloud program");

/// @brief The blocks `KVolumetricCloudGlsl` declares, in its `//@MAHO_UBO_BLOCK@` source order (one).
///
/// The manifest the DIAGNOSTIC-ONLY `CloudDetail::SpliceUboBlocks` oracle consumes, and the default block
/// list of `BuildVolumetricCloudGlsl` and of its oracle. The PRODUCTION part table below names the very
/// same generated text through `MakeMarkedProgramParts`, and the `static_assert`s pin the two to one list.
inline constexpr std::array<CloudDetail::FUboBlock, 1> KVolumetricCloudGlslBlocks = {{
	{ CloudDetail::KCloudFrameBlockGlsl },
}};

// The marker count is a COMPILE-TIME property of the embedded snippet: a `KVolumetricCloudGlsl.glsl` whose
// declaration was deleted without leaving the marker -- or whose marker was duplicated -- fails the build
// of every consumer, not the first frame. It is also the number of texts the default splice consumes, so
// this is what proves `BuildVolumetricCloudGlsl` can neither run out of markers nor leave one behind.
static_assert(CloudDetail::CountUboBlockMarkers(KVolumetricCloudGlsl)
		== KVolumetricCloudGlslBlocks.size(),
	"`KVolumetricCloudGlsl` keeps EXACTLY one '//@MAHO_UBO_BLOCK@' marker -- the `CloudFrame` declaration "
	"-- and that line is the ONLY place a builder may splice a generated declaration");

// The shared primitive splits on the SAME token this plugin's `.glsl` files carry, so a desc built with
// `MakeMarkedProgramParts` / `AppendMarkedProgramParts` consumes exactly the marker the oracle searches
// for. Two spellings of one token would be two mechanisms; this asserts there is one.
static_assert(KShaderBlockMarker == CloudDetail::KUboBlockMarker,
	"the renderer's `KShaderBlockMarker` and this plugin's `KUboBlockMarker` must be the same line: the "
	"part table and the DIAGNOSTIC-ONLY splice have to split on one marker");

/// @brief The parts of `KVolumetricCloudGlsl`: `[head][FRAME BLOCK][tail]`, positions from its ONE marker.
///
/// `MakeMarkedProgramParts` replaces the marker with the generated declaration and keeps every surrounding
/// byte, so this table is the whole snippet as DATA -- the COMPILE-time conversion the old `std::string` +
/// `Source.find` chain performed at run time. The five stage descs of `Private/VolumetricCloudShaders.h`
/// and the public builder below all reuse it, so the frame block can never be spliced at a second position
/// and can never be forgotten.
inline constexpr auto KVolumetricCloudSnippetParts = MakeMarkedProgramParts(KVolumetricCloudGlsl,
	std::array<FShaderProgramPart, 1>{ BlockPart(CloudDetail::KCloudFrameBlockGlsl) });

static_assert(KVolumetricCloudSnippetParts.size() == 3u,
	"the snippet is THREE parts: the text before its marker, the generated `CloudFrame` declaration, and "
	"the text after it -- `2 * markers + 1`");
static_assert(KVolumetricCloudSnippetParts[0].Type == EShaderProgramPartType::SourceText
		&& KVolumetricCloudSnippetParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KVolumetricCloudSnippetParts[1].Text == std::string_view(CloudDetail::KCloudFrameBlockGlsl)
		&& KVolumetricCloudSnippetParts[1].Binding.empty()
		&& KVolumetricCloudSnippetParts[2].Type == EShaderProgramPartType::SourceText,
	"part 1 of the snippet IS the generated `CloudFrame` declaration, and its `Binding` is EMPTY: the "
	"`.block` spells `binding = 0` itself, so the assembler emits no `#undef`/`#define` for a cloud block");
static_assert(CountVersionDirectives(KVolumetricCloudGlsl) == 0u,
	"`KVolumetricCloudGlsl` is a SNIPPET, not a stage: the ONE `#version` line belongs to the `Preamble` "
	"part, never to the snippet");

/// @brief `#version 450` + `ExtraDefines` + `KVolumetricCloudGlsl` + `Body`, assembled from typed parts.
///
/// The one canonical way to assemble a cloud-consuming stage: the CPU reference and every shader share the
/// snippet by text, so a pixel and a CPU probe can never disagree about the light model.
///
/// HOW IT IS ASSEMBLED (F2): the source is a `FShaderProgramDesc` walked by the renderer's ONE assembler
/// (`Render/ShaderProgramDesc.h`), so every piece of it says WHAT it is:
///
///   [0]        `Preamble`   `#version 450\n` + the caller's `ExtraDefines`, as ONE part -- glslang only
///                           accepts the directive as the first token, so the defines may never become a
///                           second preamble;
///   [1..3]     `KVolumetricCloudSnippetParts`   `[head][FRAME BLOCK][tail]`;
///   [4..]      the BODY's own marker sequence: one `[head][BLOCK]` run per marker, then the tail.
///
/// The BLOCK ORDER is the argument order and matches the pre-desc splice exactly: `Blocks[0]` is the
/// SNIPPET's declaration (its marker is the first one in the source) and `Blocks[1..]` belong to `Body`
/// (the ground shadow dispatch is the one stage that supplies a second one, its `CloudShadowPush`).
/// Nothing is searched, and `Body` is appended ONCE, after the snippet: the two defects the old
/// `std::string` chain could produce -- a re-emitted `#version`, a snippet spliced twice -- are a REFUSED
/// desc here instead of a glslang error.
///
/// NOTE ON BLOCK SLOTS: every cloud block bakes its slot into its `.block` (`CloudFrame` spells
/// `binding 0`; a push constant spells neither `set` nor `binding`), so each `BlockDeclaration` carries NO
/// `GD_UBO_BINDING` token and the assembler emits no `#undef` / `#define` line for it -- the spliced bytes
/// are exactly the generated text, which is what `CloudDetail::SpliceUboBlocks` used to produce.
/// @param Body         the consumer stage's own GLSL, appended verbatim after the snippet.
/// @param ExtraDefines optional `#define` block, placed in the SAME `Preamble` part as `#version`.
/// @param Blocks       the generated blocks `KVolumetricCloudGlsl` + `Body` declare, IN MARKER ORDER. The
///                     default is the frame block alone, which is what every stage except the ground
///                     shadow dispatch declares.
[[nodiscard]] inline std::string BuildVolumetricCloudGlsl(std::string_view Body,
	std::string_view ExtraDefines = {},
	std::span<const CloudDetail::FUboBlock> Blocks =
		std::span<const CloudDetail::FUboBlock>(KVolumetricCloudGlslBlocks))
{
	MAHO_CHECKF(!Blocks.empty(),
		"BuildVolumetricCloudGlsl needs at least the frame block: `KVolumetricCloudGlsl` declares ONE "
		"'//@MAHO_UBO_BLOCK@' marker, and a caller that supplies no block would hand glslang a stage that "
		"reads `uCloud` without ever declaring it");
	if (Blocks.empty())
	{
		// Unreachable in a checked build (the check above is fatal); total here so a shipping build fails
		// to COMPILE the stage loudly instead of indexing an empty span.
		return std::string{};
	}

	// `#version 450` and the caller's defines are ONE part, never two: a second `Preamble` is refused as
	// `MultiplePreambles`, and a second `#version` line is the very defect F2 exists to kill.
	std::string Preamble{ KCloudVersionLine };
	Preamble.append(ExtraDefines);

	std::vector<FShaderProgramPart> Parts;
	Parts.reserve(2u * Blocks.size() + 4u);
	Parts.push_back(PreamblePart(Preamble));

	// The snippet's ONE marker -> `[head][FRAME BLOCK][tail]` (the three parts
	// `KVolumetricCloudSnippetParts` holds for the default block). Built from `Blocks[0]` rather than from
	// the default table so a caller that supplies its OWN frame declaration keeps that exact text.
	AppendMarkedProgramParts(Parts, KVolumetricCloudGlsl,
		std::array<FShaderProgramPart, 1u>{ BlockPart(Blocks[0].Glsl) });

	// The BODY's markers, in order, as `BlockDeclaration` parts: the run-time twin of the `constexpr`
	// conversion the stage descs perform. `Blocks.subspan(1u)` is the tail of the caller's own list.
	std::vector<FShaderProgramPart> BodyBlocks;
	BodyBlocks.reserve(Blocks.size() - 1u);
	for (const CloudDetail::FUboBlock& Block : Blocks.subspan(1u))
	{
		BodyBlocks.push_back(BlockPart(Block.Glsl));
	}
	AppendMarkedProgramParts(Parts, Body, BodyBlocks);

	const FShaderProgramDesc Desc{ "VolumetricCloud.DynamicStage", EShaderStageType::Compute, Parts };
	return AssembleShaderProgram(Desc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the PRE-DESC assembly of `BuildVolumetricCloudGlsl`, kept VERBATIM.
///
/// This is the code the desc replaced, down to the `reserve`, the append order and the marker splice
/// (`CloudDetail::SpliceUboBlocks`, the plugin's last run-time marker search).
/// `Samples/Sandbox/Private/B4_VolumetricCloudTests.h` asserts that `BuildVolumetricCloudGlsl(Body, ...)`
/// and this function produce the same LENGTH, the same BYTES and the same SHA-256 -- for the default
/// one-block list AND for the two-block (frame + push) one -- which is how "moving the assembly onto a
/// `FShaderProgramDesc` changed no shader text" is a CI result instead of a claim.
///
/// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes it together
/// with them.
/// @param Body         the same body `BuildVolumetricCloudGlsl` appends.
/// @param ExtraDefines the same `#define` block `BuildVolumetricCloudGlsl` places after the version line.
/// @param Blocks       the same generated blocks, in the same marker order.
[[nodiscard]] inline std::string BuildVolumetricCloudGlslLegacy(std::string_view Body,
	std::string_view ExtraDefines = {},
	std::span<const CloudDetail::FUboBlock> Blocks =
		std::span<const CloudDetail::FUboBlock>(KVolumetricCloudGlslBlocks))
{
	std::string Source;
	Source.reserve(std::strlen(KVolumetricCloudGlsl) + Body.size() + ExtraDefines.size() + 32u);
	Source += "#version 450\n";
	Source += ExtraDefines;
	Source += KVolumetricCloudGlsl;
	Source += Body;
	CloudDetail::SpliceUboBlocks(Source, Blocks);
	return Source;
}

} // namespace Maho
