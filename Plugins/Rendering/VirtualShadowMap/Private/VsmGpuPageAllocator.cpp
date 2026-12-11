/// @file
/// @brief M4-B — the GPU four-list physical-page allocator (`FVsmGpuPageAllocator`).
///
/// One frame is eight dispatches, in this order (UE 5.6's `BuildPageAllocations` stages 9, 10, 11, 12 and 14,
/// `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2328-2433, 2567`):
///
///   1. `clear`                 — the page table to 0, the four list counters, the raster cursor  (`:2328-2337`)
///   2. `update`                — cross-frame match: a page still requested is REUSED            (`:2339-2392`)
///   3. `pack`                  — the single-group prefix-sum compaction                        (`:2394-2412`)
///   4. `append EMPTY->AVAIL`   — copy pass, then counts pass                                   (`:2412`)
///   5. `allocate`              — the un-mapped requests pop a free page                        (`:2414-2433`)
///   6. `append AVAIL->REQ`     — copy pass, then counts pass                                   (`:2567`)
///
/// The order is a hard constraint, not a preference: allocating before the pack would hand out a page the
/// pack is about to re-list, and the final append is what restores the invariant
/// `REQUESTED == MaxPhysicalPages`, which is the input the NEXT frame's LRU list is built from
/// (`...VirtualShadowMapPhysicalPageManagement.usf:690-706` explains the same assertion).
///
/// Everything this file records is a `Storage`-usage buffer access plus ONE `CopyBuffer` (the
/// page-table -> previous-page-table mirror, and only on the pair the allocator owns); no `FillBuffer`, no
/// indirect dispatch, no readback and no `WaitIdle` (R16). Per-dispatch parameters ride a 32-byte push
/// constant because the append pass is recorded four times per frame with different mode flags, and a single
/// mapped uniform buffer would be overwritten by every upload before the frame was submitted.
#include "VsmGpuPageAllocator.h"

#include "VsmGpuPageAllocatorShaders.h"

