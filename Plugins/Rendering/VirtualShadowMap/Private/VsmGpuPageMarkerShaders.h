/// @file
/// @brief The GLSL 450 source of the M4-A per-pixel page-marking kernel (`VsmMarkPagesFromPixels`), the
///        GPU twin of the CPU reference the mechanism already ships (`VsmMarkPageClipmap` in `VsmMath.h`).
///
/// Industrial source, line for line: `GeneratePageFlagsFromPixels`
/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:444-745`) plus the five
/// helpers it calls (`GetBiasedClipmapLevel` `:49-53`, `GetMipLevelLocal` `:55-68`, `MarkPageAddress`
/// `:70-74`, `MarkPage` `:87-142`, `MarkPageClipmap` `:144-158`) and the four the helpers call
/// (`CalcAbsoluteClipmapLevel` in `VirtualShadowMapProjectionCommon.ush:15-21`,
/// `VirtualShadowMapCalcPixelFootprintLocal` `:33-55`, `VirtualShadowMapGetCubeFace` `:324-333`,
/// `GetMipLevelLocal` in `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:137-155`).
///
/// **What the kernel writes, and only that:** ONE plain store of a flag word into the REQUEST-FLAG table
/// (`OutPageRequestFlags[PageOffset.GetResourceAddress()] = Flags`, `:70-74`). It does not write the page
/// table, it does not allocate a physical page, and it does not write a receiver mask — in UE those are
/// other writers (`AllocateNewPageMappings`, `VirtualShadowMapPhysicalPageManagement.usf`), and a marker
/// that "helpfully" allocated would double-own the one invariant the allocator exists to keep.
///
/// **Why the stores need no atomics, and why the ORDER is a hard constraint:** every pixel page carries
/// the SAME flag value (`VSM_FLAG_ALLOCATED | VSM_FLAG_DETAIL_GEOMETRY`, `:109`), so two threads storing
/// the same word cannot disagree; but a COARSE page carries `VSM_FLAG_ALLOCATED` alone (`:960`), so a
/// pixel page must OVERWRITE it and never the other way round. UE states the rule above its coarse pass —
/// "NOTE: Must do this *first* ... We avoid writing with atomics since that is much slower"
/// (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2076-2081`). In
/// Maho the coarse pages are still produced by the CPU half (`VsmMarkCoarsePages` inside `MarkPagesCPU`),
/// so the same constraint becomes a caller-side one: **coarse pages first, this kernel second**, and the
/// pixel pages overwrite the coarse ones exactly as UE's comment describes.
///
/// **Reuse, not re-derivation:** `VsmProjection` (the 176 B record), `VsmLevelPageTableOffset`, the
/// `VSM_LEVEL0_DIM_PAGES_XY` / `VSM_LOG2_PAGE_SIZE` / `VSM_PAGE_FLAG_*` constants and the
/// `VSM_PROJ_FLAG_*` bits all come from `KVsmCoreGlsl` (`VirtualShadowMap/VsmShaders.h`) — the one GLSL
/// mirror of `VsmTypes.h` that the sampler reads too, so a marked page and a sampled page can never
/// disagree about a bit position.
#pragma once

#include "VsmShaderBlocks.h"

