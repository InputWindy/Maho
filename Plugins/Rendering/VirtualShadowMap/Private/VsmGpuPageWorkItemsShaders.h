/// @file
/// @brief The GLSL 450 of M4-C: the page -> work-item build kernel, the per-tile work-item mapping the
///        consuming kernels concatenate, and the instanced page-raster vertex stage that reads
///        `PageClip[gl_InstanceIndex]`.
///
/// Why the shader sources live in their own header (and not in the module `.cpp`):
///   - `KVsmPageTileWorkItemGlsl` is a **consumer API**, exactly like `KVsmSamplingGlsl` in `VsmShaders.h`:
///     any kernel that is dispatched with `pageCount * 16` groups (a page clear / init now, a per-page HZB
///     later) concatenates it and gets UE's own `GetTileOffset` / `GetTileBasePos` decomposition
///     (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:823-857`)
///     instead of re-deriving `gid >> 4` / `gid & 15` / `tile << 5` by hand;
///   - the build kernel must agree, element for element, with the C++ constants in `VsmGpuPageWorkItems.h`.
///     Generating every literal here from those constants (`VsmMakeUIntConstGlsl`,
///     `VsmMakeStorageBufferBindingGlsl`) makes "the shader and the header agree" a build-time fact instead
///     of a diff nobody re-reads.
///
/// Set 0 slot rules (obeyed by every binding below, never a hand-written group base):
///   | group                | bindings | spelling                                          |
///   |----------------------|----------|---------------------------------------------------|
///   | `UniformBuffer`      | 0 .. 3   | `binding = 0` (slot 0)                            |
///   | `StorageBuffer`      | 12 .. 19 | `binding = KStorageBufferBindingBase + slot`      |
///
/// **Position contract of the page raster** (why `InPosition` is WORLD space): one page is one indirect draw
/// command with `InstanceCount = 1` and `FirstInstance = pageSlot`, so `gl_InstanceIndex` IS the page slot and
/// the only per-page data the vertex stage needs is that page's clip matrix. The caster stream therefore
/// carries world-space positions — exactly what `FVsmPageRasterDesc::CasterVertexBuffer` already specifies for
/// the analytic page raster (`Plugins/Rendering/VirtualShadowMap/Public/VirtualShadowMap/IVirtualShadowMap.h:73-77`,
/// recorded at `VirtualShadowMapModule.cpp:2109-2160`), so the instanced path and the analytic path rasterise
/// the same geometry with the same projection and can be compared page for page.
#pragma once

#include "VsmGpuPageWorkItems.h"
#include "VsmShaderBlocks.h"

#include <VirtualShadowMap/VsmShaders.h>

#include <cstdint>
#include <string>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The generators — every number a kernel reads comes from ONE C++ constant
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `const uint <Name> = <Value>u;` — the only way a numeric literal enters this mechanism's GLSL.
[[nodiscard]] inline std::string VsmMakeUIntConstGlsl(const char* Name, std::uint32_t Value)
{
	return std::string("const uint ") + Name + " = " + std::to_string(Value) + "u;\n";
}

/// @brief `layout(std430, binding = <KStorageBufferBindingBase + Slot>)` — the only storage-buffer spelling.
///
/// `KStorageBufferBindingBase` is `IRHI.h`'s (`12`); a shader must never write `12 .. 19` out by hand, because
/// growing a group shifts every binding below it (`IRHI.h:580-601` is that migration's authority).
[[nodiscard]] inline std::string VsmMakeStorageBufferBindingGlsl(std::uint32_t Slot)
{
	return std::string("layout(std430, binding = ")
		+ std::to_string(KStorageBufferBindingBase + Slot) + ")";
}

/// @brief The tile ladder (from `VsmGpuPageWorkItems.h`) + the `PagesToRaster` ABI (from its own header).
///
/// The tile-ladder half is the GLSL twin of the C++ constants of section 1 of `VsmGpuPageWorkItems.h`, whose
/// `static_assert`s pin the same arithmetic. The page-word half is `KVsmPageRasterPackingGlsl`, the generated
/// fragment of `Public/VirtualShadowMap/VsmPageRasterPacking.h`, concatenated verbatim: M4-B writes that word
/// and this stage only reads it, so neither side is allowed a local spelling of its bits.
#include "Shaders/KVsmPageWorkItemConstantsBodyGlsl.glsl.h"

