/// @file
/// @brief The generated GPU parameter blocks of the SIX PRIVATE VSM kernels, their splice lists, and the
///        compile-time proof that every slot / byte count the C++ mirrors assert is the one the shader
///        declares.
///
/// WHAT THIS HEADER OWNS
///   Twelve `.block` files under `Private/Shaders/Blocks/` are the single source of every GPU parameter
///   block this plugin's private kernels declare:
///
///     Push constants (1)            Uniform blocks (2)             Set 0 storage buffers (9)
///     ----------------------------  -----------------------------  ------------------------------------
///     VsmPageAllocPush.block        VsmPageMarkParams.block        VsmMarkProjectionTable.block  (12)
///                                   VsmPageWorkParams.block        VsmMarkRequestFlags.block     (13)
///                                                                  VsmPageLists.block            (12)
///                                                                  VsmPageMeta.block             (13)
///                                                                  VsmPageTableOut.block         (14)
///                                                                  VsmPageTablePrev.block        (15)
///                                                                  VsmRequestFlags.block         (16)
///                                                                  VsmPagesToRaster.block        (17)
///                                                                  VsmRasterCount.block          (18)
///
///   The seven PUBLIC blocks (`VsmMarkingParams`, `VsmPageFlags`, `VsmReceiverMasks`,
///   `VsmProjectionBuffer`, `VsmPageTable`, `VsmSmrtParams`, `VsmRasterPush`) are included and spliced by
///   `Public/VirtualShadowMap/VsmShaders.h`, because the public sources declare them and a consumer
///   (`GPUDriven`) compiles `KVsmSamplingGlsl`. The splitting rule is "the header that owns the source
///   owns the include": a public `.glsl` must not depend on a private include path.
///
/// WHY THE LISTS ARE ORDERED
///   A bare `//@MAHO_UBO_BLOCK@` marker is consumed IN FILE ORDER, so the Nth marker of a kernel receives
///   the Nth entry. `VsmSpliceBlockMarkers` (VsmShaders.h) does the substitution; the `static_assert`s
///   below pin each literal's marker count, so a declaration deleted without its marker -- or a marker
///   duplicated -- is a BUILD failure instead of a silently mis-spliced source.
///
/// WHY SEVEN FILES FOR THE ALLOCATOR'S SEVEN SLOTS
///   A `.block` bakes its `binding`, and the allocator's slot table (12..18) is the ABI all five of its
///   kernels share. One file per declaration is what lets `VsmPageAllocatorShaders.h` splice the same seven
///   texts into the one prelude every kernel includes, with the slot written once per buffer.
#pragma once

#include <VirtualShadowMap/VsmShaders.h>

#include <array>
#include <cstdint>
#include <string_view>

