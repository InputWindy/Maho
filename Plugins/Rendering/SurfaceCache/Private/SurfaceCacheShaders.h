/// @file
/// @brief W3-2 / SC-07 + SC-10: the two GPU kernels of the surface cache, and the uniform block they
///        share.
///
/// Why this header exists instead of the strings living in `SurfaceCacheModule.cpp`:
///   - there are now TWO kernels (`SurfaceCache.ShadowMask` and `SurfaceCache.Relight`) plus two
///     `#define`-driven variants (the capture encoding and the optional history images), so assembling a
///     source is real logic and deserves its own header;
///   - MSVC caps ONE string literal at 16 380 characters (C2026, `error C2026: string too big`). Every
///     literal below stays well under **12 000** characters and adjacent literals are concatenated by
///     translation phase 6, so the compiler never sees an oversized literal even though the assembled
///     source is far larger.
///
/// What the kernels do (the SC-07 / SC-10 mechanism):
///
///   1. `SurfaceCache.ShadowMask` -- one workgroup per `(tile, light slot)`. It reconstructs the WORLD
///      position of each of the tile's `8 x 8` texels from the card's atlas address + stored depth,
///      offsets it along the light direction by the UE slope-adaptive bias (`GetCardBiasForShadowing`),
///      sphere-traces the `VoxelSDF` clipmap (or samples the optional shadow map), quantizes the result to
///      7 bits and accumulates it into the mask tile with the `complete` bit. That is
///      `LumenSceneDirectLighting.ush` restructured: UE dispatches the rays from a separate pass for the
///      same reason we do -- so the relight kernel reads a `dword` instead of re-tracing per light.
///
///   2. `SurfaceCache.Relight` -- one workgroup per TILE (not per `128 x 128` card!), so a `16`-texel card
///      runs `4` groups instead of `256`. It computes direct light (sun + local lights, each multiplied by
///      its mask factor), the sky ambient (the baked L2 SH with the `CosThetaAO` cone when available), the
///      REAL 1-bounce gather (the previous frame's radiance atlas sampled through the object's own card
///      run) and finally the temporal accumulation with the second moment.
#pragma once

#include <SurfaceCache/ISurfaceCache.h>

// `MAHO_CHECK` / `MAHO_CHECKF`: the contract assertions the marker splicer below reports through.
// Core is header + `MahoCore.dll`, which this plugin already links, so this adds no dependency.
#include <Core/Base/Fatal.h>
// `KMaxStorageBufferBindings` / `KStorageBufferBindingBase`: the Set 0 group the generated
// bindings are asserted against (the plugin does not otherwise see the RHI constants).
#include <RHI/IRHI.h>

// F2: the renderer's ONE shader-assembly contract -- `FShaderProgramDesc`, `CheckShaderProgramDesc` /
// `AssembleShaderProgram` and the shared part primitives (`PreamblePart` / `BlockPart` /
// `MakeMarkedProgramParts` / `JoinProgramParts`) the six descriptions at the bottom of this file are built
// with. `Render.Interfaces` is already a `PRIVATE_DEP` of this plugin (it owns the GLSL -> SPIR-V bridge),
// so this adds no link edge: the header is header-only.
#include <Render/ShaderProgramDesc.h>
// F4b: the ENGINE-LEVEL declarative variant framework (`FAxisDesc` / `MakeAxisTable` /
// `MakeAxisUsageTable` / `FVariantDomain` / `EnumerateVariantDomain`). Header-only and Runtime-compilable, so
// this private header declares the domain of the two W3-2 kernels next to them.
#include <Shader/ShaderVariantDomain.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::SurfaceCacheDetail
{

// ── The build-time generated layouts: ONE `.block` per parameter block of this plugin ─────────────
//
// `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake, called from this plugin's `CMakeLists.txt`)
// turns each `Private/Shaders/Blocks/<Name>.block` into `<Name>.generated.h` in the BUILD tree, and
// the header holds, from ONE layout pass (std140 for a `uniform` block, std430 for a `buffer` one):
//
//   K<Prefix>BlockBytes        the whole block (std140: padded to its largest alignment; buffer: the
//                              FIXED header in front of a runtime-sized array)
//   K<Prefix>Binding / Set     the descriptor slot, when the `.block` spells it as a number
//   K<Prefix>Offset_<Field>    per-field byte offset
//   K<Prefix>Span_<Field>      per-field byte span
//   K<Prefix>BlockGlsl         the GLSL declaration, every member carrying `layout(offset = N)`
//
// The C++ offsets and the `offset = N` inside `K<Prefix>BlockGlsl` are the same numbers from the same
// arithmetic, so the CPU and the GPU cannot disagree about a byte. There is NO hand-written copy of
// any of the blocks left: their field lists, orders, array lengths and byte sizes live in the `.block`
// files only, and the `static_assert(offsetof(...) == K...Offset_...)` groups below turn an edit of
// either side into a BUILD failure instead of a silently shifted buffer.
//
// There are FIVE `.block` files for four named blocks: the shadow-mask SSBO exists twice (RW for the
// mask writer, `readonly` for the relight reader) because GLSL's access qualifier is part of the
// declaration, and the two variants are pinned against each other where they are declared below.
//
// Why they are included HERE, and only here: this header is the single entry point for every block --
// it consumes the constants (the records below, the derived descriptor slot) and it turns each generated
// `K<Prefix>BlockGlsl` into a `FShaderProgramPart` of one of the six program descriptions at the BOTTOM of
// this file (F2), so `SurfaceCacheModule.cpp` names no block at all. A name therefore cannot resolve in the
// module's translation unit and be missing in another.
//
// The generated headers deliberately `#include` nothing (they are expanded inside a namespace, so a
// standard header pulled in there would be a namespace-pollution bug); the `<cstdint>` above is what
// makes their `std::uint32_t` visible.
#include "SurfaceCacheLighting.generated.h"
#include "SurfaceProbeGather.generated.h"
#include "SurfaceReflection.generated.h"
// The plugin's ONE storage block (SSBO), in the two variants the two W3-2 kernels declare: RW for the
// mask writer, `readonly` for the relight reader. Both are emitted from std430 `.block` files by the SAME
// generator, and the pair is pinned against itself right below (`KShadowMaskTilesBinding` vs
// `KShadowMaskTilesRoBinding`, the sets and the fixed headers must agree byte for byte).
#include "ShadowMaskTiles.generated.h"
#include "ShadowMaskTilesReadOnly.generated.h"
// The rest of the Set 0 storage run: the card TILE list (slot 1), the local LIGHT array (slot 2) and the
// reflection tile classification (slot 0 of the reflection pair, a DIFFERENT pipeline). Each is the same
// single source of its declaration as the shadow-mask pair above, so no kernel spells a storage block by
// hand any more.
#include "SurfaceCacheCardTiles.generated.h"
#include "SurfaceCacheLights.generated.h"
#include "SurfaceReflectionTiles.generated.h"

/// @brief The ONE line a `.glsl` leaves where it used to declare a uniform block by hand.
///
/// A block declaration is not text that may be appended "somewhere convenient": the position it is
/// declared at is load-bearing (`uProbeRadiance` must follow the reflection block and precede the
/// `ReflectionFallback` that reads it; the relight prologue's block must precede every helper that
/// reads `uLight`). Each `.glsl` therefore keeps this marker at exactly the position its
/// `layout(...) uniform ...` declaration used to occupy.
///
/// The token is the SAME one GPUDriven uses, deliberately: `//@MAHO_UBO_BLOCK@` is the codebase-wide
/// spelling of "a generated std140 declaration is spliced here", and a second spelling would make the
/// migration greppable only half-way.
inline constexpr std::string_view KUboBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief The macro name the generator emits as the block's binding slot.
///
/// `cmake/MahoUboLayout.cmake` writes `layout(std140, set = 0, binding = GD_UBO_BINDING)` into every
/// generated block -- one spelling for the whole codebase, so no shader text ever hard-codes a
/// binding number. It is not a GPUDriven-only name: it is the generator's placeholder, and this
/// header defines it to the slot this plugin's pipelines declare (`UniformBindingCount = 1`, i.e.
/// set 0 binding 0) at the moment it splices.
inline constexpr std::string_view KUboBlockBindingMacro = "GD_UBO_BINDING";

/// @brief **DIAGNOSTIC-ONLY** (F2): replaces an assembled source's ONE `KUboBlockMarker` with the
///        generated block declaration — the pre-F2 splice, retained as the byte-level ORACLE.
///
/// The replacement is `#undef <macro>` / `#define <macro> <Binding>` followed by the generated text.
/// The `#undef` is what lets one assembled source declare more than one block later on: a macro
/// redefinition with a different body is a preprocessing error, and each `binding = <macro>` is
/// expanded in textual order, so re-defining after an earlier block cannot retroactively move it.
///
/// A source that lost its marker, or carries two, is FATAL here -- at source-assembly time, on the
/// frame that needs the pipeline -- instead of a `glslang` error that reads like a shader bug.
///
/// NO PRODUCTION PATH CALLS THIS ANY MORE (F2): the three `std140` blocks are `BlockDeclaration` parts of
/// the descriptions at the bottom of this file, and `AssembleShaderProgram` emits the very same
/// `#undef` / `#define` pair from the part's `Binding` field. This function survives ONLY so the Sandbox
/// can rebuild the pre-F2 bytes (`Build*Legacy` below) and prove the migration changed no shader text.
///
/// REMOVAL CRITERION: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines from the `.glsl` files
/// deletes this function, `SubstituteStorageBlockMarker(s)` and the `...Legacy()` builders with them.
///
/// @param Source  the assembled GLSL, mutated in place.
/// @param Binding the descriptor-set uniform slot, or a macro that expands to one.
/// @param Glsl    the generated `K<Prefix>BlockGlsl`.
inline void SubstituteUboBlockMarker(std::string& Source, std::string_view Binding,
	std::string_view Glsl)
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
	Replacement.reserve(KUboBlockMarker.size() + KUboBlockBindingMacro.size() + Binding.size()
		+ Glsl.size() + 24u);
	Replacement.append("#undef ");
	Replacement.append(KUboBlockBindingMacro);
	Replacement.append("\n#define ");
	Replacement.append(KUboBlockBindingMacro);
	Replacement.append(" ");
	Replacement.append(Binding);
	Replacement.append("\n");
	Replacement.append(Glsl);
	Source.replace(At, KUboBlockMarker.size(), Replacement);
}

/// @overload
inline void SubstituteUboBlockMarker(std::string& Source, std::uint32_t Binding,
	std::string_view Glsl)
{
	const std::string Token = std::to_string(Binding);
	SubstituteUboBlockMarker(Source, std::string_view{ Token }, Glsl);
}

/// @brief How many `KUboBlockMarker` occurrences a source carries (`1` in every block consumer).
///
/// `constexpr` on purpose: the marker count of an embedded snippet is a BUILD-time fact, so the
/// `static_assert`s below prove it instead of leaving it to a run-time scan on the first frame that needs
/// the pipeline. The two storage declarations this header splices are the first blocks in this plugin
/// whose declaration is not a `uniform`, and their marker count is the only thing that keeps the splice
/// position unambiguous.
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

/// @brief **DIAGNOSTIC-ONLY** (F2): replaces a snippet's ONE `KUboBlockMarker` with a generated
///        declaration that carries its OWN LITERAL binding — the pre-F2 splice, retained as an ORACLE.
///
/// The three `uniform` blocks of this plugin are bound through the `GD_UBO_BINDING` macro: the splice
/// above emits `#undef`/`#define GD_UBO_BINDING <slot>` from the slot the descriptor-set layout also
/// reads, so no shader text ever holds a uniform binding number. A `buffer` (SSBO) block has no such
/// freedom -- `maho_generate_ubo_layout` refuses to invent a storage slot, so the `.block` writes the
/// literal binding the frozen Set 0 table assigns (`KStorageBufferBindingBase + i`) and the generated
/// text needs no macro. Emitting the `#undef`/`#define` pair here would be harmless but misleading: the
/// text never reads it.
///
/// The count rule is identical to the uniform form's -- exactly ONE marker, or FATAL at source-assembly
/// time -- because a second marker would mean an ambiguous splice position, and a missing one would mean
/// a `.glsl` lost the position of its declaration.
///
/// NO PRODUCTION PATH CALLS THIS ANY MORE (F2): the reflection tracer's tile-classification block is a
/// `BlockDeclaration` part of `KSurfaceReflectionTraceProgramDesc` (bottom of this file) and arrives at its
/// position through the part LIST. Only `BuildSurfaceReflectionTraceGlslLegacy` calls it, to rebuild the
/// pre-F2 bytes for the Sandbox reconciliation. Removal criterion: see `SubstituteUboBlockMarker`.
///
/// @param Source the embedded `.glsl` bytes (the snippet's string literal), mutated in place.
/// @param Glsl   the generated `K<Prefix>BlockGlsl` of the storage block.
inline void SubstituteStorageBlockMarker(std::string& Source, std::string_view Glsl)
{
	const std::size_t At = Source.find(KUboBlockMarker);
	MAHO_CHECKF(At != std::string::npos
			&& Source.find(KUboBlockMarker, At + KUboBlockMarker.size()) == std::string::npos,
		"a storage-block snippet must carry the block marker '//@MAHO_UBO_BLOCK@' EXACTLY once: none "
		"means a .glsl lost the position of its declaration, two mean an ambiguous splice position");
	if (At == std::string::npos)
	{
		// Unreachable: the `static_assert`s below prove the count, and `MAHO_CHECKF` terminates in a
		// checked build. Returning the unspliced source keeps this a total function in a shipping build
		// (the shader then fails to compile, loudly, instead of the process reading a half-built source).
		return;
	}
	Source.replace(At, KUboBlockMarker.size(), Glsl);
}