#include <Core/MahoCore.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>
#include <VirtualShadowMap/VsmMath.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace
{

using namespace Maho;

/// @brief The 32-byte push-constant block every one of the five kernels declares (two `uvec4` rows).
///
/// `Info` is per-frame and identical for all eight dispatches; `Mode` changes between the append passes and
/// is `{0, 0}` for every other kernel. Kept as raw `uint32` rows so the std140 / push-constant layout is a
/// property of this struct and not of the compiler's alignment preferences.
struct FVsmGpuPageAllocatorPushConstants
{
	/// @brief `x` = MaxPhysicalPages, `y` = PageTableEntries, `z` = FrameIndex, `w` = PoolDimPages.
	std::uint32_t Info[4] = { 0u, 0u, 0u, 0u };

	/// @brief `x` = `bAppendEmptyToAvailable`, `y` = `bUpdateCounts` (the append pass only).
	std::uint32_t Mode[4] = { 0u, 0u, 0u, 0u };
};

static_assert(sizeof(FVsmGpuPageAllocatorPushConstants) == 32,
	"the allocator's push constant must stay two uvec4 rows: the GLSL block is 32 B and the Vulkan "
	"guaranteed push-constant floor is 128 B");

// The range's size is the `.block`'s number, not a second `sizeof`: `Shaders/Blocks/VsmPageAllocPush.block`
// emits both the `layout(push_constant, std430) uniform VsmPageAllocParams` declaration and
// `KVsmPageAllocPushBlockBytes`, which every one of the five pipelines is created with and which the two
// recorded dispatches push. One number, five uses.
static_assert(sizeof(FVsmGpuPageAllocatorPushConstants) == KVsmPageAllocPushBlockBytes,
	"the pushed `FVsmGpuPageAllocatorPushConstants` must be exactly the generated "
	"`KVsmPageAllocPushBlockBytes` (32 B)");
static_assert(KVsmPageAllocPushOffset_AllocInfo == 0u && KVsmPageAllocPushOffset_AllocMode == 16u,
	"the allocator push is two `uvec4` rows at bytes 0 and 16: `FVsmGpuPageAllocatorPushConstants` spells "
	"them as `uint32_t[4]` each, so the row offsets are what the mapping rests on");

// The seven storage blocks are the contiguous Set 0 run 12..18, and `VsmShaderBlocks.h` pins each generated
// `binding` against `KStorageBufferBindingBase`. Here the count is what matters: all five kernels declare
// all seven slots, which is why one bind sequence serves every dispatch.
static_assert(KVsmRasterCountBinding == KVsmPageListsBinding + 6u,
	"the allocator's seven storage declarations must be the CONTIGUOUS run 12..18 that"
	" `StorageBufferBindingCount = 7` describes");

/// @brief `ceil(Value / Divisor)` — the dispatch group count (the allocator's own tiny arithmetic).
[[nodiscard]] constexpr std::uint32_t VsmDivUp(std::uint32_t Value, std::uint32_t Divisor) noexcept
{
	return (Divisor == 0u) ? 0u : ((Value + Divisor - 1u) / Divisor);
}

} // namespace

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Section 1 — lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVsmGpuPageAllocator::Initialize(IRHI& Rhi, IRenderService& Render,
	const FVsmGpuPageAllocatorConfig& InConfig)
{
	// The five kernels are acquired from the anonymous `IShaderProgramLibrary`, so this unit no longer
	// needs a renderer entry point. The parameter stays (public signature unchanged) and is explicitly
	// discarded to keep `/W4` at zero (C4100).
	(void)Render;

	if (bInitialized)
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"FVsmGpuPageAllocator::Initialize called twice without Release");
		return false;
	}

	// ── The config, validated rather than repaired ───────────────────────────────────────────────
	// A page table whose size is not a whole number of virtual shadow maps cannot be walked by the flat
	// index this mechanism addresses pages with (`VsmCalcPageTableIndex`), and a pool wider than the ABI's
	// 10-bit physical address cannot be encoded at all -- so both are refused instead of clamped, which is
	// the same rule `VsmEncodePageTableEntry` applies to a single address (`VsmTypes.h:515-544`).
	if (InConfig.MaxPhysicalPages == 0u || InConfig.PageTableEntries == 0u)
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the page allocator needs MaxPhysicalPages > 0 and PageTableEntries > 0 (got {} / {})",
			InConfig.MaxPhysicalPages, InConfig.PageTableEntries);
		return false;
	}
	if ((InConfig.PageTableEntries % KVsmPageTableEntriesPerVsm) != 0u)
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"PageTableEntries {} is not a multiple of {} (one virtual shadow map's 8-level chain)",
			InConfig.PageTableEntries, KVsmPageTableEntriesPerVsm);
		return false;
	}

	Config = InConfig;
	const std::uint32_t VsmCountLocal = Config.PageTableEntries / KVsmPageTableEntriesPerVsm;

	if (VsmCountLocal > KVsmRasterVsmIdMask)
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"{} virtual shadow maps exceed the {} a PagesToRaster entry can name",
			VsmCountLocal, KVsmRasterVsmIdMask);
		Config = FVsmGpuPageAllocatorConfig{};
		return false;
	}

	// The pool grid's page edge. `FVsmPhysicalPagePool::ComputeDim` is the pool's own definition
	// (`VsmMath.h`), so the address this allocator encodes and the address the raster pass draws into are
	// derived from ONE rule instead of two that happen to agree.
	const std::uint32_t PoolDimPagesLocal = FVsmPhysicalPagePool::ComputeDim(Config.MaxPhysicalPages);
	if (PoolDimPagesLocal == 0u || PoolDimPagesLocal > (KVsmPageTablePhysMask + 1u))
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"a {}x{} page pool does not fit the page table's 10-bit physical address",
			PoolDimPagesLocal, PoolDimPagesLocal);
		Config = FVsmGpuPageAllocatorConfig{};
		return false;
	}

	VsmCount = VsmCountLocal;
	PoolDimPages = PoolDimPagesLocal;

	// ── The persistent buffers, all sized from Config ────────────────────────────────────────────
	// `CpuToGpu` + `UploadBuffer` is a plain memcpy on this RHI, so zeroing the cross-frame state at
	// Initialize never shows up as a blocking upload (`IRHI::GetBlockingUploadCount`).
	const auto MakeStorage = [&Rhi](std::uint64_t Bytes, const char* Name)
	{
		FRHIBufferDesc BufferDesc;
		BufferDesc.SizeBytes = (Bytes > 0u) ? Bytes : 4u;
		BufferDesc.Usage = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::TransferSrc;
		BufferDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		BufferDesc.DebugName = Name;
		return Rhi.CreateBuffer(BufferDesc);
	};
	const auto ZeroInit = [&Rhi](FRHIBufferHandle Buffer, std::uint64_t Bytes) -> bool
	{
		if (!Buffer.IsValid())
		{
			return false;
		}
		if (Bytes == 0u)
		{
			return true;
		}
		const std::vector<std::byte> Zeros(static_cast<std::size_t>(Bytes), std::byte{ 0 });
		return Rhi.UploadBuffer(Buffer, std::span<const std::byte>(Zeros.data(), Zeros.size()));
	};

	const std::uint64_t PageTableBytes =
		static_cast<std::uint64_t>(Config.PageTableEntries) * sizeof(std::uint32_t);
	const std::uint64_t PageListsBytes =
		4ull * (static_cast<std::uint64_t>(Config.MaxPhysicalPages) + 1ull) * sizeof(std::int32_t);
	const std::uint64_t PageMetaBytes =
		static_cast<std::uint64_t>(Config.MaxPhysicalPages) * sizeof(std::uint32_t) * KVsmPhysicalPageMetaWords;
	const std::uint64_t PagesToRasterBytes =
		static_cast<std::uint64_t>(Config.MaxPhysicalPages) * sizeof(std::uint32_t);
	constexpr std::uint64_t RasterCountBytes = sizeof(std::uint32_t);

	PageTableBuffer     = MakeStorage(PageTableBytes, "VSM.PageAlloc.PageTable");
	PageTablePrevBuffer = MakeStorage(PageTableBytes, "VSM.PageAlloc.PageTablePrev");
	PageListsBuffer     = MakeStorage(PageListsBytes, "VSM.PageAlloc.PageLists");
	PageMetaBuffer      = MakeStorage(PageMetaBytes, "VSM.PageAlloc.PageMeta");
	PagesToRasterBuffer = MakeStorage(PagesToRasterBytes, "VSM.PageAlloc.PagesToRaster");
	RasterCountBuffer   = MakeStorage(RasterCountBytes, "VSM.PageAlloc.RasterCount");

	const bool bResourcesCreated = PageTableBuffer.IsValid() && PageTablePrevBuffer.IsValid()
		&& PageListsBuffer.IsValid() && PageMetaBuffer.IsValid() && PagesToRasterBuffer.IsValid()
		&& RasterCountBuffer.IsValid();
	if (!bResourcesCreated)
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the page allocator's buffers could not be created");
		Release(Rhi);
		return false;
	}

	// The first frame's truth: nothing is mapped and no page holds anything.
	if (!ZeroInit(PageTableBuffer, PageTableBytes) || !ZeroInit(PageTablePrevBuffer, PageTableBytes)
		|| !ZeroInit(PageListsBuffer, PageListsBytes) || !ZeroInit(PageMetaBuffer, PageMetaBytes)
		|| !ZeroInit(PagesToRasterBuffer, PagesToRasterBytes)
		|| !ZeroInit(RasterCountBuffer, RasterCountBytes))
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the page allocator's initial (all-zero) state could not be uploaded");
		Release(Rhi);
		return false;
	}

	// ── The five compute pipelines ──────────────────────────────────────────────────────────────
	// All five share ONE Set 0 shape: 32 B of push constant and the seven storage-buffer slots of
	// `VsmGpuPageAllocatorShaders.h`'s table, so the recording path binds the same seven buffers to the
	// same slots for every dispatch and a mismatch is impossible to write.
	const auto MakeCompute = [&Rhi](const std::string& Source, const char* Name,
		FRHIComputePipelineHandle& OutPipeline) -> bool
	{
		std::vector<std::uint32_t> Spirv;
		IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
		if (ShaderLib == nullptr
			|| !ShaderLib->AcquireGlslStage(Source, EShaderStageType::Compute, Name, Spirv)
			|| Spirv.empty())
		{
			MAHO_LOG_ERROR("VirtualShadowMap", "the '{}' kernel failed to compile", Name);
			return false;
		}
		FRHIComputePipelineDesc PipelineDesc;
		PipelineDesc.ComputeSpirv = Spirv;
		PipelineDesc.PushConstantBytes = KVsmPageAllocPushBlockBytes;
		PipelineDesc.UniformBindingCount = 0;
		PipelineDesc.SampledTextureBindingCount = 0;
		PipelineDesc.StorageBufferBindingCount = 7; // Set 0 slots 0..6 = bindings 12..18
		PipelineDesc.StorageImageBindingCount = 0;
		PipelineDesc.DebugName = Name;
		OutPipeline = Rhi.CreateComputePipeline(PipelineDesc);
		if (!OutPipeline.IsValid())
		{
			MAHO_LOG_ERROR("VirtualShadowMap", "the '{}' pipeline could not be created", Name);
			return false;
		}
		return true;
	};

	const bool bPipelinesCreated = MakeCompute(KVsmPageAllocatorClearGlsl, "VSM.PageAlloc.Clear",
			ClearPageTablePipeline)
		&& MakeCompute(KVsmPageAllocatorUpdateGlsl, "VSM.PageAlloc.Update", UpdatePhysicalPagesPipeline)
		&& MakeCompute(KVsmPageAllocatorPackGlsl, "VSM.PageAlloc.Pack", PackAvailablePagesPipeline)
		&& MakeCompute(KVsmPageAllocatorAppendGlsl, "VSM.PageAlloc.Append", AppendPhysicalPageListsPipeline)
		&& MakeCompute(KVsmPageAllocatorAllocateGlsl, "VSM.PageAlloc.Allocate",
			AllocateNewPageMappingsPipeline);
	if (!bPipelinesCreated)
	{
		Release(Rhi);
		return false;
	}

	bInitialized = true;
	MAHO_LOG_INFO("VirtualShadowMap",
		"page allocator live: {} physical pages ({}x{} pool), {} page-table entries over {} virtual shadow "
		"maps, 5 pipelines",
		Config.MaxPhysicalPages, PoolDimPages, PoolDimPages, Config.PageTableEntries, VsmCount);
	return true;
}

