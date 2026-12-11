/// @file
/// @brief M4-C of the GPU virtual-shadow-map chain: the **page -> work item** half — the 16-groups-per-page
///        tile ladder, the GPU-accumulated 1D indirect dispatch arguments, the per-page draw command and the
///        per-page clip matrix the instanced page raster reads by `gl_InstanceIndex`.
///
/// Position in the chain (`docs/MAHO_M4_VSM_GPU_PIPELINE_EXECUTION_PLAN.md` §0):
/// ```
///   M4-A  pixel/froxel page marking  -> PageRequestFlags
///   M4-B  GPU four-list allocator    -> PageTable + PagesToRaster + RasterCount
///   M4-C  THIS FILE                  -> DispatchArgs + DrawCommands + PageClip
///   (page raster / page init kernels consume them, with no CPU readback anywhere)
/// ```
/// Why a page needs a work-item decomposition at all: a page is `128 x 128` texels, a thread group is
/// `16 x 16` threads and every thread owns a `2 x 2` texel block, so ONE page is exactly `4 x 4 = 16` thread
/// groups (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:749-768`).
/// That number is what makes the page's work load expressible as a single 1D indirect dispatch whose group
/// count the GPU itself accumulates — `args[0] += 16` per page (`:773-779`) — instead of a dispatch size the
/// CPU would have to learn by reading `RasterCount` back.
///
/// What this unit owns and what it deliberately does NOT:
///   - it OWNS the tile ladder constants, the reserved `CasterRangePerPage` record (the O6 hook), the
///     GPU-side build pass and the per-page clip / draw-command emission;
///   - it does NOT own the `PagesToRaster` word ABI: that word is written by M4-B and read here, so it lives
///     in the header both stages share, `Public/VirtualShadowMap/VsmPageRasterPacking.h`;
///   - it does NOT own the physical pool, the page table or the raster pass: those belong to
///     `FVirtualShadowMapModule`, which is the file the integration step wires (this unit never includes or
///     edits it, and it takes every buffer from its descriptor).
///
/// Every constant below is derived from ONE of three sources, never typed twice:
///   - UE 5.6 `VirtualShadowMapPhysicalPageManagement.usf:749-768` (the tile ladder), or
///   - this plugin's own frozen S1 constants (`VsmTypes.h`: `KVsmPageSize`, `KVsmLog2PageSize`,
///     `KVsmLevel0DimPagesXY`, `KVsmMaxMipLevels`, `KVsmMaxVsmCountDefault`), or
///   - the shared `PagesToRaster` ABI header (`VsmPageRasterPacking.h`), for everything about that word.
/// The `static_assert`s at the bottom of each section are what turns "these two spellings agree" from a
/// comment into a build error.
#pragma once

#include <VirtualShadowMap/VsmPageRasterPacking.h>
#include <VirtualShadowMap/VsmTypes.h>

