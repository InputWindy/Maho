/// @file
/// @brief M4-C implementation: the page -> work-item build pass of the GPU virtual shadow map.
///
/// The unit owns three GPU handles and nothing else — one compute pipeline and two buffers created at
/// `Initialize`, all destroyed by `Release` (R14: no handle survives a `Release`, and `Release` is safe twice).
/// Every per-frame buffer arrives through `FVsmGpuPageWorkItemDesc`, so the pass never allocates, never copies
/// to the host and never synchronizes.
///
/// The four things the recorded dispatch produces (each with its industrial source):
///   1. `DispatchArgs.GroupCountX` — accumulated ON THE GPU, `+= TILES_PER_PAGE_1D` per page
///      (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:773-779`);
///   2. `PageClip[pageSlot]` — `VsmMakePageClipFromUv(PageX, PageY, Mip) * WorldToShadowUV`: the GLSL twin
///      (`VsmMakePageClipFromUv`, `VirtualShadowMap/VsmShaders.h`) of the mechanism's ONE CPU definition
///      (`VsmMakePageClipFromUvForMip`, `VirtualShadowMap/VsmMath.h`), folded onto the record's
///      `WorldToShadowUV`;
///   3. `DrawCommands[pageSlot]` — a `FRHIDrawIndexedIndirectCommand` (20 B, `IRHI.h`) with
///      `FirstInstance = pageSlot` and `InstanceCount = 1`, so the vertex stage's `gl_InstanceIndex` IS the
///      page slot;
///   4. (the consuming halves) `VsmGetPageTileWorkItem`, the `gid >> 4 / gid & 15 / tile << 5` decomposition
///      of `:825-845`, published as a fragment in `VsmGpuPageWorkItemsShaders.h`.
///
/// **Record order is a hard prerequisite the integration owns**, exactly like UE's
/// (`VirtualShadowMapArray.cpp:2076-2083` fixes the coarse-marking order the same way): M4-B's allocator pass
/// must already have written `PagesToRaster` and `RasterCount` in THIS frame when `Record` runs, because this
/// pass reads both and writes neither. The two GPU-side counts it then produces (`DispatchArgs[0]` and the
/// per-page command list) are consumed after it — `DispatchIndirect` for the per-tile kernel and
/// `DrawIndexedIndirectCount(..., RasterCount, ...)` for the raster, both without any host readback.
#include "VsmGpuPageWorkItems.h"
#include "VsmGpuPageWorkItemsShaders.h"

#include <Log/ILog.h>