void FVsmGpuPageAllocator::Release(IRHI& Rhi)
{
	if (ClearPageTablePipeline.IsValid())
	{
		Rhi.DestroyComputePipeline(ClearPageTablePipeline);
		ClearPageTablePipeline = {};
	}
	if (UpdatePhysicalPagesPipeline.IsValid())
	{
		Rhi.DestroyComputePipeline(UpdatePhysicalPagesPipeline);
		UpdatePhysicalPagesPipeline = {};
	}
	if (PackAvailablePagesPipeline.IsValid())
	{
		Rhi.DestroyComputePipeline(PackAvailablePagesPipeline);
		PackAvailablePagesPipeline = {};
	}
	if (AppendPhysicalPageListsPipeline.IsValid())
	{
		Rhi.DestroyComputePipeline(AppendPhysicalPageListsPipeline);
		AppendPhysicalPageListsPipeline = {};
	}
	if (AllocateNewPageMappingsPipeline.IsValid())
	{
		Rhi.DestroyComputePipeline(AllocateNewPageMappingsPipeline);
		AllocateNewPageMappingsPipeline = {};
	}

	if (PageTableBuffer.IsValid())
	{
		Rhi.DestroyBuffer(PageTableBuffer);
		PageTableBuffer = {};
	}
	if (PageTablePrevBuffer.IsValid())
	{
		Rhi.DestroyBuffer(PageTablePrevBuffer);
		PageTablePrevBuffer = {};
	}
	if (PageListsBuffer.IsValid())
	{
		Rhi.DestroyBuffer(PageListsBuffer);
		PageListsBuffer = {};
	}
	if (PageMetaBuffer.IsValid())
	{
		Rhi.DestroyBuffer(PageMetaBuffer);
		PageMetaBuffer = {};
	}
	if (PagesToRasterBuffer.IsValid())
	{
		Rhi.DestroyBuffer(PagesToRasterBuffer);
		PagesToRasterBuffer = {};
	}
	if (RasterCountBuffer.IsValid())
	{
		Rhi.DestroyBuffer(RasterCountBuffer);
		RasterCountBuffer = {};
	}

	Config = FVsmGpuPageAllocatorConfig{};
	Config.MaxPhysicalPages = 0u;
	PoolDimPages = 0u;
	VsmCount = 0u;
	bInitialized = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Section 2 — one frame's allocation
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVsmGpuPageAllocator::Record(IRHI& Rhi, IRHICommandList& List, const FVsmGpuPageAllocatorDesc& Desc)
{
	(void)Rhi;
	if (!bInitialized)
	{
		return false;
	}

	// Resolve every role: the caller's buffer when it supplied one, this object's persistent buffer
	// otherwise. `RequestFlags` has no owned fallback on purpose -- it is M4-A's OUTPUT, and an allocator
	// that invented its own request list would be allocating from a truth nobody produced.
	const FRHIBufferHandle RequestFlags = Desc.RequestFlags;
	const FRHIBufferHandle PageTable =
		Desc.PageTable.IsValid() ? Desc.PageTable : PageTableBuffer;
	const FRHIBufferHandle PageTablePrev =
		Desc.PageTablePrev.IsValid() ? Desc.PageTablePrev : PageTablePrevBuffer;
	const FRHIBufferHandle PageLists =
		Desc.PageLists.IsValid() ? Desc.PageLists : PageListsBuffer;
	const FRHIBufferHandle PageMeta =
		Desc.PageMeta.IsValid() ? Desc.PageMeta : PageMetaBuffer;
	const FRHIBufferHandle PagesToRaster =
		Desc.PagesToRaster.IsValid() ? Desc.PagesToRaster : PagesToRasterBuffer;
	const FRHIBufferHandle RasterCount =
		Desc.RasterCount.IsValid() ? Desc.RasterCount : RasterCountBuffer;

	if (!RequestFlags.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the page allocator needs the frame's page-request flags (M4-A's output)");
		return false;
	}
	if (!PageTable.IsValid() || !PageTablePrev.IsValid() || !PageLists.IsValid() || !PageMeta.IsValid()
		|| !PagesToRaster.IsValid() || !RasterCount.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the page allocator is missing a required buffer");
		return false;
	}
	if (Desc.PageTable.IsValid() != Desc.PageTablePrev.IsValid())
	{
		// Supplying one without the other is refused rather than half-honoured: a host-owned current table
		// with the allocator's stale (all-zero) previous table would corroborate nothing, so every page
		// would be invalidated and re-allocated every frame -- a pool thrash that looks like a performance
		// problem instead of the contract error it is. Own both, or neither.
		MAHO_LOG_ERROR("VirtualShadowMap",
			"PageTable and PageTablePrev must be supplied together or left to the allocator's own buffers");
		return false;
	}
	if (PageTable == PageTablePrev)
	{
		// The clear dispatch would wipe the very state the cross-frame pass needs, and the allocator would
		// silently degrade to "nothing is ever reused" -- a pool thrash that looks like poor performance
		// instead of a contract error, which is why it is refused here.
		MAHO_LOG_ERROR("VirtualShadowMap",
			"PageTable and PageTablePrev must be two different buffers (the previous table is the "
			"cross-frame witness and the current one is cleared every frame)");
		return false;
	}

	// ── The recording helpers ───────────────────────────────────────────────────────────────────
	// A buffer that a dispatch reads AND writes needs a `StorageReadWrite -> StorageReadWrite`
	// dependency between the two dispatches; emitting one per buffer before every dispatch is what makes
	// four consecutive dispatches on the same page lists correct without reasoning about which one is last.
	const auto BarrierAll = [&List, &PageLists, &PageMeta, &PageTable, &PageTablePrev, &RequestFlags,
		&PagesToRaster, &RasterCount]()
	{
		const ERHIBufferState State = ERHIBufferState::StorageReadWrite;
		List.BufferBarrier(PageLists, State, State);
		List.BufferBarrier(PageMeta, State, State);
		List.BufferBarrier(PageTable, State, State);
		List.BufferBarrier(PageTablePrev, State, State);
		List.BufferBarrier(RequestFlags, State, State);
		List.BufferBarrier(PagesToRaster, State, State);
		List.BufferBarrier(RasterCount, State, State);
	};
	// The Set 0 shape of ALL five pipelines (`VsmGpuPageAllocatorShaders.h`'s slot table), bound in one
	// place so the slot numbers exist exactly once in the C++ half.
	const auto BindAll = [&List, &PageLists, &PageMeta, &PageTable, &PageTablePrev, &RequestFlags,
		&PagesToRaster, &RasterCount](FRHIComputePipelineHandle Pipeline)
	{
		List.BindComputePipeline(Pipeline);
		List.BindStorageBuffer(0u, PageLists);
		List.BindStorageBuffer(1u, PageMeta);
		List.BindStorageBuffer(2u, PageTable);
		List.BindStorageBuffer(3u, PageTablePrev);
		List.BindStorageBuffer(4u, RequestFlags);
		List.BindStorageBuffer(5u, PagesToRaster);
		List.BindStorageBuffer(6u, RasterCount);
	};

	FVsmGpuPageAllocatorPushConstants Params{};
	Params.Info[0] = Config.MaxPhysicalPages;
	Params.Info[1] = Config.PageTableEntries;
	Params.Info[2] = Desc.FrameIndex;
	Params.Info[3] = PoolDimPages;

	const auto Dispatch = [&List, &Params](FRHIComputePipelineHandle Pipeline, std::uint32_t GroupsX)
	{
		List.PushComputeConstants(Pipeline, 0u,
			KVsmPageAllocPushBlockBytes, &Params);
		List.Dispatch(GroupsX, 1u, 1u);
	};

	// ── 0. keep the cross-frame witness: next frame's `PageTablePrev` is THIS frame's page table ────
	//
	// Without this the two tables the allocator owns would never be swapped, `PageTablePrev` would stay
	// all-zero forever and the cross-frame pass would corroborate nothing -- the allocator would still be
	// correct, but it would invalidate and re-allocate every page every frame. A host that owns both buffers
	// does the same mirroring itself, which is why this runs only on the owned pair (the only pair whose
	// `TransferSrc` / `TransferDst` usage is known: `IRHI` has no buffer-desc query to test a host buffer's).
	if (!Desc.PageTablePrev.IsValid())
	{
		const std::uint64_t PageTableBytes =
			static_cast<std::uint64_t>(Config.PageTableEntries) * sizeof(std::uint32_t);
		List.BufferBarrier(PageTable, ERHIBufferState::StorageReadWrite, ERHIBufferState::TransferSrc);
		List.BufferBarrier(PageTablePrev, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferDst);
		List.CopyBuffer(PageTable, PageTablePrev, PageTableBytes);
		List.BufferBarrier(PageTable, ERHIBufferState::TransferSrc, ERHIBufferState::StorageReadWrite);
		List.BufferBarrier(PageTablePrev, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
	}

	// ── 1. clear the page table; reset the four counters and the raster cursor ───────────────────
	BarrierAll();
	BindAll(ClearPageTablePipeline);
	Dispatch(ClearPageTablePipeline,
		VsmDivUp(Config.PageTableEntries, KVsmPageAllocatorGroupSize));

	// ── 2. cross-frame match: reuse every page this frame still requests ─────────────────────────
	BarrierAll();
	BindAll(UpdatePhysicalPagesPipeline);
	Dispatch(UpdatePhysicalPagesPipeline,
		VsmDivUp(Config.MaxPhysicalPages, KVsmPageAllocatorGroupSize));

	// ── 3. compact the LRU holes into AVAILABLE (ONE group of 1024) ─────────────────────────────
	BarrierAll();
	BindAll(PackAvailablePagesPipeline);
	Dispatch(PackAvailablePagesPipeline, 1u);

	// ── 4. EMPTY -> AVAILABLE, appended at the tail so the freshest invalidation wins ────────────
	Params.Mode[0] = 1u; // bAppendEmptyToAvailable
	Params.Mode[1] = 0u; // copy pass
	BarrierAll();
	BindAll(AppendPhysicalPageListsPipeline);
	Dispatch(AppendPhysicalPageListsPipeline,
		VsmDivUp(Config.MaxPhysicalPages, KVsmPageAllocatorGroupSize));

	Params.Mode[1] = 1u; // counts pass
	BarrierAll();
	BindAll(AppendPhysicalPageListsPipeline);
	Dispatch(AppendPhysicalPageListsPipeline, 1u);

	// ── 5. the un-mapped requests pop a free page and become resident ───────────────────────────
	Params.Mode[0] = 0u;
	Params.Mode[1] = 0u;
	BarrierAll();
	BindAll(AllocateNewPageMappingsPipeline);
	Dispatch(AllocateNewPageMappingsPipeline,
		VsmDivUp(Config.PageTableEntries, KVsmPageAllocatorGroupSize));

	// ── 6. AVAILABLE -> REQUESTED: the invariant the NEXT frame's LRU input depends on ──────────
	Params.Mode[0] = 0u; // bAppendEmptyToAvailable == false -> AVAILABLE -> REQUESTED
	Params.Mode[1] = 0u; // copy pass
	BarrierAll();
	BindAll(AppendPhysicalPageListsPipeline);
	Dispatch(AppendPhysicalPageListsPipeline,
		VsmDivUp(Config.MaxPhysicalPages, KVsmPageAllocatorGroupSize));

	Params.Mode[1] = 1u; // counts pass
	BarrierAll();
	BindAll(AppendPhysicalPageListsPipeline);
	Dispatch(AppendPhysicalPageListsPipeline, 1u);

	return true;
}

} // namespace Maho