/// @file
/// @brief M4-B — every GLSL 450 source of the GPU four-list physical-page allocator, generated from the C++
///        constants of `VsmGpuPageAllocator.h` so the kernel and the host cannot disagree about a bit.
///
/// The ONE ABI this file does not own is the `PagesToRaster` word: its constants and both of its codecs come
/// from `Public/VirtualShadowMap/VsmPageRasterPacking.h` (the single header M4-B and M4-C share) and are
/// concatenated as that header's generated GLSL fragment. Nothing here spells a raster mask or shift by hand.
///
/// The five kernels are UE 5.6's, each ported from the function named in its own header comment:
///
/// | Maho kernel | UE entry point | UE file:line |
/// |---|---|---|
/// | `VsmClearPageTable` | `ClearPageTableCS` (+ `InitPageRectBounds`'s counter block) | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:574-579`, `:134-143` |
/// | `VsmUpdatePhysicalPages` | `UpdatePhysicalPages` | `:226-415` |
/// | `VsmPackAvailablePages` | `PackAvailablePages` + `ThreadGroupPrefixSum` | `:616-658`; `Engine/Shaders/Private/ThreadGroupPrefixSum.ush:30-68` |
/// | `VsmAppendPhysicalPageLists` | `AppendPhysicalPageLists` (copy pass + counts pass) | `:667-735` |
/// | `VsmAllocateNewPageMappings` | `AllocateNewPageMappings` / `AllocateNewPageMappingsCS` | `:417-477` |
///
/// Every Set 0 binding obeys the Wave 0 slot table (`Uniform 0..3`, `SampledTexture 4..11`,
/// `StorageBuffer 12..19`, `StorageImage 20..23`) and ALL FIVE kernels declare the SAME seven
/// storage-buffer slots in the SAME order, so one bind sequence serves every dispatch:
///
///   | slot | binding | buffer | role |
///   |---|---|---|---|
///   | 0 | 12 | `int  VsmPageLists[]` | the four page lists, `4 * (N + 1)` int32 |
///   | 1 | 13 | `uint VsmPageMeta[]` | `N * 6` uints = `N * 24 B` of `FPhysicalPageMetaData` |
///   | 2 | 14 | `uint VsmPageTableOut[]` | the page table being rebuilt this frame |
///   | 3 | 15 | `uint VsmPageTablePrev[]` | last frame's page table (the cross-frame witness) |
///   | 4 | 16 | `uint VsmRequestFlags[]` | this frame's page-request flags (M4-A's output) |
///   | 5 | 17 | `uint VsmPagesToRaster[]` | the packed 1D raster list (M4-C's input) |
///   | 6 | 18 | `uint VsmRasterCount[]` | one `uint`: the raster list's atomic cursor |
///
/// The per-dispatch parameters travel as a 32-byte PUSH CONSTANT rather than a uniform buffer, and that is
/// deliberate: the append pass is recorded FOUR times in one frame with different mode flags, and a single
/// mapped uniform buffer would be overwritten by each upload before the frame is ever submitted, so all four
/// dispatches would read the last value. A push constant is recorded into the command buffer, so each
/// dispatch keeps its own.
///
/// Dispatch sizes (all derived from the config, never hard-coded at the call site):
///   | kernel | groups | threads/group | UE |
///   |---|---|---|---|
///   | clear | `ceil(PageTableEntries / 256)` | 256 | `VSM_DEFAULT_CS_GROUP_X` (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapShaders.h:17`) |
///   | update | `ceil(MaxPhysicalPages / 256)` | 256 | `...VirtualShadowMapArray.cpp:2375` |
///   | pack | `1` | **1024** | `...VirtualShadowMapArray.cpp:2394-2412`; `...PhysicalPageManagement.usf:618` |
///   | append (copy) | `ceil(MaxPhysicalPages / 256)` | 256 | `...VirtualShadowMapArray.cpp:1706-1723` |
///   | append (counts) | `1` | 256 | `...VirtualShadowMapArray.cpp:1719-1729` |
///   | allocate | `ceil(PageTableEntries / 256)` | 256 | one thread per page-table entry; see the kernel's own note |
///
/// **Device requirement:** the pack kernel is `[numthreads(1024)]` because UE's is (`:618-621`) and because
/// the single-group prefix sum is what makes the compaction a one-pass operation. A device whose
/// `maxComputeWorkGroupInvocations` is below 1024 fails that pipeline's creation, and `Initialize` then
/// returns `false` — never a silently different algorithm.
#pragma once