/// @brief **DIAGNOSTIC-ONLY** (F2): replaces EVERY `KUboBlockMarker` of `Source` with its generated
///        declaration, IN FILE ORDER — the pre-F2 splice, retained as the ORACLE.
///
/// A declarations snippet declares more than one storage block (the card-tile list, the light array and
/// the shadow-mask tiles), and each of those is its own `.block`. The Nth marker therefore receives the
/// Nth entry of `GlslTexts`, which is why the call site spells the list in the order the markers appear
/// in the `.glsl` -- and why a count mismatch is FATAL instead of a silently mis-positioned block.
///
/// That `Spliced.push_back('\n')` below is a BYTE OF THE SHIPPED SHADER TEXT: the pre-F2 source carried a
/// blank line after every storage declaration, and the descriptions reproduce it as one `SourceText` part
/// per block (`KDeclarationTerminators`). It is the reason this oracle cannot simply be replaced by
/// `MakeMarkedProgramParts` in a comparison, and the reason the Sandbox compares BYTES rather than shapes.
///
/// NO PRODUCTION PATH CALLS THIS ANY MORE (F2): the two W3-2 declarations snippets are
/// `KRelightDeclarationParts` / `KShadowMaskDeclarationParts` (bottom of this file), built ONCE at compile
/// time. Removal criterion: see `SubstituteUboBlockMarker`.
///
/// @param Source    the snippet, mutated in place.
/// @param GlslTexts the generated `K<Prefix>BlockGlsl` texts, in marker order.
inline void SubstituteStorageBlockMarkers(std::string& Source,
	std::span<const std::string_view> GlslTexts)
{
	const std::size_t Markers = CountUboBlockMarkers(Source);
	MAHO_CHECKF(Markers == GlslTexts.size(),
		"a SurfaceCache declarations snippet must carry EXACTLY one '//@MAHO_UBO_BLOCK@' marker per "
		"generated storage block: none means the .glsl lost the position of a declaration, a mismatch "
		"means the splice order of SurfaceCacheModule.cpp no longer matches the file");
	if (Markers != GlslTexts.size())
	{
		return;
	}

	std::string Spliced;
	Spliced.reserve(Source.size() + 256u);
	std::size_t Cursor = 0u;
	for (const std::string_view Glsl : GlslTexts)
	{
		const std::size_t At = Source.find(KUboBlockMarker, Cursor);
		Spliced.append(Source, Cursor, At - Cursor);
		Spliced.append(Glsl);
		Spliced.push_back('\n');
		Cursor = At + KUboBlockMarker.size();
	}
	Spliced.append(Source, Cursor, std::string::npos);
	Source = std::move(Spliced);
}

/// @brief The Set 0 STORAGE-BUFFER slot of the shadow-mask tiles, DERIVED from the generated binding.
///
/// The `.block` declares `binding 15`, and `KStorageBufferBindingBase` is `12` (`RHI/IRHI.h`: the four
/// Set 0 groups are `UBO 0..3 | Sampler 4..11 | SSBO 12..19 | Image 20..23`), so the slot the CPU binds
/// is `15 - 12 = 3`. That subtraction is the whole point of the generated `K...Binding`: the shader's
/// number and the CPU's slot are ONE number, and a `.block` edit that moves the declaration cannot leave
/// `BindStorageBuffer` pointing at the neighbouring descriptor.
inline constexpr std::uint32_t KSurfaceCacheShadowMaskTilesSlot =
	KShadowMaskTilesBinding - KStorageBufferBindingBase;

/// @brief The Set 0 STORAGE-BUFFER slots of the other two declarations, DERIVED the same way.
///
/// `.block` spells `binding 13` / `binding 14` / `binding 12`, and `KStorageBufferBindingBase` is `12`, so
/// the slots the CPU binds are `13 - 12 = 1`, `14 - 12 = 2` and `12 - 12 = 0`. That subtraction is the
/// whole point of the generated `K...Binding`: a `.glsl` edit that moves a declaration cannot leave
/// `BindStorageBuffer` pointing at the neighbouring descriptor, because there is only one number.
inline constexpr std::uint32_t KSurfaceCacheCardTilesSlot =
	KSurfaceCacheCardTilesBinding - KStorageBufferBindingBase;
inline constexpr std::uint32_t KSurfaceCacheLightsSlot =
	KSurfaceCacheLightsBinding - KStorageBufferBindingBase;
inline constexpr std::uint32_t KSurfaceReflectionTilesSlot =
	KSurfaceReflectionTilesBinding - KStorageBufferBindingBase;

// The three generated storage declarations live in the SAME frozen Set 0 storage group as the shadow-mask
// pair, and each one's runtime array starts at byte 0 (the CPU writes / reads element 0 there).
static_assert(KSurfaceCacheCardTilesSet == 0u && KSurfaceCacheLightsSet == 0u
		&& KSurfaceReflectionTilesSet == 0u,
	"every storage declaration of this plugin is descriptor Set 0 (the bindless table lives in Set 1)");
static_assert(KSurfaceCacheCardTilesSlot != KSurfaceCacheLightsSlot
		&& KSurfaceCacheCardTilesSlot != KSurfaceCacheShadowMaskTilesSlot
		&& KSurfaceCacheLightsSlot != KSurfaceCacheShadowMaskTilesSlot,
	"the three Set 0 storage declarations of the W3-2 kernels must name three DIFFERENT slots, or one "
	"pass would write another pass's buffer");
static_assert(KSurfaceCacheCardTilesSlot < KMaxStorageBufferBindings
		&& KSurfaceCacheLightsSlot < KMaxStorageBufferBindings
		&& KSurfaceReflectionTilesSlot < KMaxStorageBufferBindings,
	"every storage binding must fall inside the Set 0 storage-buffer group");
static_assert(KSurfaceCacheCardTilesOffset_CardTiles == 0u && KSurfaceCacheLightsOffset_Lights == 0u
		&& KSurfaceReflectionTilesOffset_TileData == 0u,
	"each of these blocks is ONE runtime-sized array and nothing else, so the array begins at byte 0 and "
	"the fixed header is empty -- which is exactly what the CPU relies on when it indexes from element 0");
static_assert(KSurfaceCacheCardTilesBlockBytes == 0u && KSurfaceCacheLightsBlockBytes == 0u
		&& KSurfaceReflectionTilesBlockBytes == 0u,
	"an SSBO whose only member is a runtime-sized array has an EMPTY fixed header");
// The external records contribute their LAYOUT only (the shared snippets define them), and those numbers
// are the CPU record strides: 8 B for one card tile, 64 B for one local light.
static_assert(KSurfaceCacheCardTilesStructBytes_CardTiles == 8u
		&& KSurfaceCacheCardTilesStride_CardTiles == 8u,
	"SurfaceCacheCardTile is two uint32 words: 8 B per element and an 8 B std430 stride");
static_assert(KSurfaceCacheLightsStructBytes_Lights == 64u
		&& KSurfaceCacheLightsStride_Lights == 64u,
	"SurfaceCacheLocalLight is four 16 B rows: 64 B per element and a 64 B std430 stride");

// The pair of declarations is ONE buffer seen by two kernels: the access qualifier is the only thing that
// may differ, so the two generated halves are pinned against each other here, at compile time.
static_assert(KShadowMaskTilesSet == KShadowMaskTilesRoSet,
	"the RW and read-only shadow-mask declarations must live in the same descriptor set: they are the "
	"SAME buffer bound once per pipeline");
static_assert(KShadowMaskTilesBinding == KShadowMaskTilesRoBinding,
	"the two shadow-mask declarations must name the same binding, or the two kernels would read two "
	"different descriptors of the same Set 0");
static_assert(KShadowMaskTilesBlockBytes == KShadowMaskTilesRoBlockBytes,
	"the RW and read-only shadow-mask declarations must describe the same fixed header: the mask kernel "
	"writes exactly the bytes the relight kernel reads");
// The shadow-mask binding must fall inside the Set 0 storage-buffer group, or no pipeline layout can bind it.
static_assert(KSurfaceCacheShadowMaskTilesSlot < KMaxStorageBufferBindings,
	"the shadow-mask binding must fall inside the Set 0 storage-buffer group");
// The runtime-sized array IS the buffer: its first element starts at byte 0, which is what the shader's
// `uSurfaceCacheShadowMaskTiles[Word]` indexing assumes.
static_assert(KShadowMaskTilesOffset_ShadowMaskTiles == 0u,
	"the runtime-sized array must start at byte 0");

