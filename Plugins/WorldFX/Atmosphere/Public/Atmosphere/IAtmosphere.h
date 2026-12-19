/// @file
/// @brief The INDEPENDENT physical-atmosphere mechanism (`IAtmosphereService`): Bruneton / Hillaire
///        multiple-scattering sky LUTs (Rayleigh + Mie + OZONE absorption), an analytic exponential
///        height fog, a native `Texture3D` Froxel volume fog (scatter/extinction + Beer-Lambert forward
///        integration) and a 4-cascade texel-snapped PSSM sun CSM -- plus the standard GLSL snippet a
///        consumer pass includes (`KAtmosphereGlsl`: cascade select + transition blend + 9-tap Poisson
///        PCF + height fog + Froxel sampling).
///
/// Why the sky is a PRECOMPUTE and not a gradient:
///   - The radiance arriving from a direction is `integral(sigma_s * T(x) * P(theta) * L_sun)` along the
///     view ray, where `T` is the transmittance through Rayleigh + Mie + ozone. That integral depends on
///     the planet radius, the scale heights and the sun angle, so it cannot be authored -- it has to be
///     evaluated. Three LUTs make it O(1) per pixel:
///       1. `TransmittanceLUT`   `(256x64)` `T(r, mu)` -- the optical depth to the top of the atmosphere;
///       2. `MultiScatteringLUT` `(32x32)`  Hillaire-2020 isotropic multiple scattering, which is what
///          removes the black horizon a single-scatter sky has;
///       3. `SkyViewLUT`         `(192x108)` the view-dependent sky radiance, horizon-dense mapping.
///   - Ozone is the detail that makes a fantasy dusk read as TEAL-BLUE overhead and WARM-PURPLE at the
///     horizon instead of a flat orange: its 550-600 nm band absorbs the green the Rayleigh tail leaves.
///
/// Why the fog is EXACT and the volume is a `Texture3D`:
///   - A height fog's optical depth along a ray has a closed form
///     (`rho0 * d * (1 - exp(-k*dy)) / (k*dy)`), so the CPU reference and the shader agree to float
///     precision -- except at `k*dy -> 0`, where the expression is `0/0`. The `|k*dy| < 1e-4` Taylor
///     branch (`1 - x/2 + x^2/6`) is that limit, and a horizontal ray through a valley is exactly the
///     case that would otherwise produce NaN.
///   - Homogeneous fog cannot make god rays. The Froxel volume evaluates the fog PER VOXEL with the
///     Henyey-Greenstein phase and the CSM shadow map, then integrates forward once per column -- so a
///     tree line carves real light shafts into the air, at a fixed 80x45x64 cost independent of the
///     screen resolution.
///
/// The Wave 2B.2 "three-piece" volume (all of it APPENDED, every pre-existing path unchanged):
///   1. **Temporal reprojection.** The scatter volume of frame `N` is blended with frame `N-1`'s
///      RESOLVED volume, which is reprojected per voxel with `PrevViewProj` and clamped to the 3x3
///      min/max box of the CURRENT frame's neighbourhood. Two `R16G16B16A16_SFloat` volumes ping-pong,
///      so the history is never a copy: the resolve reads one and writes the other. `TemporalBlendWeight`
///      (`0.9`) is what turns 1-sample-per-voxel-per-frame into a long, stable estimate, and the clamp is
///      what keeps that estimate from smearing a torch across the room the moment it moves.
///   2. **Local light injection.** Up to `KAtmosphereMaxLocalLights` (`64`) point / spot lights are
///      uploaded as one std430 SSBO (`set 0, binding = 12`) and evaluated PER FROXEL with the physical
///      inverse-square window `(1 - (d/R)^4)^2 / d^2`, the spot cone mask and the same Henyey-Greenstein
///      phase the sun uses. Without this a torch is invisible in the fog: the volume only knows the sun.
///   3. **3D spatial filter.** A 3x3x1 neighbourhood mean around the current voxel, mixed by
///      `SpatialFilterStrength`, runs BEFORE the Beer-Lambert integration. It is what removes the slice
///      banding and the single-sample noise the temporal resolve has not converged yet, and it costs one
///      dispatch over the same 80x45x64 grid.
///
/// A `Halton(2)` jitter stratifies the per-voxel depth sample inside its own exponential slice, so the
/// temporal accumulation sees a different sub-slice position every frame instead of the same aliased one.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` only. It names no
///       `PostProcess` / `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SpatialAccel` / `VoxelSDF` /
///       `SurfaceCache` symbol, so `Atmosphere.dll` imports nothing but
///       `MahoCore.dll + CRT + KERNEL32.dll` and installs in a CLI / cook process with no device at all
///       (the whole CPU reference math needs no `IRHI`).
#pragma once

#include <Core/Base/Fatal.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

// The PROGRAM ASSEMBLY CONTRACT (F2): `FShaderProgramDesc` + `AssembleShaderProgram`, the renderer's ONE
// shader assembler (`Plugins/Rendering/Render/Public/Render/ShaderProgramDesc.h`). It is a PUBLIC dependency of this
// header because `BuildAtmosphereGlsl` below is a public assembly entry point written in terms of a desc:
// a desc's type has to be visible wherever a desc is spelled or walked. The header is header-only and
// depends on `Core` only, so the plugin's "zero cross-plugin `.lib`" red line is untouched
// (`Atmosphere/CMakeLists.txt` carries the note).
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

namespace Maho
{

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 0a) THE GENERATED std140 TRUTH of the three uniform blocks (+ the ONE marker splice)
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
//
// A std140 block used to be declared THREE times by hand -- the C++ mirror struct below, the `std140`
// block declaration inside a `.glsl`, and a written-in byte count in `AtmosphereModule.cpp`. Nothing
// compared the three, so a field inserted in the middle of one of them shifted the other two silently.
//
// The declarative `Private/Shaders/Blocks/<Name>.block` files are the ONE source of truth now:
// `maho_generate_ubo_layout(TARGET Atmosphere BLOCKS ...)` (cmake/MahoUboLayout.cmake) runs ONE
// std140 pass at BUILD time and emits, into the build tree,
//
//   K<Prefix>BlockBytes       the whole block, padded to its largest alignment
//   K<Prefix>Offset_<Field>   per-field byte offset
//   K<Prefix>Span_<Field>     per-field byte span
//   K<Prefix>BlockGlsl        the GLSL declaration, every member carrying `layout(offset = N)`
//
// The `layout(offset = N)` of the GLSL text and the C++ constants below are the SAME arithmetic from
// the SAME process, so the CPU and the GPU halves cannot disagree about a byte; the `static_assert`s
// next to each mirror struct pin the compiler's own `offsetof` against them, which turns a reorder
// into a BUILD failure in every translation unit that includes this header -- instead of a scrambled
// frame at run time.
//
// The generated headers carry no `#include` of their own on purpose (a standard header pulled in
// inside `namespace Maho` would be namespace pollution), so the `<cstdint>` / `<cstddef>` above are
// what they need. They are reached through the build-side `GeneratedUboLayout/` directory that
// `maho_generate_ubo_layout` exports on `Atmosphere.Interfaces` -- exactly the mechanism the
// `Shaders/*.glsl.h` literals below already use.
//
// `AtmosphereDetail` is the plugin's ONE `Detail` namespace, not a new one: the CPU reference math in
// `Private/AtmosphereMath.h` opens the same namespace (that header includes THIS one first), so the
// generated offsets and the math helpers a test grades them with are named alike and live together.
namespace AtmosphereDetail
{
#include "AtmosphereFrame.generated.h"
#include "AtmosphereIbl.generated.h"
#include "AtmosphereLut.generated.h"
#include "AtmosphereVolume.generated.h"

/// @brief The ONE line a `.glsl` leaves where it used to declare a uniform block by hand.
///
/// A block declaration is not text that may be appended "somewhere convenient": the position it is
/// declared at is load-bearing (it must sit at FILE SCOPE, before every function that reads its
/// instance), so each `.glsl` keeps this marker at exactly the position its hand-written
/// `layout(...) uniform ...` declaration used to occupy.
///
/// WHO READS IT (after the F2 migration): `AtmosphereMarkedParts` below, ONCE per source, when that
/// source's static part table is built at COMPILE time -- so the marker's only job is to name the part
/// INDEX the generated declaration belongs at. No production assembly path searches for it any more:
/// `BuildAtmosphereGlsl` and the ten stage assemblers in `AtmosphereShaders.h` walk a
/// `FShaderProgramDesc` part list, and each block is a `BlockDeclaration` element AT its position. The
/// one remaining runtime reader is the DIAGNOSTIC-ONLY `SubstituteBlockMarker` oracle (see its note).
inline constexpr std::string_view KUboBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc splice: replaces an assembled source's ONE
///        `KUboBlockMarker` with the generated declaration.
///
/// The replacement is `#undef GD_UBO_BINDING` / `#define GD_UBO_BINDING <Binding>` followed by the
/// generated text. The macro is how the generator names the slot (`K<Prefix>BlockGlsl` spells
/// `binding = GD_UBO_BINDING`), so no shader text hard-codes a binding number.
///
/// The `#undef` is what lets ONE assembled source declare TWO blocks (a Froxel kernel reads the frame
/// block at slot 0 AND the volume block at slot 1): a macro redefinition with a different body is a
/// preprocessing error, and the preprocessor expands each `binding = GD_UBO_BINDING` in textual
/// order, so re-defining it before the second declaration cannot retroactively move the first one.
///
/// A source that lost its marker, or carries two, is FATAL here -- at source-assembly time, on the
/// frame that needs the variant -- instead of a `glslang` error that reads like a shader bug. (With
/// `MAHO_DO_CHECK` off the check vanishes and the same defect fails loudly at shader compile.)
///
/// @note **NO PRODUCTION PATH CALLS IT ANY MORE** -- that is this batch's result. Every one of the
///       plugin's eleven assembly points is a `FShaderProgramDesc` whose blocks are `BlockDeclaration`
///       parts at their positions (`KAtmosphereConsumerPrefixParts` / the ten stage descs in
///       `AtmosphereShaders.h`), so the plugin's production path carries no marker search, no marker
///       count check and no second append sequence. The only remaining callers are the DIAGNOSTIC-ONLY
///       `...Legacy()` builders (`BuildAtmosphereGlslLegacy` below, `BuildLutKernelSourceLegacy` /
///       `BuildFroxelVolumeKernelSourceLegacy` / the eleven stage oracles in `AtmosphereShaders.h`),
///       which `Samples/Sandbox/Private/B3_AtmosphereTests.h` reconciles byte for byte. Deleting this
///       function is the closing step of F2 and is deliberately NOT in this batch: the oracle is what
///       proves the migration changed no byte.
///
/// @param Source  the assembled GLSL, mutated in place.
/// @param Binding the `set 0` uniform slot, or a macro that expands to one.
/// @param Glsl    the generated `K<Prefix>BlockGlsl`.
inline void SubstituteBlockMarker(std::string& Source, std::string_view Binding, std::string_view Glsl)
{
	const std::size_t At = Source.find(KUboBlockMarker);
	MAHO_CHECKF(At != std::string::npos
			&& Source.find(KUboBlockMarker, At + KUboBlockMarker.size()) == std::string::npos,
		"an assembled GLSL source must carry the block marker '//@MAHO_UBO_BLOCK@' EXACTLY once: none "
		"means a .glsl lost the position of its declaration, two mean an ambiguous splice position");
	if (At == std::string::npos)
	{
		return;
	}

	std::string Replacement;
	Replacement.reserve(KUboBlockMarker.size() + Binding.size() + Glsl.size() + 48u);
	Replacement.append("#undef GD_UBO_BINDING\n#define GD_UBO_BINDING ");
	Replacement.append(Binding);
	Replacement.append("\n");
	Replacement.append(Glsl);
	Source.replace(At, KUboBlockMarker.size(), Replacement);
}

/// @overload
inline void SubstituteBlockMarker(std::string& Source, std::uint32_t Binding, std::string_view Glsl)
{
	const std::string Token = std::to_string(Binding);
	SubstituteBlockMarker(Source, std::string_view{ Token }, Glsl);
}

// 鈹€鈹€ The DESC vocabulary: typed parts, composed once, walked by the ONE assembler 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
//
// `AssembleShaderProgram` (`Render/ShaderProgramDesc.h`) walks ONE ordered part list and NEVER searches
// the text. Every uniform block of this plugin therefore enters a source as a `BlockDeclaration` PART,
// at the position its `.glsl` marker occupies -- and "the position" is converted from a marker into a
// LIST INDEX exactly ONCE, at COMPILE time, by `AtmosphereMarkedParts` below. From then on the declared
// order IS the list, the assembler splices each block where its element sits, and the plugin's
// production path contains no `Source.find(KUboBlockMarker)`, no `MAHO_CHECKF` about a marker count and
// no second append sequence. The only remaining runtime reader of the marker is the DIAGNOSTIC-ONLY
// `SubstituteBlockMarker` oracle above, retained because it is the code the descs replaced.
//
// WHY THE VOCABULARY LIVES IN THIS PLUGIN: `Render/ShaderProgramDesc.h` owns the part TYPES and the
// assembler; it deliberately ships no composition helpers (`Join` / `Marked` / `Preamble`), because a
// shared composition vocabulary would grow a second API on top of the contract. Every plugin spells its
// own, and this is this plugin's (`VirtualShadowMap`'s `VsmMarkedParts` / `VsmJoinParts` are the same
// decision). The names are prefixed `Atmosphere` so they can never be mistaken for the contract's own.

/// @brief The ONE line every COMPLETE atmosphere source starts with (the text of its `Preamble` part).
///
/// Written ONCE. Before the descs it was spelled at each assembly site
/// (`std::string("#version 450\n") + ...` in `BuildLutKernelSource`, `BuildAtmosphereGlsl`,
/// `BuildSkyPassVertexSource`), i.e. three places that could each prepend a second header; now it is the
/// text of exactly one part type, and `CheckShaderProgramDesc` proves that the `Preamble` is FIRST and
/// carries the ONLY `#version` of every program.
inline constexpr std::string_view KAtmosphereVersionLine = "#version 450\n";

/// @brief How many `KUboBlockMarker` lines `Source` carries.
///
/// `constexpr` on purpose: a marker count is a BUILD-time fact of an embedded literal, so the
/// `static_assert`s next to the part tables pin it instead of leaving the match to run time.
[[nodiscard]] constexpr std::size_t AtmosphereCountBlockMarkers(std::string_view Source) noexcept
{
	std::size_t Count = 0u;
	for (std::size_t At = Source.find(KUboBlockMarker); At != std::string_view::npos;
		At = Source.find(KUboBlockMarker, At + KUboBlockMarker.size()))
	{
		++Count;
	}
	return Count;
}

/// @brief Appends `Table` to `Parts` at `Cursor` -- the loop `AtmosphereJoinParts` is built from.
template <std::size_t Total, std::size_t Count>
constexpr void AtmosphereAppendParts(std::array<FShaderProgramPart, Total>& Parts, std::size_t& Cursor,
	const std::array<FShaderProgramPart, Count>& Table) noexcept
{
	for (std::size_t Index = 0u; Index < Count; ++Index)
	{
		Parts[Cursor++] = Table[Index];
	}
}

/// @brief Concatenates part tables IN ORDER -- the ONLY way two tables compose.
///
/// This is data composition, not text concatenation: the result is a static table whose elements are
/// the same `std::string_view`s, so the assembler still sees ONE list and the duplicate rule still
/// compares literals by identity across the whole program (a shared snippet spliced twice is refused
/// by `DuplicatedPart`, not by a comment).
template <std::size_t... Counts>
[[nodiscard]] constexpr std::array<FShaderProgramPart, (Counts + ... + 0u)> AtmosphereJoinParts(
	const std::array<FShaderProgramPart, Counts>&... Tables) noexcept
{
	std::array<FShaderProgramPart, (Counts + ... + 0u)> Parts{};
	std::size_t Cursor = 0u;
	(AtmosphereAppendParts(Parts, Cursor, Tables), ...);
	return Parts;
}

/// @brief The ONE `Preamble` of a complete program, as a one-part table (`#version` first, by contract).
[[nodiscard]] constexpr std::array<FShaderProgramPart, 1u> AtmospherePreambleParts(
	std::string_view Preamble = KAtmosphereVersionLine) noexcept
{
	return { { PreamblePart(Preamble) } };
}

/// @brief ONE ordinary fragment as a one-part table (an `addition` to an `AtmosphereJoinParts` list).
[[nodiscard]] constexpr std::array<FShaderProgramPart, 1u> AtmosphereSourceParts(std::string_view Text) noexcept
{
	return { { SourcePart(Text) } };
}

/// @brief The parts of ONE marker-carrying literal: `[head][block][slice]...[tail]` (`2 * N + 1` parts).
///
/// The position of every marker becomes the position of a `BlockDeclaration` element, ONCE, at COMPILE
/// time: from then on nothing searches the text. This is what turns "each `.glsl` keeps the marker at the
/// position its hand-written declaration occupied" into "each desc carries a block part at that index",
/// i.e. plan item F2's `Parts`-order-owns-the-position rule, without rewriting the frozen `.glsl` bodies.
///
/// A marker the list does not cover (or a list longer than the marker run) is a COMPILE-TIME fact of the
/// caller: `AtmosphereCountBlockMarkers(Literal) == Blocks.size()` is `static_assert`ed next to every
/// table, and the slice is clamped instead of left to underflow so a counting mistake cannot become an
/// out-of-bounds `substr`.
/// @param Literal the `.glsl` literal carrying the markers.
/// @param Blocks  the generated `K<Prefix>BlockGlsl` texts, IN MARKER ORDER.
/// @param Binding the `GD_UBO_BINDING` token of this source's slots.
///
///                It is the PREPROCESSOR token (the generated declaration spells
///                `binding = GD_UBO_BINDING`), so it is a `std::string_view` rather than an integer, and it
///                is always the token of the ONE slot the descriptor bind call reads -- `"0"` for the
///                frame / LUT block, `"1"` for the volume block. Every block of this plugin is a `std140`
///                block, so one marker run always shares ONE token; a storage block or a push constant
///                (which bakes its slot into its own `.block`) would pass `{}` and emit no `#define`.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, 2u * BlockCount + 1u> AtmosphereMarkedParts(
	std::string_view Literal, const std::array<std::string_view, BlockCount>& Blocks,
	std::string_view Binding) noexcept
{
	std::array<FShaderProgramPart, 2u * BlockCount + 1u> Parts{};
	std::size_t Cursor = 0u;
	std::size_t SegmentBegin = 0u;
	std::size_t SearchFrom = 0u;
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		const std::size_t Found = Literal.find(KUboBlockMarker, SearchFrom);
		const std::size_t MarkerAt = (Found == std::string_view::npos) ? Literal.size() : Found;
		const std::size_t SliceEnd = (MarkerAt > SegmentBegin) ? MarkerAt : SegmentBegin;
		Parts[Cursor++] = SourcePart(Literal.substr(SegmentBegin, SliceEnd - SegmentBegin));
		Parts[Cursor++] = BlockPart(Blocks[Index], Binding);
		SegmentBegin = (MarkerAt >= Literal.size()) ? Literal.size() : MarkerAt + KUboBlockMarker.size();
		SearchFrom = SegmentBegin;
	}
	Parts[Cursor++] = SourcePart(Literal.substr(SegmentBegin));
	return Parts;
}

} // namespace AtmosphereDetail