#include "VsmGpuPageAllocator.h"
#include "VsmShaderBlocks.h"

#include <VirtualShadowMap/VsmShaders.h>

#include <cstdint>
#include <string>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The dispatch group sizes (one truth source: the GLSL `#define`s are generated from these)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Threads per group of the four 1D kernels (`VSM_DEFAULT_CS_GROUP_X`,
///        `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapShaders.h:17`).
inline constexpr std::uint32_t KVsmPageAllocatorGroupSize = 256u;

/// @brief Threads of the single pack group (`NUM_THREADS_PER_GROUP`,
///        `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:618`).
///
/// 1024 is the largest group the Vulkan 1.3 *guaranteed* floor allows (128) times eight, and UE chose it for
/// a reason that applies here verbatim: `PackAvailablePages` is ONE group so that its prefix sum needs no
/// cross-group pass, and a bigger group means fewer `GroupStart` iterations of the uniform loop.
inline constexpr std::uint32_t KVsmPagePackGroupSize = 1024u;

static_assert(KVsmPagePackGroupSize == 1024u,
	"the pack kernel's shared-memory workspace and its `local_size_x` are both sized from this constant");

/// @brief The two group-size macros, generated from the constants above — ONE part per macro.
///
/// They are a SEPARATE prefix (not part of `KVsmPageAllocatorGlsl`) because each source needs its
/// `layout(local_size_x = ...) in;` to precede every other global declaration, and the layout line names one
/// of these macros.
///
/// ## WHERE THIS TEXT GOES, AND HOW THAT ORDER IS ENFORCED (the `#define`-prefix contract)
///
/// A `#define` is legal in a FRAGMENT (the fragment rule forbids `#version` and nothing else), but it must
/// still reach the compiler AFTER the `#version` line and BEFORE the body. That order is NOT expressed here —
/// it is expressed by the Preamble of the five programs that consume this text:
///
///     KVsmPageAllocatorPreambleGlsl = KVsmVersionLine + KVsmPageAllocatorDefineGlsl
///
/// and it is then a CONTRACT fact rather than a convention of the concatenation:
///   - `PreambleVersionNotFirstLine` proves that `Preamble` starts with the directive, so nothing can be
///     placed above `#version` — and this text is only ever spliced as the TAIL of that Preamble;
///   - `CheckShaderFragmentDesc` proves this text cannot carry a `#version` of its own (`VersionInFragment`),
///     so the Preamble's ONE directive cannot become two;
///   - `PreambleNotFirst` proves no earlier part exists at all.
/// Together: `#version`, then these two defines, then the workgroup line, the core, the prelude and the body —
/// which is byte for byte the order the pre-desc path produced.
inline const std::string KVsmPageAllocatorGroupSizeDefineGlsl =
	std::string("#define VSM_PAGE_ALLOC_GROUP_SIZE ") + std::to_string(KVsmPageAllocatorGroupSize) + "\n";

/// @brief `#define VSM_PAGE_PACK_GROUP_SIZE <1024>` — the pack kernel's group size macro.
inline const std::string KVsmPagePackGroupSizeDefineGlsl =
	std::string("#define VSM_PAGE_PACK_GROUP_SIZE ") + std::to_string(KVsmPagePackGroupSize) + "\n";

/// @brief The parts of the group-size fragment: the two macros, in the order they must be emitted.
inline const auto KVsmPageAllocatorDefinesFragmentParts =
	VsmJoinParts(VsmSourceParts(KVsmPageAllocatorGroupSizeDefineGlsl),
		VsmSourceParts(KVsmPagePackGroupSizeDefineGlsl));