#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Maho
{

namespace
{

/// @brief The log category every message of this unit uses (the module's own name).
constexpr const char* KVsmPageWorkItemLogCategory = "VirtualShadowMap";

/// @brief Creates one buffer through `IRHI`, with the "never a zero-byte allocation" guard.
///
/// The guard is the RHI's own contract (`IRHIBufferDesc::SizeBytes` of 0 is not a buffer), and it matters here
/// because every size in this unit is a `MaxPages` multiple: a configuration of 0 pages must be refused by
/// `Initialize` long before this runs, not silently turned into a 4-byte buffer that a kernel would then write
/// past.
[[nodiscard]] FRHIBufferHandle VsmCreatePageWorkItemBuffer(IRHI& Rhi, std::uint64_t Bytes,
	ERHIBufferUsage Usage, ERHIMemoryUsage Memory, const char* DebugName)
{
	FRHIBufferDesc Desc;
	Desc.SizeBytes = (Bytes > 0u) ? Bytes : 4u;
	Desc.Usage = Usage;
	Desc.Memory = Memory;
	Desc.DebugName = DebugName;
	return Rhi.CreateBuffer(Desc);
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVsmGpuPageWorkItems::Initialize(IRHI& InRhi, IRenderService& Render,
	const FVsmGpuPageWorkItemConfig& InConfig)
{
	// The kernel is acquired from the anonymous `IShaderProgramLibrary`, so no renderer entry point is
	// used here any more. The parameter stays (public signature unchanged) and is explicitly discarded to
	// keep `/W4` at zero (C4100).
	(void)Render;

	if (bInitialized)
	{
		// A second `Initialize` on a live instance would leak the first pass's three handles: refused, exactly
		// like `FVirtualShadowMapModule` refuses a second module initialize.
		MAHO_LOG_ERROR(KVsmPageWorkItemLogCategory,
			"the page-work-item pass is already initialized; call Release first");
		return false;
	}
	if (InConfig.MaxPages == 0u)
	{
		MAHO_LOG_ERROR(KVsmPageWorkItemLogCategory,
			"MaxPages must be at least 1: every per-page buffer is sized from it");
		return false;
	}
	if (InConfig.TileThreads != KVsmTileThreadGroupSizeXY)
	{
		// The ladder is a compile-time identity in the mechanism this ports
		// (`LOG2_TILE_THREAD_GROUP_SIZE_XY 4u`, VirtualShadowMapPhysicalPageManagement.usf:750): changing the
		// thread-group edge changes LOG2_TILE_SIZE_XY, therefore TILES_PER_PAGE_1D, therefore `args[0] += 16`
		// per page and every consumer of it. Refusing the value is the only honest answer — silently honouring
		// it would emit a dispatch whose consumer disagrees about which tile it owns.
		MAHO_LOG_ERROR(KVsmPageWorkItemLogCategory,
			"TileThreads {} is refused: the mechanism's tile thread group is {} ({} tiles of {} x {} texels "
			"cover one {} x {} page)",
			InConfig.TileThreads, KVsmTileThreadGroupSizeXY, KVsmTilesPerPage1D, KVsmTileSizeXY,
			KVsmTileSizeXY, KVsmPageSize, KVsmPageSize);
		return false;
	}

	Config = InConfig;

	// ── The two buffers this unit owns ───────────────────────────────────────────────────────────
	UniformBuffer = VsmCreatePageWorkItemBuffer(InRhi, sizeof(FVsmPageWorkItemUniforms),
		ERHIBufferUsage::Uniform, ERHIMemoryUsage::CpuToGpu, "VSM.PageWorkItemParams");
	CasterRangeDefault = VsmCreatePageWorkItemBuffer(InRhi, VsmGetCasterRangeBytes(Config.MaxPages),
		ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst, ERHIMemoryUsage::CpuToGpu,
		"VSM.PageCasterRangeDefault");
	if (!UniformBuffer.IsValid() || !CasterRangeDefault.IsValid())
	{
		MAHO_LOG_ERROR(KVsmPageWorkItemLogCategory,
			"the page-work-item buffers could not be created");
		Release(InRhi);
		return false;
	}

	// The parameter block is uploaded once so the buffer is never read uninitialized (the first `Record`
	// overwrites it with the same 16 bytes; this is not a per-frame cost).
	const FVsmPageWorkItemUniforms InitialUniforms{ { Config.MaxPages, 0u, 0u, 0u } };
	if (!InRhi.UploadBuffer(UniformBuffer,
			std::as_bytes(std::span<const FVsmPageWorkItemUniforms>(&InitialUniforms, 1u))))
	{
		MAHO_LOG_ERROR(KVsmPageWorkItemLogCategory,
			"the page-work-item parameter block could not be uploaded");
		Release(InRhi);
		return false;
	}

	// The reserved O6 input starts as an all-zero buffer: every command then carries `IndexCount == 0`, i.e. a
	// legal zero-work indirect draw. That is the DATA-SOURCE default the M4-C brief asks for — no branch, no
	// special case, and O6 only has to fill the same buffer with real ranges.
	const std::vector<FVsmCasterRangePerPage> ZeroCasterRanges(Config.MaxPages);
	if (!ZeroCasterRanges.empty()
		&& !InRhi.UploadBuffer(CasterRangeDefault,
			std::as_bytes(std::span<const FVsmCasterRangePerPage>(ZeroCasterRanges.data(),
				ZeroCasterRanges.size()))))
	{
		MAHO_LOG_ERROR(KVsmPageWorkItemLogCategory,
			"the default caster-range buffer could not be zeroed");
		Release(InRhi);
		return false;
	}

	// ── The build pipeline ──────────────────────────────────────────────────────────────────────
	std::vector<std::uint32_t> Spirv;
	IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr
		|| !ShaderLib->AcquireGlslStage(KVsmBuildPageWorkItemsGlsl, EShaderStageType::Compute,
			"VSM.BuildPageWorkItems", Spirv)
		|| Spirv.empty())
	{
		MAHO_LOG_ERROR(KVsmPageWorkItemLogCategory,
			"the page-work-item build kernel failed to compile");
		Release(InRhi);
		return false;
	}

	FRHIComputePipelineDesc PipelineDesc;
	PipelineDesc.ComputeSpirv = Spirv;
	PipelineDesc.UniformBindingCount        = 1u; // set 0 binding 0: `VsmPageWorkParams`
	PipelineDesc.SampledTextureBindingCount = 0u; // the pass reads no texture
	PipelineDesc.StorageBufferBindingCount  = 7u; // set 0 bindings 12..18: the seven buffers below
	PipelineDesc.StorageImageBindingCount   = 0u;
	PipelineDesc.DebugName = "VSM.PageWorkItems";
	BuildPipeline = InRhi.CreateComputePipeline(PipelineDesc);
	if (!BuildPipeline.IsValid())
	{
		MAHO_LOG_ERROR(KVsmPageWorkItemLogCategory,
			"the page-work-item build pipeline could not be created");
		Release(InRhi);
		return false;
	}

	bInitialized = true;
	MAHO_LOG_INFO(KVsmPageWorkItemLogCategory,
		"M4-C page work items live: MaxPages {}, {} thread groups per page, emit dispatch {} group(s) of {} "
		"threads, {} B of page clip and {} B of draw commands per page",
		Config.MaxPages, KVsmTilesPerPage1D, VsmGetPageWorkItemEmitGroupCount(Config.MaxPages),
		KVsmPageWorkItemEmitThreads, VsmGetPageClipBytes(1u), VsmGetDrawCommandBytes(1u));
	return true;
}

void FVsmGpuPageWorkItems::Release(IRHI& InRhi)
{
	// Idempotent by construction: every branch is guarded by a validity test, and each handle is cleared the
	// moment it is destroyed, so a double `Release` (or a `Release` after a failed `Initialize`) destroys
	// nothing twice.
	if (BuildPipeline.IsValid())
	{
		InRhi.DestroyComputePipeline(BuildPipeline);
		BuildPipeline = {};
	}
	if (CasterRangeDefault.IsValid())
	{
		InRhi.DestroyBuffer(CasterRangeDefault);
		CasterRangeDefault = {};
	}
	if (UniformBuffer.IsValid())
	{
		InRhi.DestroyBuffer(UniformBuffer);
		UniformBuffer = {};
	}
	Config = FVsmGpuPageWorkItemConfig{};
	bInitialized = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The recorded pass
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVsmGpuPageWorkItems::Record(IRHI& InRhi, IRHICommandList& List,
	const FVsmGpuPageWorkItemDesc& Desc)
{
	if (!bInitialized || !BuildPipeline.IsValid() || !UniformBuffer.IsValid())
	{
		return false;
	}
	if (!Desc.PagesToRaster.IsValid() || !Desc.RasterCount.IsValid()
		|| !Desc.ProjectionBuffer.IsValid() || !Desc.DispatchArgs.IsValid()
		|| !Desc.PageClip.IsValid() || !Desc.DrawCommands.IsValid())
	{
		MAHO_LOG_ERROR(KVsmPageWorkItemLogCategory,
			"the page-work-item pass needs PagesToRaster, RasterCount, ProjectionBuffer, DispatchArgs, "
			"PageClip and DrawCommands; nothing was recorded");
		return false;
	}

	// The reserved O6 input falls back to this unit's zeroed buffer. Substituting the DATA SOURCE (never a
	// branch inside the kernel) is what keeps O6 a producer swap instead of a second code path.
	const FRHIBufferHandle CasterRanges = Desc.CasterRangePerPage.IsValid()
		? Desc.CasterRangePerPage : CasterRangeDefault;
	if (!CasterRanges.IsValid())
	{
		return false;
	}

	FVsmPageWorkItemUniforms Uniforms{};
	Uniforms.Meta[0] = Config.MaxPages;
	if (!InRhi.UploadBuffer(UniformBuffer,
			std::as_bytes(std::span<const FVsmPageWorkItemUniforms>(&Uniforms, 1u))))
	{
		MAHO_LOG_ERROR(KVsmPageWorkItemLogCategory,
			"the page-work-item parameter block could not be uploaded");
		return false;
	}

	// ── Clear the 1D indirect arguments to UE's own clear value ─────────────────────────────────
	//
	// `CreateAndClearIndirectDispatchArgs1D` clears the single 3-dword argument buffer with
	// `FIntVector3(0,1,1)` (`Engine/Source/Runtime/Renderer/Private/RendererPrivateUtils.h:479-485`, called for
	// the VSM page-init dispatch at
	// `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1918`) — NOT with all
	// zeros: the Y/Z group counts are a CONSTANT 1 for a 1D dispatch and only X is accumulated. `FillBuffer`
	// writes one 4-byte value across a range, so the exact (0,1,1) image is two fills.
	List.FillBuffer(Desc.DispatchArgs, 0u, sizeof(std::uint32_t), 0u);
	List.FillBuffer(Desc.DispatchArgs, sizeof(std::uint32_t), 2u * sizeof(std::uint32_t), 1u);
	List.BufferBarrier(Desc.DispatchArgs, ERHIBufferState::TransferDst,
		ERHIBufferState::StorageReadWrite);

	// A write-after-read dependency on the two page-indexed outputs: a consumer that sampled last frame's
	// clip / command list must finish before this frame's build rewrites them.
	List.BufferBarrier(Desc.PageClip, ERHIBufferState::StorageReadWrite,
		ERHIBufferState::StorageReadWrite);
	List.BufferBarrier(Desc.DrawCommands, ERHIBufferState::StorageReadWrite,
		ERHIBufferState::StorageReadWrite);

	// Slot order is the kernel's declaration order (`VsmGpuPageWorkItemsShaders.h`, `KVsmPageWorkItemBindings`).
	List.BindComputePipeline(BuildPipeline);
	List.BindUniformBuffer(0u, UniformBuffer);
	List.BindStorageBuffer(0u, Desc.PagesToRaster);
	List.BindStorageBuffer(1u, Desc.RasterCount);
	List.BindStorageBuffer(2u, Desc.ProjectionBuffer);
	List.BindStorageBuffer(3u, Desc.DispatchArgs);
	List.BindStorageBuffer(4u, Desc.PageClip);
	List.BindStorageBuffer(5u, Desc.DrawCommands);
	List.BindStorageBuffer(6u, CasterRanges);
	List.Dispatch(VsmGetPageWorkItemEmitGroupCount(Config.MaxPages), 1u, 1u);
	return true;
}

} // namespace Maho