/// @brief The `set 0` uniform slot the LUT bake block (`AtmosphereLutBlock as uLut`) occupies.
///
/// FROZEN: it is the slot the three LUT kernels were authored against and the one
/// `IRHICommandList::BindUniformBuffer` binds, so the GLSL declaration (which names it through the
/// generated `GD_UBO_BINDING` macro) and the bind call read this ONE value.
inline constexpr std::uint32_t KAtmosphereLutUniformBinding = 0;

/// @brief The `set 0` uniform slot the per-frame block (`AtmosphereFrameBlock as uAtmosphere`) owns.
///
/// FROZEN for the same reason: every consumer (`KAtmosphereGlsl` and the four Froxel kernels) binds
/// it at slot 0, so it can never collide with the volume block below.
inline constexpr std::uint32_t KAtmosphereFrameUniformBinding = 0;

/// @brief The `set 0` uniform slot the Wave 2B.2 volume block (`AtmosphereVolumeBlock as uVolume`)
///        owns -- slot 1, immediately after the frozen frame block.
inline constexpr std::uint32_t KAtmosphereVolumeUniformBinding = 1;

/// @brief The `set 0` uniform slot the `Atmosphere.AerialPerspective` kernel declares its
///        `AtmosphereLutBlock` at -- slot 1, after the frame block the consumer prefix declares at 0.
///
/// The LUT block's fields are FROZEN (112 B); the two AP parameters ride in its unused `.w` channels
/// (`OzoneAbsorption.w` = start depth, `MultiScattering.w` = depth slice length), so no ABI changed.
inline constexpr std::uint32_t KAtmosphereAerialLutBinding = 1;

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 0) THE PHYSICAL UNIT CALIBRATION (the ONE authority every importer / project shares)
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
//
// A converted UE level authors its lighting in UE's units (lux for a directional light, lumens /
// candelas / an EV for a punctual one, 1/cm for the height fog) while this engine's `FRenderSceneEnvironment`
// and its BRDFs are radiometric. Until this block existed every importer re-derived that chain by hand,
// which is how a project ends up with a chains of magic numbers (`*0.85` clamped to `4.5`, `*0.08`,
// `*0.0008`, `*0.050`, `*0.35`) that no photograph, no reference and no other project agrees with.
//
// Everything below is INLINE MATH with no engine dependency (this header is `Math` + header-only
// `RHI.Interfaces`), so `ProjectImporter`, a converter tool and a cook process all evaluate the SAME
// expression, and a project layer never has to name a constant of its own.
//
// The reference radiometry the engine's shading uses (`KDEvaluateUnifiedBrdfTerms`, the SurfaceCache
// relight, `TSurfaceCacheLightGpu`) is the STANDARD `rho/pi * E` form: the diffuse BRDF carries the
// `1/pi`, so the incoming `L` a directional light publishes is the IRRADIANCE `E` on a plane
// perpendicular to it -- which is exactly what UE means by a directional light's intensity in LUX.
// No `1/pi`, no `0.85`, no ceiling: the authored lux is the physically correct value and the
// EXPOSURE system (manual EV100 or the 64-bin histogram) is what maps it to a display image.

/// @brief The authoring unit of a UE punctual light's `Intensity` (UE's `ELightUnits`).
///
/// Mirrors `ProjectImporter`'s `FProjectLightDesc::EIntensityUnit` ordinal for ordinal, but lives in
/// the ENGINE so a converter, a project and a test can all name the unit without including the
/// importer's private types.
enum class EAtmosphereLightUnitType : std::uint8_t
{
	Lumens   = 0, ///< luminous flux (`lm`): the pre-UE5 default
	Candelas = 1, ///< luminous intensity (`cd`): `I = lm / (4*pi)` for a full-sphere emitter
	Unitless = 2, ///< UE's legacy artist scale: carried through unchanged (it IS the radiance)
	Ev       = 3, ///< exposure value: `radiance = 2^EV` by definition
};

/// @brief The finite clamp every calibration function shares (`+/-` this is already a broken manifest).
inline constexpr float KAtmosphereUnitSanityLimit = 1.0e6f;

/// @brief `true` when `Value` is a real number a shader can consume (rejects NaN / Inf).
[[nodiscard]] inline bool AtmosphereUnitIsFinite(float Value) noexcept
{
	return (Value == Value) && (Value > -KAtmosphereUnitSanityLimit)
		&& (Value < KAtmosphereUnitSanityLimit);
}

/// @brief UE directional-light illuminance (LUX) -> this engine's linear sun radiance.
///
/// The engine's BRDF already divides by `pi`, so the value a directional light publishes is the
/// ILLUMINANCE on a plane perpendicular to the light, and UE's `Lux` is that same quantity measured
/// the same way: the conversion is the IDENTITY. What this function really buys is the ONE place
/// that states it, plus the guard rails a manifest needs:
///   - a negative (or NaN) authored illuminance becomes `0` instead of lighting the world from
///     nowhere -- "a light that does not exist" is a legal authoring state, an inverted one is not;
///   - the value is clamped to the physical ceiling of daylight (`KAtmosphereMaxSunLux`) purely as a
///     NUMERIC guard (a corrupt bundle must not produce an `inf` that poisons every pixel).
///
/// @note There is deliberately NO artistic multiplier. A level authored at 15 lux renders at 15 lux,
///       and the exposure chain (auto or `ManualEV100`) is what makes that read on a display --
///       exactly the UE model, and the reason a `0.85x` / `4.5` ceiling used to be needed at all.
inline constexpr float KAtmosphereMaxSunLux = 1.0e5f;

[[nodiscard]] inline float AtmosphereLuxToLinearSunRadiance(float Lux) noexcept
{
	if (!AtmosphereUnitIsFinite(Lux) || !(Lux > 0.0f))
	{
		return 0.0f;
	}
	// `NdotL == 1` is the plane UE measures lux on, so the irradiance the BRDF expects IS the lux.
	return (std::min)(Lux, KAtmosphereMaxSunLux);
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 0b) THE SKY'S SUN-ILLUMINANCE SCALING -- the ONE statement of `radiance = transfer * illuminance`
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
//
// The three LUT integrals are TRANSFER functions, not radiances, and the multiple-scattering LUT is the
// reason the distinction is load-bearing rather than pedantic: it is baked against a UNIT sun so that it
// depends on the planet and NOT on the light, which is the entire point of a transfer LUT. Both halves of
// this repository say so in one line each:
//   - UE 5.6: `Engine/Shaders/Private/SkyAtmosphere.usf:1165` --
//     `float3 OneIlluminance = float3(1.0f, 1.0f, 1.0f);  // Assume a pure white light illuminance for the
//     LUT to act as a transfer (be independent of the light, only dependent on the earth)`;
//   - Maho: `KMultiScatteringBody.glsl` bakes `Psi = SecondOrder / (1 - Fms)` from the same
//     unit-illuminance integral (`AtmosphereMarchSingleScattering` never sees the sun's illuminance).
//
// The radiance is therefore `transfer * SunIlluminance`, applied ONCE, after the whole in-scatter -- both
// the single-scattered term and the multiple-scattered one -- has been accumulated. That is exactly the
// shape UE applies inside `IntegrateSingleScatteredLuminance` (`SkyAtmosphere.usf:697`):
//
//     S = ExposedLight0Illuminance * (PlanetShadow0 * TransmittanceToLight0 * PhaseTimesScattering0
//                                     + MultiScatteredLuminance0 * Medium.Scattering);
//
// i.e. the illuminance is OUTSIDE the parentheses, so it scales the single- AND the multiple-scattering
// term by the same number.
//
// WHY THIS IS A NAMED FUNCTION AND NOT JUST A `*` IN THE SHADER: a kernel that stores the transfer as if
// it were a radiance renders a sky whose brightness does not depend on the sun at all. At this engine's
// demo sun that is invisible (a dimensionless ~0.05 reads as a pale grey-blue and nobody looks twice);
// in a world authored in physical lux it is 3..24/255 of pure black, and NO amount of authoring the sun,
// the sky colour or the exposure fixes it, because the sky never read any of them. That was defect D3 of
// the Round 3B report, and `KSkyViewBody.glsl` was the kernel that had drifted.
//
// So the rule is stated here ONCE, as a pure function both halves can be graded against
// (`Tests/Atmosphere.SunIlluminanceScaling`), and `KSkyViewBody.glsl` applies the token
// `KAtmosphereSkyRadianceSunIlluminanceToken` below -- a `static_assert` in the plugin's shader
// assembly path pins the literal to it, so the kernel cannot silently lose the factor again.

/// @brief The exact GLSL expression a sky LUT kernel scales its accumulated radiance with.
///
/// Pinned twice: the plugin `static_assert`s that its `KSkyViewBody` literal contains this token, and
/// `Tests/Atmosphere.SunIlluminanceScaling` re-checks the same literal, so deleting the multiply from the
/// kernel is a BUILD failure and a red CTest, not a picture somebody has to notice.
inline constexpr std::string_view KAtmosphereSkyRadianceSunIlluminanceToken = "uLut.uSunIlluminance.rgb";

/// @brief The exact GLSL arithmetic a sky LUT kernel terminates a GROUND-HITTING view ray with.
///
/// The sky-view LUT's V axis maps the whole sphere, so half of its texels describe rays that end on the
/// planet. Such a ray does not end at zero: the light that comes back along it is the planet's own
/// Lambertian bounce -- `albedo / PI` of the sunlight that lands there, seen through the view
/// transmittance -- which is UE's ground bounce, the `Ground && tMax == tBottom` branch of
/// `IntegrateSingleScatteredLuminance` (`Engine/Shaders/Private/SkyAtmosphere.usf:766-777`). The albedo
/// rides in `FAtmosphereLutUniforms::Geometry.w` as one Rec.709 luminance
/// (`AtmosphereGroundAlbedoLuminance`), which is why the term is spelled `... Geometry.w / PI`.
///
/// Without it the lower hemisphere of the LUT carries only the aerial perspective of a few hundred metres
/// of air: below the quantisation step of any authored exposure window, i.e. a pure black hole under a
/// bright sky wherever the level's geometry does not reach the horizon.
///
/// Pinned twice, like the illuminance token: the plugin `static_assert`s that its `KSkyViewBody` literal
/// carries this term AND that it precedes the illuminance multiply (the term is a transfer per unit sun
/// illuminance, so a kernel that added it afterwards would light the ground with a squared sun), and
/// `Tests/Atmosphere.GroundRayRadiance` re-checks the same two facts plus the radiometry.
inline constexpr std::string_view KAtmosphereSkyViewGroundBounceToken = "uLut.uGeometry.w / KATM_PI";

/// @brief `radiance = transfer * SunIlluminance`, per channel: the ONE sky/illuminance contract.
///
/// @param UnitIlluminanceTransfer The LUT integration's output: radiance PER UNIT of incoming sun
///                                illuminance (what `KSkyViewBody.glsl` accumulates, what the
///                                `MultiScatteringLUT` stores).
/// @param SunIlluminance          The sun's illuminance (`rgb`, HDR, linear) -- `FAtmosphereParams::
///                                SunIlluminance`, i.e. `SunColor * SunIntensity` in the scene's units.
/// @return `UnitIlluminanceTransfer * SunIlluminance`, PER CHANNEL. A channel whose illuminance is
///         negative, zero or not finite contributes nothing -- "a sun that does not exist emits no sky"
///         is a legal authoring state, an inverted one is not, which is the rule every other calibration
///         function here follows. Per CHANNEL on purpose: one corrupt channel must not take the two
///         physical ones down with it (a red-only sun still scatters its red).
[[nodiscard]] inline FVec3 AtmosphereScaleSkyRadianceBySunIlluminance(const FVec3& UnitIlluminanceTransfer,
	const FVec3& SunIlluminance) noexcept
{
	const auto ScaleChannel = [](float Transfer, float Illuminance) noexcept
	{
		return (AtmosphereUnitIsFinite(Illuminance) && Illuminance > 0.0f) ? (Transfer * Illuminance) : 0.0f;
	};
	return FVec3{ ScaleChannel(UnitIlluminanceTransfer.X, SunIlluminance.X),
		ScaleChannel(UnitIlluminanceTransfer.Y, SunIlluminance.Y),
		ScaleChannel(UnitIlluminanceTransfer.Z, SunIlluminance.Z) };
}

/// @brief UE punctual-light intensity -> this engine's linear radiance (`FRenderSceneLight::Color`).
///
/// `FRenderSceneLight::Color` is the RADIANCE the clustered-light kernel multiplies by its physical
/// `1 / d^2` window, i.e. it plays the role of the light's LUMINOUS INTENSITY in candelas. The three
/// authoring units therefore map as:
///   - `Lumens`   -> `lm / (4*pi)`: a point light radiates its flux over the whole sphere (this is the
///                   `0.0796` the old `*0.08` approximated, now derived instead of guessed);
///   - `Candelas` -> unchanged: the author already gave the intensity;
///   - `Unitless` -> unchanged: UE's legacy scale is whatever the artist tuned against this engine;
///   - `EV`       -> `2^EV`: an exposure value IS a power-of-two radiance by definition (clamped to
///                   `+/-16` stops so a corrupt manifest cannot overflow `exp2`).
///
/// The result is clamped into `[0, KAtmosphereUnitSanityLimit]`; a NaN / negative intensity yields `0`.
[[nodiscard]] inline float AtmosphereLumensToPointRadiance(float Intensity,
	EAtmosphereLightUnitType Unit) noexcept
{
	if (!AtmosphereUnitIsFinite(Intensity) || !(Intensity > 0.0f))
	{
		return 0.0f;
	}
	constexpr float KFourPi = 4.0f * 3.14159265358979323846f;
	float Radiance = Intensity;
	switch (Unit)
	{
	case EAtmosphereLightUnitType::Candelas:
		Radiance = Intensity;
		break;
	case EAtmosphereLightUnitType::Ev:
		Radiance = std::exp2((std::max)(-16.0f, (std::min)(Intensity, 16.0f)));
		break;
	case EAtmosphereLightUnitType::Lumens:
		Radiance = Intensity / KFourPi;
		break;
	case EAtmosphereLightUnitType::Unitless:
	default:
		Radiance = Intensity;
		break;
	}
	if (!AtmosphereUnitIsFinite(Radiance) || !(Radiance >= 0.0f))
	{
		return 0.0f;
	}
	return (std::min)(Radiance, KAtmosphereUnitSanityLimit);
}

/// @brief `ln(2)`: the base change between UE's base-2 height falloff and this engine's natural `exp`.
inline constexpr float KAtmosphereLn2 = 0.69314718f;

/// @brief UE `ExponentialHeightFog.fogDensity` -> this engine's per-METRE extinction (`1/m`).
///
/// The authored number is NOT a `1/cm` coefficient. UE 5.6's renderer says so in one place
/// (`Engine/Source/Runtime/Renderer/Private/SceneCore.cpp:403-404`):
///
///     FogData[0].Density       = State.FogDensity / 1000.0f;       // authored -> 1/cm
///     FogData[0].HeightFalloff = State.FogHeightFalloff / 1000.0f; // authored -> 1/cm
///
/// and it is that `/1000`-ed value which multiplies the CENTIMETRE height integral. This engine's
/// `FHeightFogParams` integrates METRES and one metre is `100 cm`, so the two factors compose:
///
///     density_per_m = (Density / 1000) * 100 = Density * 0.1
///
/// e.g. the `0.02` shipped by a UE level is `0.002 /m`, i.e. a 10 m view keeps `e^-0.02` = 98 %.
///
/// @warning The `* 100` this function used to apply took the AUTHORED value as if it were already
///          `1/cm` and skipped UE's `/1000`: `0.02` became `2.0 /m` instead of `0.002 /m` -- exactly
///          1000x too dense, `e^-10` = 0.0045 % at 5 m, which is a screen of grey-black soup rather
///          than fog. The factor is `0.1`, and it is stated here ONCE for every project and converter.
///
/// @note A negative / NaN input yields `0` (no fog), never a negated optical depth (which would
///       AMPLIFY light along the ray -- the one way fog can make a frame brighter than the scene).
[[nodiscard]] inline float AtmosphereCmFogDensityToPerMeter(float UeFogDensity) noexcept
{
	if (!AtmosphereUnitIsFinite(UeFogDensity) || !(UeFogDensity > 0.0f))
	{
		return 0.0f;
	}
	return (std::min)(UeFogDensity * 0.1f, KAtmosphereUnitSanityLimit);
}