/// @brief THE description of the group-size fragment
///        (`VirtualShadowMap.PageAllocator.GroupSizeDefines`).
inline const FShaderProgramDesc KVsmPageAllocatorDefinesFragmentDesc = {
	"VirtualShadowMap.PageAllocator.GroupSizeDefines",
	EShaderStageType::Compute,
	KVsmPageAllocatorDefinesFragmentParts,
};

/// @brief The two macros, through the FRAGMENT assembler (no `#version`: the consumer's Preamble owns it).
inline const std::string KVsmPageAllocatorDefineGlsl =
	AssembleShaderFragment(KVsmPageAllocatorDefinesFragmentDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc composition of the two macros (oracle of `B2.H7`).
[[nodiscard]] inline std::string VsmBuildPageAllocatorDefineGlslLegacy()
{
	return std::string("#define VSM_PAGE_ALLOC_GROUP_SIZE ")
		+ std::to_string(KVsmPageAllocatorGroupSize) + "\n"
		+ "#define VSM_PAGE_PACK_GROUP_SIZE " + std::to_string(KVsmPagePackGroupSize) + "\n";
}

/// @brief The compute workgroup-size declaration, naming one of the two macros.
[[nodiscard]] inline std::string VsmMakePageAllocatorLayoutGlsl(const char* GroupSizeMacro)
{
	return std::string("layout(local_size_x = ") + GroupSizeMacro
		+ ", local_size_y = 1, local_size_z = 1) in;\n";
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The shared prelude: constants, push-constant block, the seven SSBOs and the ported helpers
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The constants, the push-constant block, the seven storage buffers and every ported helper.
///
/// It contains NO `#version` line (the accessor strings below prepend it) and NO `main`.
#include "Shaders/KVsmPageAllocatorBodyGlsl.glsl.h"

// The numbered constants above are `std::to_string` of this header's C++ constants, and `KVsmPageRasterPackingGlsl`
// is itself a runtime string, so the prelude's composition stays here (plan §1.4); the push-constant block, the
// seven storage buffers and every ported helper are the pure `.glsl` included above. Byte-identical output.
//
// THE LAST `find` OF THIS PLUGIN WAS HERE. The EIGHT `//@MAHO_UBO_BLOCK@` markers of
// `KVsmPageAllocatorBodyGlsl.glsl` used to be spliced by searching the assembled string for each one in turn;
// they are now the `BlockDeclaration` ELEMENTS of the fragment below, in file order: the 32 B push constant
// first (it sits at the top of the prelude) and then the allocator's seven Set 0 storage slots 12..18. All
// five kernels include this one string, so the five pipelines are built from one set of declarations, cannot
// declare different slots for the same buffer, and nothing searches any text at assembly time.

/// @brief The prelude's generated HEAD: the provenance banner, the eight numbered constants, the ABI.
///
/// It is ONE part because it is ONE generated text: every line after the banner is a `std::to_string` of a
/// constant this header owns, and the `PagesToRaster` ABI enters as its own generated string. What follows it
/// (the eight declarations) is where positions matter, and those are parts.
inline const std::string KVsmPageAllocatorPreludeSourceGlsl =
	std::string("// ── M4-B: the GPU physical-page allocator's shared prelude ─────────────────────────────\n")
	+ "const int  VSM_INDEX_NONE = -1;\n"
	+ "const uint VSM_PAGE_LIST_LRU       = " + std::to_string(KVsmPageListLru) + "u;\n"
	+ "const uint VSM_PAGE_LIST_AVAILABLE = " + std::to_string(KVsmPageListAvailable) + "u;\n"
	+ "const uint VSM_PAGE_LIST_EMPTY     = " + std::to_string(KVsmPageListEmpty) + "u;\n"
	+ "const uint VSM_PAGE_LIST_REQUESTED = " + std::to_string(KVsmPageListRequested) + "u;\n"
	+ "const uint VSM_PAGE_LIST_COUNT     = " + std::to_string(KVsmPageListCount) + "u;\n"
	+ "const uint VSM_PAGE_META_WORDS     = " + std::to_string(KVsmPhysicalPageMetaWords) + "u;\n"
	+ "const uint VSM_PAGE_TABLE_ENTRIES_PER_VSM = " + std::to_string(KVsmPageTableEntriesPerVsm) + "u;\n"
	// The `PagesToRaster` word is NOT restated here. Its constants, its decoded struct and both of its codecs
	// are the generated GLSL of the ONE header that owns that ABI
	// (`Public/VirtualShadowMap/VsmPageRasterPacking.h`), concatenated verbatim: the kernel's encoder and the
	// host's `VsmEncodePageToRaster` are therefore the same text, not two derivations that happen to agree.
	+ KVsmPageRasterPackingGlsl;

/// @brief The parts of the shared-prelude fragment: `[generated head][body head][push][slice]...[tail]`.
///
/// `VsmMarkedParts` converts the body's EIGHT markers into `BlockDeclaration` elements ONCE, when this static
/// table is built, so the declarations are spliced by POSITION — the property the eight `find` calls used to
/// provide by searching for a marker that could be missing, duplicated or out of order.
inline const auto KVsmPageAllocatorPreludeFragmentParts = VsmJoinParts(
	VsmSourceParts(KVsmPageAllocatorPreludeSourceGlsl),
	VsmMarkedParts(KVsmPageAllocatorBodyGlsl, KVsmPageAllocatorBodyBlocks));

/// @brief THE description of the allocator's shared prelude
///        (`VirtualShadowMap.PageAllocator.Prelude`).
inline const FShaderProgramDesc KVsmPageAllocatorPreludeFragmentDesc = {
	"VirtualShadowMap.PageAllocator.Prelude",
	EShaderStageType::Compute,
	KVsmPageAllocatorPreludeFragmentParts,
};

/// @brief The shared prelude of all five allocator kernels, through the FRAGMENT assembler.
inline const std::string KVsmPageAllocatorGlsl =
	AssembleShaderFragment(KVsmPageAllocatorPreludeFragmentDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc composition of the shared prelude (oracle of `B2.H8`).
///
/// It keeps the `find`-based splice (`VsmWithBlocks`) and the original `+` chain on purpose: the Sandbox
/// compares the two PATHS, so the oracle has to be the code the desc replaced rather than a second spelling of
/// the desc's own parts.
[[nodiscard]] inline std::string VsmBuildPageAllocatorGlslLegacy()
{
	return VsmWithBlocks(
		std::string("// ── M4-B: the GPU physical-page allocator's shared prelude ─────────────────────────────\n")
		+ "const int  VSM_INDEX_NONE = -1;\n"
		+ "const uint VSM_PAGE_LIST_LRU       = " + std::to_string(KVsmPageListLru) + "u;\n"
		+ "const uint VSM_PAGE_LIST_AVAILABLE = " + std::to_string(KVsmPageListAvailable) + "u;\n"
		+ "const uint VSM_PAGE_LIST_EMPTY     = " + std::to_string(KVsmPageListEmpty) + "u;\n"
		+ "const uint VSM_PAGE_LIST_REQUESTED = " + std::to_string(KVsmPageListRequested) + "u;\n"
		+ "const uint VSM_PAGE_LIST_COUNT     = " + std::to_string(KVsmPageListCount) + "u;\n"
		+ "const uint VSM_PAGE_META_WORDS     = " + std::to_string(KVsmPhysicalPageMetaWords) + "u;\n"
		+ "const uint VSM_PAGE_TABLE_ENTRIES_PER_VSM = "
			+ std::to_string(KVsmPageTableEntriesPerVsm) + "u;\n"
		+ KVsmPageRasterPackingGlsl
		+ KVsmPageAllocatorBodyGlsl,
		KVsmPageAllocatorBodyBlocks);
}

// The marker count of the shared prelude: EIGHT, the 32 B push constant plus the allocator's seven storage
// slots. All five kernels below include this one string, so a lost or duplicated marker would misalign the
// declarations for every dispatch of the stage -- it fails this build instead.
static_assert(VsmCountBlockMarkers(KVsmPageAllocatorBodyGlsl) == KVsmPageAllocatorBodyBlocks.size(),
	"`KVsmPageAllocatorBodyGlsl.glsl` keeps exactly one '//@MAHO_UBO_BLOCK@' marker per declaration: the "
	"32 B push constant plus the seven storage buffers of the allocator's slot table (bindings 12..18)");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) Kernel 1 — clear the page table and reset the four list counters
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `ClearPageTableCS` (`...PhysicalPageManagement.usf:574-579`) + `InitPageRectBounds`'s counters
///        (`:134-143`), dispatched once per frame BEFORE anything writes the page table.
///
/// UE clears a mip-chained 2D texture through `FPerPageDispatchSetup` because its page table's layout is the
/// per-VSM 128x192 texel block (`...PageAccessCommon.ush:124-144`); Maho's page table is one flat `uint32[]`
/// in the SAME entry order (`VsmCalcPageTableIndex`), so the same clear is one store per entry with no
/// layout walk. What must not change is the ORDER: the clear runs before the cross-frame pass, exactly as
/// `BuildPageAllocations` clears at `...VirtualShadowMapArray.cpp:2328-2337` and updates at `:2339-2392`.
#include "Shaders/KVsmPageAllocatorClearBodyGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Kernel 2 — the cross-frame match
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `UpdatePhysicalPages` (`...PhysicalPageManagement.usf:226-415`): one thread per physical page.
///
/// The question it answers is the whole point of keeping 24 bytes per page across frames: "the page in pool
/// slot `i` says it holds virtual page `(VsmId, Mip, PageXY)` — did THIS frame's request flags ask for that
/// page again?" If yes the page is REUSED (its page-table entry is rewritten, it is pushed to `REQUESTED`,
/// it is queued for raster), and if no it is released to `EMPTY` so it can back some other page later.
///
/// Two deliberate differences from UE, both of them because this stage has no page-age tolerance (O11) and
/// no per-light `bUnreferenced` flag (O11/O3):
///
///   1. The LRU slot index IS the physical page index. UE permutes it through last frame's `REQUESTED`
///      order (`:243-252`) so the LRU ordering survives a frame; with every page either requested or
///      invalidated there is no cached-but-unrequested page to preserve an order for, so the permutation
///      would reorder an empty set. `PackAvailablePages` is unchanged and still compacts the holes.
///   2. `LastRequestedSceneFrameNumber` is written but not read: it is the field O11 will test, and writing
///      it now is what makes turning O11 on a one-line predicate instead of a data-layout change.
///
/// The cross-frame WITNESS: a retained mapping must also be corroborated by the PREVIOUS page table — the
/// entry that page's metadata names must still decode to this same physical page. Without that check a
/// stale metadata record (a host that reused a buffer, a first frame whose metadata was not zeroed) would
/// resurrect a mapping the page table never had, and the sampler would read another page's depth: the
/// failure mode is a plausible-looking wrong shadow, which is the one thing this mechanism may never
/// produce. A mapping that cannot be corroborated is dropped and the page goes back on the free list.
#include "Shaders/KVsmPageAllocatorUpdateBodyGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) Kernel 3 — the prefix-sum compaction
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `PackAvailablePages` (`...PhysicalPageManagement.usf:616-658`): ONE group of 1024 threads.
///
/// The LRU list this frame is the pool with holes (`INDEX_NONE`) where pages left it, so the compaction is
/// an exclusive prefix sum of "is this slot a live page", and each live page lands at
/// `TotalCount + its-exclusive-prefix` in the `AVAILABLE` list. `TotalCount` accumulates the per-iteration
/// group sum, which is why the loop must be uniform and the workspace must be re-read only after a barrier.
///
/// The compaction is what makes the append pass order-preserving: `AVAILABLE` is the live pages in LRU
/// order, and the invalidated pages are appended to its TAIL afterwards, so the allocation that pops the
/// tail reuses the most recently invalidated page first (`:36-37`).
#include "Shaders/KVsmPageAllocatorPackBodyGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) Kernel 4 — append one list to another (copy pass + counts pass)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `AppendPhysicalPageLists` (`...PhysicalPageManagement.usf:667-735`), recorded FOUR times a frame:
///        `EMPTY -> AVAILABLE` (copy, counts) after the pack and `AVAILABLE -> REQUESTED` (copy, counts)
///        after the allocations.
///
/// Why two passes instead of one: the copy pass reads both counts and writes items only, the counts pass
/// (single group, thread 0) writes both counts only. That split is what lets the copy pass run wide without
/// a barrier between "read the counts" and "write the counts", and it is UE's own structure
/// (`...VirtualShadowMapArray.cpp:1706-1729`).
///
/// `CopyCount = max(0, min(InputCount, MaxPhysicalPages - OutputCount))` (`:679`) is the overflow clamp: a
/// full output list silently drops the surplus rather than overrunning, and the final
/// `AVAILABLE -> REQUESTED` append is what re-establishes the `REQUESTED == MaxPhysicalPages` invariant
/// that makes the next frame's LRU input complete (`:690-706`).
#include "Shaders/KVsmPageAllocatorAppendBodyGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) Kernel 5 — allocate the un-mapped request pages
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `AllocateNewPageMappings` (`...PhysicalPageManagement.usf:417-477`): every request page that the
///        cross-frame pass did not already map pops a free page and becomes resident.
///
/// The three steps that matter, in this order:
///   1. **pop `AVAILABLE`** — the tail, i.e. the page invalidated most recently (`:429`). `VSM_INDEX_NONE`
///      means the pool is dry: the page keeps a zero page-table entry, which the sampler already answers as
///      "lit", and UE's own behaviour here is deliberately the same ("we end up here if we're out of
///      physical pages ... some parts get no physical backing provided", `:468-474`).
///   2. **unmap the recycled page's previous owner first** (`:439-449`) — a physical page keeps its bytes, so
///      a page handed out again must not still be named by another virtual page's entry.
///   3. **encode and publish** — `ShadowEncodePageTable(address, true)` into the page table, the 24-byte
///      metadata record, and one `PagesToRaster` entry for M4-C.
///
/// @note The dispatch is one thread per page-table entry (`ceil(PageTableEntries / 256)` groups), not UE's
///       per-page bin dispatcher (`...VirtualShadowMapArray.cpp:1116-1258`). That dispatcher exists to avoid
///       starting threads for mip levels a virtual shadow map cannot reach (O10 in the plan); the WORK each
///       thread does is identical, and the inverse index decode below is how a flat thread finds its
///       `(VsmId, Mip, PageAddress)` without the bin ids. Entries belonging to unused virtual shadow maps
///       read a zero request flag and return immediately.
#include "Shaders/KVsmPageAllocatorAllocateBodyGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8) The five complete sources — ONE `FShaderProgramDesc` each, walked by the renderer's ONE assembler
//    `#version` + the group-size defines -> the workgroup-size declaration -> the shared core -> this
//    allocator's prelude -> the kernel body.
//    The workgroup declaration precedes every other global declaration on purpose: a compute shader's
//    `local_size_*` is a property of the entry point's input, and putting it first removes any dependence
//    on how permissive the GLSL front end is about a later position.
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The `Preamble` of all five kernels: `#version` FIRST, then the two generated group-size defines.
///
/// The defines belong to the `Preamble` part (that IS the part's responsibility: the version line plus the
/// stage's own prologue defines), so no body and no later `SourceText` can push a `#define` above the
/// directive -- the exact failure `PreambleVersionNotFirstLine` names.
inline const std::string KVsmPageAllocatorPreambleGlsl =
	std::string(KVsmVersionLine) + KVsmPageAllocatorDefineGlsl;

/// @brief The four dispatches that run 256 threads per group (`VSM_PAGE_ALLOC_GROUP_SIZE`).
inline const std::string KVsmPageAllocatorAllocLayoutGlsl =
	VsmMakePageAllocatorLayoutGlsl("VSM_PAGE_ALLOC_GROUP_SIZE");

/// @brief The single pack dispatch (`VSM_PAGE_PACK_GROUP_SIZE`, 1024 threads).
inline const std::string KVsmPageAllocatorPackLayoutGlsl =
	VsmMakePageAllocatorLayoutGlsl("VSM_PAGE_PACK_GROUP_SIZE");

/// @brief The parts ALL FIVE kernels share: `[Preamble][workgroup line][core][prelude]`, 256-thread form.
///
/// Writing the shared prefix ONCE is the point of the desc: the five kernels can no longer declare the
/// seven storage slots in five different orders, and the core is spliced exactly ONCE per program (a
/// second copy is refused by identity, never by parsing the text).
inline const auto KVsmPageAllocatorAllocPrefixParts = VsmJoinParts(
	VsmPreambleParts(KVsmPageAllocatorPreambleGlsl), VsmSourceParts(KVsmPageAllocatorAllocLayoutGlsl),
	VsmSourceParts(KVsmCoreGlsl), VsmSourceParts(KVsmPageAllocatorGlsl));

/// @overload
inline const auto KVsmPageAllocatorPackPrefixParts = VsmJoinParts(
	VsmPreambleParts(KVsmPageAllocatorPreambleGlsl), VsmSourceParts(KVsmPageAllocatorPackLayoutGlsl),
	VsmSourceParts(KVsmCoreGlsl), VsmSourceParts(KVsmPageAllocatorGlsl));

/// @brief `VsmClearPageTable` — clear the page table, reset the four counters and the raster cursor.
inline const auto KVsmPageAllocatorClearProgramParts =
	VsmJoinParts(KVsmPageAllocatorAllocPrefixParts, VsmSourceParts(KVsmPageAllocatorClearBodyGlsl));
inline const FShaderProgramDesc KVsmPageAllocatorClearProgramDesc = {
	"VirtualShadowMap.PageAllocator.Clear",
	EShaderStageType::Compute,
	KVsmPageAllocatorClearProgramParts,
};
inline const std::string KVsmPageAllocatorClearGlsl =
	AssembleShaderProgram(KVsmPageAllocatorClearProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the clear kernel (oracle of `B2.F4`).
[[nodiscard]] inline std::string VsmBuildPageAllocatorClearGlslLegacy()
{
	return std::string(KVsmVersionLine) + KVsmPageAllocatorDefineGlsl
		+ VsmMakePageAllocatorLayoutGlsl("VSM_PAGE_ALLOC_GROUP_SIZE")
		+ KVsmCoreGlsl + KVsmPageAllocatorGlsl + KVsmPageAllocatorClearBodyGlsl;
}

/// @brief `VsmUpdatePhysicalPages` — the cross-frame reuse / invalidation pass.
inline const auto KVsmPageAllocatorUpdateProgramParts =
	VsmJoinParts(KVsmPageAllocatorAllocPrefixParts, VsmSourceParts(KVsmPageAllocatorUpdateBodyGlsl));
inline const FShaderProgramDesc KVsmPageAllocatorUpdateProgramDesc = {
	"VirtualShadowMap.PageAllocator.Update",
	EShaderStageType::Compute,
	KVsmPageAllocatorUpdateProgramParts,
};
inline const std::string KVsmPageAllocatorUpdateGlsl =
	AssembleShaderProgram(KVsmPageAllocatorUpdateProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the update kernel (oracle of `B2.F5`).
[[nodiscard]] inline std::string VsmBuildPageAllocatorUpdateGlslLegacy()
{
	return std::string(KVsmVersionLine) + KVsmPageAllocatorDefineGlsl
		+ VsmMakePageAllocatorLayoutGlsl("VSM_PAGE_ALLOC_GROUP_SIZE")
		+ KVsmCoreGlsl + KVsmPageAllocatorGlsl + KVsmPageAllocatorUpdateBodyGlsl;
}

/// @brief `VsmPackAvailablePages` — the single-group prefix-sum compaction (the 1024-thread prefix).
inline const auto KVsmPageAllocatorPackProgramParts =
	VsmJoinParts(KVsmPageAllocatorPackPrefixParts, VsmSourceParts(KVsmPageAllocatorPackBodyGlsl));
inline const FShaderProgramDesc KVsmPageAllocatorPackProgramDesc = {
	"VirtualShadowMap.PageAllocator.Pack",
	EShaderStageType::Compute,
	KVsmPageAllocatorPackProgramParts,
};
inline const std::string KVsmPageAllocatorPackGlsl =
	AssembleShaderProgram(KVsmPageAllocatorPackProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the pack kernel (oracle of `B2.F6`).
[[nodiscard]] inline std::string VsmBuildPageAllocatorPackGlslLegacy()
{
	return std::string(KVsmVersionLine) + KVsmPageAllocatorDefineGlsl
		+ VsmMakePageAllocatorLayoutGlsl("VSM_PAGE_PACK_GROUP_SIZE")
		+ KVsmCoreGlsl + KVsmPageAllocatorGlsl + KVsmPageAllocatorPackBodyGlsl;
}

/// @brief `VsmAppendPhysicalPageLists` — the two-pass list concatenation (four dispatches a frame).
inline const auto KVsmPageAllocatorAppendProgramParts =
	VsmJoinParts(KVsmPageAllocatorAllocPrefixParts, VsmSourceParts(KVsmPageAllocatorAppendBodyGlsl));
inline const FShaderProgramDesc KVsmPageAllocatorAppendProgramDesc = {
	"VirtualShadowMap.PageAllocator.Append",
	EShaderStageType::Compute,
	KVsmPageAllocatorAppendProgramParts,
};
inline const std::string KVsmPageAllocatorAppendGlsl =
	AssembleShaderProgram(KVsmPageAllocatorAppendProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the append kernel (oracle of `B2.F7`).
[[nodiscard]] inline std::string VsmBuildPageAllocatorAppendGlslLegacy()
{
	return std::string(KVsmVersionLine) + KVsmPageAllocatorDefineGlsl
		+ VsmMakePageAllocatorLayoutGlsl("VSM_PAGE_ALLOC_GROUP_SIZE")
		+ KVsmCoreGlsl + KVsmPageAllocatorGlsl + KVsmPageAllocatorAppendBodyGlsl;
}

/// @brief `VsmAllocateNewPageMappings` — the free-page pop and the page-table / metadata publish.
inline const auto KVsmPageAllocatorAllocateProgramParts =
	VsmJoinParts(KVsmPageAllocatorAllocPrefixParts, VsmSourceParts(KVsmPageAllocatorAllocateBodyGlsl));
inline const FShaderProgramDesc KVsmPageAllocatorAllocateProgramDesc = {
	"VirtualShadowMap.PageAllocator.Allocate",
	EShaderStageType::Compute,
	KVsmPageAllocatorAllocateProgramParts,
};
inline const std::string KVsmPageAllocatorAllocateGlsl =
	AssembleShaderProgram(KVsmPageAllocatorAllocateProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the allocate kernel (oracle of `B2.F8`).
[[nodiscard]] inline std::string VsmBuildPageAllocatorAllocateGlslLegacy()
{
	return std::string(KVsmVersionLine) + KVsmPageAllocatorDefineGlsl
		+ VsmMakePageAllocatorLayoutGlsl("VSM_PAGE_ALLOC_GROUP_SIZE")
		+ KVsmCoreGlsl + KVsmPageAllocatorGlsl + KVsmPageAllocatorAllocateBodyGlsl;
}

// Every one of the five bodies is a FRAGMENT: its program's `Preamble` part carries the ONE `#version`, and
// the two `#define`s that follow it are the preamble's own text (never a body's).
static_assert(CountVersionDirectives(KVsmPageAllocatorClearBodyGlsl) == 0u
		&& CountVersionDirectives(KVsmPageAllocatorUpdateBodyGlsl) == 0u
		&& CountVersionDirectives(KVsmPageAllocatorPackBodyGlsl) == 0u
		&& CountVersionDirectives(KVsmPageAllocatorAppendBodyGlsl) == 0u
		&& CountVersionDirectives(KVsmPageAllocatorAllocateBodyGlsl) == 0u,
	"the five allocator kernels are bodies: `KVsmPageAllocatorPreambleGlsl` is the only carrier of "
	"`#version` (first line) and of the two group-size `#define`s");
static_assert(CountVersionDirectives(KVsmPageAllocatorBodyGlsl) == 0u,
	"`KVsmPageAllocatorBodyGlsl.glsl` is the SHARED PRELUDE (constants, the push constant, the seven "
	"storage buffers, the ported helpers): a `#version` here would put a second directive in all five "
	"kernels at once");

} // namespace Maho