/// @brief The `SurfaceCacheLighting` uniform block (std140: 24 `vec4` rows, 384 bytes -- the size is
///        `KLightingBlockBytes`, generated from `Shaders/Blocks/SurfaceCacheLighting.block`).
///
/// Every row is documented on the field it occupies; the GLSL block is GENERATED from the SAME field
/// order, and the per-field `static_assert`s right below (offsetof + the array spans) are the two-way
/// ABI guard the plan's red line requires.
struct alignas(16) FSurfaceCacheRelightUniforms
{
	/// row 0: xyz = direction TOWARDS the sun (WORLD space, unit), w unused
	float SunDirection[4] = { 0.0f, 1.0f, 0.0f, 0.0f };
	/// row 1: rgb = HDR sun radiance (intensity folded in), w unused
	float SunColorHdr[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// row 2: rgb = the CONSTANT hemispheric ambient (the fallback), w = `bUseSkySh` (`0`/`1`)
	float SkyAmbient[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// row 3: x = indirect / bounce gain, y = legacy hysteresis, z = atlas edge (texels), w = depth tolerance
	float Params[4] = { 0.0f, 1.0f, 0.0f, 0.02f };
	/// row 4: x = TILE count this dispatch covers, y = lights per tile, z = frame index, w = `bSecondMoment`
	float Window[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// row 5: x = MaxFramesAccumulated, y = VarianceKappa, z = MinInstantWeight, w = MaxInstantWeight
	float History[4] = { 16.0f, 2.0f, 0.05f, 1.0f };
	/// row 6: x = tile edge (8), y = `bIndirect1Bounce`, z = hemisphere direction count, w = trace scale
	float Tiles[4] = { 8.0f, 0.0f, 5.0f, 0.5f };
	/// row 7: xyz = the SDF clipmap's `WrapAnchor`, w = its voxel size
	float Sdf[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	/// row 8: x = MaxDistance, y = clipmap resolution, z = `bSdfValid`, w = the shadow bias
	float SdfParams[4] = { 0.0f, 32.0f, 0.0f, 0.5f };
	/// row 9: x = `bShadowEnabled`, y = MaxTraceDistance, z = TraceStepScale, w = MaxTraceSteps
	float ShadowParams[4] = { 0.0f, 600.0f, 1.0f, 24.0f };
	/// rows 10..18: the nine L2 sky SH coefficients (`xyz`, `w` unused)
	float Sh[9][4] = {};
	/// row 19: x = `bSdfAo`, y = the AO proximity distance, z = `bShadowMapValid`, w reserved
	float Extra[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// rows 20..23: the world -> shadow-map projection (COLUMN major: `[Column][Row]`, as `FMat4::At`)
	float WorldToShadow[4][4] = {};
};

/// @brief Bytes one relight uniform block occupies -- GENERATED, never hand-computed.
///
/// `KLightingBlockBytes` is the end of the last field rounded up to the block's largest std140
/// alignment, produced by the SAME pass that writes the `layout(offset = N)` of the GLSL block, so
/// this constant, the GLSL text and the `offsetof` asserts below move together. The `std::uint64_t`
/// spelling is what `FRHIBufferDesc::SizeBytes` takes.
inline constexpr std::uint64_t KSurfaceCacheRelightUniformBytes =
	static_cast<std::uint64_t>(KLightingBlockBytes);

// ── THE CPU <-> GLSL LAYOUT GUARD (one assert per field, plus `sizeof` for the two arrays) ───────
//
// `offsetof` is the CPU compiler's answer; `KLightingOffset_<Field>` is the GPU's, from the pass that
// emitted the GLSL `layout(offset = N)`. A field that moves in ONE of the two places fails HERE, at
// compile time, in every translation unit that includes this header. `sizeof` cannot see a swap of
// two same-sized rows, which is why every field -- not just the interesting ones -- is pinned.
static_assert(sizeof(FSurfaceCacheRelightUniforms) == KLightingBlockBytes,
	"FSurfaceCacheRelightUniforms must be EXACTLY the generated std140 block: "
	"Shaders/Blocks/SurfaceCacheLighting.block is the single source of truth for its field list, "
	"order and byte size");
static_assert(offsetof(FSurfaceCacheRelightUniforms, SunDirection) == KLightingOffset_SunDirection,
	"SunDirection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceCacheRelightUniforms, SunColorHdr) == KLightingOffset_SunColorHdr,
	"SunColorHdr: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceCacheRelightUniforms, SkyAmbient) == KLightingOffset_SkyAmbient,
	"SkyAmbient: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceCacheRelightUniforms, Params) == KLightingOffset_Params,
	"Params: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceCacheRelightUniforms, Window) == KLightingOffset_Window,
	"Window: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceCacheRelightUniforms, History) == KLightingOffset_History,
	"History: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceCacheRelightUniforms, Tiles) == KLightingOffset_Tiles,
	"Tiles: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceCacheRelightUniforms, Sdf) == KLightingOffset_Sdf,
	"Sdf: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceCacheRelightUniforms, SdfParams) == KLightingOffset_SdfParams,
	"SdfParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceCacheRelightUniforms, ShadowParams) == KLightingOffset_ShadowParams,
	"ShadowParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceCacheRelightUniforms, Sh) == KLightingOffset_Sh,
	"the SH rows must start at the generated offset or the kernel reads the wrong coefficients");
static_assert(offsetof(FSurfaceCacheRelightUniforms, Extra) == KLightingOffset_Extra,
	"Extra: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceCacheRelightUniforms, WorldToShadow) == KLightingOffset_WorldToShadow,
	"the shadow matrix must sit at the generated offset or every shadow-map lookup is offset");
static_assert(sizeof(FSurfaceCacheRelightUniforms::Sh) == KLightingSpan_Sh,
	"Sh: the C++ array's byte span must equal `vec4 Sh[9]` of the .block");
static_assert(sizeof(FSurfaceCacheRelightUniforms::WorldToShadow)
		== KLightingSpan_WorldToShadow,
	"WorldToShadow: the C++ array's byte span must equal `mat4 WorldToShadow` of the .block");

/// @brief The Set 0 binding table both kernels use (the GLSL declarations below must match).
///
/// Set 0 is FROZEN at `UBO 0..3 | Sampler 4..11 | SSBO 12..19 | StorageImage 20..23`
/// (`IRHI.h:495-535`), so the whole W3-2 feature has to fit that budget. It does, with one slot to spare:
///
///   UBO     0      `SurfaceCacheLighting` (`KLightingBlockBytes`, 24 vec4 rows)
///   Sampler 4      albedo atlas
///   Sampler 5      normal atlas
///   Sampler 6      depth atlas
///   Sampler 7      emissive atlas (`SqrtAlbedo` only) OR the radiance HISTORY atlas (`Legacy`)
///   Sampler 8      radiance HISTORY atlas (`SqrtAlbedo`) OR the SDF clipmap (`Legacy`)
///   Sampler 9      the SDF clipmap (`SqrtAlbedo`) OR the optional shadow map (`Legacy`)
///   Sampler 10     the optional shadow map (`SqrtAlbedo` only)
///   SSBO    12     the card table (`KSurfaceCacheGlsl` already declares it)
///   SSBO    13     the card TILE list (`FSurfaceCacheCardTileGpu`, 8 B each)
///   SSBO    14     the local-light array (`FSurfaceCacheLightGpu`, 64 B each)
///   SSBO    15     the shadow-mask tiles (RW in the mask kernel, `readonly` in the relight kernel).
///                  GENERATED from `Shaders/Blocks/ShadowMaskTiles*.block`; the CPU slot is
///                  `KSurfaceCacheShadowMaskTilesSlot` (`KShadowMaskTilesBinding - KStorageBufferBindingBase`)
///   Image   16     radiance atlas (`RGBA16F`)
///   Image   17     `NumFramesAccumulated` (`R8_UNorm`, only when `KSC_HISTORY` is defined)
///   Image   18     `SecondMoment` (`R16G16_SFloat`, only when `KSC_HISTORY` is defined)
///
/// The `sampler3D` at slot 8/9 is the ONE binding whose view type differs from the rest: the module
/// therefore creates a `1 x 1 x 1` `+MaxDistance` fallback so the descriptor is always legal, which is
/// also the "no SDF installed" degrade the red line requires.
struct FSurfaceCacheRelightSamplerLayout
{
	std::uint32_t Albedo        = 0u;
	std::uint32_t Normal        = 1u;
	std::uint32_t Depth         = 2u;
	/// @brief The emissive slot, or `KSurfaceCacheInvalidIndex` when the kernel has no emissive sampler.
	std::uint32_t Emissive      = KSurfaceCacheInvalidIndex;
	std::uint32_t History       = 3u;
	std::uint32_t Sdf           = 4u;
	std::uint32_t ShadowMap     = 5u;
	/// @brief How many Set 0 sampled-texture slots the pipeline declares (`binding = 4 .. 4 + Count - 1`).
	std::uint32_t Count         = 6u;
};

/// @brief The sampler layout of the kernel compiled for `bEncoded`.
[[nodiscard]] inline FSurfaceCacheRelightSamplerLayout GetSurfaceCacheRelightSamplerLayout(
	bool bEncoded) noexcept
{
	FSurfaceCacheRelightSamplerLayout Layout;
	if (bEncoded)
	{
		Layout.Emissive  = 3u;
		Layout.History   = 4u;
		Layout.Sdf       = 5u;
		Layout.ShadowMap = 6u;
		Layout.Count     = 7u;
	}
	return Layout;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The shared GLSL prologue: the uniform block plus the helpers BOTH kernels need
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The `SurfaceCacheLighting` block and the helpers both kernels share (it declares ONE binding).
///
/// Concatenation order the module uses (each piece is a separate literal):
///   `#version 450` -> `#define`s -> `KSurfaceCacheGlsl` -> `KSurfaceCacheCardTileGlsl`
///   -> `KSurfaceCacheSkyShGlsl` -> THIS -> the kernel's declarations -> the kernel's body.
#include "Shaders/KSurfaceCacheRelightPrologueGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The shared sampler declarations (`#if KSC_ENCODED` shifts every slot past the emissive one)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The `sampler2D` / `sampler3D` declarations BOTH kernels use, at the slots the module binds.
///
/// `KSC_ENCODED` is defined by the module when `Config.CaptureEncoding == SqrtAlbedo`, which adds the
/// emissive sampler at slot 3 and therefore shifts the history / SDF / shadow-map slots by one. The
/// `FSurfaceCacheRelightSamplerLayout` struct above is the CPU side of this exact table.
#include "Shaders/KSurfaceCacheSamplerDeclarationsGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Kernel 1: SurfaceCache.ShadowMask
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The shadow-mask kernel's declarations: two hand-written SSBOs + the GENERATED mask buffer.
///
/// The mask buffer's declaration is NOT in this snippet any more: the snippet carries one
/// `//@MAHO_UBO_BLOCK@` where it used to sit, and `SubstituteStorageBlockMarker` splices
/// `KShadowMaskTilesBlockGlsl` there (`ShadowMaskTiles.block` is its only source of truth). The two
/// struct-typed neighbours stay hand-written: their records (`SurfaceCacheCardTile`,
/// `SurfaceCacheLocalLight`) are defined by the shared `Public/SurfaceCache/Shaders/` snippet
/// `KSurfaceCacheCardTileGlsl.glsl`, so a `.block` for them would have to re-declare those records as
/// `struct ... external` -- a second copy of a field list this unit does not own.
#include "Shaders/KSurfaceCacheShadowMaskDeclarationsGlsl.glsl.h"

/// @brief The shadow-mask body: one workgroup per `(tile, light slot)`, `8 x 8` texels.
///
/// The mask is accumulated with `atomicAnd` / `atomicOr` exactly like
/// `LumenSceneDirectLighting.ush:146-154`: a "complete" write clears the 8-bit slot first, then ORs the
/// final factor in, so several rays of the same light compose without a read-modify-write race.
#include "Shaders/KSurfaceCacheShadowMaskBodyGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Kernel 2: SurfaceCache.Relight
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The relight kernel's declarations (masks are `readonly`, plus the three storage images).
///
/// Same splice as the mask kernel above, with the READ-ONLY twin of the block
/// (`KShadowMaskTilesRoBlockGlsl`): this kernel only reads the factor the mask kernel composed.
#include "Shaders/KSurfaceCacheRelightDeclarationsGlsl.glsl.h"

// The two snippets the storage-block splice touches: exactly THREE markers each (the card-tile list, the
// light array and the shadow-mask tiles, in that file order), proven at BUILD time instead of discovered
// by a `glslang` error on the frame that creates the pipeline. A snippet that lost a marker (the
// declaration deleted again) or gained one (an ambiguous position) fails here.
static_assert(CountUboBlockMarkers(KSurfaceCacheShadowMaskDeclarationsGlsl) == 3u,
	"the shadow-mask declarations must carry EXACTLY three '//@MAHO_UBO_BLOCK@' markers: the card-tile "
	"list, the light array and the read/write shadow-mask block are spliced there, in that order");
static_assert(CountUboBlockMarkers(KSurfaceCacheRelightDeclarationsGlsl) == 3u,
	"the relight declarations must carry EXACTLY three '//@MAHO_UBO_BLOCK@' markers: the card-tile list, "
	"the light array and the read-only shadow-mask block are spliced there, in that order");

/// @brief The generated storage declarations of the relight kernel's snippet, IN FILE ORDER.
///
/// The order is the order of the three declarations the snippet used to spell by hand: the card-tile
/// list (binding 13), the light array (binding 14), then the READ-ONLY shadow-mask tiles (binding 15).
inline constexpr std::array<std::string_view, 3> KRelightDeclarationBlocks = {
	KSurfaceCacheCardTilesBlockGlsl,
	KSurfaceCacheLightsBlockGlsl,
	KShadowMaskTilesRoBlockGlsl,
};

/// @brief The generated storage declarations of the shadow-mask kernel's snippet, IN FILE ORDER.
///
/// Identical to the relight list except for the LAST entry: this kernel composes the mask word, so its
/// shadow-mask declaration is the read/write variant.
inline constexpr std::array<std::string_view, 3> KShadowMaskDeclarationBlocks = {
	KSurfaceCacheCardTilesBlockGlsl,
	KSurfaceCacheLightsBlockGlsl,
	KShadowMaskTilesBlockGlsl,
};

static_assert(CountUboBlockMarkers(KSurfaceCacheShadowMaskDeclarationsGlsl)
		== KShadowMaskDeclarationBlocks.size()
	&& CountUboBlockMarkers(KSurfaceCacheRelightDeclarationsGlsl) == KRelightDeclarationBlocks.size(),
	"each splice list above must name exactly as many generated blocks as its snippet has markers: a "
	"swapped entry that kept the count would declare the wrong block at the right place, which is what "
	"the block/member names in the kernel bodies catch on the first assembly");

/// @brief The relight body, part 1: the per-texel gather helpers (direct, ambient, 1-bounce).
///
/// The 1-bounce gather is the "cancel the fake `BounceFactor`" deliverable: it reads the PREVIOUS frame's
/// radiance atlas through the object's own card run, so the light a texel receives is light the cache
/// actually computed, not a scalar multiplier. The taps are world-space reprojections (the card plane is
/// reconstructed from the world offset, exactly like `SurfaceCacheCardPlaneUv` documents).
#include "Shaders/KSurfaceCacheRelightGatherGlsl.glsl.h"

/// @brief The relight body, part 2: `main()` -- direct + ambient + bounce + the second-moment history.
#include "Shaders/KSurfaceCacheRelightBodyGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 2B / W2B.1: the Screen Probe Gather uniform block + the two kernels
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The `SurfaceProbeGather` uniform block (std140: 29 `vec4` rows, `KProbeGatherBlockBytes`
///        = 464 bytes, generated from `Shaders/Blocks/SurfaceProbeGather.block`).
///
/// The field list, the order, the `Sh[9]` length and the byte size are that `.block` file's; the
/// `static_assert`s below pin this record against it field by field. (The prose that used to call
/// this block "28 rows / 448 B" was stale -- the code has always uploaded 464 -- which is exactly
/// the class of drift the generated constants end.)
struct alignas(16) FScreenProbeUniforms
{
	/// row 0: x = pixel width, y = pixel height, z = probes X, w = probes Y
	float Viewport[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// row 1: x = tanHalfFovY, y = aspect, z = near, w = far
	float Projection[4] = { 1.0f, 1.0f, 0.1f, 1000.0f };
	/// row 2: xyz = camera world position, w = max trace distance
	float CameraPosition[4] = { 0.0f, 0.0f, 0.0f, 200.0f };
	/// row 3: xyz = camera forward (unit), w = the sun disk sharpness
	float CameraForward[4] = { 0.0f, 0.0f, -1.0f, 64.0f };
	/// row 4: xyz = camera right (unit), w = screen trace steps
	float CameraRight[4] = { 1.0f, 0.0f, 0.0f, 24.0f };
	/// row 5: xyz = camera up (unit), w = the trace stride scale
	float CameraUp[4] = { 0.0f, 1.0f, 0.0f, 1.35f };
	/// row 6: xyz = direction TOWARDS the sun (unit), w = the thickness scale
	float SunDirection[4] = { 0.0f, 1.0f, 0.0f, 2.0f };
	/// row 7: rgb = HDR sun radiance, w = the relative history depth threshold
	float SunColor[4] = { 0.0f, 0.0f, 0.0f, 0.02f };
	/// row 8: x = octahedron resolution, y = max frames, z = downsample, w = frame index
	float Params[4] = { 8.0f, 10.0f, 16.0f, 0.0f };
	/// row 9: x = kernel radius, y = depth weight scale, z = normal threshold (deg), w = depth threshold
	float Filter[4] = { 1.0f, 1000.0f, 25.0f, 0.15f };
	/// row 10: x = history normal threshold (deg), y = history relative depth, z = max frames, w = reset
	float History[4] = { 45.0f, 0.02f, 10.0f, 0.0f };
	/// row 11: x = bSpatialFilter, y = bTemporal, z = bSkySh, w = reserved
	float Flags[4] = { 1.0f, 1.0f, 1.0f, 0.0f };
	/// rows 12..20: the nine L2 sky SH coefficients (`xyz`, `w` unused)
	float Sh[9][4] = {};
	/// rows 21..24: the CURRENT view projection (COLUMN major: `[Column][Row]`, as `FMat4::At`)
	float ViewProj[4][4] = {};
	/// rows 25..28: the PREVIOUS view projection (the reprojection)
	float PrevViewProj[4][4] = {};
};

// ── THE CPU <-> GLSL LAYOUT GUARD (one assert per field, plus `sizeof` for the two arrays) ───────
static_assert(sizeof(FScreenProbeUniforms) == KProbeGatherBlockBytes,
	"FScreenProbeUniforms must be EXACTLY the generated std140 block: "
	"Shaders/Blocks/SurfaceProbeGather.block is the single source of truth for its field list, "
	"order and byte size");
static_assert(offsetof(FScreenProbeUniforms, Viewport) == KProbeGatherOffset_Viewport,
	"Viewport: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, Projection) == KProbeGatherOffset_Projection,
	"Projection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, CameraPosition) == KProbeGatherOffset_CameraPosition,
	"CameraPosition: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, CameraForward) == KProbeGatherOffset_CameraForward,
	"CameraForward: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, CameraRight) == KProbeGatherOffset_CameraRight,
	"CameraRight: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, CameraUp) == KProbeGatherOffset_CameraUp,
	"CameraUp: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, SunDirection) == KProbeGatherOffset_SunDirection,
	"SunDirection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, SunColor) == KProbeGatherOffset_SunColor,
	"SunColor: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, Params) == KProbeGatherOffset_Params,
	"Params: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, Filter) == KProbeGatherOffset_Filter,
	"Filter: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, History) == KProbeGatherOffset_History,
	"History: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, Flags) == KProbeGatherOffset_Flags,
	"Flags: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FScreenProbeUniforms, Sh) == KProbeGatherOffset_Sh,
	"the SH rows must start at the generated offset or the kernel reads the wrong coefficients");
static_assert(offsetof(FScreenProbeUniforms, ViewProj) == KProbeGatherOffset_ViewProj,
	"the current view projection must sit at the generated offset");
static_assert(offsetof(FScreenProbeUniforms, PrevViewProj) == KProbeGatherOffset_PrevViewProj,
	"the previous view projection must sit at the generated offset");
static_assert(sizeof(FScreenProbeUniforms::Sh) == KProbeGatherSpan_Sh,
	"Sh: the C++ array's byte span must equal `vec4 Sh[9]` of the .block");
static_assert(sizeof(FScreenProbeUniforms::ViewProj) == KProbeGatherSpan_ViewProj,
	"ViewProj: the C++ array's byte span must equal `mat4 ViewProj` of the .block");
static_assert(sizeof(FScreenProbeUniforms::PrevViewProj) == KProbeGatherSpan_PrevViewProj,
	"PrevViewProj: the C++ array's byte span must equal `mat4 PrevViewProj` of the .block");

/// @brief What the trace kernel's `gl_WorkGroupID` means (the module's dispatch arithmetic).
///
/// `Dispatch(ProbesX, ProbesY)` with `local_size = 8 x 8`: one workgroup is ONE probe and the 64
/// invocations are its 64 octahedral texels. That is the whole "amortize 64 traces over 256 pixels"
/// mechanism, and it is why the probe atlas needs no descriptor array.
inline constexpr std::uint32_t KScreenProbeWorkgroupSize = 8;

/// @brief Bytes one screen-probe uniform block occupies -- GENERATED, never hand-computed.
inline constexpr std::uint64_t KSurfaceProbeUniformBytes =
	static_cast<std::uint64_t>(KProbeGatherBlockBytes);

/// @brief The Set 0 table the two SPG kernels use (frozen at `UBO 0..3 | Tex 4..11 | SSBO 12..19 | Img 20..23`).
///
///   UBO     0   `SurfaceProbeGather` (`KProbeGatherBlockBytes`, 29 vec4 rows)
///   Sampler 4   the scene depth (`R32_SFloat`, reverse-Z device Z)
///   Sampler 5   the scene colour the screen march samples (trace kernel only)
///   Sampler 6   the probe GEOMETRY HISTORY (filter kernel only)
///   Image   20  the TRACED radiance (`RGBA16F`: rgb = radiance, a = the rung the trace answered from)
///   Image   21  the probe geometry (`RGBA16F`: r = linear depth, gb = octahedral normal, a = unused)
///   Image   22  the HISTORY radiance (`RGBA16F`: rgb = radiance, a = frames accumulated)
///   Image   23  the PUBLISHED radiance (`RGBA16F`: rgb = radiance, a = frames accumulated)
///
/// The three images 20/21/22 are all "the same 4 storage slots" budget the Wave-0 rule allocates, and the
/// history GEOMETRY is a sixth texture because it must be SAMPLED (a sampled image and a storage image
/// cannot be the same descriptor in one dispatch, which is why it is a separate texture rather than
/// in-place).
inline constexpr std::uint32_t KSurfaceProbeSceneDepthSlot      = 0u; // -> binding 4
inline constexpr std::uint32_t KSurfaceProbeSceneColorSlot      = 1u; // -> binding 5
inline constexpr std::uint32_t KSurfaceProbeHistoryGeometrySlot = 2u; // -> binding 6

/// @brief The `SurfaceProbeGather` block + the helpers both SPG kernels share (declares ONE binding).
#include "Shaders/KSurfaceProbeSharedGlsl.glsl.h"

/// @brief Kernel 1 of the SPG pair: `SurfaceCache.ScreenProbeTrace` (one workgroup per probe).
///
/// Each of the 64 invocations owns one octahedral texel and runs the SAME ladder the CPU reference runs:
/// a screen-space march against the depth buffer (`ScreenProbeTraceLadder`'s first rung) and, on a miss,
/// the L2 sky SH plus the analytic sun disk (the last rung). The MeshCard rung's GPU twin is the
/// reflection pass's `uProbeRadiance` fallback, so the two rungs do not overlap.
#include "Shaders/KSurfaceProbeTraceGlsl.glsl.h"

/// @brief Kernel 2 of the SPG pair: `SurfaceCache.ScreenProbeFilter` (bilateral + temporal).
///
/// This is `ScreenProbeFilterTexel` + the temporal accumulation in ONE dispatch, because the filter's
/// guide (the probe geometry) and its source (the traced radiance) were both produced by kernel 1. The
/// history geometry is the only SAMPLED input: it must be a different texture because a sampled image and
/// a storage image cannot be the same descriptor in one dispatch.
#include "Shaders/KSurfaceProbeFilterGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 2B / W2B.1: the roughness-adaptive hybrid reflection uniform block + the two kernels
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The `SurfaceReflection` uniform block (std140: 26 `vec4` rows, `KReflectionBlockBytes`
///        = 416 bytes, generated from `Shaders/Blocks/SurfaceReflection.block`).
///
/// The field list, the order, the `Sh[9]` length and the byte size are that `.block` file's; the
/// `static_assert`s below pin this record against it field by field.
struct alignas(16) FSurfaceReflectionUniforms
{
	/// row 0: x = pixel width, y = pixel height, z = tiles X, w = tiles Y
	float Viewport[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// row 1: x = tanHalfFovY, y = aspect, z = near, w = far
	float Projection[4] = { 1.0f, 1.0f, 0.1f, 1000.0f };
	/// row 2: xyz = camera world position, w = max trace distance
	float CameraPosition[4] = { 0.0f, 0.0f, 0.0f, 500.0f };
	/// row 3: xyz = camera forward (unit), w = the SSR step count
	float CameraForward[4] = { 0.0f, 0.0f, -1.0f, 32.0f };
	/// row 4: xyz = camera right (unit), w = the SSR thickness scale
	float CameraRight[4] = { 1.0f, 0.0f, 0.0f, 2.0f };
	/// row 5: xyz = camera up (unit), w = the SSR stride scale
	float CameraUp[4] = { 0.0f, 1.0f, 0.0f, 1.25f };
	/// row 6: xyz = direction TOWARDS the sun (unit), w = `GgxSamplingBias`
	float SunDirection[4] = { 0.0f, 1.0f, 0.0f, 0.1f };
	/// row 7: rgb = HDR sun radiance, w = `MaxRoughnessToTrace`
	float SunColor[4] = { 0.0f, 0.0f, 0.0f, 0.6f };
	/// row 8: x = `RoughnessFadeLength`, y = tile size, z = max frames, w = frame index
	float Params[4] = { 0.1f, 8.0f, 4.0f, 0.0f };
	/// row 9: x = kernel radius, y = sample count, z = depth weight scale, w = luminance floor
	float Filter[4] = { 8.0f, 8.0f, 1000.0f, 0.001f };
	/// row 10: x = tile smooth threshold, y = tile rough threshold, z / w reserved
	float Tiles[4] = { 0.2f, 0.5f, 0.0f, 0.0f };
	/// row 11: x = probes X, y = probes Y, z = probe downsample, w = probe octahedron resolution
	float ProbeGrid[4] = { 0.0f, 0.0f, 16.0f, 8.0f };
	/// row 12: x = bSpatialFilter, y = bTemporal, z = bHasProbes, w = bResetHistory
	float Flags[4] = { 1.0f, 1.0f, 0.0f, 0.0f };
	/// rows 13..21: the nine L2 sky SH coefficients (`xyz`, `w` unused)
	float Sh[9][4] = {};
	/// rows 22..25: the PREVIOUS view projection (COLUMN major)
	float PrevViewProj[4][4] = {};
};

// ── THE CPU <-> GLSL LAYOUT GUARD (one assert per field, plus `sizeof` for the two arrays) ───────
static_assert(sizeof(FSurfaceReflectionUniforms) == KReflectionBlockBytes,
	"FSurfaceReflectionUniforms must be EXACTLY the generated std140 block: "
	"Shaders/Blocks/SurfaceReflection.block is the single source of truth for its field list, "
	"order and byte size");
static_assert(offsetof(FSurfaceReflectionUniforms, Viewport) == KReflectionOffset_Viewport,
	"Viewport: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, Projection) == KReflectionOffset_Projection,
	"Projection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, CameraPosition) == KReflectionOffset_CameraPosition,
	"CameraPosition: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, CameraForward) == KReflectionOffset_CameraForward,
	"CameraForward: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, CameraRight) == KReflectionOffset_CameraRight,
	"CameraRight: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, CameraUp) == KReflectionOffset_CameraUp,
	"CameraUp: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, SunDirection) == KReflectionOffset_SunDirection,
	"SunDirection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, SunColor) == KReflectionOffset_SunColor,
	"SunColor: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, Params) == KReflectionOffset_Params,
	"Params: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, Filter) == KReflectionOffset_Filter,
	"Filter: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, Tiles) == KReflectionOffset_Tiles,
	"Tiles: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, ProbeGrid) == KReflectionOffset_ProbeGrid,
	"ProbeGrid: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, Flags) == KReflectionOffset_Flags,
	"Flags: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSurfaceReflectionUniforms, Sh) == KReflectionOffset_Sh,
	"the SH rows must start at the generated offset or the kernel reads the wrong coefficients");
static_assert(offsetof(FSurfaceReflectionUniforms, PrevViewProj) == KReflectionOffset_PrevViewProj,
	"the previous view projection must sit at the generated offset");
static_assert(sizeof(FSurfaceReflectionUniforms::Sh) == KReflectionSpan_Sh,
	"Sh: the C++ array's byte span must equal `vec4 Sh[9]` of the .block");
static_assert(sizeof(FSurfaceReflectionUniforms::PrevViewProj) == KReflectionSpan_PrevViewProj,
	"PrevViewProj: the C++ array's byte span must equal `mat4 PrevViewProj` of the .block");

/// @brief Bytes one reflection uniform block occupies -- GENERATED, never hand-computed.
inline constexpr std::uint64_t KSurfaceReflectionUniformBytes =
	static_cast<std::uint64_t>(KReflectionBlockBytes);


/// @brief The Set 0 table the two reflection kernels use.
///
///   UBO     0   `SurfaceReflection` (`KReflectionBlockBytes`, 26 vec4 rows)
///   Sampler 4   the scene depth (`R32_SFloat`, reverse-Z device Z)
///   Sampler 5   the scene normal + roughness (`RGBA16F`: rgb = normal, a = roughness)
///   Sampler 6   the scene colour the SSR march samples
///   Sampler 7   the probe radiance atlas (the rough-surface fallback; may be a 1x1 black texture)
///   SSBO    12  the per-tile classification (`uint` per tile: `type | smooth << 8 | rough << 16`)
///   Image   20  the traced colour (`RGBA16F`: rgb = colour, a = the roughness trace weight)
///   Image   21  the hit / confidence (`RGBA16F`: x = hit distance, y = confidence, z = roughness,
///               w = the tile type)
///   Image   22  the HISTORY colour (`RGBA16F`: rgb = colour, a = frames accumulated)
///   Image   23  the PUBLISHED colour (`RGBA16F`: rgb = colour, a = frames accumulated)
inline constexpr std::uint32_t KSurfaceReflectionSceneDepthSlot   = 0u; // -> binding 4
inline constexpr std::uint32_t KSurfaceReflectionNormalSlot       = 1u; // -> binding 5
inline constexpr std::uint32_t KSurfaceReflectionSceneColorSlot   = 2u; // -> binding 6
inline constexpr std::uint32_t KSurfaceReflectionProbeSlot        = 3u; // -> binding 7

/// @brief The `SurfaceReflection` block + every helper the two reflection kernels share.
///
/// The octahedral codec / the pixel ray / the device-Z decode are repeated here under `Reflection*`
/// names rather than concatenated from the SPG block: that block declares the SPG uniform block, and a
/// shader that declared a 464-byte UBO while the module binds a 416-byte one would be undefined
/// behaviour even if it never read it.
#include "Shaders/KSurfaceReflectionSharedGlsl.glsl.h"

/// @brief Kernel 1 of the reflection pair: `SurfaceCache.ReflectionTrace` (one workgroup per 8x8 tile).
///
/// The workgroup classifies ITS OWN tile in shared memory before it traces (UE's
/// `ScreenProbeTileClassificationMarkCS` + `BuildListsCS` fused), so a fully rough tile skips the march for
/// all 64 pixels at once, a fully smooth tile traces every pixel, and a mixed tile lets the per-pixel
/// roughness weight decide. That is the "8 x 8 tile roughness classification" the plan names, and it costs
/// one 64-tap reduction per tile instead of a second dispatch.
#include "Shaders/KSurfaceReflectionTraceGlsl.glsl.h"

/// @brief The generated storage declaration of the reflection trace kernel, IN FILE ORDER.
///
/// The snippet carries ONE `//@MAHO_UBO_BLOCK@`, where its hand-written
/// `layout(std430, binding = 12) writeonly buffer SurfaceReflectionTiles { uint uTileData[]; };` used to
/// sit -- the tile-classification word array the kernel writes.
inline constexpr std::array<std::string_view, 1> KReflectionTraceBlocks = {
	KSurfaceReflectionTilesBlockGlsl,
};

static_assert(CountUboBlockMarkers(KSurfaceReflectionTraceGlsl) == KReflectionTraceBlocks.size(),
	"the reflection trace kernel must carry EXACTLY one '//@MAHO_UBO_BLOCK@' marker: the write-only tile "
	"classification block is spliced there, and nowhere else");

/// @brief Kernel 2 of the reflection pair: `SurfaceCache.ReflectionTemporal` (bilateral + 4-frame history).
///
/// `FilterReflectionTexel`'s GLSL twin (`LumenReflectionDenoiserSpatial.usf:80-135`) followed by the
/// temporally accumulated blend (`LumenReflectionDenoiserTemporal.usf:390-500`): the kernel radius follows
/// the roughness (`KernelRadius * saturate(8 * rough)`), the history is clamped to the 3x3 luminance box so
/// a disocclusion is dropped instead of smeared, and the frame counter is the alpha's denominator. The
/// frame counter lives in the history texture's ALPHA channel, so no fifth storage image is needed.
#include "Shaders/KSurfaceReflectionTemporalGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// F2 — THE SIX PROGRAM DESCRIPTIONS: what the module compiles, as DATA
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Before F2 `SurfaceCacheModule.cpp` assembled each of the six stages itself, at RUN time, at the moment
// the pipeline was created:
//
//     std::string Shared = std::string("#version 450\n") + Defines + Maho::KSurfaceCacheGlsl + ... ;
//     SubstituteUboBlockMarker(Shared, 0u, KLightingBlockGlsl);       // a TEXT SEARCH per block
//     std::string Declarations = KSurfaceCacheRelightDeclarationsGlsl;
//     SubstituteStorageBlockMarkers(Declarations, KRelightDeclarationBlocks);
//     const std::string Source = Shared + Declarations + ... ;         // four hand-ordered `+` chains
//
// Six stages, six concatenation chains, six `find("//@MAHO_UBO_BLOCK@")` splices -- the G4 defect the plan
// names, and one that no test could see without comparing bytes.
//
// Every one of them is an `FShaderProgramDesc` now (`Render/ShaderProgramDesc.h`): ONE ordered part list
// whose ELEMENT TYPE says what each piece of text IS, traversed by `AssembleShaderProgram` -- the
// renderer's only assembler, which has no `find`, no `replace` and no count:
//
//   | program                           | parts | block parts | preamble                        |
//   |-----------------------------------|-------|-------------|---------------------------------|
//   | `SurfaceCache.Relight`            |  20   |      4      | `#version 450\n` + 3 `Defines`  |
//   | `SurfaceCache.ShadowMask`         |  19   |      4      | `#version 450\n` + 3 `Defines`  |
//   | `SurfaceCache.ScreenProbeTrace`   |   6   |      1      | `#version 450\n`                |
//   | `SurfaceCache.ScreenProbeFilter`  |   6   |      1      | `#version 450\n`                |
//   | `SurfaceCache.ReflectionTrace`    |   8   |      2      | `#version 450\n`                |
//   | `SurfaceCache.ReflectionTemporal` |   6   |      1      | `#version 450\n`                |
//
// The four STATIC descs are `inline constexpr` and pinned by `static_assert` below, so their shape is a
// BUILD-time fact: a desc that re-emitted `#version`, spliced a library twice or declared a block at the
// wrong position fails the build of every consumer. The two W3-2 kernels are the one VARIANT pair
// (`KSC_ENCODED` / `KSC_HISTORY` / `KSC_LEGACY_BOUNCE`), and as of F4b their variant is the DOMAIN's verdict:
// `ResolveSurfaceCacheRelightVariant` produces the `Defines` list (`FShaderProgramDesc::Defines`) and the
// assembler emits it directly after the STATIC `#version` line -- so their `Preamble` part is now literally
// one line for all eight permutations, and "the variant changed the shape of the program" is impossible by
// construction instead of merely unlikely. The `MakeSurfaceCacheRelightPreamble` helper that used to build
// that line by hand survives as the TEXT spelling of the same resolver (the acceptance suite and the byte
// oracle grade it), never as a production path.
//
// BYTE-FOR-BYTE equality with the pre-F2 path is this migration's acceptance criterion, so the two
// newline details of the old splices are reproduced EXACTLY:
//
//   - `SubstituteUboBlockMarker` pushed NO byte of its own (the line feed that ended the marker line
//     survives in the next slice), so a `std140` block is ONE `BlockDeclaration` part with
//     `Binding = "0"`, and `AssembleShaderProgram` emits the same `#undef GD_UBO_BINDING` /
//     `#define GD_UBO_BINDING 0` pair the splice used to write;
//   - `SubstituteStorageBlockMarkers` (PLURAL, the two W3-2 declarations) also pushed one line feed per
//     declaration (`Spliced.push_back('\n')`), so each of those storage blocks is followed by a one-byte
//     `SourceText` part (`KDeclarationTerminators`). Dropping it would shorten every W3-2 kernel by one byte
//     per declaration -- a whitespace-only change that compiles and renders, i.e. exactly the drift this
//     header must not trade away;
//   - `SubstituteStorageBlockMarker` (SINGULAR, the reflection tracer) pushed NOTHING -- it is a plain
//     `Source.replace` -- so that splice has NO terminator part (`KSurfaceReflectionTraceDeclarationParts`).
//     The two spellings differ by one byte per declaration, and the Sandbox compares BOTH against their
//     oracles precisely because a reader would expect them to agree.
//
// The pre-F2 builders survive as `...Legacy()` (marked `DIAGNOSTIC-ONLY`) and are the ORACLE:
// `Samples/Sandbox/Private/B6_SurfaceCacheTests.h` reconciles each desc against its oracle by LENGTH, by
// BYTES and by SHA-256, for every variant, so "the migration changed no shader text" is a result.

// ── The pieces every description is built from ─────────────────────────────────────────────────────

/// @brief The ONE line every stage of this plugin opens with (`#version` at byte 0 of each program).
inline constexpr std::string_view KSurfaceCacheVersionLine = "#version 450\n";

static_assert(CountVersionDirectives(KSurfaceCacheVersionLine) == 1u
		&& FirstLineOf(KSurfaceCacheVersionLine) == "#version 450",
	"the single spelling of this plugin's prologue must stay exactly '#version 450\\n': one directive, on "
	"the Preamble's first line");

/// @brief The `GD_UBO_BINDING` token of the three `std140` blocks: descriptor Set 0, binding 0.
///
/// The generated declaration spells `binding = GD_UBO_BINDING` and the assembler defines the macro from
/// this token, so no shader text holds a slot number -- the same contract the pre-F2 splice kept.
inline constexpr std::string_view KSurfaceCacheUniformBindingToken = "0";

/// @brief The six stage names, spelled ONCE (the module's `PipelineDesc.DebugName` strings).
inline constexpr std::string_view KSurfaceCacheRelightProgramId            = "SurfaceCache.Relight";
inline constexpr std::string_view KSurfaceCacheShadowMaskProgramId         = "SurfaceCache.ShadowMask";
inline constexpr std::string_view KSurfaceProbeTraceProgramId              = "SurfaceCache.ScreenProbeTrace";
inline constexpr std::string_view KSurfaceProbeFilterProgramId             = "SurfaceCache.ScreenProbeFilter";
inline constexpr std::string_view KSurfaceReflectionTraceProgramId         = "SurfaceCache.ReflectionTrace";
inline constexpr std::string_view KSurfaceReflectionTemporalProgramId      = "SurfaceCache.ReflectionTemporal";

// ── The generated declarations, as `BlockDeclaration` parts (IN MARKER ORDER) ──────────────────────

/// @brief The three `std140` blocks: BOUND (`Binding = "0"`), so the assembler emits the macro pair.
inline constexpr std::array<FShaderProgramPart, 1u> KLightingUniformBlockParts = { {
	BlockPart(KLightingBlockGlsl, KSurfaceCacheUniformBindingToken) } };
inline constexpr std::array<FShaderProgramPart, 1u> KProbeGatherUniformBlockParts = { {
	BlockPart(KProbeGatherBlockGlsl, KSurfaceCacheUniformBindingToken) } };
inline constexpr std::array<FShaderProgramPart, 1u> KReflectionUniformBlockParts = { {
	BlockPart(KReflectionBlockGlsl, KSurfaceCacheUniformBindingToken) } };

static_assert(KLightingUniformBlockParts[0u].Type == EShaderProgramPartType::BlockDeclaration
		&& KProbeGatherUniformBlockParts[0u].Type == EShaderProgramPartType::BlockDeclaration
		&& KReflectionUniformBlockParts[0u].Type == EShaderProgramPartType::BlockDeclaration,
	"each `std140` block of this plugin is ONE `BlockDeclaration` part of its program");
static_assert(KLightingUniformBlockParts[0u].Binding == KSurfaceCacheUniformBindingToken
		&& KProbeGatherUniformBlockParts[0u].Binding == KSurfaceCacheUniformBindingToken
		&& KReflectionUniformBlockParts[0u].Binding == KSurfaceCacheUniformBindingToken
		&& KLightingUniformBlockParts[0u].BindingMacro.empty()
		&& KProbeGatherUniformBlockParts[0u].BindingMacro.empty()
		&& KReflectionUniformBlockParts[0u].BindingMacro.empty(),
	"the three `std140` blocks are declared through the generator's OWN `GD_UBO_BINDING` macro and the "
	"slot this plugin's pipelines declare (Set 0 binding 0) -- exactly what `SubstituteUboBlockMarker` "
	"wrote; an EMPTY `Binding` would leave `binding = GD_UBO_BINDING` undefined in the shader");
static_assert(CountShaderBlockMarkers(KLightingBlockGlsl) == 0u
		&& CountShaderBlockMarkers(KProbeGatherBlockGlsl) == 0u
		&& CountShaderBlockMarkers(KReflectionBlockGlsl) == 0u,
	"a generated declaration must not itself carry a marker: the marker is the `.glsl`'s splice position, "
	"never part of the declaration");

/// @brief The three `std430` blocks of the W3-2 declarations, IN THE FILE ORDER of the snippets.
///
/// LITERAL-binding blocks: `maho_generate_ubo_layout` refuses to invent a storage slot, so each `.block`
/// bakes its own `binding 13` / `14` / `15` into the text and no `#undef`/`#define` pair is emitted. That is
/// byte for byte what `SubstituteStorageBlockMarkers` emitted, which is why these parts carry no `Binding`.
inline constexpr std::array<FShaderProgramPart, 3u> KRelightDeclarationBlockParts = { {
	BlockPart(KSurfaceCacheCardTilesBlockGlsl),
	BlockPart(KSurfaceCacheLightsBlockGlsl),
	BlockPart(KShadowMaskTilesRoBlockGlsl),
} };
inline constexpr std::array<FShaderProgramPart, 3u> KShadowMaskDeclarationBlockParts = { {
	BlockPart(KSurfaceCacheCardTilesBlockGlsl),
	BlockPart(KSurfaceCacheLightsBlockGlsl),
	BlockPart(KShadowMaskTilesBlockGlsl),
} };
inline constexpr std::array<FShaderProgramPart, 1u> KSurfaceReflectionTraceBlockParts = { {
	BlockPart(KSurfaceReflectionTilesBlockGlsl) } };

static_assert(KRelightDeclarationBlockParts[0u].Text == KRelightDeclarationBlocks[0u]
		&& KRelightDeclarationBlockParts[1u].Text == KRelightDeclarationBlocks[1u]
		&& KRelightDeclarationBlockParts[2u].Text == KRelightDeclarationBlocks[2u],
	"`KRelightDeclarationBlockParts` and the ORACLE's `KRelightDeclarationBlocks` must name the same three "
	"generated texts in the same order -- ONE spelling of \"which blocks does this snippet declare\"");
static_assert(KShadowMaskDeclarationBlockParts[0u].Text == KShadowMaskDeclarationBlocks[0u]
		&& KShadowMaskDeclarationBlockParts[1u].Text == KShadowMaskDeclarationBlocks[1u]
		&& KShadowMaskDeclarationBlockParts[2u].Text == KShadowMaskDeclarationBlocks[2u],
	"`KShadowMaskDeclarationBlockParts` and `KShadowMaskDeclarationBlocks` must name the same three texts "
	"(the two kernels differ ONLY in the last: RW mask writer vs `readonly` reader)");
static_assert(KSurfaceReflectionTraceBlockParts[0u].Text == KReflectionTraceBlocks[0u],
	"the reflection tracer's tile-classification part IS the generated text the oracle splices");
static_assert(KRelightDeclarationBlockParts[0u].Binding.empty()
		&& KRelightDeclarationBlockParts[1u].Binding.empty()
		&& KRelightDeclarationBlockParts[2u].Binding.empty()
		&& KShadowMaskDeclarationBlockParts[0u].Binding.empty()
		&& KShadowMaskDeclarationBlockParts[1u].Binding.empty()
		&& KShadowMaskDeclarationBlockParts[2u].Binding.empty()
		&& KSurfaceReflectionTraceBlockParts[0u].Binding.empty(),
	"every STORAGE block leaves `Binding` EMPTY: its `.block` spells the slot literally, and the "
	"`#undef`/`#define` pair of a bound part would CHANGE the bytes the pre-F2 splice emitted");
static_assert(CountShaderBlockMarkers(KSurfaceCacheCardTilesBlockGlsl) == 0u
		&& CountShaderBlockMarkers(KSurfaceCacheLightsBlockGlsl) == 0u
		&& CountShaderBlockMarkers(KShadowMaskTilesBlockGlsl) == 0u
		&& CountShaderBlockMarkers(KShadowMaskTilesRoBlockGlsl) == 0u
		&& CountShaderBlockMarkers(KSurfaceReflectionTilesBlockGlsl) == 0u,
	"no generated storage declaration carries a marker of its own");

// ── The `'\n'` the pre-F2 storage splice pushed after every declaration ────────────────────────────
//
// `SubstituteStorageBlockMarkers` appends the generated text AND a line feed of its own, on top of the one
// that ended the marker line in the `.glsl`. The assembled kernel therefore reads
//
//     };\n   \n   // the next section
//             ^
//             +-- the byte the splice pushed
//
// i.e. a blank line after each storage declaration. That byte is part of the compiled shader text in
// production, so each declaration is followed by a one-byte `SourceText` part holding exactly it.
//
// WHY THREE OFFSETS OF ONE OBJECT, and neither one shared constant nor three `"\n"` literals:
// `CheckShaderProgramPartIdentity` refuses two parts whose `(data(), size())` are IDENTICAL -- the rule that
// catches "the shared math library was appended twice" -- and one relight kernel carries THREE of these
// terminators. One shared constant would be `DuplicatedPart` at the first `AssembleShaderProgram` call; three
// identical one-byte literals would be folded to ONE address by `/OPT:ICF`. Three views at DIFFERENT offsets
// of ONE object cannot collide under either rule, and each is exactly one line feed.
inline constexpr std::string_view KDeclarationTerminatorBank = "\n\n\n";

/// @brief The terminator of each storage declaration of the PLURAL splice, in the same order as the blocks.
///
/// Used by the two W3-2 declarations snippets (`KRelightDeclarationParts` /
/// `KShadowMaskDeclarationParts`). The reflection tracer's splice is the SINGULAR one and takes no
/// terminator -- see `KSurfaceReflectionTraceDeclarationParts`.
inline constexpr std::array<std::string_view, 3u> KDeclarationTerminators = { {
	KDeclarationTerminatorBank.substr(0u, 1u),
	KDeclarationTerminatorBank.substr(1u, 1u),
	KDeclarationTerminatorBank.substr(2u, 1u),
} };

static_assert(KDeclarationTerminators[0u].size() == 1u
		&& KDeclarationTerminators[1u].size() == 1u
		&& KDeclarationTerminators[2u].size() == 1u
		&& KDeclarationTerminators[0u][0u] == '\n'
		&& KDeclarationTerminators[1u][0u] == '\n'
		&& KDeclarationTerminators[2u][0u] == '\n',
	"each terminator is exactly ONE line feed -- the byte `Spliced.push_back('\\n')` pushed, and nothing "
	"else may sneak into it");
static_assert(KDeclarationTerminators[1u].data() == KDeclarationTerminators[0u].data() + 1
		&& KDeclarationTerminators[2u].data() == KDeclarationTerminators[0u].data() + 2,
	"the three terminators must be DIFFERENT views of ONE object: `CheckShaderProgramPartIdentity` compares "
	"`(data(), size())`, so one shared address would refuse the W3-2 descs as `DuplicatedPart`");

/// @brief `MakeMarkedProgramParts` PLUS the `'\n'` the pre-F2 PLURAL storage splice pushed after every block.
///
/// The public primitive turns a marker-carrying literal into `[slice][block]...[tail]`; the plural splice
/// (`SubstituteStorageBlockMarkers`, used by the two W3-2 declarations snippets) additionally pushed one line
/// feed after each block, so this wrapper interleaves that byte:
///
///     [slice0][BLOCK0][TERMINATOR0][slice1][BLOCK1][TERMINATOR1]...[tail]      (3 * N + 1 parts)
///
/// Everything else -- the ONE marker scan, the marker being consumed, the slice/tail boundaries -- is
/// `MakeMarkedProgramParts` itself, so this is not a second implementation of the splice: it is the same
/// table with the legacy byte put back where it belonged.
///
/// @param Literal     the embedded `.glsl` fragment (one marker per block, in order).
/// @param Blocks      the generated declarations, IN MARKER ORDER.
/// @param Terminators the byte each declaration was followed by, IN MARKER ORDER.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, 3u * BlockCount + 1u> MakeDeclaredProgramParts(
	std::string_view Literal, const std::array<FShaderProgramPart, BlockCount>& Blocks,
	const std::array<std::string_view, BlockCount>& Terminators) noexcept
{
	const std::array<FShaderProgramPart, 2u * BlockCount + 1u> Marked =
		MakeMarkedProgramParts(Literal, Blocks);

	std::array<FShaderProgramPart, 3u * BlockCount + 1u> Parts{};
	std::size_t Cursor = 0u;
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		Parts[Cursor] = Marked[2u * Index];                 // the slice before this marker
		++Cursor;
		Parts[Cursor] = Marked[2u * Index + 1u];            // the declaration itself
		++Cursor;
		Parts[Cursor] = SourcePart(Terminators[Index]);     // the byte the old splice pushed
		++Cursor;
	}
	Parts[Cursor] = Marked[2u * BlockCount];                // the text after the LAST marker
	return Parts;
}

/// @brief The W3-2 declarations snippet of the RELIGHT kernel, with its three storage blocks spliced.
inline constexpr auto KRelightDeclarationParts = MakeDeclaredProgramParts(
	KSurfaceCacheRelightDeclarationsGlsl, KRelightDeclarationBlockParts, KDeclarationTerminators);

/// @brief The W3-2 declarations snippet of the SHADOW-MASK kernel (the RW variant of the mask block).
inline constexpr auto KShadowMaskDeclarationParts = MakeDeclaredProgramParts(
	KSurfaceCacheShadowMaskDeclarationsGlsl, KShadowMaskDeclarationBlockParts, KDeclarationTerminators);

/// @brief The reflection tracer's snippet with its ONE storage block spliced — and NO pushed byte.
///
/// THE ONE ASYMMETRY OF THIS MIGRATION, and it is a byte of the shipped shader text: the pre-F2 code spliced
/// the two W3-2 declarations snippets through `SubstituteStorageBlockMarkers` (PLURAL), which pushed one
/// `'\n'` after every declaration, but it spliced THIS snippet through `SubstituteStorageBlockMarker`
/// (SINGULAR), which is a plain `Source.replace` and pushes nothing. The desc therefore has THREE parts here
/// -- `[slice][BLOCK][tail]`, i.e. `MakeMarkedProgramParts` itself -- where the W3-2 declarations have
/// `[slice][BLOCK][\n]...[tail]` (`MakeDeclaredProgramParts`). Giving this splice a terminator would make
/// every reflection tracer source one byte longer than the bytes the shipped pipeline compiles; the
/// Sandbox's byte comparison against `BuildSurfaceReflectionTraceGlslLegacy` is what proves it does not.
inline constexpr auto KSurfaceReflectionTraceDeclarationParts = MakeMarkedProgramParts(
	KSurfaceReflectionTraceGlsl, KSurfaceReflectionTraceBlockParts);

static_assert(KRelightDeclarationParts.size() == 10u
		&& KShadowMaskDeclarationParts.size() == 10u
		&& KSurfaceReflectionTraceDeclarationParts.size() == 3u,
	"`MakeDeclaredProgramParts` is `3 * blocks + 1` parts by construction, so the three-marker W3-2 "
	"snippets become ten parts; the reflection tracer's SINGULAR splice pushed no byte and is therefore "
	"`2 * blocks + 1` = three parts");
static_assert(KRelightDeclarationParts[1u].Type == EShaderProgramPartType::BlockDeclaration
		&& KRelightDeclarationParts[2u].Text == KDeclarationTerminators[0u]
		&& KRelightDeclarationParts[4u].Type == EShaderProgramPartType::BlockDeclaration
		&& KRelightDeclarationParts[5u].Text == KDeclarationTerminators[1u]
		&& KRelightDeclarationParts[7u].Type == EShaderProgramPartType::BlockDeclaration
		&& KRelightDeclarationParts[8u].Text == KDeclarationTerminators[2u],
	"each W3-2 storage declaration is followed by ITS terminator, at list indexes -- never a search result");
static_assert(CountVersionDirectives(KRelightDeclarationParts[0u].Text) == 0u
		&& CountVersionDirectives(KRelightDeclarationParts[9u].Text) == 0u
		&& CountVersionDirectives(KSurfaceReflectionTraceDeclarationParts[0u].Text) == 0u,
	"a declarations snippet is a FRAGMENT: no slice of it may carry a `#version` line (the program's "
	"`Preamble` owns the directive)");

// ── The shared prefixes: the `#version` line + the snippets two kernels of a pair have in common ────

/// @brief `SurfaceCache.Relight` / `SurfaceCache.ShadowMask`, everything EXCEPT the `Preamble`.
///
/// The order is the order of the pre-F2 `+=` chain and every entry is load-bearing:
/// `KSurfaceCacheGlsl` -> `KSurfaceCacheCardTileGlsl` -> `KSurfaceCacheSkyShGlsl` (the public records and
/// helpers the generated declarations and the prologue both read) -> the SAMPLER declarations -> the shared
/// prologue. The sampler block comes BEFORE the prologue because GLSL requires a declaration to precede its
/// use and the prologue's `SurfaceCacheSdfSampleClipmap` / `SurfaceCacheShadowMapFactor` read `uSdfClipmap` /
/// `uShadowMap`; reversed, the kernel fails with "'uSdfClipmap' : undeclared identifier".
///
/// The prologue's ONE marker is the `SurfaceCacheLighting` block, at the position its hand-written
/// `layout(...) uniform` used to occupy -- every helper below it reads `uLight`.
inline constexpr auto KSurfaceCacheRelightSharedParts = JoinProgramParts(
	MakeSourceParts(Maho::KSurfaceCacheGlsl),
	MakeSourceParts(Maho::KSurfaceCacheCardTileGlsl),
	MakeSourceParts(Maho::KSurfaceCacheSkyShGlsl),
	MakeSourceParts(KSurfaceCacheSamplerDeclarationsGlsl),
	MakeMarkedProgramParts(KSurfaceCacheRelightPrologueGlsl, KLightingUniformBlockParts));

static_assert(CountShaderBlockMarkers(Maho::KSurfaceCacheGlsl) == 0u
		&& CountShaderBlockMarkers(Maho::KSurfaceCacheCardTileGlsl) == 0u
		&& CountShaderBlockMarkers(Maho::KSurfaceCacheSkyShGlsl) == 0u
		&& CountShaderBlockMarkers(KSurfaceCacheSamplerDeclarationsGlsl) == 0u
		&& CountShaderBlockMarkers(KSurfaceCacheRelightPrologueGlsl) == 1u,
	"the shared prefix carries EXACTLY one marker -- the `SurfaceCacheLighting` block in the prologue. A "
	"marker in one of the four snippets before it would survive the scan as a GLSL COMMENT (silently), so "
	"its absence is asserted here rather than discovered on the frame that creates the pipeline");
static_assert(KSurfaceCacheRelightSharedParts.size() == 7u
		&& KSurfaceCacheRelightSharedParts[4u].Type == EShaderProgramPartType::SourceText
		&& KSurfaceCacheRelightSharedParts[5u].Type == EShaderProgramPartType::BlockDeclaration
		&& KSurfaceCacheRelightSharedParts[5u].Text == KLightingBlockGlsl
		&& KSurfaceCacheRelightSharedParts[6u].Type == EShaderProgramPartType::SourceText,
	"the shared prefix is [snippet][snippet][snippet][snippet][prologue slice][LIGHTING BLOCK][prologue "
	"tail]: the block lands where the marker was, as a list index");

/// @brief `SurfaceCache.ScreenProbeTrace` / `...Filter`, everything EXCEPT the kernel's own body.
inline constexpr auto KSurfaceProbeSharedProgramParts = JoinProgramParts(
	MakePreambleParts(KSurfaceCacheVersionLine),
	MakeSourceParts(Maho::KSurfaceCacheSkyShGlsl),
	MakeMarkedProgramParts(KSurfaceProbeSharedGlsl, KProbeGatherUniformBlockParts));

static_assert(CountShaderBlockMarkers(Maho::KSurfaceCacheSkyShGlsl) == 0u
		&& CountShaderBlockMarkers(KSurfaceProbeSharedGlsl) == 1u,
	"the SPG pair's prefix carries EXACTLY one marker: the `SurfaceProbeGather` block in the shared snippet");
static_assert(KSurfaceProbeSharedProgramParts.size() == 5u
		&& KSurfaceProbeSharedProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& KSurfaceProbeSharedProgramParts[3u].Type == EShaderProgramPartType::BlockDeclaration
		&& KSurfaceProbeSharedProgramParts[3u].Text == KProbeGatherBlockGlsl,
	"the SPG prefix is [PREAMBLE][sky SH][shared slice][PROBE GATHER BLOCK][shared tail]");

/// @brief `SurfaceCache.ReflectionTrace` / `...Temporal`, everything EXCEPT the kernel's own body.
inline constexpr auto KSurfaceReflectionSharedProgramParts = JoinProgramParts(
	MakePreambleParts(KSurfaceCacheVersionLine),
	MakeSourceParts(Maho::KSurfaceCacheSkyShGlsl),
	MakeMarkedProgramParts(KSurfaceReflectionSharedGlsl, KReflectionUniformBlockParts));

static_assert(CountShaderBlockMarkers(KSurfaceReflectionSharedGlsl) == 1u,
	"the reflection pair's prefix carries EXACTLY one marker: the `SurfaceReflection` block -- the "
	"`uProbeRadiance` sampler below it is a sampled texture, not a `std140` member, so it stays hand-written "
	"in the snippet");
static_assert(KSurfaceReflectionSharedProgramParts.size() == 5u
		&& KSurfaceReflectionSharedProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& KSurfaceReflectionSharedProgramParts[3u].Type == EShaderProgramPartType::BlockDeclaration
		&& KSurfaceReflectionSharedProgramParts[3u].Text == KReflectionBlockGlsl,
	"the reflection prefix is [PREAMBLE][sky SH][shared slice][REFLECTION BLOCK][shared tail]");

// ── The two W3-2 kernel bodies (everything after the `Preamble`) ──────────────────────────────────

/// @brief `SurfaceCache.Relight` minus its `Preamble`: the variant does NOT change a single part.
///
/// Only the `#define`s differ between the eight permutations, and they live in the `Preamble` -- so the part
/// list is ONE `constexpr` table shared by all of them. The order is the pre-F2 chain: the shared prefix,
/// the spliced declarations, the gather helpers (`SurfaceCacheReadMask` and the 1-bounce taps), then
/// `main()`.
inline constexpr auto KSurfaceCacheRelightBodyParts = JoinProgramParts(
	KSurfaceCacheRelightSharedParts,
	KRelightDeclarationParts,
	MakeSourceParts(KSurfaceCacheRelightGatherGlsl),
	MakeSourceParts(KSurfaceCacheRelightBodyGlsl));

/// @brief `SurfaceCache.ShadowMask` minus its `Preamble`: the same prefix and declarations, its own body.
inline constexpr auto KSurfaceCacheShadowMaskBodyParts = JoinProgramParts(
	KSurfaceCacheRelightSharedParts,
	KShadowMaskDeclarationParts,
	MakeSourceParts(KSurfaceCacheShadowMaskBodyGlsl));

static_assert(KSurfaceCacheRelightBodyParts.size() == 19u
		&& KSurfaceCacheShadowMaskBodyParts.size() == 18u,
	"the W3-2 bodies are 19 / 18 parts (7 shared + 10 declaration + 1-2 body pieces), i.e. 20 / 19 parts "
	"once the dynamic `Preamble` is in front -- the shape `MakeSurfaceCache*ProgramParts` builds");
static_assert(KSurfaceCacheRelightBodyParts[0u].Type == EShaderProgramPartType::SourceText,
	"a body table starts with a `SourceText`: the `Preamble` is the ONLY part in front of it, and it is the "
	"only dynamic piece of the two W3-2 descs");

/// @brief The three `#define`s of the W3-2 kernel pair, as a VALUE (the F4 variant model, pre-allocated).
///
/// The module derives them from the same device / config facts it always did
/// (`IsEncodedCapture()`, `bHistoryTextures`, `Config.bEnableIndirect1Bounce`); they are named here so the
/// variant is ONE object instead of three positional `bool`s, and so the Sandbox can enumerate all eight.
struct FSurfaceCacheRelightVariant
{
	/// @brief `KSC_ENCODED`: the capture is the `SqrtAlbedo` encoding (adds the emissive sampler).
	bool bEncoded = false;
	/// @brief `KSC_HISTORY`: the device can store `R8_UNorm` / `R16G16_SFloat` as storage images.
	bool bHistory = false;
	/// @brief `KSC_LEGACY_BOUNCE` is the INVERSE: `false` keeps the legacy scalar gain, `true` the gather.
	bool bIndirect1Bounce = false;
};

/// @brief `KSC_HISTORY`: whether the device can store the temporal-accumulation images as storage images.
///
/// A typed axis value (instead of the third positional `bool`): the variant model of F4 is a
/// `MakeAxisTable` domain, and an axis whose values are unreadable booleans is exactly the "switch that
/// silently stopped being read" this batch removes.
enum class ESurfaceCacheHistoryType : std::uint32_t
{
	/// @brief No history images: the relight kernel integrates the frame on its own (no temporal component).
	Off = 0,
	/// @brief `NumFramesAccumulated` + `SecondMoment` are declared and accumulated.
	On = 1,
};

/// @brief `KSC_LEGACY_BOUNCE`: whether the 1-bounce gather is OFF (legacy scalar gain) or ON.
///
/// The axis is named after the MACRO (positive meaning = the legacy gain is in effect) while the variant
/// struct's field is `bIndirect1Bounce` (positive meaning = the gather is in effect), because each name
/// describes what its own side reads. The resolver is the ONE place that inverts between them.
enum class ESurfaceCacheLegacyBounceType : std::uint32_t
{
	/// @brief `KSC_LEGACY_BOUNCE 0`: the REAL 1-bounce gather (opt-in).
	Off = 0,
	/// @brief `KSC_LEGACY_BOUNCE 1`: the shipped default, the legacy scalar `BounceFactor` gain.
	On = 1,
};

/// @brief The W3-2 axis table: THREE axes, `2 x 2 x 2 == 8` combinations.
///
/// `bInterface` records which axes move the DESCRIPTOR-SET SHAPE as well as the code:
///   * `CaptureEncoding` adds the emissive sampler (`Count` 6 -> 7) -- `true`;
///   * `History` declares the two history storage images at 17 / 18 -- `true`;
///   * `LegacyBounce` only selects between two ways of computing the same term -- `false`.
inline constexpr std::array<FAxisDesc, 3u> KSurfaceCacheRelightAxes = MakeAxisTable(
	std::array<FAxisDesc, 3u>{ {
		{ 0u, "CaptureEncoding", 2u, true },
		{ 1u, "History", 2u, true },
		{ 2u, "LegacyBounce", 2u, false },
	} });

/// @brief What `SurfaceCache.Relight` does with the three axes: it reads ALL of them.
///
/// `KSC_ENCODED` branches the sampler declarations, the gather taps and the albedo decode; `KSC_HISTORY`
/// branches the history image declarations and the temporal accumulation; `KSC_LEGACY_BOUNCE` selects the
/// scalar gain or the real gather.
inline constexpr std::array<FAxisUsageEntry, 3u> KSurfaceCacheRelightAxisUsage =
	MakeAxisUsageTable<3u>(std::array<FAxisUsageEntry, 3u>{ {
		{ 0u, EAxisUsageType::Consumed, {} },
		{ 1u, EAxisUsageType::Consumed, {} },
		{ 2u, EAxisUsageType::Consumed, {} },
	} });

/// @brief What `SurfaceCache.ShadowMask` does with the three axes: it CONSUMES all three, one semantically.
///
/// The mask kernel shares the sampler declarations (so `KSC_ENCODED` shifts its emissive slot) and reads the
/// encoded albedo of the captured card -- that axis is read by its BODY. It declares no history image and
/// computes no bounce term, so `KSC_HISTORY` / `KSC_LEGACY_BOUNCE` still reach its program (byte identity with
/// the pre-migration prologue, which emitted all three for BOTH kernels) but no `#if` in its body branches on
/// them: the axis is marked `Consumed` because the program's `Defines` genuinely differ, and this note records
/// what that difference does NOT mean. Marking it `NotApplicable` would claim the mask program is not built for
/// those two values, which is false -- it is built for all eight.
inline constexpr std::array<FAxisUsageEntry, 3u> KSurfaceCacheShadowMaskAxisUsage =
	MakeAxisUsageTable<3u>(std::array<FAxisUsageEntry, 3u>{ {
		{ 0u, EAxisUsageType::Consumed, {} },
		{ 1u, EAxisUsageType::Consumed, {} },
		{ 2u, EAxisUsageType::Consumed, {} },
	} });

/// @brief The W3-2 domain: three axes, eight combinations, all `Legal`, shared by the TWO kernel types.
///
/// ONE domain for two shader types on purpose: they are two bodies compiled from the SAME eight
/// permutations, so a second axis table would be a second spelling of `KSC_ENCODED` / `KSC_HISTORY` /
/// `KSC_LEGACY_BOUNCE`. The usage tables above are per TYPE (G4), the domain is per FAMILY.
inline constexpr FVariantDomain KSurfaceCacheRelightVariantDomain = {
	"SurfaceCache.Relight|ShadowMask",
	KSurfaceCacheRelightAxes,
	nullptr,
	8u,
};

static_assert(IsAxisTableValid(KSurfaceCacheRelightAxes),
	"the W3-2 axis table must be `MakeAxisTable`-valid: indices 0..N-1, a value count, a unique name");
static_assert(IsAxisUsageTableValid(KSurfaceCacheRelightAxisUsage, 3u)
		&& IsAxisUsageTableValid(KSurfaceCacheShadowMaskAxisUsage, 3u),
	"BOTH W3-2 kernel types must name all three axes exactly once (G4: a new axis cannot be forgotten)");
static_assert(IsAxisConsumed(KSurfaceCacheRelightAxisUsage, 0u)
		&& IsAxisConsumed(KSurfaceCacheRelightAxisUsage, 1u)
		&& IsAxisConsumed(KSurfaceCacheRelightAxisUsage, 2u),
	"the relight kernel reads all three axes (the gather, the history and the encoding)");
static_assert(GetVariantDomainSize(KSurfaceCacheRelightAxes)
		== KSurfaceCacheRelightVariantDomain.MaxCandidates,
	"the declared upper bound must be the domain's real size (8), or a coverage test would grade a phantom");

/// @brief The verdict + the `#define`s of ONE W3-2 permutation -- the F4b resolver's whole output.
struct FSurfaceCacheRelightVariantResolution
{
	/// @brief `Legal` for all eight permutations: every one of them ships.
	EVariantLegalityType Legality = EVariantLegalityType::Legal;

	/// @brief Empty when `Legality == Legal`.
	std::string_view Reason{};

	/// @brief The three macros, IN EMISSION ORDER -- the pre-migration prologue's order, byte for byte.
	std::array<FShaderDefine, 3u> Defines{};

	/// @brief How many entries of `Defines` are live (always `3` for a legal permutation).
	std::size_t DefineCount = 0u;

	/// @brief `Defines` as the span `FShaderProgramDesc::Defines` takes.
	[[nodiscard]] constexpr std::span<const FShaderDefine> GetDefines() const noexcept
	{
		return std::span<const FShaderDefine>(Defines.data(), DefineCount);
	}
};

/// @brief THE W3-2 resolver: the three `#define`s of ONE permutation of the domain.
///
/// `KSC_LEGACY_BOUNCE` is the ONLY inverted one (`LegacyBounce::On` -> `1`), and this function is the ONE
/// place that inversion lives: the variant struct spells `bIndirect1Bounce` (gather on), the macro spells the
/// legacy gain, and a reader never has to remember which side is negated.
[[nodiscard]] constexpr FSurfaceCacheRelightVariantResolution ResolveSurfaceCacheRelightVariant(
	ESurfaceCacheCaptureEncodingType CaptureEncoding, ESurfaceCacheHistoryType History,
	ESurfaceCacheLegacyBounceType LegacyBounce) noexcept
{
	FSurfaceCacheRelightVariantResolution Resolution{};
	Resolution.Defines[0] = FShaderDefine{ "KSC_ENCODED",
		(CaptureEncoding == ESurfaceCacheCaptureEncodingType::SqrtAlbedo) ? std::string_view{ "1" }
																		 : std::string_view{ "0" } };
	Resolution.Defines[1] = FShaderDefine{ "KSC_HISTORY",
		(History == ESurfaceCacheHistoryType::On) ? std::string_view{ "1" } : std::string_view{ "0" } };
	Resolution.Defines[2] = FShaderDefine{ "KSC_LEGACY_BOUNCE",
		(LegacyBounce == ESurfaceCacheLegacyBounceType::On) ? std::string_view{ "1" }
														   : std::string_view{ "0" } };
	Resolution.DefineCount = 3u;
	return Resolution;
}

/// @brief The module's own variant struct, resolved -- the ONE adapter between the two spellings.
///
/// `FSurfaceCacheRelightVariant` is what `SurfaceCacheModule.cpp` builds from the device / config facts
/// (`IsEncodedCapture()`, `bHistoryTextures`, `Config.bEnableIndirect1Bounce`); the typed axis values above
/// are what the domain is declared in. Converting HERE keeps the inversion in one place and leaves the
/// module's call sites unchanged.
[[nodiscard]] constexpr FSurfaceCacheRelightVariantResolution ResolveSurfaceCacheRelightVariant(
	const FSurfaceCacheRelightVariant& Variant) noexcept
{
	return ResolveSurfaceCacheRelightVariant(
		Variant.bEncoded ? ESurfaceCacheCaptureEncodingType::SqrtAlbedo
						 : ESurfaceCacheCaptureEncodingType::Legacy,
		Variant.bHistory ? ESurfaceCacheHistoryType::On : ESurfaceCacheHistoryType::Off,
		Variant.bIndirect1Bounce ? ESurfaceCacheLegacyBounceType::Off
								 : ESurfaceCacheLegacyBounceType::On);
}

/// @brief The `Preamble` of the W3-2 kernels: `#version 450` first, then the three variant `#define`s.
///
/// The defines live INSIDE the `Preamble` part and never as parts of their own: `#version` must be the
/// program's first token (glslang), a `#define` before it is illegal, and a second `Preamble` is refused by
/// the contract. They also have to precede the FIRST snippet, because `KSurfaceCacheSamplerDeclarationsGlsl`
/// and the prologue read them with `#if`.
///
/// **DIAGNOSTIC-ONLY (F4b):** the PRODUCTION path no longer calls this. The desc's `Defines` carries the
/// macros and the assembler emits them after the directive, so no caller builds prologue text. This function
/// survives as the TEXT spelling of the resolver's output -- it is DERIVED from
/// `ResolveSurfaceCacheRelightVariant` above, never hand-written, and it is what
/// `Samples/Sandbox/Private/B6_SurfaceCacheTests.h` grades and what the byte oracle expects.
[[nodiscard]] inline std::string MakeSurfaceCacheRelightPreamble(
	const FSurfaceCacheRelightVariant& Variant)
{
	const FSurfaceCacheRelightVariantResolution Resolution = ResolveSurfaceCacheRelightVariant(Variant);

	std::string Preamble{ KSurfaceCacheVersionLine };
	Preamble.reserve(KSurfaceCacheVersionLine.size() + 96u);
	for (const FShaderDefine& Define : Resolution.GetDefines())
	{
		Preamble.append("#define ");
		Preamble.append(Define.Name);
		if (!Define.Value.empty())
		{
			Preamble.push_back(' ');
			Preamble.append(Define.Value);
		}
		Preamble.push_back('\n');
	}
	return Preamble;
}

/// @brief `[Preamble][the 19 body parts]`, aliasing `Preamble` — the caller keeps it alive.
[[nodiscard]] inline std::vector<FShaderProgramPart> MakeSurfaceCacheRelightProgramParts(
	std::string_view Preamble)
{
	std::vector<FShaderProgramPart> Parts;
	Parts.reserve(1u + KSurfaceCacheRelightBodyParts.size());
	Parts.push_back(PreamblePart(Preamble));
	for (const FShaderProgramPart& Part : KSurfaceCacheRelightBodyParts)
	{
		Parts.push_back(Part);
	}
	return Parts;
}

/// @brief `[Preamble][the 18 body parts]`, aliasing `Preamble` — the caller keeps it alive.
[[nodiscard]] inline std::vector<FShaderProgramPart> MakeSurfaceCacheShadowMaskProgramParts(
	std::string_view Preamble)
{
	std::vector<FShaderProgramPart> Parts;
	Parts.reserve(1u + KSurfaceCacheShadowMaskBodyParts.size());
	Parts.push_back(PreamblePart(Preamble));
	for (const FShaderProgramPart& Part : KSurfaceCacheShadowMaskBodyParts)
	{
		Parts.push_back(Part);
	}
	return Parts;
}

// The BUILD-time proof of the two DYNAMIC descs: the same body table behind the STATIC `#version` line is a
// legal Complete program. The only thing this cannot see is the defines' text, which the contract does not
// inspect either (it is inside the `Preamble`, whose first line is still `#version 450`); the Sandbox
// asserts the real thing for all eight variants at RUN time.
inline constexpr auto KRelightDescProbeParts = JoinProgramParts(
	MakePreambleParts(KSurfaceCacheVersionLine), KSurfaceCacheRelightBodyParts);
inline constexpr auto KShadowMaskDescProbeParts = JoinProgramParts(
	MakePreambleParts(KSurfaceCacheVersionLine), KSurfaceCacheShadowMaskBodyParts);
static_assert(CheckShaderProgramDesc(FShaderProgramDesc{ KSurfaceCacheRelightProgramId,
		EShaderStageType::Compute, KRelightDescProbeParts }).IsLegal(),
	"`SurfaceCache.Relight` must satisfy the assembly contract: one `Preamble` carrying the ONE `#version` "
	"line, first, four block declarations at their positions, no duplicated part");
static_assert(CheckShaderProgramDesc(FShaderProgramDesc{ KSurfaceCacheShadowMaskProgramId,
		EShaderStageType::Compute, KShadowMaskDescProbeParts }).IsLegal(),
	"`SurfaceCache.ShadowMask` must satisfy the assembly contract at BUILD time");

// ── The four STATIC descriptions ─────────────────────────────────────────────────────────────────

inline constexpr auto KSurfaceProbeTraceProgramParts = JoinProgramParts(
	KSurfaceProbeSharedProgramParts, MakeSourceParts(KSurfaceProbeTraceGlsl));
inline constexpr auto KSurfaceProbeFilterProgramParts = JoinProgramParts(
	KSurfaceProbeSharedProgramParts, MakeSourceParts(KSurfaceProbeFilterGlsl));

inline constexpr FShaderProgramDesc KSurfaceProbeTraceProgramDesc = {
	KSurfaceProbeTraceProgramId,
	EShaderStageType::Compute,
	KSurfaceProbeTraceProgramParts,
};
inline constexpr FShaderProgramDesc KSurfaceProbeFilterProgramDesc = {
	KSurfaceProbeFilterProgramId,
	EShaderStageType::Compute,
	KSurfaceProbeFilterProgramParts,
};

inline constexpr auto KSurfaceReflectionTraceProgramParts = JoinProgramParts(
	KSurfaceReflectionSharedProgramParts, KSurfaceReflectionTraceDeclarationParts);
inline constexpr auto KSurfaceReflectionTemporalProgramParts = JoinProgramParts(
	KSurfaceReflectionSharedProgramParts, MakeSourceParts(KSurfaceReflectionTemporalGlsl));

inline constexpr FShaderProgramDesc KSurfaceReflectionTraceProgramDesc = {
	KSurfaceReflectionTraceProgramId,
	EShaderStageType::Compute,
	KSurfaceReflectionTraceProgramParts,
};
inline constexpr FShaderProgramDesc KSurfaceReflectionTemporalProgramDesc = {
	KSurfaceReflectionTemporalProgramId,
	EShaderStageType::Compute,
	KSurfaceReflectionTemporalProgramParts,
};

static_assert(KSurfaceProbeTraceProgramParts.size() == 6u
		&& KSurfaceProbeFilterProgramParts.size() == 6u
		&& KSurfaceReflectionTraceProgramParts.size() == 8u
		&& KSurfaceReflectionTemporalProgramParts.size() == 6u,
	"the four static descs are 6 / 6 / 8 / 6 parts: the shared prefix (5) plus one body piece, and the "
	"reflection tracer's three-part spliced declaration (its singular splice pushed no byte)");
static_assert(CheckShaderProgramDesc(KSurfaceProbeTraceProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(KSurfaceProbeFilterProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(KSurfaceReflectionTraceProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(KSurfaceReflectionTemporalProgramDesc).IsLegal(),
	"all four static descs must satisfy the assembly contract at BUILD time, not on the first frame that "
	"creates their pipeline");
static_assert(KSurfaceProbeTraceProgramDesc.Stage == EShaderStageType::Compute
		&& KSurfaceProbeFilterProgramDesc.Stage == EShaderStageType::Compute
		&& KSurfaceReflectionTraceProgramDesc.Stage == EShaderStageType::Compute
		&& KSurfaceReflectionTemporalProgramDesc.Stage == EShaderStageType::Compute,
	"all six stages of this plugin are COMPUTE: `Stage` is what `CompileGlslStageToSpirv` compiles the "
	"bytes as, and it is never inferred from `Id`");
static_assert(KSurfaceProbeTraceProgramDesc.Id == KSurfaceProbeTraceProgramId
		&& KSurfaceProbeFilterProgramDesc.Id == KSurfaceProbeFilterProgramId
		&& KSurfaceReflectionTraceProgramDesc.Id == KSurfaceReflectionTraceProgramId
		&& KSurfaceReflectionTemporalProgramDesc.Id == KSurfaceReflectionTemporalProgramId,
	"each desc names its stage through the ONE constant the module's `PipelineDesc.DebugName` uses");
static_assert(KSurfaceProbeTraceProgramDesc.Parts[0u].Type == EShaderProgramPartType::Preamble
		&& KSurfaceProbeFilterProgramDesc.Parts[0u].Type == EShaderProgramPartType::Preamble
		&& KSurfaceReflectionTraceProgramDesc.Parts[0u].Type == EShaderProgramPartType::Preamble
		&& KSurfaceReflectionTemporalProgramDesc.Parts[0u].Type == EShaderProgramPartType::Preamble,
	"part 0 of every program IS the `Preamble`: `#version` is the first token glslang sees");
static_assert(CountVersionDirectives(KSurfaceProbeTraceProgramDesc.Parts[0u].Text) == 1u
		&& CountVersionDirectives(KSurfaceReflectionTraceProgramDesc.Parts[0u].Text) == 1u,
	"... and it carries exactly ONE `#version` directive");
static_assert(KSurfaceReflectionTraceProgramDesc.Parts[6u].Type
			== EShaderProgramPartType::BlockDeclaration
		&& KSurfaceReflectionTraceProgramDesc.Parts[6u].Text == KSurfaceReflectionTilesBlockGlsl
		&& KSurfaceReflectionTraceProgramDesc.Parts[7u].Type == EShaderProgramPartType::SourceText
		&& KSurfaceReflectionTraceProgramDesc.Parts[7u].Text.starts_with("\n"),
	"the reflection tracer's tile-classification block lands at part 6 (its marker's position) and part 7 is "
	"the `.glsl`'s OWN text after it -- the singular splice pushed no byte, so there is no terminator part "
	"here (only the two W3-2 declarations have one)");

// ── The SIX builders: ONE assembler call each, no text of their own ──────────────────────────────

/// @brief `SurfaceCache.Relight`: the shared prefix + the spliced declarations + the gather + `main()`.
///
/// The bytes are `AssembleShaderProgram(<desc>)`, i.e. the renderer's ONE assembler over the part tables
/// above -- so what the compiler receives and what the contract validated are the same object. The `Preamble`
/// is the STATIC directive (`KSurfaceCacheVersionLine`), and the variant is the resolver's `Defines`, which
/// the assembler emits directly after it: no caller builds a `#define` line, and the directive cannot be
/// re-emitted.
///
/// NOT `noexcept` on purpose: the contract check inside `AssembleShaderProgram` reports a FATAL error, and a
/// `noexcept` frame would turn that into an anonymous `std::terminate` instead of the message that names the
/// broken `.glsl`.
[[nodiscard]] inline std::string BuildSurfaceCacheRelightGlsl(
	const FSurfaceCacheRelightVariant& Variant)
{
	const FSurfaceCacheRelightVariantResolution Resolution =
		ResolveSurfaceCacheRelightVariant(Variant);
	const std::vector<FShaderProgramPart> Parts =
		MakeSurfaceCacheRelightProgramParts(KSurfaceCacheVersionLine);
	const FShaderProgramDesc Desc{ KSurfaceCacheRelightProgramId, EShaderStageType::Compute, Parts,
		Resolution.GetDefines() };
	return AssembleShaderProgram(Desc);
}

/// @brief `SurfaceCache.ShadowMask`: the SAME prefix and defines, the RW mask declaration and its body.
[[nodiscard]] inline std::string BuildSurfaceCacheShadowMaskGlsl(
	const FSurfaceCacheRelightVariant& Variant)
{
	const FSurfaceCacheRelightVariantResolution Resolution =
		ResolveSurfaceCacheRelightVariant(Variant);
	const std::vector<FShaderProgramPart> Parts =
		MakeSurfaceCacheShadowMaskProgramParts(KSurfaceCacheVersionLine);
	const FShaderProgramDesc Desc{ KSurfaceCacheShadowMaskProgramId, EShaderStageType::Compute, Parts,
		Resolution.GetDefines() };
	return AssembleShaderProgram(Desc);
}

/// @brief `SurfaceCache.ScreenProbeTrace`: `#version 450` + the sky SH + the SPG block + the tracer.
[[nodiscard]] inline std::string BuildSurfaceProbeTraceGlsl()
{
	return AssembleShaderProgram(KSurfaceProbeTraceProgramDesc);
}

/// @brief `SurfaceCache.ScreenProbeFilter`: the same prefix + the bilateral / temporal filter.
[[nodiscard]] inline std::string BuildSurfaceProbeFilterGlsl()
{
	return AssembleShaderProgram(KSurfaceProbeFilterProgramDesc);
}

/// @brief `SurfaceCache.ReflectionTrace`: the reflection prefix + the tile-classification block + the tracer.
[[nodiscard]] inline std::string BuildSurfaceReflectionTraceGlsl()
{
	return AssembleShaderProgram(KSurfaceReflectionTraceProgramDesc);
}

/// @brief `SurfaceCache.ReflectionTemporal`: the same prefix + the 4-frame history denoiser.
[[nodiscard]] inline std::string BuildSurfaceReflectionTemporalGlsl()
{
	return AssembleShaderProgram(KSurfaceReflectionTemporalProgramDesc);
}

// ── The retained pre-F2 builders: the byte-level ORACLE (diagnostics only) ────────────────────────
//
// VERBATIM the code `SurfaceCacheModule.cpp` ran in production before this batch: the same `std::string`
// chain, the same `SubstituteUboBlockMarker(..., 0u, ...)`, the same `SubstituteStorageBlockMarker(s)`, in
// the same order. Only the three `bool`s arrive as a `FSurfaceCacheRelightVariant`, so the oracle and the
// desc are called with the SAME arguments.
//
// REMOVAL CRITERION: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines from the `.glsl` files
// deletes these -- and the four `Substitute*` helpers above -- together with them.

/// @brief **DIAGNOSTIC-ONLY** -- `BuildSurfaceCacheRelightGlsl` before F2 (the `B6.A1` oracle).
[[nodiscard]] inline std::string BuildSurfaceCacheRelightGlslLegacy(
	const FSurfaceCacheRelightVariant& Variant)
{
	std::string Defines = "#define KSC_ENCODED ";
	Defines += Variant.bEncoded ? "1\n" : "0\n";
	Defines += "#define KSC_HISTORY ";
	Defines += Variant.bHistory ? "1\n" : "0\n";
	Defines += "#define KSC_LEGACY_BOUNCE ";
	Defines += Variant.bIndirect1Bounce ? "0\n" : "1\n";

	std::string Shared = std::string("#version 450\n") + Defines + Maho::KSurfaceCacheGlsl
		+ Maho::KSurfaceCacheCardTileGlsl + Maho::KSurfaceCacheSkyShGlsl
		+ KSurfaceCacheSamplerDeclarationsGlsl + KSurfaceCacheRelightPrologueGlsl;
	SubstituteUboBlockMarker(Shared, 0u, KLightingBlockGlsl);

	std::string Declarations = KSurfaceCacheRelightDeclarationsGlsl;
	SubstituteStorageBlockMarkers(Declarations, KRelightDeclarationBlocks);

	return Shared + Declarations + KSurfaceCacheRelightGatherGlsl + KSurfaceCacheRelightBodyGlsl;
}

/// @brief **DIAGNOSTIC-ONLY** -- `BuildSurfaceCacheShadowMaskGlsl` before F2 (the `B6.A2` oracle).
[[nodiscard]] inline std::string BuildSurfaceCacheShadowMaskGlslLegacy(
	const FSurfaceCacheRelightVariant& Variant)
{
	std::string Defines = "#define KSC_ENCODED ";
	Defines += Variant.bEncoded ? "1\n" : "0\n";
	Defines += "#define KSC_HISTORY ";
	Defines += Variant.bHistory ? "1\n" : "0\n";
	Defines += "#define KSC_LEGACY_BOUNCE ";
	Defines += Variant.bIndirect1Bounce ? "0\n" : "1\n";

	std::string Shared = std::string("#version 450\n") + Defines + Maho::KSurfaceCacheGlsl
		+ Maho::KSurfaceCacheCardTileGlsl + Maho::KSurfaceCacheSkyShGlsl
		+ KSurfaceCacheSamplerDeclarationsGlsl + KSurfaceCacheRelightPrologueGlsl;
	SubstituteUboBlockMarker(Shared, 0u, KLightingBlockGlsl);

	std::string Declarations = KSurfaceCacheShadowMaskDeclarationsGlsl;
	SubstituteStorageBlockMarkers(Declarations, KShadowMaskDeclarationBlocks);

	return Shared + Declarations + KSurfaceCacheShadowMaskBodyGlsl;
}

/// @brief **DIAGNOSTIC-ONLY** -- `BuildSurfaceProbeTraceGlsl` before F2 (the `B6.A3` oracle).
[[nodiscard]] inline std::string BuildSurfaceProbeTraceGlslLegacy()
{
	std::string Shared = std::string("#version 450\n") + Maho::KSurfaceCacheSkyShGlsl
		+ KSurfaceProbeSharedGlsl;
	SubstituteUboBlockMarker(Shared, 0u, KProbeGatherBlockGlsl);
	return Shared + KSurfaceProbeTraceGlsl;
}

/// @brief **DIAGNOSTIC-ONLY** -- `BuildSurfaceProbeFilterGlsl` before F2 (the `B6.A4` oracle).
[[nodiscard]] inline std::string BuildSurfaceProbeFilterGlslLegacy()
{
	std::string Shared = std::string("#version 450\n") + Maho::KSurfaceCacheSkyShGlsl
		+ KSurfaceProbeSharedGlsl;
	SubstituteUboBlockMarker(Shared, 0u, KProbeGatherBlockGlsl);
	return Shared + KSurfaceProbeFilterGlsl;
}

/// @brief **DIAGNOSTIC-ONLY** -- `BuildSurfaceReflectionTraceGlsl` before F2 (the `B6.A5` oracle).
[[nodiscard]] inline std::string BuildSurfaceReflectionTraceGlslLegacy()
{
	std::string Shared = std::string("#version 450\n") + Maho::KSurfaceCacheSkyShGlsl
		+ KSurfaceReflectionSharedGlsl;
	SubstituteUboBlockMarker(Shared, 0u, KReflectionBlockGlsl);

	std::string TraceDeclarations{ KSurfaceReflectionTraceGlsl };
	SubstituteStorageBlockMarker(TraceDeclarations, KSurfaceReflectionTilesBlockGlsl);
	return Shared + TraceDeclarations;
}

/// @brief **DIAGNOSTIC-ONLY** -- `BuildSurfaceReflectionTemporalGlsl` before F2 (the `B6.A6` oracle).
[[nodiscard]] inline std::string BuildSurfaceReflectionTemporalGlslLegacy()
{
	std::string Shared = std::string("#version 450\n") + Maho::KSurfaceCacheSkyShGlsl
		+ KSurfaceReflectionSharedGlsl;
	SubstituteUboBlockMarker(Shared, 0u, KReflectionBlockGlsl);
	return Shared + KSurfaceReflectionTemporalGlsl;
}

} // namespace Maho::SurfaceCacheDetail