/// @brief UE `ExponentialHeightFog.fogHeightFalloff` -> this engine's natural-exponential `1/m` rate.
///
/// Two physically independent conversions compose, and BOTH are visible in UE 5.6's
/// `SceneCore.cpp:403-404`:
///
///   1. the same `/1000` as the density (authored -> `1/cm`) followed by the `* 100` that turns a
///      CENTIMETRE height axis into a METRE one => `H * 0.1` in `1/m`;
///   2. UE evaluates the height factor as `pow(2, -k * dh)` -- a BASE-2 e-folding -- while
///      `FHeightFogParams` and the fog shader use `exp(-k * dh)` (natural base), so the rate is
///      rescaled by `ln(2) = 0.69314718`.
///
///     falloff_per_m = H * 0.1 * ln(2)
///
/// e.g. a UE `0.2` is `0.01386 /m` (a ~72 m e-folding layer). Dropping step 2 would make the layer
/// `1/ln(2)` = 1.44x too tall, which is how a tight ground haze turns into a whole-level haze.
[[nodiscard]] inline float AtmosphereUeFogHeightFalloffToPerMeter(float UeHeightFalloff) noexcept
{
	if (!AtmosphereUnitIsFinite(UeHeightFalloff) || !(UeHeightFalloff > 0.0f))
	{
		return 0.0f;
	}
	return (std::min)(UeHeightFalloff * 0.1f * KAtmosphereLn2, KAtmosphereUnitSanityLimit);
}

/// @brief UE `exposureCompensation` (EV stops) -> this engine's `FRenderSceneEnvironment::ExposureBias`.
///
/// Both sides are EV stops and `RenderKit` applies the bias as the linear multiplier `2^bias`, so the
/// conversion is the IDENTITY again: one EV is one stop on both sides. The function exists so the
/// project layer never has to guess a factor (`*0.35` used to compress a full stop into a third of
/// one, which is why an authored `+1 EV` never read as a stop).
[[nodiscard]] inline float AtmosphereExposureCompensationToEvBias(float UeExposureCompensation) noexcept
{
	if (!AtmosphereUnitIsFinite(UeExposureCompensation))
	{
		return 0.0f;
	}
	return (std::max)(-32.0f, (std::min)(UeExposureCompensation, 32.0f));
}

/// @brief The composite weight ONE unit of UE `bloomIntensity` is worth in this engine's chain (`0.05`).
///
/// UE's field is a MULTIPLIER on the whole bloom contribution and its unit is fixed by its own
/// documentation and default: `Engine/Classes/Engine/Scene.h:1533-1535` says
/// "Multiplier for all bloom contributions >=0: off, 1(default), >1 brighter" with
/// `ClampMin = "0.0", UIMax = "8.0"`, and `Engine/Source/Runtime/Engine/Private/Scene.cpp:422` initialises
/// it to `0.675`.
///
/// This engine's `PostProcess::FPostProcessParams::BloomIntensity` is the same KIND of number -- the
/// additive weight of the pyramid in the composite -- but its neutral is `0.05` ("a subtle halo"), because
/// its pyramid is accumulated at full linear radiance rather than at UE's own intensity scale. So the two
/// scales differ by exactly the ratio of their neutrals, and ONE authored UE unit is `0.05` here. Stating
/// the ratio ONCE (here, next to every other unit conversion) is what lets the scene field keep UE's unit
/// instead of being pre-divided by an importer -- the "two layers each keep half the conversion" defect.
inline constexpr float KAtmosphereChainBloomWeightPerUeUnit = 0.05f;

/// @brief UE `bloomIntensity` (multiplier, `1` == the authored default) -> this chain's composite weight.
///
/// The conversion is linear in the authored number and has NO artistic ceiling: the only bound is UE's own
/// authoring domain (`ClampMin 0`, `UIMax 8` -- `Engine/Classes/Engine/Scene.h:1534`), so a level that
/// authors `2.0` really gets twice the default glow instead of being flattened onto a project-side cap.
/// A value UE itself could not represent (NaN, negative, absurd) publishes NO bloom (`0`), which is the
/// same "a contribution that cannot exist contributes nothing" rule every other function here follows.
[[nodiscard]] inline float AtmosphereUeBloomIntensityToChainWeight(float UeBloomIntensity) noexcept
{
	if (!AtmosphereUnitIsFinite(UeBloomIntensity) || !(UeBloomIntensity > 0.0f))
	{
		return 0.0f;
	}
	constexpr float KUeBloomIntensityUiMax = 8.0f;
	return (std::min)(UeBloomIntensity, KUeBloomIntensityUiMax) * KAtmosphereChainBloomWeightPerUeUnit;
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 1) Physical constants and the atmosphere parameter block (ALL in SI / km, never "tweak units")
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

/// @brief Mean planetary radius of the modelled world (`6360 km`, Earth's volumetric mean).
inline constexpr float KAtmospherePlanetRadiusKm = 6360.0f;

/// @brief Radius of the top of the atmosphere (`6460 km`, i.e. a 100 km shell).
inline constexpr float KAtmosphereTopRadiusKm = 6460.0f;

/// @brief Rayleigh scale height (`8 km`): the e-folding altitude of the molecular density.
inline constexpr float KAtmosphereRayleighScaleHeightKm = 8.0f;

/// @brief Mie scale height (`1.2 km`): the e-folding altitude of the aerosol density.
inline constexpr float KAtmosphereMieScaleHeightKm = 1.2f;

/// @brief Centre of the ozone layer (`25 km`).
inline constexpr float KAtmosphereOzoneCenterKm = 25.0f;

/// @brief Half width of the ozone layer's tent profile (`15 km`).
inline constexpr float KAtmosphereOzoneHalfWidthKm = 15.0f;

/// @brief Largest supported cascade count of the sun CSM (`4`).
inline constexpr std::uint32_t KCsmMaxCascades = 4;

/// @brief The three precomputed LUT extents (frozen: the GPU mapping constants assume them).
inline constexpr std::uint32_t KAtmosphereTransmittanceWidth  = 256;
inline constexpr std::uint32_t KAtmosphereTransmittanceHeight = 64;
inline constexpr std::uint32_t KAtmosphereMultiScatteringWidth  = 32;
inline constexpr std::uint32_t KAtmosphereMultiScatteringHeight = 32;
inline constexpr std::uint32_t KAtmosphereSkyViewWidth  = 192;
inline constexpr std::uint32_t KAtmosphereSkyViewHeight = 108;

/// @brief The Froxel volume the plan freezes: `80 x 45 x 64` (`1920x1080` / 24 x 24, 64 exponential
///        depth slices). One voxel therefore covers a 24x24 pixel tile, which is what keeps the scatter
///        pass under a millisecond at 1080p.
inline constexpr std::uint32_t KAtmosphereFroxelWidth  = 80;
inline constexpr std::uint32_t KAtmosphereFroxelHeight = 45;
inline constexpr std::uint32_t KAtmosphereFroxelDepth  = 64;

/// @brief How many directions the `MultiScatteringLUT` integrates per texel (Fibonacci sphere).
inline constexpr std::uint32_t KAtmosphereMultiScatteringDirections = 64;

/// @brief The Camera Aerial Perspective volume's defaults (UE 5.6 `SkyAtmosphereRendering.cpp:120-139,
///        298-305`: `32 x 32 x 16`, start depth `0.1 km`, slice length `6 km` -> `96 km` of air).
inline constexpr std::uint32_t KAtmosphereAerialPerspectiveWidth  = 32;
inline constexpr std::uint32_t KAtmosphereAerialPerspectiveHeight = 32;
inline constexpr std::uint32_t KAtmosphereAerialPerspectiveDepth  = 16;
inline constexpr float KAtmosphereAerialPerspectiveStartDepthKm        = 0.1f;
inline constexpr float KAtmosphereAerialPerspectiveDepthSliceLengthKm  = 6.0f;

/// @brief Everything the physical sky needs, in physical units.
///
/// The defaults are the plan's: an Earth-like planet at noon. `SunDirection` points TOWARDS the sun (a
/// direction, not a position), and `SunIlluminance` is the HDR radiance that arrives at the top of the
/// atmosphere -- not a display colour.
struct FAtmosphereParams
{
	/// @brief Planet radius (`km`).
	float PlanetRadiusKm = KAtmospherePlanetRadiusKm;
	/// @brief Top-of-atmosphere radius (`km`).
	float AtmosphereRadiusKm = KAtmosphereTopRadiusKm;
	/// @brief Camera altitude above the ground (`km`). The sky LUTs are baked for this altitude.
	float CameraAltitudeKm = 0.2f;

	/// @brief Rayleigh volume scattering coefficient per channel (`km^-1`) at sea level.
	///        `1/lambda^4`, hence the blue >> red ratio that makes a sky blue at all.
	FVec3 RayleighScattering{ 5.802e-3f, 13.558e-3f, 33.1e-3f };
	/// @brief Rayleigh density e-folding altitude (`km`).
	float RayleighScaleHeightKm = KAtmosphereRayleighScaleHeightKm;

	/// @brief Mie (aerosol) volume scattering coefficient (`km^-1`, grey).
	float MieScattering = 3.996e-3f;
	/// @brief Mie volume extinction coefficient (`km^-1`, grey; >= scattering because of absorption).
	float MieExtinction = 4.40e-3f;
	/// @brief Henyey-Greenstein anisotropy of the aerosol lobe (`0.8` = a strong forward glow).
	float MieAnisotropyG = 0.8f;
	/// @brief Mie density e-folding altitude (`km`).
	float MieScaleHeightKm = KAtmosphereMieScaleHeightKm;

	/// @brief OZONE absorption per channel (`km^-1`) at the layer's peak.
	///
	/// This is the detail that separates a real dusk from a gradient: ozone's Chappuis band eats the
	/// 550-600 nm green, which is why a physically-lit twilight zenith is TEAL while the horizon is warm.
	FVec3 OzoneAbsorption{ 0.650e-3f, 1.881e-3f, 0.085e-3f };

	/// @brief Unit vector TOWARDS the sun (never normalized implicitly: the CPU and GPU must agree).
	FVec3 SunDirection{ 0.0f, 0.70710678f, 0.70710678f };
	/// @brief HDR sun illuminance that arrives at the top of the atmosphere (`rgb`).
	FVec3 SunIlluminance{ 18.0f, 15.5f, 12.5f };
	/// @brief Angular radius of the sun disc (`rad`; `0.00935` = the real 0.53 deg).
	float SunAngularRadiusRad = 0.00935f;
	/// @brief Diffuse albedo of the ground (used by the multiple-scattering estimate).
	///
	/// It reaches the multiple-scattering kernel through `FAtmosphereLutUniforms::Geometry.w`, which is ONE
	/// number: `AtmosphereGroundAlbedoLuminance` below reduces this colour to its Rec.709 luminance at the
	/// CPU -> GPU boundary. There is no second, plugin-local copy of the albedo anywhere.
	FVec3 GroundAlbedo{ 0.18f, 0.22f, 0.28f };
};

/// @brief Rec.709 relative luminance of the ground albedo the multiple-scattering LUT consumes.
///
/// The reduction exists because of the LUT block's shape, not because of a colour-space preference:
/// `FAtmosphereLutUniforms::Geometry` is one `vec4` whose first three channels are the planet radius, the
/// top radius and the camera altitude, so the albedo rides in `.w` as a single scalar. The kernel then
/// bounces `NdotL * w / PI` off the planet (`SkyAtmosphere.usf:766-777`), i.e. an ACHROMATIC bounce whose
/// magnitude is exactly the albedo's luminance -- the one scalar that preserves the bounced ENERGY.
///
/// The weights are the Rec.709 ones every other reduction in the engine uses (`MahoLuminance` in
/// `MaterialShadersCommon.h:51`, `PostProcessLuminance` in `IPostProcess.h:1799`), so "luminance" means the
/// same thing in all three places.
///
/// @param Albedo The diffuse ground albedo (`FAtmosphereParams::GroundAlbedo`).
/// @return `0.2126 r + 0.7152 g + 0.0722 b`.
[[nodiscard]] constexpr float AtmosphereGroundAlbedoLuminance(const FVec3& Albedo) noexcept
{
	return 0.2126f * Albedo.X + 0.7152f * Albedo.Y + 0.0722f * Albedo.Z;
}

// The reduction is PINNED here so `FAtmosphereLutUniforms::Geometry.w` can never drift back into a
// written-in number: the three weights are the Rec.709 ones, and a change of albedo that keeps the
// luminance identical (i.e. a grey albedo with the same luminance) is the ONLY change that is allowed to
// leave `Geometry.w` untouched. The "GroundAlbedo moves -> `.w` moves" end-to-end assert needs a filled
// block and therefore lives with the other device-facing assertions in `MahoSandbox`.
static_assert(AtmosphereGroundAlbedoLuminance(FVec3{ 1.0f, 0.0f, 0.0f }) == 0.2126f,
	"the red weight of the ground-albedo reduction must stay Rec.709");
static_assert(AtmosphereGroundAlbedoLuminance(FVec3{ 0.0f, 1.0f, 0.0f }) == 0.7152f,
	"the green weight of the ground-albedo reduction must stay Rec.709");
static_assert(AtmosphereGroundAlbedoLuminance(FVec3{ 0.0f, 0.0f, 1.0f }) == 0.0722f,
	"the blue weight of the ground-albedo reduction must stay Rec.709");
static_assert(AtmosphereGroundAlbedoLuminance(FVec3{ 0.18f, 0.22f, 0.28f })
		!= AtmosphereGroundAlbedoLuminance(FVec3{ 0.2f, 0.2f, 0.2f }),
	"the default ground albedo must not reduce to the old written-in 0.2");

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 1b) The CPU reference of the sky-view kernel's first-order term (gradeable with no device at all)
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
//
// This header promises that the GLSL half and the CPU half are the SAME mathematics (see the snippet
// includes in section 7: "the functions are the SAME text the CPU reference implements"), and the sky is
// the one radiometric quantity a test cannot otherwise grade -- it needs a device, a 192x108 LUT and a
// completed bake.
//
// So this is the `Phase * SunT` term of `KSkyViewBody.glsl`'s march, in CPU arithmetic: the same 32
// midpoint steps, the same Rayleigh / Mie / ozone densities and scale heights, the same two phase
// functions, the same analytic ray/atmosphere solve, and the same final
// `AtmosphereScaleSkyRadianceBySunIlluminance`. The ONE substitution is the sun's transmittance: the
// kernel samples the 256x64 `TransmittanceLUT`, and this reference integrates that same optical depth
// directly (the LUT *is* that integral, quantised).
//
// What it deliberately does NOT reproduce is the kernel's isotropic MULTIPLE-scattering term (the
// `MultiScatteringLUT` fetch). That LUT is a GPU-side estimate of the second scattering order; mirroring
// an approximation would make the reference wrong in the same direction as the thing it grades. What the
// reference therefore grades is the TRANSFER the sky is built from, and -- with the illuminance applied --
// the two properties a sky must have under ANY sun: exact zero at zero illuminance, exact linearity in it.
//
// It DOES reproduce the kernel's GROUND HEMISPHERE, because that half of the LUT is not an approximation
// but a closed form of the ray: a view direction that ends on the planet carries the ground bounce
// (`KAtmosphereSkyViewGroundBounceToken`, UE `SkyAtmosphere.usf:766-777`) on top of the march. Mirroring
// it is what lets `Tests/Atmosphere.GroundRayRadiance` assert that a downward direction is neither zero
// nor brighter than the lit ground -- the two properties the black horizon band broke and the reason this
// reference is the only place the lower hemisphere can be graded with no device.