// The ladder's numbers are `VsmMakeUIntConstGlsl` calls over this header's C++ constants and
// `KVsmPageRasterPackingGlsl` is itself a runtime string, so the composition stays here (plan §1.4); the
// structs and codecs they precede are the pure `.glsl` above. Each chunk is a typed PART of the fragment
// below, in byte order, so the load-bearing fact -- the `PagesToRaster` ABI sits BETWEEN the tile ladder and
// `VSM_CASTER_RANGE_WORDS` -- is a position in a list rather than the order of two `+` operands.

/// @brief The tile ladder: TEN `const uint` lines, one per C++ constant of `VsmGpuPageWorkItems.h` section 1.
inline const std::string KVsmPageWorkItemLadderGlsl =
	VsmMakeUIntConstGlsl("VSM_LOG2_TILE_THREAD_GROUP_SIZE_XY", KVsmLog2TileThreadGroupSizeXY)
	+ VsmMakeUIntConstGlsl("VSM_TILE_THREAD_GROUP_SIZE_XY", KVsmTileThreadGroupSizeXY)
	+ VsmMakeUIntConstGlsl("VSM_LOG2_TILE_SIZE_XY", KVsmLog2TileSizeXY)
	+ VsmMakeUIntConstGlsl("VSM_TILE_SIZE_XY", KVsmTileSizeXY)
	+ VsmMakeUIntConstGlsl("VSM_LOG2_TILES_PER_PAGE_XY", KVsmLog2TilesPerPageXY)
	+ VsmMakeUIntConstGlsl("VSM_TILES_PER_PAGE_XY", KVsmTilesPerPageXY)
	+ VsmMakeUIntConstGlsl("VSM_TILES_PER_PAGE_XY_MASK", KVsmTilesPerPageXYMask)
	+ VsmMakeUIntConstGlsl("VSM_LOG2_TILES_PER_PAGE_1D", KVsmLog2TilesPerPage1D)
	+ VsmMakeUIntConstGlsl("VSM_TILES_PER_PAGE_1D", KVsmTilesPerPage1D)
	+ VsmMakeUIntConstGlsl("VSM_TILES_PER_PAGE_1D_MASK", KVsmTilesPerPage1DMask);

/// @brief `VSM_CASTER_RANGE_WORDS`, generated like the ladder but placed AFTER the `PagesToRaster` ABI.
inline const std::string KVsmPageWorkItemCasterRangeGlsl =
	VsmMakeUIntConstGlsl("VSM_CASTER_RANGE_WORDS", KVsmCasterRangeWordsPerPage);

/// @brief The parts of the tile-ladder fragment: `[ladder][PagesToRaster ABI][caster range][codecs]`.
///
/// The `PagesToRaster` word is NOT restated here: M4-B writes it and this stage reads it, so its constants,
/// its decoded struct and both of its codecs are the generated GLSL of the ONE header that owns that ABI
/// (`Public/VirtualShadowMap/VsmPageRasterPacking.h`) — spliced as its own part, at its own position.
inline const auto KVsmPageWorkItemConstantsFragmentParts = VsmJoinParts(
	VsmSourceParts(KVsmPageWorkItemLadderGlsl), VsmSourceParts(KVsmPageRasterPackingGlsl),
	VsmSourceParts(KVsmPageWorkItemCasterRangeGlsl),
	VsmSourceParts(KVsmPageWorkItemConstantsBodyGlsl));

/// @brief THE description of the tile-ladder fragment (`VirtualShadowMap.PageWorkItemConstants`).
inline const FShaderProgramDesc KVsmPageWorkItemConstantsFragmentDesc = {
	"VirtualShadowMap.PageWorkItemConstants",
	EShaderStageType::Compute,
	KVsmPageWorkItemConstantsFragmentParts,
};