namespace Maho
{

// The generated halves. No `#include` inside them by design, so this header owns `<cstdint>` and the
// namespace -- exactly like the `Shaders/*.glsl.h` literals.
#include "VsmPageAllocPush.generated.h"
#include "VsmPageMarkParams.generated.h"
#include "VsmPageWorkParams.generated.h"
#include "VsmMarkProjectionTable.generated.h"
#include "VsmMarkRequestFlags.generated.h"
#include "VsmPageLists.generated.h"
#include "VsmPageMeta.generated.h"
#include "VsmPageTableOut.generated.h"
#include "VsmPageTablePrev.generated.h"
#include "VsmRequestFlags.generated.h"
#include "VsmPagesToRaster.generated.h"
#include "VsmRasterCount.generated.h"

// ── The per-source marker manifests ─────────────────────────────────────────────────────────────

/// @brief The blocks `KVsmMarkPagesFromPixelsBodyGlsl.glsl` declares, in marker order.
///
/// The 192 B per-dispatch uniform, then the projection table (`binding 12`, slot 0) and the request-flag
/// output (`binding 13`, slot 1) -- the order the hand-written declarations sat in.
inline constexpr std::array<std::string_view, 3> KVsmMarkPagesFromPixelsBodyBlocks = {{
	KVsmPageMarkParamsBlockGlsl,
	KVsmMarkProjectionTableBlockGlsl,
	KVsmMarkRequestFlagsBlockGlsl,
}};

/// @brief The blocks `KVsmBuildPageWorkItemsKernelGlsl.glsl` declares, in marker order.
///
/// ONE: the 16 B `MaxPages` block at `binding 0`. The build kernel's seven storage buffers are NOT in this
/// list -- `VsmGpuPageWorkItemsShaders.h` generates them from `KStorageBufferBindingBase + slot`, because
/// that pass's whole slot table is derived from the group base rather than from a literal.
inline constexpr std::array<std::string_view, 1> KVsmBuildPageWorkItemsKernelBlocks = {{
	KVsmPageWorkParamsBlockGlsl,
}};

/// @brief The blocks `KVsmPageAllocatorBodyGlsl.glsl` declares, in marker order.
///
/// EIGHT: the 32 B push constant first (it sits at the top of the prelude, above the storage run), then the
/// allocator's seven Set 0 storage slots 0..6 = bindings 12..18. All five kernels of this stage include the
/// same prelude, so this one list is spliced once and the seven slots are identical for every dispatch.
inline constexpr std::array<std::string_view, 8> KVsmPageAllocatorBodyBlocks = {{
	KVsmPageAllocPushBlockGlsl,
	KVsmPageListsBlockGlsl,
	KVsmPageMetaBlockGlsl,
	KVsmPageTableOutBlockGlsl,
	KVsmPageTablePrevBlockGlsl,
	KVsmRequestFlagsBlockGlsl,
	KVsmPagesToRasterBlockGlsl,
	KVsmRasterCountBlockGlsl,
}};

// ── The marker-count proofs ──────────────────────────────────────────────────────────────────────
//
// They live NEXT TO the include of each literal, not here: a marker count is a property of one embedded
// `.glsl`, and `Private/VsmShaderBlocks.h` is included BEFORE those literals (so `VsmCountBlockMarkers`
// is available to them). The three asserts are at the end of `VsmGpuPageMarkerShaders.h`,
// `VsmGpuPageWorkItemsShaders.h` and `VsmGpuPageAllocatorShaders.h`, exactly like
// `GPUDrivenVgClosedLoop.cpp` / `GPUDrivenMegaLights.cpp` pin the bodies they assemble.

// ── The numbers the C++ mirrors depend on ───────────────────────────────────────────────────────

static_assert(KVsmPageMarkParamsBlockBytes == 192u,
	"`VsmPageMarkParams` must stay 192 B (`mat4 + mat4 + vec4 + vec4 + vec4 + uvec4`), like "
	"`FVsmPageMarkerUniforms` in `VsmGpuPageMarker.cpp`");
static_assert(KVsmPageWorkParamsBlockBytes == 16u,
	"`VsmPageWorkParams` must stay 16 B (one `uvec4`), like `FVsmPageWorkItemUniforms`");
static_assert(KVsmPageAllocPushBlockBytes == 32u,
	"the allocator's push constant must stay 32 B (two `uvec4` rows): it IS the `VkPushConstantRange::size` "
	"every one of the five allocator pipelines is created with");

// The two projection declarations must lay the SAME record out: the marker's table (`binding 12`) and the
// S3 kernel's (`binding 14`) are bound over different buffers but must stride identically, or one of the two
// kernels reads a neighbour view's `Meta` and marks the wrong pages.
static_assert(KVsmMarkProjectionTableStructBytes_Projections == KVsmProjectionStructBytes
		&& KVsmMarkProjectionTableStride_Projections == KVsmProjectionStructBytes,
	"`VsmMarkProjectionTable.block` and `VsmProjectionBuffer.block` must derive the identical 176 B "
	"`VsmProjection` record -- both declarations are spliced into kernels that address the same table layout");

// The seven storage slots are `KStorageBufferBindingBase + 0 .. 6` (`IRHI.h` fixes the group at 12..19), and
// each generated `binding` is the number its `BindStorageBuffer(slot, ...)` call feeds. A block whose slot
// moved would bind one pass's buffer over another's with zero validation errors.
static_assert(KVsmPageListsBinding == KStorageBufferBindingBase + 0u
		&& KVsmPageMetaBinding == KStorageBufferBindingBase + 1u
		&& KVsmPageTableOutBinding == KStorageBufferBindingBase + 2u
		&& KVsmPageTablePrevBinding == KStorageBufferBindingBase + 3u
		&& KVsmRequestFlagsBinding == KStorageBufferBindingBase + 4u
		&& KVsmPagesToRasterBinding == KStorageBufferBindingBase + 5u
		&& KVsmRasterCountBinding == KStorageBufferBindingBase + 6u,
	"the allocator's seven storage blocks are the CONTIGUOUS Set 0 run 12..18 (`KStorageBufferBindingBase "
	"+ 0 .. + 6`) that every one of its five pipelines declares with `StorageBufferBindingCount = 7`");
static_assert(KVsmMarkProjectionTableBinding == KStorageBufferBindingBase + 0u
		&& KVsmMarkRequestFlagsBinding == KStorageBufferBindingBase + 1u,
	"the per-pixel marker declares its two storage tables as slots 0 / 1 (`binding 12` / `13`)");
static_assert(KVsmPageMarkParamsSet == 0u && KVsmPageWorkParamsSet == 0u
		&& KVsmMarkProjectionTableSet == 0u && KVsmMarkRequestFlagsSet == 0u
		&& KVsmPageListsSet == 0u && KVsmPageMetaSet == 0u && KVsmPageTableOutSet == 0u
		&& KVsmPageTablePrevSet == 0u && KVsmRequestFlagsSet == 0u
		&& KVsmPagesToRasterSet == 0u && KVsmRasterCountSet == 0u,
	"every block of this plugin is descriptor Set 0: the mechanism declares no second set");

} // namespace Maho