/// @brief The CPU reference of one sky-view direction's FIRST-ORDER sky radiance (`rgb`, linear).
///
/// The result ALREADY carries the sun's illuminance (`AtmosphereScaleSkyRadianceBySunIlluminance`), so it
/// is a radiance in the scene's units, directly comparable with a BRDF's output -- not a transfer.
///
/// A ray that ends on the planet also carries the planet's own Lambertian bounce, exactly like the kernel
/// (`KSkyViewBody.glsl`'s `if (bHitGround)` block), so a DOWNWARD direction is a real radiance under any
/// lit sun instead of the `{0,0,0}` the LUT used to hold below the horizon.
///
/// @param Params        the physical sky state (`FAtmosphereParams`): radii, densities, sun direction and
///                      sun illuminance. A non-positive `RayleighScaleHeightKm` / `MieScaleHeightKm`
///                      would make the densities `exp(-h/0)`, so both are floored at `1e-4 km` -- a
///                      manifest cannot turn the atmosphere into a division by zero.
/// @param ViewDirection the world-space direction to evaluate; normalised here. `+Y` is the planet
///                      zenith, because that is the frame every LUT of this plugin is expressed in.
/// @return the radiance along `ViewDirection`; `{0,0,0}` for a degenerate (zero) direction, for a ray
///         that never enters the atmosphere, and for a sun that carries no illuminance.
[[nodiscard]] inline FVec3 AtmosphereEvaluateSkyRadianceCpu(const FAtmosphereParams& Params,
	const FVec3& ViewDirection) noexcept
{
	constexpr float KSkyPi    = 3.14159265358979323846f;
	constexpr int   KSteps    = 32; // `KSkyViewBody.glsl`'s `KSteps`
	constexpr int   KSunSteps = 32; // the quadrature the `TransmittanceLUT` bake uses

	const float DirectionLength = ViewDirection.Length();
	if (!(DirectionLength > 1.0e-6f))
	{
		return FVec3{};
	}
	const FVec3 Direction    = ViewDirection * (1.0f / DirectionLength);
	const FVec3 SunDirection = Params.SunDirection.Normalized();

	const float PlanetRadius = (Params.PlanetRadiusKm > 0.0f) ? Params.PlanetRadiusKm
															  : KAtmospherePlanetRadiusKm;
	const float TopRadius    = (std::max)(Params.AtmosphereRadiusKm, PlanetRadius + 1.0e-3f);
	const float CameraRadius = PlanetRadius + (std::max)(Params.CameraAltitudeKm, 0.0f);
	const float RayleighScaleHeight = (std::max)(Params.RayleighScaleHeightKm, 1.0e-4f);
	const float MieScaleHeight      = (std::max)(Params.MieScaleHeightKm, 1.0e-4f);

	// The analytic ray solve of `AtmosphereRayLength` (`KAtmosphereLutGlsl.glsl`), branch for branch --
	// including the `out bool bHitGround` the GLSL half reports, because the ground hemisphere below is
	// the ONE branch of the kernel that depends on it.
	const auto RayLength = [PlanetRadius, TopRadius](
							   float SampleRadius, float CosZenith, bool& bOutHitGround)
	{
		bOutHitGround    = false;
		const float B    = SampleRadius * CosZenith;
		const float Disc = B * B - (SampleRadius * SampleRadius - TopRadius * TopRadius);
		if (Disc < 0.0f)
		{
			return 0.0f;
		}
		const float ToTop  = -B + std::sqrt(Disc);
		const float DiscG  = B * B - (SampleRadius * SampleRadius - PlanetRadius * PlanetRadius);
		if (B < 0.0f && DiscG >= 0.0f)
		{
			const float ToGround = -B - std::sqrt(DiscG);
			if (ToGround > 0.0f && ToGround < ToTop)
			{
				bOutHitGround = true;
				return ToGround;
			}
		}
		return (std::max)(ToTop, 0.0f);
	};

	// The three media of `KAtmosphereLutGlsl.glsl`, all in `1/km`.
	const auto RayleighDensity = [&Params, RayleighScaleHeight](float HeightKm)
	{
		const float Density = std::exp(-(std::max)(HeightKm, 0.0f) / RayleighScaleHeight);
		return FVec3{ Params.RayleighScattering.X * Density, Params.RayleighScattering.Y * Density,
			Params.RayleighScattering.Z * Density };
	};
	const auto MieDensity = [&Params, MieScaleHeight](float HeightKm)
	{
		return Params.MieExtinction * std::exp(-(std::max)(HeightKm, 0.0f) / MieScaleHeight);
	};
	// The SCATTERING coefficient, which differs from the extinction one by the single-scattering albedo:
	// Mie extinction includes absorption, so the phase-weighted source must use MieScattering while the
	// transmittance uses MieExtinction (`SkyAtmosphereCommon.ush:348-352`).
	const auto MieScatteringDensity = [&Params, MieScaleHeight](float HeightKm)
	{
		return Params.MieScattering * std::exp(-(std::max)(HeightKm, 0.0f) / MieScaleHeight);
	};
	const auto OzoneDensity = [&Params](float HeightKm)
	{
		const float Tent =
			1.0f - std::fabs(HeightKm - KAtmosphereOzoneCenterKm) / KAtmosphereOzoneHalfWidthKm;
		const float Density = (std::max)(Tent, 0.0f);
		return FVec3{ Params.OzoneAbsorption.X * Density, Params.OzoneAbsorption.Y * Density,
			Params.OzoneAbsorption.Z * Density };
	};
	const auto Mul = [](const FVec3& Left, const FVec3& Right)
	{
		return FVec3{ Left.X * Right.X, Left.Y * Right.Y, Left.Z * Right.Z };
	};

	// The sun's transmittance: the same optical depth the `TransmittanceLUT` (256x64) bakes, marched here
	// with the same midpoint quadrature instead of sampled out of the LUT.
	const auto SunTransmittance = [&](float SampleRadius, float CosZenith)
	{
		bool        bSunHitGround = false; // the sun path never uses the ground hemisphere of the LUT
		const float Length        = RayLength(SampleRadius, CosZenith, bSunHitGround);
		if (!(Length > 0.0f))
		{
			return FVec3{ 1.0f, 1.0f, 1.0f }; // the ray leaves the shell immediately: no extinction
		}
		const float StepLength = Length / static_cast<float>(KSunSteps);
		FVec3       OpticalDepth{};
		for (int Index = 0; Index < KSunSteps; ++Index)
		{
			const float T                = (static_cast<float>(Index) + 0.5f) * StepLength;
			const float RadiusAlongRay   = std::sqrt((std::max)(SampleRadius * SampleRadius
					+ 2.0f * SampleRadius * CosZenith * T + T * T, 0.0f));
			const float HeightKm         = RadiusAlongRay - PlanetRadius;
			const FVec3 SigmaR           = RayleighDensity(HeightKm);
			const float SigmaM           = MieDensity(HeightKm);
			const FVec3 SigmaO           = OzoneDensity(HeightKm);
			OpticalDepth += FVec3{ SigmaR.X + SigmaM + SigmaO.X, SigmaR.Y + SigmaM + SigmaO.Y,
				SigmaR.Z + SigmaM + SigmaO.Z } * StepLength;
		}
		return FVec3{ std::exp(-OpticalDepth.X), std::exp(-OpticalDepth.Y), std::exp(-OpticalDepth.Z) };
	};

	bool        bHitGround = false;
	const float PathLength = RayLength(CameraRadius, Direction.Y, bHitGround);
	if (!(PathLength > 0.0f))
	{
		return FVec3{};
	}

	// The two phase functions, evaluated ONCE per direction (they depend on the sun angle, not on the step).
	const float CosSun        = (std::max)((std::min)(Direction.Dot(SunDirection), 1.0f), -1.0f);
	const float RayleighPhase = 3.0f / (16.0f * KSkyPi) * (1.0f + CosSun * CosSun);
	const float MieG          = (std::max)(-0.99f, (std::min)(Params.MieAnisotropyG, 0.99f));
	const float MieG2         = MieG * MieG;
	const float MieDenominator = (std::max)(1.0f + MieG2 - 2.0f * MieG * CosSun, 1.0e-6f);
	const float MiePhase      = (1.0f - MieG2) / (4.0f * KSkyPi * MieDenominator * std::sqrt(MieDenominator));

	const float Step = PathLength / static_cast<float>(KSteps);
	FVec3       Accumulated{};
	FVec3       ViewTransmittance{ 1.0f, 1.0f, 1.0f };
	for (int Index = 0; Index < KSteps; ++Index)
	{
		const float T         = (static_cast<float>(Index) + 0.5f) * Step;
		const float PositionX = Direction.X * T;
		const float PositionY = CameraRadius + Direction.Y * T;
		const float PositionZ = Direction.Z * T;
		const float SampleRadius = std::sqrt(
			(std::max)(PositionX * PositionX + PositionY * PositionY + PositionZ * PositionZ, 0.0f));
		const float HeightKm = SampleRadius - PlanetRadius;

		const FVec3 SigmaR = RayleighDensity(HeightKm);
		const float SigmaM = MieDensity(HeightKm);
		const float SigmaMScat = MieScatteringDensity(HeightKm);
		const FVec3 SigmaO = OzoneDensity(HeightKm);
		const FVec3 SigmaT{ SigmaR.X + SigmaM + SigmaO.X, SigmaR.Y + SigmaM + SigmaO.Y,
			SigmaR.Z + SigmaM + SigmaO.Z };

		const float MuSun = (PositionX * SunDirection.X + PositionY * SunDirection.Y
								+ PositionZ * SunDirection.Z)
			/ (std::max)(SampleRadius, 1.0e-6f);
		const FVec3 SunT = SunTransmittance(SampleRadius, MuSun);

		// `SigmaR * RayleighPhase + SigmaMScat * HenyeyGreenstein`, i.e. the kernel's `Phase`, times the
		// sun's transmittance and the step. Still a pure TRANSFER -- the illuminance is applied once,
		// below.
		const FVec3 Phase{ (SigmaR.X * RayleighPhase) + (SigmaMScat * MiePhase),
			(SigmaR.Y * RayleighPhase) + (SigmaMScat * MiePhase),
			(SigmaR.Z * RayleighPhase) + (SigmaMScat * MiePhase) };
		Accumulated += Mul(Mul(ViewTransmittance, Phase), SunT) * Step;
		ViewTransmittance =
			Mul(ViewTransmittance, FVec3{ std::exp(-SigmaT.X * Step), std::exp(-SigmaT.Y * Step),
									   std::exp(-SigmaT.Z * Step) });
	}

	// ── THE GROUND HEMISPHERE (the kernel's `if (bHitGround)` block, term for term) ─────────────────
	//
	// A ray that ends on the planet does not end at zero: the light that comes back along it is the
	// planet's own Lambertian bounce -- `albedo / PI` of the sunlight that lands on the hit point, seen
	// through the view transmittance -- which is UE's ground bounce
	// (`Engine/Shaders/Private/SkyAtmosphere.usf:766-777`) and the same term `KMultiScatteringBody`
	// bounces. It is a TRANSFER per unit sun illuminance, so it is added BEFORE the scale below,
	// exactly like the march's own in-scatter.
	if (bHitGround)
	{
		const float HitX = Direction.X * PathLength;
		const float HitY = CameraRadius + Direction.Y * PathLength;
		const float HitZ = Direction.Z * PathLength;
		const float HitRadius =
			(std::max)(std::sqrt(HitX * HitX + HitY * HitY + HitZ * HitZ), 1.0e-6f);
		const float HitCosSun =
			(HitX * SunDirection.X + HitY * SunDirection.Y + HitZ * SunDirection.Z) / HitRadius;
		const FVec3 HitSunT = SunTransmittance(HitRadius, HitCosSun);
		const float GroundWeight = (std::max)(HitCosSun, 0.0f)
			* AtmosphereGroundAlbedoLuminance(Params.GroundAlbedo) / KSkyPi;
		Accumulated += Mul(HitSunT, ViewTransmittance) * GroundWeight;
	}

	return AtmosphereScaleSkyRadianceBySunIlluminance(Accumulated, Params.SunIlluminance);
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 2) Analytic exponential height fog (world units: METERS, unlike the atmosphere's km)
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

/// @brief The analytic height-fog / aerial-perspective parameters.
///
/// Density at world height `y` is `BaseDensity * exp(-HeightFalloff * (y - ReferenceHeight))`. A ray from
/// `Eye` to `WorldPos` therefore has the CLOSED-FORM optical depth
/// `rho0 * d * (1 - exp(-k*dy)) / (k*dy)`, which is what `ComputeHeightFogCpu` and the GLSL snippet both
/// evaluate -- with the `|k*dy| < 1e-4` Taylor branch for the horizontal-ray limit.
struct FHeightFogParams
{
	/// @brief Sea-level density (`m^-1`). `0.02` is a thick valley morning.
	float BaseDensity = 0.02f;
	/// @brief Density e-folding rate (`m^-1`). `0.08` means /12.5 m.
	float HeightFalloff = 0.08f;
	/// @brief World height (`m`) where the density equals `BaseDensity`.
	float ReferenceHeight = 0.0f;
	/// @brief No fog inside this camera distance (`m`) -- keeps the player's hands clear.
	float StartDistance = 10.0f;
	/// @brief Upper bound on how much of the background the fog may hide (`0..1`).
	float MaxOpacity = 1.0f;
	/// @brief Ambient (sky-tinted) inscattering colour, applied as `InscatteringColor * (1 - T)`.
	FVec3 InscatteringColor{ 0.32f, 0.42f, 0.58f };
	/// @brief Sun-facing (warm) inscattering tint -- the back-lit gold a fantasy dusk needs.
	FVec3 DirectionalInscatteringColor{ 1.45f, 1.05f, 0.62f };
	/// @brief Cosine exponent of the directional lobe (`12` = a tight halo around the sun).
	float DirectionalInscatteringExponent = 12.0f;
	/// @brief Unit vector TOWARDS the light, used by the directional lobe.
	FVec3 SunDirection{ 0.0f, 1.0f, 0.0f };
};

/// @brief The exact result of the analytic height-fog integral at one world position.
struct FHeightFogSample
{
	/// @brief Per-channel transmittance of the fog between `Eye` and `WorldPos` (`1` = clear).
	FVec3 Transmittance{ 1.0f, 1.0f, 1.0f };
	/// @brief Per-channel inscattered radiance (`InscatteringColor * (1 - T)` + the directional lobe).
	FVec3 Inscattering{ 0.0f, 0.0f, 0.0f };
	/// @brief The scalar optical depth `tau` (channel-independent, since the density is grey).
	float OpticalDepth = 0.0f;
};

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 3) The 3D Froxel volume fog
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

/// @brief The Froxel grid: a view-frustum-aligned `Texture3D` with EXPONENTIAL depth slices.
///
/// Slice `s` sits at `z(s) = Near * (Far/Near)^(s/Slices)`, so slice 0 is a fraction of a metre from the
/// camera and slice 63 is kilometres away: the near field (where a player sees individual light shafts)
/// gets density, the far field only needs a coarse aerial-perspective tint.
struct FFroxelFogConfig
{
	/// @brief Grid width in voxels (`80`).
	std::uint32_t GridWidth = KAtmosphereFroxelWidth;
	/// @brief Grid height in voxels (`45`).
	std::uint32_t GridHeight = KAtmosphereFroxelHeight;
	/// @brief Number of depth slices (`64`).
	std::uint32_t GridDepth = KAtmosphereFroxelDepth;
	/// @brief Distance of slice 0 (`m`).
	float NearMeters = 0.5f;
	/// @brief Distance of the last slice (`m`).
	float FarMeters = 2000.0f;
	/// @brief `false` = the plugin allocates no volume and every consumer path degrades to height fog.
	bool bEnable = true;
};

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 3b) Wave 2B.2 -- LOCAL LIGHT injection into the Froxel volume (torches, magic lamps, braziers)
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

/// @brief How many local lights one frame may inject into the volume (`64`).
///
/// The cap is the physical size of the SSBO the scatter kernel reads at `set 0, binding = 12`
/// (`64 * 64 == 4096` bytes, one `FAtmosphereLocalLightGpu` per light). The kernel walks the array with a
/// UNIFORM count, so a frame that supplies more is clamped rather than looped over: the first
/// `KAtmosphereMaxLocalLights` entries are the ones that light the fog.
inline constexpr std::uint32_t KAtmosphereMaxLocalLights = 64;

/// @brief One point / spot light the volumetric fog must carry.
///
/// Why a Froxel needs this at all: the scatter pass otherwise only knows the SUN (its illuminance, its
/// phase and its CSM shadow), so a torch in a foggy corridor contributed nothing and the fog stayed a
/// uniform grey haze lit by a sun that was not there. This descriptor is the missing light.
///
/// The evaluation per froxel is
///   `L = Color * Intensity * ProjectionWeight * Window(d) * Cone * HG(dot(ViewRay, ToLight), g)`
/// with `Window(d) = (1 - (d/R)^4)^2 / max(d^2, 1e-4)` (the inverse-square falloff times UE's
/// influence-radius window, which reaches exactly zero -- value AND slope -- at `d == R`).
struct FAtmosphereLocalLightDesc
{
	/// @brief World position (`m`), the light's centre.
	FVec3 Position{ 0.0f, 0.0f, 0.0f };
	/// @brief Influence radius (`m`). Outside it the light contributes EXACTLY zero.
	float Radius = 10.0f;

	/// @brief HDR radiance (`rgb`, linear). A RADIANCE, not a UI colour: a torch is tens, not ones.
	FVec3 Color{ 1.0f, 1.0f, 1.0f };
	/// @brief Multiplier folded into `Color` (the one knob a gameplay light normally animates).
	float Intensity = 1.0f;

	/// @brief Unit vector of the spot cone's axis (ignored when `bSpotLight` is `false`).
	FVec3 Direction{ 0.0f, -1.0f, 0.0f };
	/// @brief Outer half angle (`rad`): outside it the spot contributes exactly zero.
	float OuterConeAngleRad = 0.6f;

	/// @brief Inner half angle (`rad`): inside it the spot is at full strength.
	float InnerConeAngleRad = 0.3f;
	/// @brief `false` = omnidirectional point light, `true` = cone.
	bool bSpotLight = false;
	/// @brief Optional projection weight (`0..1`) a shadowed / culled / attenuated light can fade with.
	float ProjectionWeight = 1.0f;
};