#include <VirtualShadowMap/VsmShaders.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace Maho
{

/// @brief Threads per edge of the marking thread group (`8`), i.e. `8 x 8 = 64` threads per group.
///
/// UE's kernel reuses the Single-Layer-Water tile size for its group size and says why:
/// `[numthreads(SLW_TILE_SIZE_XY, SLW_TILE_SIZE_XY, 1)]`
/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:444-450`) with
/// `#define SLW_TILE_SIZE_XY (8U)` (`Engine/Shaders/Shared/SingleLayerWaterDefinitions.h:10`).
///
/// It lives here, in ONE place, because the shader's `layout(local_size_*)` and the C++ dispatch
/// (`ceil(ceil(extent / PixelStride) / 8)`, `VirtualShadowMapArray.cpp:2238-2240, 2265-2270`) must agree
/// exactly: a dispatch computed for a different group size would leave whole bands of the screen unmarked,
/// which reads as "shadows missing along the edge of the frame".
inline constexpr std::uint32_t KVsmPageMarkerGroupSize = 8;

/// @brief Threads in one marking group (`8 * 8 = 64`).
inline constexpr std::uint32_t KVsmPageMarkerThreadsPerGroup =
	KVsmPageMarkerGroupSize * KVsmPageMarkerGroupSize;

/// @brief The complete per-pixel marking compute source (`#version` + `KVsmCoreGlsl` + the body).
///
/// The `layout(local_size_*)` line is GENERATED from `KVsmPageMarkerGroupSize` rather than typed a second
/// time, because that number is also what the C++ dispatch divides by.
#include "Shaders/KVsmMarkPagesFromPixelsBodyGlsl.glsl.h"

// `#version`, the shared core and the generated `layout(local_size_*)` line are the prologue this header owns
// (plan §0③ / §1.4); the kernel -- bindings, helpers and `main` -- is the pure `.glsl` above. The three
// adjacent literals the old definition split for MSVC C2026 are now ONE file, re-split by the build step.
//
// The body carries THREE `//@MAHO_UBO_BLOCK@` markers (its 192 B uniform block and its two storage
// tables); `VsmMarkedParts` turns them into `BlockDeclaration` parts at COMPILE time, so the surface
// offsets / strides this kernel computes with are the ones `VsmGpuPageMarker.cpp` uploads and binds, and
// nothing searches the text at assembly time.

/// @brief The provenance line the pre-desc builder concatenated between the core and the layout line.
///
/// It is a `Preamble`-free fragment (a comment), so it is its own `SourceText` part: UE's entry point is
/// named on the line that carries its group size, and that placement is part of the bytes.
inline constexpr std::string_view KVsmMarkPagesFromPixelsOriginNote =
	"// [numthreads(SLW_TILE_SIZE_XY, SLW_TILE_SIZE_XY, 1)] "
	"Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:444-450\n";

/// @brief `layout(local_size_x = <group>, ...) in;` — GENERATED from `KVsmPageMarkerGroupSize`.
///
/// It stays a `std::string` (the number is `std::to_string` of the constant the CPU dispatch divides by),
/// so it is ONE `SourceText` part rather than a `constexpr` one: two spellings of this number is exactly
/// the drift the constant exists to prevent.
inline const std::string KVsmMarkPagesFromPixelsLayoutGlsl =
	std::string("layout(local_size_x = ") + std::to_string(KVsmPageMarkerGroupSize)
	+ ", local_size_y = " + std::to_string(KVsmPageMarkerGroupSize)
	+ ", local_size_z = 1) in;\n";

/// @brief `#define` line selecting the `sampler2D` (D32_SFloat) depth variant, as ONE generated part.
inline constexpr std::string_view KVsmMarkPagesFromPixelsFloatDepthDefine =
	"#define VSM_MARK_DEPTH_SAMPLER_FLOAT 1\n";

/// @brief `#define` line selecting the `usampler2D` (R32_UInt float bits) depth variant.
inline constexpr std::string_view KVsmMarkPagesFromPixelsUIntDepthDefine =
	"#define VSM_MARK_DEPTH_SAMPLER_FLOAT 0\n";

/// @brief The parts of the complete per-pixel marking source, in the exact byte order it compiles in.
///
/// The `#define` part is present in BOTH variants (as `0` here and `1` in the float twin below) so the body's
/// `#if VSM_MARK_DEPTH_SAMPLER_FLOAT` always reads a macro this header wrote, never an undefined identifier.
inline const auto KVsmMarkPagesFromPixelsProgramParts =
	VsmJoinParts(VsmPreambleParts(), VsmSourceParts(KVsmCoreGlsl),
		VsmSourceParts(KVsmMarkPagesFromPixelsOriginNote),
		VsmSourceParts(KVsmMarkPagesFromPixelsLayoutGlsl),
		VsmSourceParts(KVsmMarkPagesFromPixelsUIntDepthDefine),
		VsmMarkedParts(KVsmMarkPagesFromPixelsBodyGlsl, KVsmMarkPagesFromPixelsBodyBlocks));

/// @brief THE description of the per-pixel page-marking compute program.
inline const FShaderProgramDesc KVsmMarkPagesFromPixelsProgramDesc = {
	"VirtualShadowMap.MarkPagesFromPixels",
	EShaderStageType::Compute,
	KVsmMarkPagesFromPixelsProgramParts,
};

/// @brief The complete per-pixel marking compute source, through the renderer's ONE assembler.
inline const std::string KVsmMarkPagesFromPixelsGlsl =
	AssembleShaderProgram(KVsmMarkPagesFromPixelsProgramDesc);

// ── The D32_SFloat sampling variant (the second legal depth carrier) ─────────────────────────────
//
// The SAME body, compiled with `VSM_MARK_DEPTH_SAMPLER_FLOAT` = 1: `uniform sampler2D` instead of
// `uniform usampler2D` and a direct `texelFetch(...).r`, i.e. the exact twin of the `R32_UInt` path for a
// `D32_SFloat` attachment. Both variants exist because the descriptor's sampler TYPE must match the image's
// format; which one `Record` binds is decided per frame from `FVsmGpuPageMarkerDesc::DepthFormat`, which the
// host fills from `IRenderKitService::GetSceneDepthFormat()`. The mechanism's arithmetic (device depth ->
// clip.w -> `RadiusWorld` -> mip) is one body, so the two variants cannot drift.

/// @brief The parts of the `D32_SFloat` variant: the UInt program with its `#define` set to `1`.
inline const auto KVsmMarkPagesFromPixelsFloatProgramParts =
	VsmJoinParts(VsmPreambleParts(), VsmSourceParts(KVsmCoreGlsl),
		VsmSourceParts(KVsmMarkPagesFromPixelsOriginNote),
		VsmSourceParts(KVsmMarkPagesFromPixelsLayoutGlsl),
		VsmSourceParts(KVsmMarkPagesFromPixelsFloatDepthDefine),
		VsmMarkedParts(KVsmMarkPagesFromPixelsBodyGlsl, KVsmMarkPagesFromPixelsBodyBlocks));

/// @brief THE description of the `D32_SFloat` variant (`VirtualShadowMap.MarkPagesFromPixelsFloat`).
inline const FShaderProgramDesc KVsmMarkPagesFromPixelsFloatProgramDesc = {
	"VirtualShadowMap.MarkPagesFromPixelsFloat",
	EShaderStageType::Compute,
	KVsmMarkPagesFromPixelsFloatProgramParts,
};

/// @brief The complete `D32_SFloat` variant source.
inline const std::string KVsmMarkPagesFromPixelsFloatGlsl =
	AssembleShaderProgram(KVsmMarkPagesFromPixelsFloatProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the per-pixel marking source (oracle of `B2.F1`).
[[nodiscard]] inline std::string VsmBuildMarkPagesFromPixelsGlslLegacy()
{
	return VsmWithBlocks(
		std::string(KVsmVersionLine) + KVsmCoreGlsl + std::string(KVsmMarkPagesFromPixelsOriginNote)
		+ KVsmMarkPagesFromPixelsLayoutGlsl + KVsmMarkPagesFromPixelsBodyGlsl,
		KVsmMarkPagesFromPixelsBodyBlocks);
}

// The marker count is a COMPILE-TIME property of the embedded literal: a `.glsl` whose declaration was
// deleted without leaving its marker (or whose marker was duplicated) fails this build instead of splicing
// the wrong text at run time, and the count is also what proves the list can neither run out nor leave one.
static_assert(VsmCountBlockMarkers(KVsmMarkPagesFromPixelsBodyGlsl)
		== KVsmMarkPagesFromPixelsBodyBlocks.size(),
	"`KVsmMarkPagesFromPixelsBodyGlsl.glsl` keeps exactly one '//@MAHO_UBO_BLOCK@' marker per declaration: "
	"its 192 B uniform block and its two storage tables (the projection table and the request flags)");

// The body must be a FRAGMENT: `KVsmMarkPagesFromPixelsProgramDesc` owns the ONE `#version` line of this
// program, and `CountVersionDirectives` is `constexpr`, so a `.glsl` that re-emitted a header fails here
// instead of reaching glslang as a second directive.
static_assert(CountVersionDirectives(KVsmMarkPagesFromPixelsBodyGlsl) == 0u,
	"`KVsmMarkPagesFromPixelsBodyGlsl.glsl` is a body: the `Preamble` part of "
	"`KVsmMarkPagesFromPixelsProgramDesc` is the only carrier of `#version`");

} // namespace Maho