/// @brief The tile ladder + the page-word ABI + the codecs, through the FRAGMENT assembler.
inline const std::string KVsmPageWorkItemConstantsGlsl =
	AssembleShaderFragment(KVsmPageWorkItemConstantsFragmentDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc composition of the ladder fragment (oracle of `B2.H4`).
///
/// It re-emits the original `+` chain, INCLUDING the ladder lines and the caster-range line from
/// `VsmMakeUIntConstGlsl`, so the reconciliation compares two independent compositions rather than two names
/// for one string.
[[nodiscard]] inline std::string VsmBuildPageWorkItemConstantsGlslLegacy()
{
	return VsmMakeUIntConstGlsl("VSM_LOG2_TILE_THREAD_GROUP_SIZE_XY", KVsmLog2TileThreadGroupSizeXY)
		+ VsmMakeUIntConstGlsl("VSM_TILE_THREAD_GROUP_SIZE_XY", KVsmTileThreadGroupSizeXY)
		+ VsmMakeUIntConstGlsl("VSM_LOG2_TILE_SIZE_XY", KVsmLog2TileSizeXY)
		+ VsmMakeUIntConstGlsl("VSM_TILE_SIZE_XY", KVsmTileSizeXY)
		+ VsmMakeUIntConstGlsl("VSM_LOG2_TILES_PER_PAGE_XY", KVsmLog2TilesPerPageXY)
		+ VsmMakeUIntConstGlsl("VSM_TILES_PER_PAGE_XY", KVsmTilesPerPageXY)
		+ VsmMakeUIntConstGlsl("VSM_TILES_PER_PAGE_XY_MASK", KVsmTilesPerPageXYMask)
		+ VsmMakeUIntConstGlsl("VSM_LOG2_TILES_PER_PAGE_1D", KVsmLog2TilesPerPage1D)
		+ VsmMakeUIntConstGlsl("VSM_TILES_PER_PAGE_1D", KVsmTilesPerPage1D)
		+ VsmMakeUIntConstGlsl("VSM_TILES_PER_PAGE_1D_MASK", KVsmTilesPerPage1DMask)
		+ KVsmPageRasterPackingGlsl
		+ VsmMakeUIntConstGlsl("VSM_CASTER_RANGE_WORDS", KVsmCasterRangeWordsPerPage)
		+ KVsmPageWorkItemConstantsBodyGlsl;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The per-tile work-item mapping — the CONSUMER API (UE `GetTileOffset` / `GetTileBasePos`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One thread group's slice of one page: which page, which tile, where the tile starts.
struct FVsmPageTileWorkItem
{
	/// @brief `GroupIndex >> LOG2_TILES_PER_PAGE_1D`: the index into the page list (`PagesToRaster`).
	std::uint32_t PageSlot = 0;

	/// @brief `GroupIndex & TILES_PER_PAGE_1D_MASK`: the tile's linear index inside the page.
	std::uint32_t LocalTileIndex = 0;

	/// @brief `(LocalTileIndex & 3, LocalTileIndex >> 2)`: the tile's 2D index inside the page.
	std::uint32_t LocalTileX = 0;
	std::uint32_t LocalTileY = 0;

	/// @brief `LocalTile << LOG2_TILE_SIZE_XY`: the tile's texel origin inside the PAGE (`0, 32, 64, 96`).
	std::uint32_t TileOriginX = 0;
	std::uint32_t TileOriginY = 0;
};

/// @brief The CPU reference of the consumer mapping (`VirtualShadowMapPhysicalPageManagement.usf:825-841`,
///        `:845`), for a host that must predict a group's slice without a device (assertions, debugging).
///
/// @note The pool-texel form of UE's `TileOffset` also adds the PHYSICAL page address
///       (`(PhysPageAddress << 7) + (LocalTile << 5)`, `:845`); that term is deliberately NOT part of this
///       reference, because the physical address lives in the page table (M4-B's output), not in the page
///       list this unit reads. `VsmGetPageTilePoolTexelOffset` below takes it as an explicit argument for
///       exactly that reason.
[[nodiscard]] constexpr FVsmPageTileWorkItem VsmGetPageTileWorkItem(std::uint32_t GroupIndex) noexcept
{
	FVsmPageTileWorkItem Item;
	Item.PageSlot = GroupIndex >> KVsmLog2TilesPerPage1D;
	Item.LocalTileIndex = GroupIndex & KVsmTilesPerPage1DMask;
	Item.LocalTileX = Item.LocalTileIndex & KVsmTilesPerPageXYMask;
	Item.LocalTileY = Item.LocalTileIndex >> KVsmLog2TilesPerPageXY;
	Item.TileOriginX = Item.LocalTileX << KVsmLog2TileSizeXY;
	Item.TileOriginY = Item.LocalTileY << KVsmLog2TileSizeXY;
	return Item;
}

static_assert(KVsmTilesPerPage1D == 16u && KVsmTilesPerPageXY == 4u && KVsmTileSizeXY == 32u,
	"the consumer mapping is UE's 16 tiles per page of 4 x 4 tiles of 32 x 32 texels");

/// @brief The consumer fragment: `KVsmCoreGlsl` + the tile ladder + the work-item mapping (NO `#version`).
///
/// A kernel that is dispatched with `VsmGetPageWorkItemGroupCount(PageCount)` groups concatenates this and
/// calls `VsmGetPageTileWorkItem(gl_GlobalInvocationID.x)`; a kernel that writes the physical pool also calls
/// `VsmGetPageTilePoolTexelOffset` with the page's PHYSICAL address (from the page table).
#include "Shaders/KVsmPageTileWorkItemBodyGlsl.glsl.h"

// Core + ladder are prepended HERE: both are runtime strings (`KVsmCoreGlsl` carries the generated SMRT
// constant, the ladder is `std::to_string` output), so the mapping fragment is the pure `.glsl` above and the
// three-way composition is C++ (plan §1.4). `KVsmCoreGlsl` is still concatenated exactly ONCE.
//
// The two prepended texts enter as PARTS of a fragment desc, in byte order, and the fragment assembler
// validates the result carries no `#version` -- which is the whole contract of a consumer API: whatever a
// kernel concatenates after its own prologue cannot smuggle a second directive into that stage.
inline const auto KVsmPageTileWorkItemFragmentParts = VsmJoinParts(
	VsmSourceParts(KVsmCoreGlsl), VsmSourceParts(KVsmPageWorkItemConstantsGlsl),
	VsmSourceParts(KVsmPageTileWorkItemBodyGlsl));

/// @brief THE description of the consumer per-tile mapping fragment (`VirtualShadowMap.PageTileWorkItem`).
inline const FShaderProgramDesc KVsmPageTileWorkItemFragmentDesc = {
	"VirtualShadowMap.PageTileWorkItem",
	EShaderStageType::Compute,
	KVsmPageTileWorkItemFragmentParts,
};

/// @brief The consumer fragment, through the FRAGMENT assembler (NO `#version`: the caller owns it).
inline const std::string KVsmPageTileWorkItemGlsl =
	AssembleShaderFragment(KVsmPageTileWorkItemFragmentDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc composition of the consumer mapping (oracle of `B2.H6`).
[[nodiscard]] inline std::string VsmBuildPageTileWorkItemGlslLegacy()
{
	return KVsmCoreGlsl + KVsmPageWorkItemConstantsGlsl + KVsmPageTileWorkItemBodyGlsl;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The build kernel — page -> (dispatch args, page clip, draw command)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The build kernel's bindings, generated from the slot table (`KStorageBufferBindingBase + slot`).
///
/// Slot map (the same numbers `FVsmGpuPageWorkItems::Record` binds, and the same order as the descriptor):
///   | slot | buffer | access |
///   |---|---|---|
///   | 0 | `PagesToRaster`      | read  |
///   | 1 | `RasterCount`        | read  |
///   | 2 | `ProjectionBuffer`   | read  |
///   | 3 | `DispatchArgs`       | atomic read-modify-write (never `writeonly`: `atomicAdd` reads) |
///   | 4 | `PageClip`           | write |
///   | 5 | `DrawCommands`       | write |
///   | 6 | `CasterRangePerPage` | read (the reserved O6 input) |
///
/// This `std::string` is the FRAGMENT's ONE part: every binding is the GENERATOR's output
/// (`KStorageBufferBindingBase + slot`), never a hand-written group base, which is the one thing that must
/// not be re-spelled here.
inline const std::string KVsmPageWorkItemBindingsSourceGlsl =
	VsmMakeStorageBufferBindingGlsl(0u)
	+ " readonly buffer VsmPagesToRasterBuffer { uint VsmPagesToRaster[]; };\n"
	+ VsmMakeStorageBufferBindingGlsl(1u)
	+ " readonly buffer VsmPageRasterCountBuffer { uint VsmPageRasterCount[]; };\n"
	+ VsmMakeStorageBufferBindingGlsl(2u)
	+ " readonly buffer VsmProjectionBuffer { VsmProjection VsmProjections[]; };\n"
	+ VsmMakeStorageBufferBindingGlsl(3u)
	+ " buffer VsmPageWorkDispatchArgsBuffer { uint VsmPageWorkDispatchArgs[]; };\n"
	+ VsmMakeStorageBufferBindingGlsl(4u)
	+ " writeonly buffer VsmPageClipBuffer { mat4 VsmPageClip[]; };\n"
	+ VsmMakeStorageBufferBindingGlsl(5u)
	+ " writeonly buffer VsmDrawCommandsBuffer { VsmDrawIndexedCommand VsmDrawCommands[]; };\n"
	+ VsmMakeStorageBufferBindingGlsl(6u)
	+ " readonly buffer VsmCasterRangeBuffer { VsmCasterRangePerPage VsmCasterRange[]; };\n";

/// @brief The parts of the bindings fragment: the one generated declaration run.
///
/// ONE part on purpose: all seven slots are the SAME generated form
/// (`layout(std430, binding = <base + slot>) <qualifier> buffer <Name> { <Type> <Member>[]; };`), so the
/// honest unit is the run, not a hand-split per slot. It is still a `FShaderProgramDesc`, which is what makes
/// the fragment assembler check it (no `#version`) and what lets the batch reconcile it byte for byte.
inline const auto KVsmPageWorkItemBindingsFragmentParts =
	VsmSourceParts(KVsmPageWorkItemBindingsSourceGlsl);

/// @brief THE description of the build kernel's binding fragment
///        (`VirtualShadowMap.PageWorkItemBindings`).
inline const FShaderProgramDesc KVsmPageWorkItemBindingsFragmentDesc = {
	"VirtualShadowMap.PageWorkItemBindings",
	EShaderStageType::Compute,
	KVsmPageWorkItemBindingsFragmentParts,
};

/// @brief The seven Set 0 declarations, through the FRAGMENT assembler.
inline const std::string KVsmPageWorkItemBindingsGlsl =
	AssembleShaderFragment(KVsmPageWorkItemBindingsFragmentDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc composition of the binding run (oracle of `B2.H5`).
///
/// It re-emits the original chain from `VsmMakeStorageBufferBindingGlsl`, so the reconciliation proves the
/// desc did not reorder or re-spell a slot.
[[nodiscard]] inline std::string VsmBuildPageWorkItemBindingsGlslLegacy()
{
	return VsmMakeStorageBufferBindingGlsl(0u)
		+ " readonly buffer VsmPagesToRasterBuffer { uint VsmPagesToRaster[]; };\n"
		+ VsmMakeStorageBufferBindingGlsl(1u)
		+ " readonly buffer VsmPageRasterCountBuffer { uint VsmPageRasterCount[]; };\n"
		+ VsmMakeStorageBufferBindingGlsl(2u)
		+ " readonly buffer VsmProjectionBuffer { VsmProjection VsmProjections[]; };\n"
		+ VsmMakeStorageBufferBindingGlsl(3u)
		+ " buffer VsmPageWorkDispatchArgsBuffer { uint VsmPageWorkDispatchArgs[]; };\n"
		+ VsmMakeStorageBufferBindingGlsl(4u)
		+ " writeonly buffer VsmPageClipBuffer { mat4 VsmPageClip[]; };\n"
		+ VsmMakeStorageBufferBindingGlsl(5u)
		+ " writeonly buffer VsmDrawCommandsBuffer { VsmDrawIndexedCommand VsmDrawCommands[]; };\n"
		+ VsmMakeStorageBufferBindingGlsl(6u)
		+ " readonly buffer VsmCasterRangeBuffer { VsmCasterRangePerPage VsmCasterRange[]; };\n";
}

/// @brief The build kernel body: one thread per page slot.
#include "Shaders/KVsmBuildPageWorkItemsKernelGlsl.glsl.h"

/// @brief `layout(local_size_x = <emit threads>, 1, 1) in;` — GENERATED from `KVsmPageWorkItemEmitThreads`.
///
/// The workgroup size is a C++ constant (`VsmGetPageWorkItemGroupCount` divides by it), so the line stays a
/// generated `std::string` and is ONE `SourceText` part of the program's desc.
inline const std::string KVsmBuildPageWorkItemsLayoutGlsl =
	std::string("layout(local_size_x = ") + std::to_string(KVsmPageWorkItemEmitThreads)
	+ ", local_size_y = 1, local_size_z = 1) in;\n";

/// @brief The parts of the complete build kernel, in the exact byte order it compiles in.
///
/// `[Preamble][core][constants ladder][bindings][workgroup line][kernel head][MaxPages block][tail]`. The
/// kernel's ONE uniform block (16 B, `binding 0`) is a `BlockDeclaration` at its position, so the position it
/// is declared at is data -- the pre-desc path located it by searching the assembled text for the block
/// marker, once per block.
inline const auto KVsmBuildPageWorkItemsProgramParts = VsmJoinParts(VsmPreambleParts(),
	VsmSourceParts(KVsmCoreGlsl), VsmSourceParts(KVsmPageWorkItemConstantsGlsl),
	VsmSourceParts(KVsmPageWorkItemBindingsGlsl), VsmSourceParts(KVsmBuildPageWorkItemsLayoutGlsl),
	VsmMarkedParts(KVsmBuildPageWorkItemsKernelGlsl, KVsmBuildPageWorkItemsKernelBlocks));

/// @brief THE description of the page -> work-item build compute program.
inline const FShaderProgramDesc KVsmBuildPageWorkItemsProgramDesc = {
	"VirtualShadowMap.BuildPageWorkItems",
	EShaderStageType::Compute,
	KVsmBuildPageWorkItemsProgramParts,
};

/// @brief The complete build kernel (`#version` + core + constants + bindings + body), ONE assembler.
///
/// Concatenation order is the contract: `KVsmCoreGlsl` declares `VSM_PAGE_SIZE` /
/// `VSM_LEVEL0_DIM_PAGES_XY` / `VsmProjection`, `KVsmPageWorkItemConstantsGlsl` declares the tile ladder
/// and the page word, the bindings declare the SSBOs, and only then does the body reference any of them.
/// `KVsmCoreGlsl` is part 1 exactly ONCE (a second one would redeclare every constant, and the assembler
/// now refuses that by identity instead of glslang reporting a redeclaration).
inline const std::string KVsmBuildPageWorkItemsGlsl =
	AssembleShaderProgram(KVsmBuildPageWorkItemsProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the build kernel (oracle of `B2.F2`).
[[nodiscard]] inline std::string VsmBuildBuildPageWorkItemsGlslLegacy()
{
	const std::string Body = KVsmBuildPageWorkItemsLayoutGlsl
		+ VsmWithBlocks(KVsmBuildPageWorkItemsKernelGlsl, KVsmBuildPageWorkItemsKernelBlocks);
	return std::string(KVsmVersionLine) + KVsmCoreGlsl + KVsmPageWorkItemConstantsGlsl
		+ KVsmPageWorkItemBindingsGlsl + Body;
}

// The build pass's uniform block, pinned against the `.block` that also emits the kernel's declaration: the
// C++ record spells the block's ONE `uvec4` as `uint32_t Meta[4]`, which is the same 16 bytes, so what has to
// hold is that the row starts at byte 0 and that the whole record is the generated size.
static_assert(sizeof(FVsmPageWorkItemUniforms) == KVsmPageWorkParamsBlockBytes,
	"`FVsmPageWorkItemUniforms` must be exactly `KVsmPageWorkParamsBlockBytes` (16 B)");
static_assert(offsetof(FVsmPageWorkItemUniforms, Meta) == KVsmPageWorkParamsOffset_PageWorkMeta
		&& KVsmPageWorkParamsSpan_PageWorkMeta == 16u,
	"`Meta` is the block's ONE `uvec4` (`layout(offset = 0) uvec4 VsmPageWorkMeta`): a `uint32_t[4]` and a "
	"`uvec4` are the same 16 bytes, so the mapping is offset 0 + span 16, not `offsetof` of a vector type "
	"the C++ record does not have");
static_assert(KVsmPageWorkParamsBinding == 0u && KVsmPageWorkParamsSet == 0u,
	"the build pass declares ONE uniform block at Set 0 slot 0, which is what"
	" `PipelineDesc.UniformBindingCount = 1` describes");

// The marker count of the kernel literal: ONE, its 16 B `MaxPages` block. A literal that lost the marker (or
// gained a second one) fails this build instead of splicing the wrong text at run time.
static_assert(VsmCountBlockMarkers(KVsmBuildPageWorkItemsKernelGlsl)
		== KVsmBuildPageWorkItemsKernelBlocks.size(),
	"`KVsmBuildPageWorkItemsKernelGlsl.glsl` keeps exactly one '//@MAHO_UBO_BLOCK@' marker: its 16 B "
	"`VsmPageWorkParams` uniform block");

// The kernel literal must be a FRAGMENT: `KVsmBuildPageWorkItemsProgramDesc` owns the ONE `#version` line.
static_assert(CountVersionDirectives(KVsmBuildPageWorkItemsKernelGlsl) == 0u,
	"`KVsmBuildPageWorkItemsKernelGlsl.glsl` is a body: the `Preamble` part of "
	"`KVsmBuildPageWorkItemsProgramDesc` is the only carrier of `#version`");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The instanced page-raster VERTEX stage — `PageClip[gl_InstanceIndex]`
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The vertex stage of the page raster when ONE draw command covers ONE page.
///
/// What changes against the per-page-push-constant path (`KVsmPageRasterVertexGlsl`, `VsmShaders.h:869-886`):
/// the matrix no longer arrives in a push constant and the page is no longer selected by a host-recorded
/// viewport. It arrives in the `PageClip` SSBO, indexed by `gl_InstanceIndex`, whose value the build kernel
/// wrote into `FirstInstance`. So the whole page list becomes ONE `DrawIndexedIndirectCount` whose count is
/// the GPU's own `RasterCount` — no host loop, no readback, and no viewport change per page.
///
/// The pipeline that binds this stage must be created with
///   - `ColorFormat = R32_UInt` / `DepthFormat = D32_SFloat` (the physical pool's texture contract,
///     `VsmShaders.h:14-18`; the pool is created that way at `VirtualShadowMapModule.cpp:1690-1713`),
///   - `StorageBufferBindingCount >= 1` (slot 0 == `binding = KStorageBufferBindingBase + 0`),
///   - `PushConstantBytes = 0` (nothing is per-draw any more),
///   - the same depth state the analytic raster uses, because the depth test — not the write order — is what
///     keeps the NEAREST occluder under Reverse-Z.
/// Creating that PSO is deliberately NOT done here: it needs the pool's attachments, which belong to the pass
/// that owns the pool, and a second PSO with a second depth-state truth is exactly the drift this mechanism
/// must not have.
#include "Shaders/KVsmPageRasterInstancedVertexBodyGlsl.glsl.h"

// `#version` and the generated `layout(std430, binding = KStorageBufferBindingBase + 0)` are the prologue the
// C++ owns (its slot number must follow `IRHI.h`); the stage body -- which begins mid-declaration, with the
// leading space the generator needs -- is the pure `.glsl` above, byte for byte.
//
// The binding text is ONE `SourceText` part, and it stays a generated `std::string`: writing `binding = 12`
// by hand would re-spell the group base `IRHI.h` owns, which is the one thing this generator exists to
// prevent.
inline const std::string KVsmPageRasterInstancedVertexBindingGlsl = VsmMakeStorageBufferBindingGlsl(0u);

/// @brief The parts of the instanced page-raster vertex stage, in the exact byte order it compiles in.
inline const auto KVsmPageRasterInstancedVertexProgramParts =
	VsmJoinParts(VsmPreambleParts(), VsmSourceParts(KVsmPageRasterInstancedVertexBindingGlsl),
		VsmSourceParts(KVsmPageRasterInstancedVertexBodyGlsl));

/// @brief THE description of the instanced page-raster VERTEX stage (no block: `PageClip` is an SSBO).
inline const FShaderProgramDesc KVsmPageRasterInstancedVertexProgramDesc = {
	"VirtualShadowMap.PageRasterInstancedVertex",
	EShaderStageType::Vertex,
	KVsmPageRasterInstancedVertexProgramParts,
};

inline const std::string KVsmPageRasterInstancedVertexGlsl =
	AssembleShaderProgram(KVsmPageRasterInstancedVertexProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the instanced raster stage (oracle of `B2.F3`).
[[nodiscard]] inline std::string VsmBuildPageRasterInstancedVertexGlslLegacy()
{
	return std::string(KVsmVersionLine) + KVsmPageRasterInstancedVertexBindingGlsl
		+ KVsmPageRasterInstancedVertexBodyGlsl;
}

// The instanced stage's body begins MID-DECLARATION (the generated binding text is its head), so the body
// literal must carry no `#version`: `KVsmPageRasterInstancedVertexProgramDesc` owns the ONE directive. The
// same assert is what keeps the "the body starts with a space, byte for byte" arrangement honest.
static_assert(CountVersionDirectives(KVsmPageRasterInstancedVertexBodyGlsl) == 0u,
	"`KVsmPageRasterInstancedVertexBodyGlsl.glsl` is a body: the `Preamble` part of "
	"`KVsmPageRasterInstancedVertexProgramDesc` is the only carrier of `#version`");

} // namespace Maho