/// @brief The std430 mirror of ONE light in the `binding = 12` SSBO (`64` bytes, four 16-byte rows).
///
/// `static_assert`-locked because the scatter kernel indexes it as `uLocalLights.Lights[Index]`: a padding
/// difference here would replace the light table with a plausible-looking scramble.
struct FAtmosphereLocalLightGpu
{
	/// @brief `xyz` = world position (`m`), `w` = influence radius (`m`).
	FVec4 PositionRadius{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `rgb` = HDR radiance, `w` = intensity multiplier.
	FVec4 ColorIntensity{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `xyz` = spot cone axis, `w` = `cos(OuterConeAngleRad)`.
	FVec4 DirectionCosOuter{ 0.0f, -1.0f, 0.0f, 0.0f };
	/// @brief `x` = `cos(InnerConeAngleRad)`, `y` = spot flag (`0` / `1`), `z` = projection weight.
	FVec4 ConeParams{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FAtmosphereLocalLightGpu) == 64,
	"one light is four vec4 rows: 64 bytes, the std430 array stride the SSBO declares");
static_assert(offsetof(FAtmosphereLocalLightGpu, ConeParams) == 48,
	"the cone row must stay the fourth 16-byte row of the std430 element");

/// @brief Packs one `FAtmosphereLocalLightDesc` into the std430 element the SSBO carries.
///
/// Public because it IS the descriptor <-> SSBO ABI: a host that fills the `binding = 12` buffer itself
/// (rather than going through `FAtmosphereFrameDesc::LocalLights`) must produce byte-identical rows, and a
/// test can grade the packing with no device at all. The angle -> cosine conversion happens here, exactly
/// once, so the CPU reference and the kernel can never disagree about which half angle is which.
[[nodiscard]] inline FAtmosphereLocalLightGpu AtmospherePackLocalLight(
	const FAtmosphereLocalLightDesc& Light) noexcept
{
	FAtmosphereLocalLightGpu Packed{};
	Packed.PositionRadius    = FVec4{ Light.Position, (Light.Radius > 0.0f) ? Light.Radius : 0.0f };
	Packed.ColorIntensity    = FVec4{ Light.Color, (Light.Intensity > 0.0f) ? Light.Intensity : 0.0f };
	Packed.DirectionCosOuter = FVec4{ Light.Direction.Normalized(),
		std::cos((std::min)((std::max)(Light.OuterConeAngleRad, 0.0f), 3.14159265358979323846f)) };
	Packed.ConeParams = FVec4{
		std::cos((std::min)((std::max)(Light.InnerConeAngleRad, 0.0f), 3.14159265358979323846f)),
		Light.bSpotLight ? 1.0f : 0.0f,
		(Light.ProjectionWeight > 0.0f) ? Light.ProjectionWeight : 0.0f, 0.0f };
	return Packed;
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 4) The 4-cascade PSSM sun CSM
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺?
/// @brief The practical-split sun cascade configuration.
struct FCsmConfig
{
	/// @brief Number of cascades (`1..KCsmMaxCascades`).
	///
	/// `4` is UE 5.6's own default (`DynamicShadowCascades = 4`,
	/// `Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:1049`).
	std::uint32_t CascadeCount = KCsmMaxCascades;
	/// @brief Shadow map edge in texels (`1024` or `2048`). The atlas is a 2x2 tile grid of this size.
	std::uint32_t ShadowMapResolution = 1024;
	/// @brief Log-linear blend (`0` = pure linear, `1` = pure logarithmic; `0.72` is the sweet spot).
	float SplitLambda = 0.72f;
	/// @brief Distance the last cascade must cover (`m`).
	///
	/// `400` is UE 5.6's own default, converted to this engine's metres: the engine authors
	/// `DynamicShadowDistanceMovableLight = 40000` CENTIMETRES
	/// (`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:1047`), i.e. `400 m`.
	/// It is the ONLY value that lives here -- a map that needs a different square metres of coverage
	/// (a factory hall, a 60 m wall, a valley) authors its `FCsmConfig` in `Projects/`, which is where
	/// scene data belongs (R0: no scene calibration in `Plugins/`).
	float MaxShadowDistance = 400.0f;
	/// @brief Width of the cascade transition band as a fraction of the cascade (`0.1` = 10%).
	///
	/// UE's `CascadeTransitionFraction` default is the same `0.1`
	/// (`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:1060`).
	float FadeFraction = 0.1f;
};

/// @brief One cascade's CPU-computed matrices and derived constants.
///
/// `static_assert`-locked to the ABI a GPU uniform block reads: `mat4` + six `vec4` planes + one `vec4`
/// split row. A consumer may copy the array straight into a UBO, which is exactly what this plugin's own
/// kernels and `KAtmosphereGlsl` do.
struct FCsmCascadeData
{
	/// @brief World -> light clip (`[0, 1]` depth, standard `Less` compare -- NOT Reverse-Z).
	FMat4 LightViewProj{};
	/// @brief The six world-space frustum planes (`xyz` = inward normal, `w` = plane offset).
	FVec4 Planes[6]{};
	/// @brief `x = SplitNear`, `y = SplitFar`, `z = WorldTexelSize`, `w = BlendStart`.
	///
	/// `WorldTexelSize` is the ONE number a normal-offset bias needs: offsetting a receiver by
	/// `WorldTexelSize * (1 + 2*(1 - |N.L|))` along its normal pushes it out of its own shadow footprint by
	/// a texel, which is what removes both shadow acne and the Peter-Panning a constant depth bias causes.
	FVec4 SplitNearFar{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FCsmCascadeData) == 176,
	"one cascade is mat4 (64) + six vec4 planes (96) + one vec4 split row (16) = 176 bytes, std140-clean");
static_assert(alignof(FCsmCascadeData) == alignof(float),
	"the cascade array is copied verbatim into a uniform block, so it may carry no padding");

/// @brief The sun-CSM fit this engine's HDR stack renders with -- ONE owner, two consumers.
///
/// `IAtmosphereService::ComputeCsmCascades` is a PURE function of `(camera view, fov, aspect, near, far,
/// sun, config)`, so two callers agree EXACTLY if and only if they hand it the same eight arguments. That
/// is a real requirement, not a nicety: the caster (the GPU-driven cascade views) rasterises the depth
/// atlas through `LightViewProj`, and the volumetric fog (and, since the Top-3 fix, the forward sun term
/// as a full-geometry backstop) has to project the SAME world point into the SAME texel of the SAME
/// quadrant. Two private copies of the five numbers below would silently drift the moment either side was
/// re-tuned, and the symptom would be a fog that shadows the wrong half of the room -- which is exactly
/// the class of bug this function exists to make impossible.
///
/// The cascade count, the distance the last cascade covers, the PSSM log-linear blend and the transition
/// band all come from ONE place: the `FCsmConfig` field defaults above, which are UE 5.6's own defaults in
/// this engine's units (see `MaxShadowDistance` / `FadeFraction` / `CascadeCount`). This factory therefore
/// overrides NOTHING but the shadow-map resolution: a second copy of `400` / `0.72` / `0.1` here is exactly
/// the "two sources of truth that silently drift" defect, and a scene calibration (`a 60 m wall at a 1.5 m
/// eye height`) belongs in `Projects/`, never in the engine mechanism.
[[nodiscard]] inline FCsmConfig AtmosphereDefaultCsmConfig(
	std::uint32_t ShadowMapResolution = 1024) noexcept
{
	FCsmConfig Config{};
	Config.ShadowMapResolution = (ShadowMapResolution > 0u) ? ShadowMapResolution : 1024u;
	return Config;
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 5) The GPU-side service configuration
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

/// @brief The Camera Aerial Perspective 3D volume (UE 5.6 Hillaire 2020).
///
/// A per-view `GridWidth x GridHeight x GridDepth` `R16G16B16A16_SFloat` volume that stores
/// `(in-scattered radiance, grey transmittance)` for every direction of the view frustum, addressing
/// distance with the square-slice mapping of `SkyAtmosphereCommon.ush:42-121`. It is the physical
/// aerial perspective of the AIR, composited over opaque surfaces by `Atmosphere.ApplyFog`.
struct FAerialPerspectiveConfig
{
	/// @brief Volume width in texels (`clamped 4..64`).
	std::uint32_t GridWidth = KAtmosphereAerialPerspectiveWidth;
	/// @brief Volume height in texels (`clamped 4..64`).
	std::uint32_t GridHeight = KAtmosphereAerialPerspectiveHeight;
	/// @brief Depth slices (`clamped 4..64`); also the `DepthResolution` of the mapping.
	std::uint32_t GridDepth = KAtmosphereAerialPerspectiveDepth;
	/// @brief The distance the volume starts at (`km`, UE default `0.1` = 100 m).
	float StartDepthKm = KAtmosphereAerialPerspectiveStartDepthKm;
	/// @brief The distance each depth slice spans (`km`); `6 * 16 = 96 km` of air.
	float DepthSliceLengthKm = KAtmosphereAerialPerspectiveDepthSliceLengthKm;
	/// @brief `false` = no AP volume is allocated; `ApplyFog` skips AP (and binds its neutral fallback).
	bool bEnable = true;
};

/// @brief The CPU mirror of the AP volume's distance mapping for one camera distance.
///
/// The GPU's `AtmosphereSampleAerialPerspective` evaluates exactly these numbers; a test can grade the
/// square-slice mapping, the near fade-out and the `(rgb, a)` weight without a device.
struct FAerialPerspectiveMapping
{
	/// @brief `max(0, DistanceKm - StartDepthKm)` (`km`), the depth the volume covers.
	float TDepthKm = 0.0f;
	/// @brief `DepthSliceLengthKm * GridDepth` (`km`), the volume's total covered depth.
	float TotalDepthKm = 0.0f;
	/// @brief `TDepthKm / TotalDepthKm`, clamped to `[0, 1]`.
	float LinearW = 0.0f;
	/// @brief `sqrt(LinearW)`: the `W` coordinate the 3D texture is sampled at.
	float NonLinearW = 0.0f;
	/// @brief `NonLinearW * GridDepth`: the sample's slice coordinate (`0 .. GridDepth`).
	float NonLinearSlice = 0.0f;
	/// @brief The near-fade weight the sample's radiance is scaled by / transmittance is faded with.
	float Weight = 0.0f;
};

/// @brief The Wave 2A real-time sky IBL configuration (appended to `FAtmosphereConfig`).
///
/// The IBL turns the plugin's existing `SkyViewLUT` into the products an image-based lighting path
/// consumes: a GGX-prefiltered specular cubemap (roughness -> mip), a 9-coefficient (3-band) diffuse
/// irradiance SH, and the 128x32 split-sum BRDF LUT. Every default is OFF: `bEnable == false` means
/// zero extra textures, zero buffers, zero pipelines and an `UpdateSkyIbl` that returns `true`
/// immediately, so the pre-Wave-2A frame is byte-for-byte unchanged.
struct FAtmosphereIblConfig
{
	/// @brief Creates and updates the IBL resources. `false` (the default) = zero-cost.
	bool bEnable = false;
	/// @brief Specular cubemap face size, clamped to a power of two in `32..256` (`64` -> 7 mips).
	std::uint32_t SpecularCubeSize = 64;
	/// @brief Split-sum Preintegrated GF LUT extent (UE `SystemTextures.cpp:603-615`: 128x32).
	std::uint32_t BrdfLutWidth  = 128;
	std::uint32_t BrdfLutHeight = 32;
	/// @brief Replaces the captured lower hemisphere with `LowerHemisphereColor` when set.
	bool  bLowerHemisphereSolid = false;
	/// @brief The linear HDR colour `bLowerHemisphereSolid` substitutes.
	FVec3 LowerHemisphereColor{ 0.05f, 0.05f, 0.05f };
	/// @brief Scales the captured sky radiance (the analogue of UE `SkyLightCaptureParameters`'s
	///        colour multiplier).
	float Intensity = 1.0f;
};

/// @brief Readiness / counters of the real-time sky IBL (`GetIblStats`).
struct FAtmosphereIblStats
{
	std::uint32_t CubeSize = 0;
	std::uint32_t MipCount = 0;
	std::uint32_t UpdateCount = 0;
	std::uint32_t BrdfLutWidth = 0;
	std::uint32_t BrdfLutHeight = 0;
	bool bBrdfLutUploaded = false;
	bool bShValid = false;
};

/// @brief Everything `IAtmosphereService::Initialize` needs.
struct FAtmosphereConfig
{
	/// @brief `TransmittanceLUT` extent (clamped to `64..1024` x `16..256`).
	std::uint32_t TransmittanceWidth  = KAtmosphereTransmittanceWidth;
	std::uint32_t TransmittanceHeight = KAtmosphereTransmittanceHeight;
	/// @brief `MultiScatteringLUT` extent (clamped to `8..128` square-ish).
	std::uint32_t MultiScatteringWidth  = KAtmosphereMultiScatteringWidth;
	std::uint32_t MultiScatteringHeight = KAtmosphereMultiScatteringHeight;
	/// @brief `SkyViewLUT` extent (clamped to `32..1024` x `16..512`).
	std::uint32_t SkyViewWidth  = KAtmosphereSkyViewWidth;
	std::uint32_t SkyViewHeight = KAtmosphereSkyViewHeight;

	/// @brief The Froxel grid.
	FFroxelFogConfig Froxel{};

	/// @brief The physical sky.
	FAtmosphereParams Params{};
	/// @brief The analytic fog.
	FHeightFogParams Fog{};
	/// @brief The sun CSM.
	FCsmConfig Csm{};

	/// @brief Renderer target names the `Setup`-stage feature contributes its passes to.
	///
	/// `nullptr` (the default) means "the host drives the passes explicitly through `RecordSkyPass` /
	/// `RecordApplyFog`", which is what a CLI / cook process and the numerical tests do. When a host
	/// registers these named targets the feature also records them inside its own `BuildFrame`, so a
	/// game gets the same code path without any extra plumbing.
	const char* SkyColorTargetName = nullptr;
	const char* SkyDepthTargetName = nullptr;
	const char* FogSourceTargetName = nullptr;
	const char* FogColorTargetName = nullptr;

	/// @brief The Camera Aerial Perspective volume (appended: default-constructed = enabled).
	FAerialPerspectiveConfig AerialPerspective{};

	/// @brief The Wave 2A real-time sky IBL (appended LAST: default-off, zero resources when disabled).
	FAtmosphereIblConfig Ibl{};
};

/// @brief The CPU mirror of the IBL SSBO (`AtmosphereIbl.block`, `buffer`, std430, `binding = 12`).
///
/// `OutIrradianceEnvMapSH[0..6]` is the EXACT UE 5.6 packing `GetSkySHDiffuse`
/// (`ReflectionEnvironmentShared.ush:84-103`) evaluates; `[7]` is the per-channel average irradiance in
/// `.xyz` with the "SH is valid" flag in `.w`. The two trailing rows are the constant capture
/// parameters: `CaptureParams` = `(intensity, lower-hemisphere solid, mip count, cube size)` and
/// `LowerHemisphereColor` = the override colour. Keeping the SH rows at OFFSET 0 is the public bridge:
/// a consumer that only wants the lighting binds this buffer and declares its own 8x`vec4` block.
struct FAtmosphereIblGpuBuffer
{
	FVec4 OutIrradianceEnvMapSH[8]{
		FVec4{ 0.0f, 0.0f, 0.0f, 0.0f }, FVec4{ 0.0f, 0.0f, 0.0f, 0.0f },
		FVec4{ 0.0f, 0.0f, 0.0f, 0.0f }, FVec4{ 0.0f, 0.0f, 0.0f, 0.0f },
		FVec4{ 0.0f, 0.0f, 0.0f, 0.0f }, FVec4{ 0.0f, 0.0f, 0.0f, 0.0f },
		FVec4{ 0.0f, 0.0f, 0.0f, 0.0f }, FVec4{ 0.0f, 0.0f, 0.0f, 0.0f } };
	FVec4 CaptureParams{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 LowerHemisphereColor{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FAtmosphereIblGpuBuffer) == AtmosphereDetail::KIblBlockBytes,
	"FAtmosphereIblGpuBuffer must be EXACTLY the generated std430 block: the .block file is the single "
	"source of truth for the IBL SSBO's field list, order and byte size");
static_assert(offsetof(FAtmosphereIblGpuBuffer, OutIrradianceEnvMapSH)
		== AtmosphereDetail::KIblOffset_OutIrradianceEnvMapSH,
	"OutIrradianceEnvMapSH: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FAtmosphereIblGpuBuffer, CaptureParams)
		== AtmosphereDetail::KIblOffset_CaptureParams,
	"CaptureParams: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FAtmosphereIblGpuBuffer, LowerHemisphereColor)
		== AtmosphereDetail::KIblOffset_LowerHemisphereColor,
	"LowerHemisphereColor: the C++ offsetof must equal the generated std430 offset");
static_assert(sizeof(FAtmosphereIblGpuBuffer::OutIrradianceEnvMapSH)
		== AtmosphereDetail::KIblSpan_OutIrradianceEnvMapSH,
	"OutIrradianceEnvMapSH: the C++ array's byte span must equal `vec4 OutIrradianceEnvMapSH[8]`");
static_assert(AtmosphereDetail::KIblBinding == KStorageBufferBindingBase,
	"the IBL SSBO must be declared at the slot `BindStorageBuffer(0, ...)` binds (KStorageBufferBindingBase)");

/// @brief One frame's camera / sun / fog / cascade state, shared by the sky, fog and Froxel passes.
struct FAtmosphereFrameDesc
{
	/// @brief World -> clip (the engine's **Reverse-Z** perspective: near = 1.0, far = 0.0).
	FMat4 ViewProj{};

	/// @brief Camera position in world meters (the atmosphere LUTs assume `y` is "up").
	FVec3 CameraPosition{ 0.0f, 0.0f, 0.0f };
	/// @brief Camera right axis; `TanHalfFovX` is carried separately.
	FVec3 CameraRight{ 1.0f, 0.0f, 0.0f };
	/// @brief Camera up axis; `TanHalfFovY` is carried separately.
	FVec3 CameraUp{ 0.0f, 1.0f, 0.0f };
	/// @brief Camera forward axis.
	FVec3 CameraForward{ 0.0f, 0.0f, -1.0f };
	/// @brief `tan(FovX / 2)` (`Aspect * tan(FovY / 2)`).
	float TanHalfFovX = 1.0f;
	/// @brief `tan(FovY / 2)`.
	float TanHalfFovY = 1.0f;
	/// @brief Reverse-Z near plane distance (`m`).
	float NearZ = 0.1f;
	/// @brief Reverse-Z far plane distance (`m`).
	float FarZ = 10000.0f;
	/// @brief Target extent (`0` = derive from the target texture the pass writes).
	std::uint32_t ViewportWidth  = 0;
	std::uint32_t ViewportHeight = 0;

	/// @brief Unit vector TOWARDS the sun.
	FVec3 SunDirection{ 0.0f, 1.0f, 0.0f };
	/// @brief HDR sun illuminance (`rgb`), folded into the volumetric inscattering.
	FVec3 SunIlluminance{ 18.0f, 15.5f, 12.5f };
	/// @brief The analytic fog (its `SunDirection` is overwritten by the field above).
	FHeightFogParams Fog{};

	/// @brief The cascades `ComputeCsmCascades` produced for THIS frame.
	FCsmCascadeData Cascades[KCsmMaxCascades]{};
	/// @brief How many of `Cascades` are valid (`0` = the volume runs unshadowed).
	std::uint32_t CascadeCount = 0;
	/// @brief The CSM shadow atlas (`2x2` tiles). Invalid = unshadowed (the plugin binds its own white
	///        1x1 fallback, so the descriptor is always bound and Validation never sees a null image).
	FRHITextureHandle ShadowMap{};
	/// @brief Henyey-Greenstein anisotropy the Froxel scatter uses (`0.8` = the Mie default).
	float MieAnisotropyG = 0.8f;

	// 鈹€鈹€ Wave 2B.2 (appended): temporal reprojection / local lights / spatial filter 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// Every field below defaults to "the pre-Wave-2B.2 behaviour", so a caller that never touches them
	// (RHIDemo's P4.2 probe, the sandbox's CPU suite, any host driving `RenderFroxelVolume`) keeps the
	// exact fog it had: no history read, no extra lights, the same scatter -> integrate pair.

	/// @brief The PREVIOUS frame's world -> clip (Reverse-Z perspective), used by the voxel reprojection.
	///
	/// `identity` (the default) means "use the view-projection the module itself recorded last frame",
	/// which is the correct answer for a single-view renderer. A host rendering several views off one
	/// module instance passes the previous view's matrix explicitly.
	FMat4 PrevViewProj{};

	/// @brief How much of the reprojected history a voxel keeps (`0.9` = a ~10-frame window).
	/// @note Clamped to `[0, 0.98]`; `0` degrades to "the current frame only" while still exercising the
	///       temporal pass (which is what makes the weight testable).
	float TemporalBlendWeight = 0.9f;

	/// @brief Enables the temporal resolve. `false` (the default) keeps the legacy single-frame volume.
	bool bEnableTemporalReprojection = false;

	/// @brief Adopts THIS frame verbatim (a camera cut, a level load, the first frame of a sequence).
	/// @note The module also resets on its very first temporal frame, so a host never has to set this for
	///       frame 0.
	bool bResetVolumetricFogHistory = false;

	/// @brief Monotonic frame counter; its Halton(2) radical inverse phases the Z jitter inside a slice.
	std::uint32_t FrameIndex = 0;

	/// @brief The 3x3x1 spatial filter's blend (`0` = bypass, `1` = the full neighbourhood mean).
	/// @note Always runs (it is the pass that removes the slice banding); this is only its strength.
	float SpatialFilterStrength = 1.0f;

	/// @brief Up to `KAtmosphereMaxLocalLights` point / spot lights injected into EVERY Froxel.
	///
	/// The span must stay alive until the recording call returns (`RenderFroxelVolume` / `SetFrameDesc`
	/// both upload it immediately); `SetFrameDesc` snapshots it into the module, so the frame-graph path
	/// never holds a caller pointer across a frame.
	std::span<const FAtmosphereLocalLightDesc> LocalLights{};
};

/// @brief `Atmosphere.SkyPass`: a fullscreen Reverse-Z sky draw into a caller-owned target pair.
struct FAtmosphereSkyPassDesc
{
	FAtmosphereFrameDesc Frame{};
	/// @brief The HDR colour target the sky is written into.
	FRHITextureHandle ColorTarget{};
	/// @brief The Reverse-Z depth target the sky is depth-tested against (cleared to `0.0` = far).
	FRHITextureHandle DepthTarget{};
	/// @brief `ColorTarget`'s format (selects / creates the matching pipeline).
	ERHIFormat ColorFormat = ERHIFormat::R8G8B8A8_UNorm;
};

/// @brief `Atmosphere.ApplyFog`: reads the Reverse-Z depth and composites aerial perspective + Froxel.
struct FAtmosphereFogPassDesc
{
	FAtmosphereFrameDesc Frame{};
	/// @brief The scene colour the fog reads (must NOT be the same texture as `ColorTarget`).
	FRHITextureHandle SceneColor{};
	/// @brief The Reverse-Z depth the pass linearizes (`0.0` = sky, and sky pixels skip foreground fog).
	FRHITextureHandle DepthTexture{};
	/// @brief Where the fogged image is written.
	FRHITextureHandle ColorTarget{};
	/// @brief `ColorTarget`'s format (selects / creates the matching pipeline).
	ERHIFormat ColorFormat = ERHIFormat::R8G8B8A8_UNorm;

	/// @brief Appended flags; both default to the pre-existing behavior.
	///
	/// `bCompositeSkyOnFarDepth`: when the host's colour pass exports an `R32_SFloat` depth (the
	/// GPU-driven `FrameExport` path) there is no `D32_SFloat` attachment for `Atmosphere.SkyPass`, so
	/// far-depth pixels (`RawDepth == 0`) are filled here from the `SkyViewLut` instead of being copied
	/// through. `false` keeps the legacy behavior (a sky pixel returns `SceneColor`).
	bool bCompositeSkyOnFarDepth = false;
	/// @brief Applies the Camera Aerial Perspective volume when a valid one was rendered for this view.
	bool bApplyAerialPerspective = true;
};

/// @brief The GPU uniform block `KAtmosphereGlsl` declares at `set 0, binding 0`.
///
/// All members are 16-byte rows in the same order as the GLSL block, so `std140` and this struct are the
/// same bytes: `static_assert` below pins the size, and every consumer copies it verbatim.
struct FAtmosphereGpuFrame
{
	FMat4 ViewProj{};
	FVec4 CameraPosition{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec4 CameraRight{ 1.0f, 0.0f, 0.0f, 1.0f };
	FVec4 CameraUp{ 0.0f, 1.0f, 0.0f, 1.0f };
	FVec4 CameraForward{ 0.0f, 0.0f, -1.0f, 0.0f };
	FVec4 SunDirection{ 0.0f, 1.0f, 0.0f, 0.0f };
	FVec4 SunIlluminance{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec4 HeightFog{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec4 HeightFogColor{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 DirectionalColor{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec4 FroxelParams{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 FroxelGrid{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 CsmParams{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 CsmSplits[KCsmMaxCascades]{};
	FMat4 CsmViewProj[KCsmMaxCascades]{};
	FVec4 Viewport{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 DepthParams{ 0.0f, 0.0f, 0.0f, 0.0f };
};

// 鈹€鈹€ THE CPU <-> GLSL LAYOUT GUARD 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
//
// `offsetof` is the CPU compiler's answer; `AtmosphereDetail::KAtmosFrameOffset_<Field>` is the GPU's,
// from the SAME std140 pass that emitted the GLSL `layout(offset = N)` of
// `Shaders/Blocks/AtmosphereFrame.block`. A field that moves in ONE of the two places fails HERE, at
// compile time, in every translation unit that includes this header. Before the generator the only
// guard was a `sizeof` against a hand-written byte count, which cannot see a swap of two same-sized
// fields.
static_assert(sizeof(FAtmosphereGpuFrame) == AtmosphereDetail::KAtmosFrameBlockBytes,
	"FAtmosphereGpuFrame must be EXACTLY the generated std140 block: the .block file is the single "
	"source of truth for its field list, order and byte size");
static_assert(offsetof(FAtmosphereGpuFrame, ViewProj) == AtmosphereDetail::KAtmosFrameOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, CameraPosition) == AtmosphereDetail::KAtmosFrameOffset_CameraPosition,
	"CameraPosition: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, CameraRight) == AtmosphereDetail::KAtmosFrameOffset_CameraRight,
	"CameraRight: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, CameraUp) == AtmosphereDetail::KAtmosFrameOffset_CameraUp,
	"CameraUp: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, CameraForward) == AtmosphereDetail::KAtmosFrameOffset_CameraForward,
	"CameraForward: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, SunDirection) == AtmosphereDetail::KAtmosFrameOffset_SunDirection,
	"SunDirection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, SunIlluminance) == AtmosphereDetail::KAtmosFrameOffset_SunIlluminance,
	"SunIlluminance: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, HeightFog) == AtmosphereDetail::KAtmosFrameOffset_HeightFog,
	"HeightFog: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, HeightFogColor) == AtmosphereDetail::KAtmosFrameOffset_HeightFogColor,
	"HeightFogColor: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, DirectionalColor) == AtmosphereDetail::KAtmosFrameOffset_DirectionalColor,
	"DirectionalColor: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, FroxelParams) == AtmosphereDetail::KAtmosFrameOffset_FroxelParams,
	"FroxelParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, FroxelGrid) == AtmosphereDetail::KAtmosFrameOffset_FroxelGrid,
	"FroxelGrid: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, CsmParams) == AtmosphereDetail::KAtmosFrameOffset_CsmParams,
	"CsmParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, CsmSplits) == AtmosphereDetail::KAtmosFrameOffset_CsmSplits,
	"CsmSplits: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, CsmViewProj) == AtmosphereDetail::KAtmosFrameOffset_CsmViewProj,
	"CsmViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, Viewport) == AtmosphereDetail::KAtmosFrameOffset_Viewport,
	"Viewport: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereGpuFrame, DepthParams) == AtmosphereDetail::KAtmosFrameOffset_DepthParams,
	"DepthParams: the C++ offsetof must equal the generated std140 offset");

// The two `sizeof(<array member>)` asserts additionally pin the FLATTENED declarations of the `.block`
// (`vec4 CsmSplits[4]`, `mat4 CsmViewProj[4]`): if `KCsmMaxCascades` ever changes, the `.block` must
// change with it and ONE of these fails until it does.
static_assert(sizeof(FAtmosphereGpuFrame::CsmSplits) == AtmosphereDetail::KAtmosFrameSpan_CsmSplits,
	"CsmSplits: the C++ array's byte span must equal `vec4 CsmSplits[4]` of the .block");
static_assert(sizeof(FAtmosphereGpuFrame::CsmViewProj) == AtmosphereDetail::KAtmosFrameSpan_CsmViewProj,
	"CsmViewProj: the C++ array's byte span must equal `mat4 CsmViewProj[4]` of the .block");

/// @brief The uniform block the three LUT precompute kernels declare at `set 0, binding 0`.
struct FAtmosphereLutUniforms
{
	/// @brief `rgb` = Rayleigh scattering, `w` = scale height (`km`).
	FVec4 RayleighScattering{ 0.0f, 0.0f, 0.0f, KAtmosphereRayleighScaleHeightKm };
	/// @brief `x` = Mie scattering, `y` = Mie extinction, `z` = anisotropy `g`, `w` = scale height.
	FVec4 Mie{ 0.0f, 0.0f, 0.0f, KAtmosphereMieScaleHeightKm };
	/// @brief `rgb` = ozone absorption, `w` = Camera Aerial Perspective start depth (`km`).
	///
	/// `.w` used to be unused and is the AP start depth (`SkyAtmosphereRendering.cpp:298-305`), read by
	/// `KAerialPerspectiveBody.glsl`; no frozen size/offset moved.
	FVec4 OzoneAbsorption{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `xyz` = unit direction towards the sun, `w` = sun angular radius (`rad`).
	FVec4 SunDirection{ 0.0f, 1.0f, 0.0f, 0.00935f };
	/// @brief `x` = planet radius, `y` = top radius, `z` = camera altitude (`km`), `w` = the ground
	///        albedo LUMINANCE (the multiple-scattering ground bounce, Rec.709).
	///
	/// `.w` is filled by `FAtmosphereModule::FillLutUniforms` from
	/// `AtmosphereGroundAlbedoLuminance(Params.GroundAlbedo)` and read by the multi-scattering kernel
	/// (`AtmosphereShaders.h`, `KMultiScatteringBody`, the `bHitGround` bounce). The struct default is `0`,
	/// i.e. "no ground bounce": a block that was never filled by the module must not invent an albedo.
	FVec4 Geometry{ KAtmospherePlanetRadiusKm, KAtmosphereTopRadiusKm, 0.2f, 0.0f };
	/// @brief `rgb` = HDR sun illuminance.
	FVec4 SunIlluminance{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = reserved, `y` = the number of Fibonacci directions, `z` = the march step count,
	///        `w` = Camera Aerial Perspective depth slice length (`km`), read by `KAerialPerspectiveBody`.
	///
	/// `.w` used to be unused and is now the AP slice length (`SkyAtmosphereRendering.cpp:125-128`);
	/// the frozen 112-byte block is untouched.
	FVec4 MultiScattering{ 1.0f, 64.0f, 32.0f, 0.0f };
};

static_assert(sizeof(FAtmosphereLutUniforms) == AtmosphereDetail::KAtmosLutBlockBytes,
	"FAtmosphereLutUniforms must be EXACTLY the generated std140 block "
	"(Shaders/Blocks/AtmosphereLut.block: seven vec4 rows)");
static_assert(offsetof(FAtmosphereLutUniforms, RayleighScattering)
		== AtmosphereDetail::KAtmosLutOffset_RayleighScattering,
	"RayleighScattering: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereLutUniforms, Mie) == AtmosphereDetail::KAtmosLutOffset_Mie,
	"Mie: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereLutUniforms, OzoneAbsorption)
		== AtmosphereDetail::KAtmosLutOffset_OzoneAbsorption,
	"OzoneAbsorption: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereLutUniforms, SunDirection) == AtmosphereDetail::KAtmosLutOffset_SunDirection,
	"SunDirection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereLutUniforms, Geometry) == AtmosphereDetail::KAtmosLutOffset_Geometry,
	"Geometry: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereLutUniforms, SunIlluminance) == AtmosphereDetail::KAtmosLutOffset_SunIlluminance,
	"SunIlluminance: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereLutUniforms, MultiScattering) == AtmosphereDetail::KAtmosLutOffset_MultiScattering,
	"MultiScattering: the C++ offsetof must equal the generated std140 offset");

/// @brief The Wave 2B.2 volume block the temporal / spatial / scatter kernels declare at
///        `set 0, binding = 1` (`std140`).
///
/// A SECOND uniform block rather than more fields on `FAtmosphereGpuFrame`, and that is deliberate:
/// `FAtmosphereGpuFrame` is a FROZEN ABI every pre-existing consumer copies verbatim (the sandbox pins
/// its size with a `static_assert`), so growing it would silently desynchronise every already-compiled
/// consumer's block. This block carries only what the new passes need.
///
/// Layout: `mat4` + three `vec4` rows, i.e. `Shaders/Blocks/AtmosphereVolume.block` -- the `.block`
/// owns the field list and the byte count (`KAtmosVolumeBlockBytes`), this struct is only its mirror.
struct FAtmosphereVolumeGpuParams
{
	/// @brief The PREVIOUS frame's world -> clip (Reverse-Z perspective), for the voxel reprojection.
	FMat4 PrevViewProj{};
	/// @brief `x` = temporal blend weight (`0..0.98`), `y` = temporal enabled, `z` = reset history,
	///        `w` = frame index (the Halton Z jitter's phase).
	FVec4 TemporalParams{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = local light count, `y` = Henyey-Greenstein `g` the local lights use,
	///        `z` = the resolved Halton Z jitter in slice units (`-0.5..0.5`), `w` = flags.
	FVec4 LocalLightParams{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x/y/z` = the Froxel grid extents, `w` = the spatial filter strength (`0` = bypass).
	FVec4 FroxelVolume{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FAtmosphereVolumeGpuParams) == AtmosphereDetail::KAtmosVolumeBlockBytes,
	"FAtmosphereVolumeGpuParams must be EXACTLY the generated std140 block "
	"(Shaders/Blocks/AtmosphereVolume.block: mat4 + three vec4 rows)");
static_assert(offsetof(FAtmosphereVolumeGpuParams, PrevViewProj)
		== AtmosphereDetail::KAtmosVolumeOffset_PrevViewProj,
	"PrevViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereVolumeGpuParams, TemporalParams)
		== AtmosphereDetail::KAtmosVolumeOffset_TemporalParams,
	"TemporalParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereVolumeGpuParams, LocalLightParams)
		== AtmosphereDetail::KAtmosVolumeOffset_LocalLightParams,
	"LocalLightParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FAtmosphereVolumeGpuParams, FroxelVolume)
		== AtmosphereDetail::KAtmosVolumeOffset_FroxelVolume,
	"FroxelVolume: the C++ offsetof must equal the generated std140 offset");

/// @brief One Froxel's reprojection into the PREVIOUS frame (the CPU mirror of the temporal resolve).
struct FFroxelReprojection
{
	/// @brief The voxel's world position THIS frame (`m`), at the slice centre.
	FVec3 WorldPosition{ 0.0f, 0.0f, 0.0f };
	/// @brief The voxel's view distance (`m`) along the camera ray.
	float ViewDepth = 0.0f;

	/// @brief The previous-frame texture uv the voxel reprojects to (`[0, 1]^2`).
	FVec2 HistoryUv{ 0.0f, 0.0f };
	/// @brief The previous-frame NORMALIZED slice coordinate (`0` = near, `1` = far) the history is
	///        sampled at -- the `w` of a `texture(History, vec3(uv, w))` lookup.
	float HistoryDepthCoordinate = 0.0f;
	/// @brief The previous-frame CONTINUOUS slice coordinate (`0 .. GridDepth`).
	float HistorySliceCoordinate = 0.0f;

	/// @brief `true` when the reprojection landed inside the previous volume. `false` means "adopt the
	///        current frame" -- never "sample a clamped border", which is how a camera teleport ghosts.
	bool bValid = false;
};

/// @brief One local light's contribution at one world position (the CPU mirror of the GPU kernel).
struct FAtmosphereLocalLightSample
{
	/// @brief `rgb` = the light's in-scattered radiance at the sample (already phase-weighted).
	FVec3 Inscattering{ 0.0f, 0.0f, 0.0f };
	/// @brief The scalar distance window (`(1 - (d/R)^4)^2 / d^2`; `0` outside the radius).
	float Attenuation = 0.0f;
	/// @brief The cone mask (`1` inside the inner cone, `0` outside the outer one, `1` for a point light).
	float Cone = 0.0f;
	/// @brief The Henyey-Greenstein phase for this geometry.
	float Phase = 0.0f;
	/// @brief `dot(ViewRay, ToLight)`, the phase function's argument (exposed so a test can grade it).
	float CosTheta = 0.0f;
	/// @brief `true` when the sample is inside the influence radius AND (for a spot) inside its cone.
	bool bInside = false;
};

/// @brief The "does the plugin actually work" counters (never a timing, always a count).
struct FAtmosphereStats
{
	std::uint64_t LutUpdateBatches = 0;   ///< how many times the three LUTs were re-baked
	std::uint64_t TransmittanceUpdates = 0;
	std::uint64_t MultiScatteringUpdates = 0;
	std::uint64_t SkyViewUpdates = 0;
	std::uint64_t FroxelUpdates = 0;      ///< how many scatter + integrate pairs were recorded
	std::uint64_t SkyPasses = 0;
	std::uint64_t FogPasses = 0;
	std::uint64_t FeatureFrames = 0;      ///< `BuildFrame` calls the `Setup` feature participated in
	std::uint32_t FroxelVoxelCount = 0;
	std::uint32_t FroxelSliceCount = 0;

	// 鈹€鈹€ Wave 2B.2 (appended): the volumetric-fog three-piece observables 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	std::uint64_t FroxelTemporalResolves = 0; ///< how many temporal resolve dispatches ran
	std::uint64_t FroxelSpatialFilters   = 0; ///< how many 3x3x1 filter dispatches ran
	std::uint64_t FroxelHistoryResets    = 0; ///< how many times the history was adopted verbatim
	std::uint64_t LocalLightInjections   = 0; ///< how many local lights were uploaded to the SSBO

	/// @brief Appended: how many Camera Aerial Perspective volume dispatches ran.
	std::uint64_t AerialPerspectiveUpdates = 0;
};

/// @brief The Reverse-Z contract of `Atmosphere.SkyPass`, reported so a test can assert it instead of
///        trusting a comment.
struct FAtmospherePassState
{
	bool            bHasSkyPass    = false;
	bool            bDepthTest     = true;
	bool            bDepthWrite    = false;
	ERHICompareOp   DepthCompareOp = ERHICompareOp::GreaterOrEqual;
	float           SkyClipZ       = 0.0f;   ///< the `z` a sky vertex writes (`0.0` = the far plane)
	ERHITextureState DepthState    = ERHITextureState::DepthStencilAttachment;
};

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 6) The service
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

class IRDGBuilder;

/// @brief The atmosphere mechanism: a CPU reference half that needs no device, and a GPU half.
class IAtmosphereService
{
public:
	virtual ~IAtmosphereService() = default;

	/// @brief Before scheduling any recording through this service, enlist its
	/// private layouts and temporal history in the current graph transaction.
	/// Idempotent for multiple passes in the same graph.
	virtual void TrackFrame(IRDGBuilder& Graph, std::size_t Slot) = 0;

	// 鈹€鈹€ The CPU reference half (deterministic, no device, usable from a cook / CLI process) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€

	/// @brief `T(altitude, cosZenith)` through Rayleigh + Mie + ozone, integrated in 32 exact steps.
	///
	/// This is the number the `TransmittanceLUT` bakes and the number the CPU tests grade, from ONE
	/// formula. A ray that hits the ground is integrated only up to the ground.
	[[nodiscard]] virtual FVec3 ComputeTransmittanceCpu(const FAtmosphereParams& Params,
		float AltitudeKm, float CosZenith) const = 0;

	/// @brief The normalised Henyey-Greenstein phase `(1-g^2) / (4*pi*(1+g^2-2g*cos)^1.5)`.
	///
	/// Integrating it over the sphere yields exactly `1`; that is the property the CPU test asserts, and
	/// it is what makes the phase a distribution instead of an arbitrary glow curve.
	[[nodiscard]] virtual float EvaluateHenyeyGreensteinCpu(float CosTheta, float G) const = 0;

	/// @brief The EXACT analytic height-fog integral between two world positions (`m`).
	///
	/// The horizontal-ray index (the only point where it is ill-defined) uses the `|k*dy| < 1e-4` Taylor
	/// branch and therefore never produces NaN: `ComputeHeightFogCpu(Fog, Eye, Eye + {d, 0, 0})` is the
	/// `T = exp(-rho0 * d * exp(-k*(y0 - yref)))` limit exactly.
	[[nodiscard]] virtual FHeightFogSample ComputeHeightFogCpu(const FHeightFogParams& Fog, FVec3 Eye,
		FVec3 WorldPos) const = 0;

	/// @brief The distance (`m`) of Froxel slice boundary `Slice` (`0` = near, `GridDepth` = far).
	///
	/// `z(s) = Near * (Far/Near)^(s/Slices)`; the CPU and GPU evaluate the identical expression, so a test
	/// can assert the near slices really are dense.
	[[nodiscard]] virtual float ComputeFroxelSliceDistanceCpu(const FFroxelFogConfig& Config,
		float Slice) const = 0;

	/// @brief Log-linear PSSM splits + per-cascade light matrices with LIGHT-SPACE TEXEL SNAPPING.
	///
	/// @param CameraView The world -> view matrix (`FMat4::LookAt` convention; the camera position is
	///                   recovered from its translation, so the caller does not pass it twice).
	/// @param OutCascades Receives exactly `min(Config.CascadeCount, KCsmMaxCascades)` entries; the span
	///                    must be at least that large. Returns `false` (and writes nothing) otherwise.
	///
	/// The snapping is the whole point: every cascade's orthographic centre is rounded to WHOLE shadow
	/// texels in light space, so a camera translating by less than a texel leaves the matrix bit-identical
	/// and a translating camera quantises its shadow motion to texels instead of shimmering continuously.
	///
	/// Each cascade's orthographic DEPTH slab is symmetrically clamped to
	/// `[min(-R, -50 m), max(+R, +50 m)]` (`R` = the cascade's bounding-sphere radius) -- UE 5.6's
	/// hard-coded `DepthRangeClamp = 5000 cm`
	/// (`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1053-1059`). It is a FLOOR: it only
	/// widens a small cascade's depth range (so casters/receivers just outside its own sphere still have
	/// depth) and never narrows a large one. The light VIEW is not pushed back to fake it; only the
	/// projection's z row moves (`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1030, 1090-1093`).
	[[nodiscard]] virtual bool ComputeCsmCascades(const FMat4& CameraView, float FovYRadians,
		float Aspect, float NearZ, float FarZ, FVec3 SunDirection, const FCsmConfig& Config,
		std::span<FCsmCascadeData> OutCascades) const = 0;

	// 鈹€鈹€ The GPU half 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

	/// @brief Creates the 5 textures, the 2 uniform rings and the 5 compute pipelines.
	virtual bool Initialize(const FAtmosphereConfig& Config) = 0;
	virtual void Shutdown() = 0;
	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief Replaces the physical sky parameters (the next `UpdatePrecomputedLuts` re-bakes).
	virtual void SetParams(const FAtmosphereParams& Params) = 0;
	[[nodiscard]] virtual FAtmosphereParams GetParams() const noexcept = 0;

	/// @brief Replaces the height-fog parameters (no bake needed: the fog is analytic).
	virtual void SetHeightFogParams(const FHeightFogParams& Fog) = 0;
	[[nodiscard]] virtual FHeightFogParams GetHeightFogParams() const noexcept = 0;

	/// @brief Records `TransmittanceLUT` -> `MultiScatteringLUT` -> `SkyViewLUT` into `List`, in order.
	///
	/// THREE dispatches, ~0.05 ms each: the sky is re-baked only when the sun / parameters changed, which
	/// is why a static-sun frame pays nothing. The caller owns the submit; the plugin owns the barriers.
	[[nodiscard]] virtual bool UpdatePrecomputedLuts(IRHI& RHI, IRHICommandList& List) = 0;

	/// @brief Records the Froxel `scatter` + `integrate` pair into `List` (one column per invocation).
	///
	/// Reads the CSM shadow atlas named by `Frame.ShadowMap` (or the plugin's white fallback), so the
	/// volume really carries light shafts instead of a uniform grey. Requires `bEnable` on the Froxel
	/// config and `Initialize`.
	[[nodiscard]] virtual bool RenderFroxelVolume(const FAtmosphereFrameDesc& Frame, IRHI& RHI,
		IRHICommandList& List) = 0;

	/// @brief The `Atmosphere.SkyPass` facts (Reverse-Z compare / no depth write / `z = 0`).
	[[nodiscard]] virtual FAtmospherePassState GetSkyPassState() const noexcept = 0;

	/// @brief Records a fullscreen `Atmosphere.SkyPass` into `Desc.ColorTarget` against `Desc.DepthTarget`.
	///
	/// The pipeline state is the Reverse-Z contract: `DepthCompareOp == GreaterOrEqual`, `bDepthWrite ==
	/// false`, and the vertex stage writes `z = 0.0` (the FAR plane), so the sky passes on the cleared
	/// depth and is rejected wherever geometry already wrote a nearer (larger) value. The caller owns the
	/// target layout transitions and the render-pass scope.
	[[nodiscard]] virtual bool RecordSkyPass(IRHI& RHI, IRHICommandList& List,
		const FAtmosphereSkyPassDesc& Desc) = 0;

	/// @brief Records a fullscreen `Atmosphere.ApplyFog` from `Desc.SceneColor` into `Desc.ColorTarget`.
	///
	/// Reads the Reverse-Z depth: `depth == 0.0` is the sky, which SKIPS the foreground fog (the sky pass
	/// already carries the aerial perspective); every other pixel gets the analytic height fog plus the
	/// Froxel volume sample, composited with `Color * T + Inscattering`.
	[[nodiscard]] virtual bool RecordApplyFog(IRHI& RHI, IRHICommandList& List,
		const FAtmosphereFogPassDesc& Desc) = 0;

	/// @brief Fills `OutFrame` from the current parameters + `Desc` (the exact block the shaders read).
	///
	/// Exposed so a host that records its own passes uses the SAME uniform layout the plugin's kernels do
	/// instead of re-deriving a 608-byte block.
	[[nodiscard]] virtual bool BuildGpuFrame(const FAtmosphereFrameDesc& Desc,
		FAtmosphereGpuFrame& OutFrame) const = 0;

	/// @brief Publishes this frame's camera / sun / cascade state to the `Setup`-stage feature.
	///
	/// The host calls it once per frame (after its own `ComputeCsmCascades`); the feature then records the
	/// Froxel scatter + integrate on its own, and the sky / fog passes when the named targets are
	/// configured. Without a published frame the feature stays idle, so a host that drives the explicit
	/// recording API pays nothing.
	virtual void SetFrameDesc(const FAtmosphereFrameDesc& Frame) = 0;

	// 鈹€鈹€ Accessors 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

	[[nodiscard]] virtual FRHITextureHandle GetTransmittanceLut() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetMultiScatteringLut() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetSkyViewLut() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetFroxelScatterExtinction() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetFroxelIntegrated() const noexcept = 0;
	/// @brief The `1x1` white fallback the Froxel scatter binds when no shadow atlas is supplied.
	[[nodiscard]] virtual FRHITextureHandle GetShadowFallback() const noexcept = 0;

	[[nodiscard]] virtual FAtmosphereStats GetStats() const noexcept = 0;
	[[nodiscard]] virtual FAtmosphereConfig GetConfig() const noexcept = 0;

	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// Wave 2B.2 -- the volumetric-fog three-piece (temporal reprojection + local lights + filter)
	//
	// Appended at the very END of the interface on purpose: inserting a virtual anywhere above would
	// shift the vtable slot of every method declared after it, and every already-built consumer holding
	// an `IAtmosphereService*` would dispatch into the wrong body.
	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

	/// @brief The CPU mirror of the temporal resolve's FIRST half: one Froxel's world position and the
	///        previous-frame (uv, slice) it reprojects to.
	///
	/// The GPU kernel evaluates exactly this (`KFroxelTemporalBody`): the voxel centre is rebuilt from the
	/// grid indices and the exponential slice mapping, transformed by `PrevViewProj`, and the resulting
	/// NDC is turned into a uv plus -- through `clip.w`, which a Reverse-Z perspective projection makes
	/// the LINEAR view distance -- a previous-frame slice coordinate. A reprojection that falls outside
	/// the previous volume answers `bValid == false`, and the kernel then adopts the current frame.
	///
	/// @param Frame  The CURRENT frame's descriptor (`ViewProj`, camera basis, `PrevViewProj`).
	/// @param Config The Froxel grid (`NearMeters` / `FarMeters` / extents).
	/// @param VoxelX / VoxelY / VoxelZ The voxel indices (out-of-range values are clamped, not refused, so
	///        a test can walk the whole grid without a bounds check of its own).
	[[nodiscard]] virtual FFroxelReprojection ComputeFroxelReprojectionCpu(
		const FAtmosphereFrameDesc& Frame, const FFroxelFogConfig& Config, std::uint32_t VoxelX,
		std::uint32_t VoxelY, std::uint32_t VoxelZ) const = 0;

	/// @brief The scalar distance window a local light deposits at `WorldPosition`
	///        (`(1 - (d/R)^4)^2 / max(d^2, 1e-4)`, `0` outside `Radius`).
	///
	/// The cone mask is deliberately NOT folded in here: a test that grades the inverse-square law wants
	/// a function of distance alone, and a point light's cone is `1` everywhere anyway.
	[[nodiscard]] virtual float ComputeLocalLightAttenuationCpu(const FAtmosphereLocalLightDesc& Light,
		FVec3 WorldPosition) const = 0;

	/// @brief The full CPU reference of one local light's in-scatter at one world position.
	///
	/// @param EyeWorld      The camera position (`m`); the phase argument is
	///                      `dot(normalize(WorldPosition - EyeWorld), ToLight)`, the SAME convention the
	///                      sun term uses (`dot(view-ray, direction-towards-light)`), so a point light
	///                      and the sun cannot disagree about which way the Mie lobe points.
	/// @param AnisotropyG   The Henyey-Greenstein `g` (`0` = isotropic).
	[[nodiscard]] virtual FAtmosphereLocalLightSample EvaluateLocalLightCpu(
		const FAtmosphereLocalLightDesc& Light, FVec3 WorldPosition, FVec3 EyeWorld,
		float AnisotropyG) const = 0;

	/// @brief The Halton(2) Z jitter for `FrameIndex`, in SLICE units (`-0.5 .. +0.5`).
	///
	/// The scatter kernel stratifies its per-voxel depth sample as
	/// `ZCenter = Z0 + clamp(0.5 + Jitter, 0.02, 0.98) * (Z1 - Z0)`, so the temporal accumulation sees a
	/// different sub-slice position every frame instead of the same aliased one. Exposed so a test can
	/// grade determinism / range / period without re-deriving the sequence.
	[[nodiscard]] virtual float ComputeHaltonZJitterCpu(std::uint32_t FrameIndex) const = 0;

	/// @brief The temporally resolved scatter volume (`FroxelHistory`'s newest half), or an invalid
	///        handle when the volume is disabled.
	[[nodiscard]] virtual FRHITextureHandle GetFroxelHistory() const noexcept = 0;

	/// @brief The 3x3x1-filtered scatter volume the integrate pass consumes.
	[[nodiscard]] virtual FRHITextureHandle GetFroxelFiltered() const noexcept = 0;

	/// @brief Which of the two ping-pong history volumes holds the NEWEST resolve (`0` or `1`).
	[[nodiscard]] virtual std::uint32_t GetFroxelHistoryIndex() const noexcept = 0;

	/// @brief `true` when the LAST recorded volume adopted the current frame instead of blending history.
	[[nodiscard]] virtual bool WasFroxelHistoryReset() const noexcept = 0;

	// 鈹€ Wave 1D (appended): the Camera Aerial Perspective volume 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// Appended AFTER `WasFroxelHistoryReset()` on purpose: `IAtmosphereService` is a vtable ABI every
	// pre-built consumer dispatches through, so a new virtual may only ever be added at the very END.

	/// @brief Renders the per-view Camera Aerial Perspective 3D volume (`Atmosphere.AerialPerspective`).
	///
	/// Requires `TransmittanceLUT` / `MultiScatteringLUT` to be current (`UpdatePrecomputedLuts` first)
	/// and `Config.AerialPerspective.bEnable`. The LUTs are left in `ShaderRead`; the caller owns the
	/// submit and the layout bookkeeping the module already tracks.
	[[nodiscard]] virtual bool RenderAerialPerspectiveVolume(const FAtmosphereFrameDesc& Frame,
		IRHI& RHI, IRHICommandList& List) = 0;

	/// @brief The Camera Aerial Perspective 3D volume (`R16G16B16A16_SFloat`), or an invalid handle.
	[[nodiscard]] virtual FRHITextureHandle GetAerialPerspectiveLut() const noexcept = 0;

	/// @brief The CPU mirror of the AP volume's distance mapping (UE `SkyAtmosphereCommon.ush:65-108`).
	[[nodiscard]] virtual FAerialPerspectiveMapping ComputeAerialPerspectiveMappingCpu(
		float DistanceMeters, const FAerialPerspectiveConfig& Config) const = 0;

	// ── Wave 2A (appended): the real-time sky IBL ──────────────────────────────────────────────
	//
	// Appended after `ComputeAerialPerspectiveMappingCpu` on purpose: `IAtmosphereService` is a vtable
	// ABI every pre-built consumer dispatches through, so a new virtual may only ever be added at the
	// very END.

	/// @brief Turns `SkyViewLUT` into the specular prefilter cube, the diffuse irradiance SH and the
	///        split-sum BRDF LUT.
	///
	/// Call AFTER `UpdatePrecomputedLuts` (it samples a `SkyViewLut` that is in `ShaderRead`), before
	/// the frame's lighting passes consume `GetSpecularPrefilterCubemap` / `GetSkyIrradianceShBuffer`.
	/// When `Config.Ibl.bEnable == false` this returns `true` and records NOTHING: the default-off
	/// path creates no resource, no pipeline and no pass. The caller owns the submit; the plugin owns
	/// the barriers and leaves every texture in `ShaderRead` and the SH SSBO in `ShaderRead`.
	[[nodiscard]] virtual bool UpdateSkyIbl(IRHI& RHI, IRHICommandList& List) = 0;

	/// @brief The IBL SSBO: 8 `float4` at offset 0. `[0..6]` = the packed UE 3-band SH diffuse
	///        constants `GetSkySHDiffuse` evaluates; `[7].xyz` = average irradiance, `[7].w` = valid
	///        (1 after the first successful `UpdateSkyIbl`). See `FAtmosphereIblGpuBuffer`.
	[[nodiscard]] virtual FRHIBufferHandle GetSkyIrradianceShBuffer() const noexcept = 0;

	/// @brief The GGX-prefiltered `TextureCube` (`R16G16B16A16_SFloat`, full mip chain), or an invalid
	///        handle when the IBL is disabled.
	[[nodiscard]] virtual FRHITextureHandle GetSpecularPrefilterCubemap() const noexcept = 0;

	/// @brief The split-sum preintegrated GF LUT (`Texture2D`, `R16G16_SFloat`, x = NoV,
	///        y = Roughness, `A` in R and `B` in G), or an invalid handle when the IBL is disabled.
	[[nodiscard]] virtual FRHITextureHandle GetBrdfLut() const noexcept = 0;

	/// @brief The prefilter cubemap's mip count (`floor(log2(SpecularCubeSize)) + 1`, `0` when off).
	[[nodiscard]] virtual std::uint32_t GetSpecularPrefilterMipCount() const noexcept = 0;

	/// @brief The IBL's readiness / counters.
	[[nodiscard]] virtual FAtmosphereIblStats GetIblStats() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the atmosphere service (`nullptr` when not installed).
[[nodiscard]] inline IAtmosphereService* GetAtmosphere() noexcept
{
	return GetService<IAtmosphereService>();
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 7) The standard GLSL a consumer pass prepends
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

/// @brief Binding-free GLSL: constants, LUT mappings, phase functions and the analytic fog.
///
/// Nothing here declares a descriptor, so this half can be prepended to a compute kernel, a fragment
/// stage or the plugin's own LUT bakers without dragging a binding along. The functions are the SAME text
/// the CPU reference implements (`Private/AtmosphereMath.h`), which is what keeps the two halves honest.
#include "Shaders/KAtmosphereLutGlsl.glsl.h"

/// @brief The C++ mirror of the GLSL `AtmosphereHaltonZJitter` (`-0.5 .. +0.5` slice units).
///
/// Free function rather than a service method so the test can grade it with no module installed; the
/// service's `ComputeHaltonZJitterCpu` delegates here, so there is exactly one implementation.
[[nodiscard]] inline float AtmosphereHaltonZJitterCpu(std::uint32_t FrameIndex) noexcept
{
	std::uint32_t Index    = FrameIndex + 1u;
	float         Result   = 0.0f;
	float         Fraction = 0.5f;
	for (int Bit = 0; Bit < 24; ++Bit)
	{
		if ((Index & 1u) != 0u)
		{
			Result += Fraction;
		}
		Index >>= 1u;
		Fraction *= 0.5f;
	}
	return Result - 0.5f;
}


// ── Wave 1D: the CPU mirror of the Camera Aerial Perspective distance mapping ─────────────────────
//
// UE 5.6 `SkyAtmosphereCommon.ush:65-108`: the volume addresses distance with the SQUARE ROOT of the
// normalised depth and fades the first two slices in with `saturate(NonLinSlice^2 * 2)` plus a 1 cm
// `saturate(tDepth * 1e5)` fade-out. The GLSL twins are `AtmosphereAerialPerspectiveW` /
// `AtmosphereAerialPerspectiveWeight` in `KAtmosphereLutGlsl.glsl`.
[[nodiscard]] inline float AtmosphereAerialPerspectiveW(float DistanceMeters, float StartDepthKm,
	float SliceLengthKm, float DepthResolution) noexcept
{
	const float Resolution   = (std::max)(DepthResolution, 1.0f);
	const float TotalDepthKm = (std::max)(SliceLengthKm, 0.001f) * Resolution;
	const float TDepthKm     = (std::max)(DistanceMeters * 0.001f - (std::max)(StartDepthKm, 0.0f), 0.0f);
	return std::sqrt((std::max)((std::min)(TDepthKm / (std::max)(TotalDepthKm, 1.0e-4f), 1.0f), 0.0f));
}

[[nodiscard]] inline float AtmosphereAerialPerspectiveWeight(float DistanceMeters, float StartDepthKm,
	float SliceLengthKm, float DepthResolution) noexcept
{
	const float Resolution   = (std::max)(DepthResolution, 1.0f);
	const float TotalDepthKm = (std::max)(SliceLengthKm, 0.001f) * Resolution;
	const float TDepthKm     = (std::max)(DistanceMeters * 0.001f - (std::max)(StartDepthKm, 0.0f), 0.0f);
	const float LinearW      = (std::max)((std::min)(TDepthKm / (std::max)(TotalDepthKm, 1.0e-4f), 1.0f), 0.0f);
	const float NonLinW      = std::sqrt(LinearW);
	const float NonLinSlice  = NonLinW * Resolution;
	const float NearWeight   = (NonLinSlice < 0.70710678f)
		? (std::max)((std::min)(NonLinSlice * NonLinSlice * 2.0f, 1.0f), 0.0f)
		: 1.0f;
	return NearWeight * (std::max)((std::min)(TDepthKm * 1.0e5f, 1.0f), 0.0f);
}


/// @brief The frame uniform block + the cascade / PCF / fog / Froxel SAMPLING helpers.
///
/// Declares ONE `std140` block at `set 0, binding 0` (the `FAtmosphereGpuFrame` mirror) and NOTHING else,
/// so a consumer binds one uniform buffer plus whichever textures its own pass wants and calls these
/// functions with those samplers as ARGUMENTS (never as a hidden global binding).
///
/// What it encodes:
///   - the 4-cascade selection with a transition band (`mix` between two cascades prevents the visible
///     seam every PSSM has at a split);
///   - the 9-tap Poisson-disc PCF with a NORMAL-OFFSET bias driven by `WorldTexelSize`;
///   - the analytic height fog (`AtmosphereApplyHeightFog`), including the "sky has no foreground fog"
///     rule the Reverse-Z depth enables;
///   - the Froxel volume sample (`AtmosphereSampleFroxelIntegrated`) that turns the integrated
///     `{rgb = inscattering, a = transmittance}` column into a compositable colour.
#include "Shaders/KAtmosphereGlsl.glsl.h"

/// @brief Binding-free GLSL for the Wave 2B.2 LOCAL LIGHT injection (point / spot lights in the fog).
///
/// A separate snippet, and for a real reason rather than tidiness: `KAtmosphereGlsl` is already ~11 KB,
/// and MSVC's `C2026: string too big` limit is 16383 bytes per literal. Splitting keeps every literal
/// comfortably inside the limit while `BuildAtmosphereGlsl` still assembles the canonical stage.
///
/// The maths is UE's inverse-squared local light falloff (`(1 - (d/R)^4)^2 / d^2`) plus the SAME
/// Henyey-Greenstein phase the sun in-scatter uses, with the phase argument
/// `dot(view-ray, direction-towards-light)` -- the identical convention, so a torch cannot light the fog
/// from behind while the sun lights it from the front.
#include "Shaders/KAtmosphereLocalLightGlsl.glsl.h"


// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// The frame snippet and the consumer prefix, as TYPED PARTS (F2)
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
//
// `KAtmosphereGlsl` is the public snippet EVERY consumer -- and every one of this plugin's ten stages --
// compiles, and it declares the 608 B frame block at file scope. Its `.glsl` keeps the ONE marker at the
// position the hand-written `layout(...)` occupied; `AtmosphereMarkedParts` converts that marker into a
// part INDEX here, ONCE, at compile time, so:
//
//   parts 0..2 of `KAtmosphereFrameSnippetParts` = [head][FRAME BLOCK][tail]
//
// and the assembler splices the generated declaration at index 1 because it walks the LIST, never
// because a search found a comment. The SIX parts of `KAtmosphereConsumerPrefixParts` then reproduce
// the byte order the pre-desc `BuildAtmosphereGlsl` produced:
//
//   [Preamble "#version 450\n"] [KAtmosphereLutGlsl] [frame head] [FRAME BLOCK] [frame tail]
//                                                                          [KAtmosphereLocalLightGlsl]
//
// A Froxel kernel's body carries its OWN marker (the volume block at slot 1) and `AtmosphereShaders.h`
// appends that block as its own `BlockDeclaration` part AFTER this prefix -- which is why the volume
// block can never be spliced on top of the frame block's position.
namespace AtmosphereDetail
{

/// @brief The `GD_UBO_BINDING` token of the per-frame block (`set 0, binding 0`).
///
/// A `constexpr std::string_view` because a block part's `Binding` is the PREPROCESSOR token, not a
/// number, and the generated declaration spells `binding = GD_UBO_BINDING`. The `static_assert`s below
/// pin it to the ONE constant the descriptor bind call reads (`KAtmosphereFrameUniformBinding`), so the
/// shader's slot and the bind call's slot are still one number spelled once.
inline constexpr std::string_view KAtmosphereFrameBindingToken = "0";

/// @brief The `GD_UBO_BINDING` token of the LUT-bake block (`set 0, binding 0`).
inline constexpr std::string_view KAtmosphereLutBindingToken = "0";

/// @brief The `GD_UBO_BINDING` token of the Wave 2B.2 volume block (`set 0, binding 1`).
inline constexpr std::string_view KAtmosphereVolumeBindingToken = "1";

/// @brief The `GD_UBO_BINDING` token of the LUT block as the AP kernel declares it (`set 0, binding 1`).
inline constexpr std::string_view KAtmosphereAerialLutBindingToken = "1";

static_assert(KAtmosphereFrameUniformBinding == 0u && KAtmosphereFrameBindingToken == "0",
	"the frame block's declaration token must BE the slot `BindUniformBuffer` binds (0): the shader and "
	"the bind call read one number, spelled once as the `GD_UBO_BINDING` token");
static_assert(KAtmosphereLutUniformBinding == 0u && KAtmosphereLutBindingToken == "0",
	"the LUT-bake block is the `set 0, binding 0` block the three LUT kernels bind: its token is 0");
static_assert(KAtmosphereVolumeUniformBinding == 1u && KAtmosphereVolumeBindingToken == "1",
	"the volume block's token must BE the slot `BindUniformBuffer` binds for it (1), immediately after the "
	"frozen frame block at 0");
static_assert(KAtmosphereAerialLutBinding == 1u && KAtmosphereAerialLutBindingToken == "1",
	"the AP kernel's LUT block token must BE the slot `BindUniformBuffer` binds for it (1), immediately "
	"after the frozen frame block at 0");

/// @brief The blocks `KAtmosphereGlsl` declares, in marker order (its ONE `std140` frame block).
inline constexpr std::array<std::string_view, 1u> KAtmosphereFrameSnippetBlocks = { {
	KAtmosFrameBlockGlsl,
} };

/// @brief The parts of `KAtmosphereGlsl`: `[head][FRAME BLOCK][tail]`, positions from its ONE marker.
inline constexpr auto KAtmosphereFrameSnippetParts = AtmosphereMarkedParts(KAtmosphereGlsl,
	KAtmosphereFrameSnippetBlocks, KAtmosphereFrameBindingToken);

static_assert(AtmosphereCountBlockMarkers(KAtmosphereGlsl) == KAtmosphereFrameSnippetBlocks.size(),
	"`KAtmosphereGlsl.glsl` keeps exactly one '//@MAHO_UBO_BLOCK@' marker -- the 608 B frame block every "
	"consumer and every stage of this plugin declares -- so its part table is [head][block][tail]");
static_assert(CountVersionDirectives(KAtmosphereGlsl) == 0u,
	"`KAtmosphereGlsl.glsl` is a SNIPPET, not a stage: the `#version` line belongs to the `Preamble` part "
	"of `KAtmosphereConsumerPrefixParts`, never to the snippet");
static_assert(KAtmosphereFrameSnippetParts.size() == 3u
		&& KAtmosphereFrameSnippetParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KAtmosphereFrameSnippetParts[1].Text == std::string_view(KAtmosFrameBlockGlsl)
		&& KAtmosphereFrameSnippetParts[1].Binding == KAtmosphereFrameBindingToken,
	"part 1 of the frame snippet IS the generated `AtmosFrameBlock` declaration, with the ONE slot token: "
	"the spliced text and the slot can never be chosen independently again");

/// @brief `[Preamble][LUT snippet][frame snippet][local-light snippet]` -- the prefix of every source that
///        declares the frame block, in the exact byte order the pre-desc builder established.
///
/// Six parts (`Preamble`, the LUT snippet, the frame snippet's three, the local-light snippet) and every
/// one of them is DATA: no `+` chain, no `Source.find`, no `MAHO_CHECKF` about a marker count.
inline constexpr auto KAtmosphereConsumerPrefixParts = AtmosphereJoinParts(
	AtmospherePreambleParts(), AtmosphereSourceParts(KAtmosphereLutGlsl),
	KAtmosphereFrameSnippetParts, AtmosphereSourceParts(KAtmosphereLocalLightGlsl));

static_assert(KAtmosphereConsumerPrefixParts.size() == 6u,
	"the consumer prefix is [Preamble][LUT][frame head][FRAME BLOCK][frame tail][local light] -- six parts; "
	"a caller that appends a body gets exactly seven");
static_assert(KAtmosphereConsumerPrefixParts[0].Type == EShaderProgramPartType::Preamble
		&& KAtmosphereConsumerPrefixParts[0].Text == KAtmosphereVersionLine,
	"part 0 IS the `Preamble`: `#version 450\\n` and nothing else, first, by contract");

} // namespace AtmosphereDetail


/// @brief `#version 450` + `KAtmosphereLutGlsl` + `KAtmosphereGlsl` + `KAtmosphereLocalLightGlsl` +
///        `Body`, ready to compile -- through the renderer's ONE assembler.
///
/// The one canonical way to assemble a consumer stage. The snippets share the mapping / physics functions
/// by TEXT, so a kernel that calls `AtmosphereSkyViewUv` and one that calls
/// `AtmosphereSampleFroxelIntegrated` can never disagree about the atlas layout.
///
/// HOW IT IS ASSEMBLED (after F2): the prefix is `AtmosphereDetail::KAtmosphereConsumerPrefixParts` -- a
/// STATIC part table in which the frame block's declaration is a `BlockDeclaration` element at index 3,
/// i.e. at the exact position `KAtmosphereGlsl`'s marker occupies -- and `Body` is appended as ONE
/// `SourceText` element after it. `AssembleShaderProgram` validates the list (exactly one `Preamble`,
/// first; the ONE `#version`; no duplicated text) and appends it in order. Nothing is searched: neither
/// the snippet's marker nor the body is scanned, which is what lets a consumer pass ANY body (RHIDemo's
/// probe kernel passes one whose own tables were spliced by its own assembler).
///
/// `Body` is deliberately ONE part and not a list: it belongs to the caller, it declares what the caller
/// wants, and this entry point must not assume a marker order over text it does not own. A consumer that
/// needs its own `BlockDeclaration`s composes its own desc (the pattern `AtmosphereShaders.h` uses for the
/// Froxel volume block).
/// @param Body  the consumer stage's own GLSL, appended verbatim after the prefix.
/// @param Stage the stage the consumer compiles the result as. It is recorded on the desc (diagnostics
///              today, the cache key in F3); the assembler does not branch on it, and the default is the
///              compute stage the only in-tree consumer (RHIDemo's probe kernel) compiles it as.
[[nodiscard]] inline std::string BuildAtmosphereGlsl(std::string_view Body,
	EShaderStageType Stage = EShaderStageType::Compute)
{
	std::array<FShaderProgramPart, AtmosphereDetail::KAtmosphereConsumerPrefixParts.size() + 1u> Parts{};
	std::size_t Cursor = 0u;
	for (const FShaderProgramPart& Part : AtmosphereDetail::KAtmosphereConsumerPrefixParts)
	{
		Parts[Cursor++] = Part;
	}
	Parts[Cursor] = SourcePart(Body);

	const FShaderProgramDesc Desc{ "Atmosphere.ConsumerStage", Stage, Parts };
	return AssembleShaderProgram(Desc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of `BuildAtmosphereGlsl`, kept VERBATIM as the
///        byte-level ORACLE of `Samples/Sandbox/Private/B3_AtmosphereTests.h` (`B3.B*`).
///
/// It is the code the desc replaced, down to the `reserve`, the append order and the marker splice
/// (`AtmosphereDetail::SubstituteBlockMarker`, the plugin's last runtime marker search). The Sandbox
/// asserts that `BuildAtmosphereGlsl(Body)` and this function produce the same LENGTH, the same BYTES and
/// the same SHA-256 for the same body, which is how "moving the assembly onto a `FShaderProgramDesc`
/// changed no shader text" is a CI result instead of a claim.
///
/// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes it together
/// with them.
/// @param Body the same body `BuildAtmosphereGlsl` appends.
[[nodiscard]] inline std::string BuildAtmosphereGlslLegacy(std::string_view Body)
{
	std::string Source;
	Source.reserve(std::strlen(KAtmosphereLutGlsl) + std::strlen(KAtmosphereGlsl)
		+ std::strlen(KAtmosphereLocalLightGlsl) + Body.size()
		+ std::strlen(AtmosphereDetail::KAtmosFrameBlockGlsl) + 96u);
	Source += "#version 450\n";
	Source += KAtmosphereLutGlsl;
	Source += KAtmosphereGlsl;
	AtmosphereDetail::SubstituteBlockMarker(Source, KAtmosphereFrameUniformBinding,
		AtmosphereDetail::KAtmosFrameBlockGlsl);
	Source += KAtmosphereLocalLightGlsl;
	Source += Body;
	return Source;
}

} // namespace Maho