#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace Maho
{

/// @brief The render service is named by REFERENCE only (`Initialize` compiles the build kernel through it),
///        so the private header forward-declares it instead of dragging `<Render/IRender.h>` into every
///        translation unit that will include this one during the integration step.
class IRenderService;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The tile ladder — ONE page is 16 thread groups (UE `:749-768`, restated from Maho's S1 numbers)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `LOG2_TILE_THREAD_GROUP_SIZE_XY` (`4`): a tile's thread group is `16 x 16` threads.
///
/// `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:750`.
inline constexpr std::uint32_t KVsmLog2TileThreadGroupSizeXY = 4;

/// @brief `TILE_THREAD_GROUP_SIZE_XY` (`16`): thread-group edge of one tile (`:751`).
inline constexpr std::uint32_t KVsmTileThreadGroupSizeXY = 1u << KVsmLog2TileThreadGroupSizeXY;

/// @brief `LOG2_TILE_SIZE_XY` (`5`): each thread takes a `2 x 2` texel block, so a tile is `2 x` the group
///        edge — `32` texels (`:753-754`). This is why the page is covered by `128 / 32 = 4` tiles per axis
///        and not by `128 / 16 = 8`.
inline constexpr std::uint32_t KVsmLog2TileSizeXY = KVsmLog2TileThreadGroupSizeXY + 1u;

/// @brief `TILE_SIZE_XY` (`32`): texels along one edge of a tile.
inline constexpr std::uint32_t KVsmTileSizeXY = 1u << KVsmLog2TileSizeXY;

/// @brief `LOG2_TILES_PER_PAGE_XY` (`2`): tiles per axis to cover a page (`:761`).
inline constexpr std::uint32_t KVsmLog2TilesPerPageXY = KVsmLog2PageSize - KVsmLog2TileSizeXY;

/// @brief `TILES_PER_PAGE_XY` (`4`): tiles per axis to cover a page.
inline constexpr std::uint32_t KVsmTilesPerPageXY = 1u << KVsmLog2TilesPerPageXY;

/// @brief `TILES_PER_PAGE_XY_MASK` (`3`): the intra-row tile index mask (`:767`).
inline constexpr std::uint32_t KVsmTilesPerPageXYMask = KVsmTilesPerPageXY - 1u;

/// @brief `LOG2_TILES_PER_PAGE_1D` (`4`): `2 * LOG2_TILES_PER_PAGE_XY` (`:763`).
inline constexpr std::uint32_t KVsmLog2TilesPerPage1D = 2u * KVsmLog2TilesPerPageXY;

/// @brief `TILES_PER_PAGE_1D` (**16**): thread groups launched per page — the frozen §1.2 constant.
///
/// `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:765`.
/// Self-check `[derived, from the four numbers above]`:
/// `16 groups x 16 x 16 threads x 2 x 2 texels = 16 384 = 128 x 128` -> one page, exactly, with no
/// remainder and no double coverage.
inline constexpr std::uint32_t KVsmTilesPerPage1D = 1u << KVsmLog2TilesPerPage1D;

/// @brief `TILES_PER_PAGE_1D_MASK` (`15`): `GroupIndex & this` is the tile, the complement is the page slot.
inline constexpr std::uint32_t KVsmTilesPerPage1DMask = KVsmTilesPerPage1D - 1u;

/// @brief Threads in the EMIT pass's thread group (`256`), one thread per page slot.
///
/// UE's page-status kernels are `[numthreads(VSM_DEFAULT_CS_GROUP_X,1,1)]` with a
/// `ceil(MaxPhysicalPages / 256)` dispatch (`VirtualShadowMapPhysicalPageManagement.usf:226` and the
/// dispatch table in `docs/ue_distill/VSM_GPU_MARKING_AND_LIGHT_INTEGRALS_UE56_DISTILL.md` §2.9, rows
/// `UpdatePhysicalPages` / `GenerateHierarchicalPageFlags`,
/// `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2339-2392, 2435-2478`).
/// This is a DISPATCH SHAPE, not a mechanism constant: no kernel arithmetic reads it.
inline constexpr std::uint32_t KVsmPageWorkItemEmitThreads = 256;

/// @brief Groups the emit pass launches for a pool of `MaxPages` pages: `ceil(MaxPages / 256)`.
[[nodiscard]] constexpr std::uint32_t VsmGetPageWorkItemEmitGroupCount(
	std::uint32_t MaxPages) noexcept
{
	return (KVsmPageWorkItemEmitThreads == 0u)
		? 0u : ((MaxPages + KVsmPageWorkItemEmitThreads - 1u) / KVsmPageWorkItemEmitThreads);
}

/// @brief Groups the CONSUMING tile kernel must launch: `pageCount * 16`, i.e. what the GPU accumulates into
///        `DispatchArgs[0]` (`:773-779`). A host may call this only for a bound check; the production path
///        consumes `DispatchArgs` directly through `IRHICommandList::DispatchIndirect`.
[[nodiscard]] constexpr std::uint32_t VsmGetPageWorkItemGroupCount(std::uint32_t PageCount) noexcept
{
	return PageCount * KVsmTilesPerPage1D;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The `PagesToRaster` word — the M4-B -> M4-C ABI, declared by its ONE owning header
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// M4-B hands M4-C a compact 1D list (its `PagesToRaster` output). M4-C must recover, per entry, the VIRTUAL
// page address the page clip is built from and the projection record the page belongs to. Both are needed per
// entry, M4-C gets ONE 32-bit word per entry, so the fields are packed as
//
//   [0:6]   PageX  (7 bits)      [7:13]  PageY (7 bits)
//   [14:16] Mip    (3 bits)      [17:31] VsmId (15 bits)
//
// The layout is NOT declared here. `Public/VirtualShadowMap/VsmPageRasterPacking.h` owns it — the constants
// (`KVsmRasterPageXBits/Shift`, `KVsmRasterPageYBits/Shift`, `KVsmRasterMipBits/Shift`,
// `KVsmRasterVsmIdBits/Shift` and their masks), the decoded struct `FVsmPageToRaster`, the codec
// (`VsmEncodePageToRaster` / `VsmDecodePageToRaster`) and the generated GLSL of the same ABI — because the
// word is WRITTEN by M4-B and READ here: it is an ABI between two translation units, not a detail of this
// one. The local copy that used to live here (`KVsmPageToRaster*`, with its own `MipLevel` / `VsmIndex` field
// names) is deleted, so writer and reader are now two USES of one definition instead of two definitions that
// happened to agree.
//
// The widths come from the mechanism's own limits and are pinned by that header's `static_assert`s: PageX/Y
// from `KVsmLevel0DimPagesXY = 128` (7 bits — a page address never exceeds the level-0 page grid at ANY mip,
// because every coarser level is a subset of it, `VsmTypes.h:67-71, 252-256`), Mip from
// `KVsmMaxMipLevels = 8` (3 bits, `VsmTypes.h:76-81`), and VsmId from the 15 bits that remain against the
// service's own `KVsmMaxVsmCountDefault = 41` (`VsmTypes.h:296-306`). `7 + 7 + 3 + 15 == 32`, so a decoded
// word is always a COMPLETE page identity: no field can have come out of padding.

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The reserved `CasterRangePerPage` record — the O6 hook (data source only, never a code branch)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `uint32` words per page in `CasterRangePerPage` (`4`, i.e. `16 B`).
inline constexpr std::uint32_t KVsmCasterRangeWordsPerPage = 4;

/// @brief The per-page caster range a page draw command is built from (the **reserved O6 input**).
///
/// `docs/MAHO_M4_VSM_GPU_PIPELINE_EXECUTION_PLAN.md` §0: M4-C does NOT implement O6 (GPU page-level
/// instance culling). It does, however, freeze the DATA SHAPE the draw command reads, so that O6 landing is a
/// change of DATA SOURCE and not a change of command structure:
///   - today the integration binds no `CasterRangePerPage`, and this unit substitutes a class-owned buffer
///     that is zeroed ONCE at `Initialize` — every command then has `IndexCount == 0`, i.e. a legal
///     zero-work indirect draw, which is exactly "nothing culled in yet", not "a wrong range";
///   - when O6 exists it fills the same buffer with the page's real caster bucket and NOTHING here changes.
///
/// Byte layout `[derived from the frozen field order]`: `FirstIndex@0, IndexCount@4, VertexOffset@8,
/// Reserved@12` = `16 B`, std430-clean (four 4-byte scalars, no padding).
struct FVsmCasterRangePerPage
{
	/// @brief First index of the page's caster index range (`IndexCount` 0 = draw nothing).
	std::uint32_t FirstIndex = 0;

	/// @brief Indices in the caster index range (`0` = this page draws nothing).
	std::uint32_t IndexCount = 0;

	/// @brief Base vertex added to every fetched index (`VertexOffset` of the indirect command, `int32`).
	std::int32_t  VertexOffset = 0;

	/// @brief Reserved; MUST be written as `0` and ignored on read (keeps the stride `16 B` and gives O6 a
	///        free lane for a flags word without changing any stride).
	std::uint32_t Reserved = 0;
};

static_assert(sizeof(FVsmCasterRangePerPage) == 16
		&& KVsmCasterRangeWordsPerPage * sizeof(std::uint32_t) == sizeof(FVsmCasterRangePerPage),
	"the reserved caster-range record is specified as 4 x uint32 per page (std430, stride 16)");
static_assert(std::is_trivially_copyable_v<FVsmCasterRangePerPage>,
	"a GPU record must be memcpy-able");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The output buffer sizes — ONE formula each, so the recorder and the buffer owner cannot disagree
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `float`s per page of `PageClip` (`16` = one `mat4`).
inline constexpr std::uint32_t KVsmPageClipFloatsPerPage = 16;

/// @brief Bytes of the `PageClip` SSBO: `MaxPages * sizeof(mat4)` = `MaxPages * 64`.
[[nodiscard]] constexpr std::uint64_t VsmGetPageClipBytes(std::uint32_t MaxPages) noexcept
{
	return static_cast<std::uint64_t>(MaxPages) * KVsmPageClipFloatsPerPage * sizeof(float);
}

/// @brief Bytes of the `DrawCommands` SSBO: `MaxPages * sizeof(FRHIDrawIndexedIndirectCommand)` = `20 B` each.
///
/// `20` is Vulkan's `VkDrawIndexedIndirectCommand` verbatim (`IRHI.h`'s `static_assert` pins it, and the
/// engine-side consumer of the same shape is `FInstanceCullingContext::IndirectArgsNumWords == 5`,
/// `Engine/Source/Runtime/Renderer/Public/InstanceCulling/InstanceCullingContext.h:94`).
[[nodiscard]] constexpr std::uint64_t VsmGetDrawCommandBytes(std::uint32_t MaxPages) noexcept
{
	return static_cast<std::uint64_t>(MaxPages) * sizeof(FRHIDrawIndexedIndirectCommand);
}

/// @brief Bytes of the `CasterRangePerPage` SSBO: `MaxPages * 16`.
[[nodiscard]] constexpr std::uint64_t VsmGetCasterRangeBytes(std::uint32_t MaxPages) noexcept
{
	return static_cast<std::uint64_t>(MaxPages) * sizeof(FVsmCasterRangePerPage);
}

/// @brief Bytes of the `DispatchArgs` buffer: ONE `FRHIDispatchIndirectCommand` (`12 B`, 3 dwords).
[[nodiscard]] constexpr std::uint64_t VsmGetPageWorkItemDispatchArgsBytes() noexcept
{
	return sizeof(FRHIDispatchIndirectCommand);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The build pass's parameter block (`std140`, 16 B) — the mirror of the GLSL `VsmPageWorkParams`
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The build kernel's uniform block (`uvec4`, `std140`, `16 B`).
///
/// `Meta.x` is the ONLY number the kernel needs from the host: `MaxPages`. It is a WRITE BOUND, not a count —
/// the count is `RasterCount[0]`, which lives on the GPU and is never read back (that is the whole point of
/// M4-C). A page slot at or beyond `MaxPages` is skipped, which is what keeps `PageClip` / `DrawCommands`
/// inside the buffers the caller sized with `VsmGetPageClipBytes` / `VsmGetDrawCommandBytes`.
///
/// `Meta.y .. w` are reserved and written as `0` so the block has one fixed size and a future parameter is an
/// append inside the same 16 bytes (never a second uniform buffer).
struct FVsmPageWorkItemUniforms
{
	std::uint32_t Meta[4] = { 0u, 0u, 0u, 0u };
};

static_assert(sizeof(FVsmPageWorkItemUniforms) == 16,
	"the page-work-item uniform block must stay 16 B (std140 uvec4) to match its GLSL mirror");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The frozen M4-C contract (execution plan §1.2, verbatim) + the recorded pass
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many pages / tile threads this instance was built for (§1.2).
struct FVsmGpuPageWorkItemConfig
{
	/// @brief Pages the per-page outputs are sized for (`2048` = UE's `r.Shadow.Virtual.MaxPhysicalPages`
	///        default). `PageClip` / `DrawCommands` / the default `CasterRangePerPage` are all `MaxPages`
	///        records long, created once at `Initialize`.
	std::uint32_t MaxPages    = 2048;

	/// @brief Thread-group edge of ONE tile (`16`), i.e. `TILE_THREAD_GROUP_SIZE_XY`.
	///
	/// It is a config field because §1.2 declares one, but the tile ladder is a compile-time identity in the
	/// mechanism it ports (`LOG2_TILE_THREAD_GROUP_SIZE_XY 4u` is a `#define`,
	/// `VirtualShadowMapPhysicalPageManagement.usf:750`), and a different value would silently change
	/// `TILES_PER_PAGE_1D` — and therefore `args[0] += 16` per page and every consumer of it. `Initialize`
	/// therefore REFUSES any value other than `KVsmTileThreadGroupSizeXY` instead of pretending to support a
	/// second ladder; the field exists so the refusal is a checked contract rather than a surprise.
	std::uint32_t TileThreads = KVsmTileThreadGroupSizeXY;
};

/// @brief The buffers one recorded build pass writes and reads (§1.2, plus the two appended O6 hooks).
///
/// The unit CREATES none of these: they are the frame's resources, owned by whoever owns the physical pool
/// (the integration step), and this descriptor is the whole binding contract. Required usage flags:
///   | buffer | usage |
///   |---|---|
///   | `PagesToRaster` / `RasterCount` / `ProjectionBuffer` | `Storage` (read) |
///   | `DispatchArgs` | `Storage` + `Indirect` + `TransferDst` (it is filled and then read as an indirect arg) |
///   | `PageClip` / `DrawCommands` | `Storage` (+ `Storage` read by the raster pass) |
///   | `CasterRangePerPage` | `Storage` (read) |
struct FVsmGpuPageWorkItemDesc
{
	/// @brief INPUT: M4-B's compact page list, one `VsmEncodePageToRaster` word per page.
	FRHIBufferHandle PagesToRaster{};

	/// @brief INPUT: M4-B's page count, ONE `uint32` (`[0]` = pages to raster this frame).
	FRHIBufferHandle RasterCount{};

	/// @brief INPUT: the existing projection SSBO (`176 B` records, `FVsmLightProjectionGpu`), indexed by
	///        `FVsmPageToRaster::VsmId` — the same indexing the CPU reference uses
	///        (`VirtualShadowMapModule.cpp:1436-1439`).
	FRHIBufferHandle ProjectionBuffer{};

	/// @brief OUTPUT: `1 x FRHIDispatchIndirectCommand` (`12 B`). `GroupCountX` is accumulated by the GPU
	///        (`args[0] += 16` per page, `VirtualShadowMapPhysicalPageManagement.usf:773-779`); it is the
	///        dispatch size of the per-tile consuming kernel and is never read back on the host.
	FRHIBufferHandle DispatchArgs{};

	/// @brief OUTPUT: `MaxPages x 16` floats, one `mat4` per page slot, read by the raster vertex stage as
	///        `PageClip[gl_InstanceIndex]`.
	FRHIBufferHandle PageClip{};

	/// @brief OUTPUT: `MaxPages x FRHIDrawIndexedIndirectCommand` (`20 B` each), `FirstInstance = pageSlot`.
	FRHIBufferHandle DrawCommands{};

	/// @brief INPUT, RESERVED (O6): `MaxPages x FVsmCasterRangePerPage` (`16 B` each).
	///
	/// Leaving it invalid is legal and is the state of this single: the unit then binds its own zeroed
	/// default, so every command has `IndexCount == 0`. When O6 lands this becomes the page's culled caster
	/// bucket — the same buffer shape, the same code, only a different producer.
	FRHIBufferHandle CasterRangePerPage{};
};

/// @brief M4-C: builds the frame's per-page work items on the GPU (no host readback, ever).
///
/// Lifetime: `Initialize` -> any number of `Record` -> `Release`. `Release` is idempotent and is what makes
/// "0 leaked GPU handles" (R14) true; it must run before the `IRHI` that created the handles goes away.
/// Copies are deleted because the instance owns GPU handles (a copy would double-release).
class FVsmGpuPageWorkItems
{
public:
	FVsmGpuPageWorkItems() = default;
	~FVsmGpuPageWorkItems() = default;
	FVsmGpuPageWorkItems(const FVsmGpuPageWorkItems&) = delete;
	FVsmGpuPageWorkItems& operator=(const FVsmGpuPageWorkItems&) = delete;

	/// @brief Creates the build pipeline, the parameter buffer and the zeroed `CasterRangePerPage` default.
	/// @return `false` on a missing device / renderer, an unsupported `TileThreads`, or any failed creation —
	///         in which case everything this call created is already released again (no half state).
	bool Initialize(IRHI& Rhi, IRenderService& Render, const FVsmGpuPageWorkItemConfig& Config);

	/// @brief Destroys every GPU handle this unit owns (idempotent, safe on a never-initialized instance).
	void Release(IRHI& Rhi);

	/// @brief Records the page -> work-item build pass into `List`.
	///
	/// The pass: (1) clears `DispatchArgs` to UE's `FIntVector3(0,1,1)` 1D indirect clear value, (2) emits per
	/// page slot the `PageClip` matrix, the draw command and the `args[0] += 16` accumulation. It records no
	/// draw and no dispatch of its own — the consuming kernels belong to the passes that own the pool.
	/// @return `false` when the instance is not initialized or a REQUIRED buffer handle is missing.
	bool Record(IRHI& Rhi, IRHICommandList& List, const FVsmGpuPageWorkItemDesc& Desc);

	[[nodiscard]] bool IsInitialized() const noexcept { return bInitialized; }
	[[nodiscard]] const FVsmGpuPageWorkItemConfig& GetConfig() const noexcept { return Config; }

private:
	FVsmGpuPageWorkItemConfig  Config{};
	FRHIComputePipelineHandle  BuildPipeline{};
	FRHIBufferHandle           UniformBuffer{};
	FRHIBufferHandle           CasterRangeDefault{};
	bool                       bInitialized = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The build-time proofs of the arithmetic above
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The `PagesToRaster` word's own proofs (four widths summing to 32, every field able to hold the mechanism's
// limit, the round trip, the saturation rule) are NOT repeated here: they live in the header that owns the
// word, `Public/VirtualShadowMap/VsmPageRasterPacking.h`, next to the constants they pin. Those asserts are
// checked in every translation unit that includes that header — including this one — so nothing is lost by
// not spelling them twice.

static_assert(KVsmLog2TileSizeXY == KVsmLog2TileThreadGroupSizeXY + 1u,
	"a tile is twice its thread group because every thread owns a 2x2 texel block "
	"(VirtualShadowMapPhysicalPageManagement.usf:753-754)");
static_assert(KVsmLog2PageSize >= KVsmLog2TileSizeXY,
	"UE `#error`s when the page is smaller than a tile "
	"(VirtualShadowMapPhysicalPageManagement.usf:756-758)");
static_assert(KVsmTileThreadGroupSizeXY == 16u && KVsmTileSizeXY == 32u,
	"the ladder is specified as 16x16 threads of 2x2 texels per 32x32 tile");
static_assert(KVsmTilesPerPageXY == 4u && KVsmTilesPerPage1D == 16u,
	"a 128-texel page is 4x4 = 16 thread groups of 32x32 texels");
static_assert(KVsmTileThreadGroupSizeXY * KVsmTileThreadGroupSizeXY * 4u * KVsmTilesPerPage1D
		== KVsmPageSize * KVsmPageSize,
	"self-check: 16 groups x 256 threads x 4 texels must be exactly 128 x 128 texels");
static_assert((KVsmPageWorkItemEmitThreads & (KVsmPageWorkItemEmitThreads - 1u)) == 0u,
	"the emit group size must be a power of two so the dispatch is a plain shift");
static_assert(VsmGetPageClipBytes(1u) == 64u && VsmGetDrawCommandBytes(1u) == 20u,
	"one page is one mat4 of clip plus one 20 B draw command");

} // namespace Maho