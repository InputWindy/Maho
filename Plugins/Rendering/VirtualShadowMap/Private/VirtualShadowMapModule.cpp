/// @file
/// @brief The anonymous `VirtualShadowMap` module: `IModule` lifecycle plus the whole S1..S7 service.
///
/// Division of labour inside this file:
///   1. **The CPU half** (sections 1-4) is the authoritative mechanism: the 17-level clipmap build, the
///      page-marking reference, the page-table / pool allocation and the S6 cache. It needs no device, it
///      is 100% deterministic, and the acceptance suite grades it twice with a `memcmp`.
///   2. **The GPU half** (sections 5-6b) creates the physical pool, the four SSBOs and the four pipelines,
///      and records the four passes into the CALLER's command list. Every binding obeys the Wave 0 Set 0
///      table: `Uniform 0..3`, `SampledTexture 4..11`, `StorageBuffer 12..19`, `StorageImage 20..23`.
///   3. **The M4 GPU page chain** (sections 5b and 6a) is the second frame path: the page REQUEST FLAGS, the
///      page TABLE and the "pages to raster" list are produced on the GPU in one frame by
///      `FVsmGpuPageMarker` -> `FVsmGpuPageAllocator` -> `FVsmGpuPageWorkItems`, with no host readback.
///      `bGpuPagePipeline` is the single selector between that chain and the CPU path above; the required
///      pass order and the ownership of every buffer are stated at the head of Section 6a.
///
/// Why the CPU half owns the page TABLE whenever the M4 chain is off or absent: a shadow page's residency is
/// a CACHE decision (S6), and a cache decision the CPU cannot invalidate, age, promote or assert on is not
/// gradeable. The GPU only ever CONSUMES the table the CPU wrote on that path, which is what makes the whole
/// S1..S6 half runnable in a headless process and byte-comparable across runs. The M4 chain replaces exactly
/// that producer when it is live (and then the GPU owns marking, allocation and the raster list, still with
/// no readback); it never runs at the same time as the CPU producer — see `bGpuPagePipeline`'s contract.
#include <VirtualShadowMap/IVirtualShadowMap.h>
// The assembled GLSL sources (`KVsmPageMarkingGlsl` / `KVsmPageRasterVertexGlsl` / `KVsmSmrtEvaluateGlsl`)
// AND the generated block constants this file asserts against (`KVsmMarkingParams*`, `KVsmSmrtParams*`,
// `KVsmRasterPush*`). Named explicitly even though `IVirtualShadowMap.h` pulls it in: a constant this file
// USES is included by the file that uses it.
#include <VirtualShadowMap/VsmShaders.h>

// The three M4 GPU-page stages this module is the ONLY caller of (each is a `Private/` unit with a frozen
// contract; the public interface deliberately never includes them, which is why the descs in
// `IVirtualShadowMap.h` are flattened copies rather than embeds).
#include "VsmGpuPageAllocator.h"
#include "VsmGpuPageMarker.h"
#include "VsmGpuPageWorkItems.h"

#include <Core/MahoCore.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace
{

using namespace Maho;

/// @brief The uniforms the page-marking kernel declares (`std140`, 112 B).
struct FVsmMarkingUniforms
{
	float         InverseViewProjection[16] = {};
	float         ScreenParams[4] = {};
	float         DilationParams[4] = {};
	std::uint32_t Meta[4] = {};
};

static_assert(sizeof(FVsmMarkingUniforms) == 112, "the marking uniform block must match its std140 mirror");

// The block's field list, offsets and byte size live in `Shaders/Blocks/VsmMarkingParams.block`; these
// asserts compare the compiler's own `offsetof` with the generated numbers, which is what turns a field
// inserted in the middle of the `.block` into a BUILD failure instead of a shader that reads the screen
// extent where it expects a stride.
static_assert(sizeof(FVsmMarkingUniforms) == KVsmMarkingParamsBlockBytes,
	"`FVsmMarkingUniforms` must be exactly `KVsmMarkingParamsBlockBytes` (112 B)");
static_assert(offsetof(FVsmMarkingUniforms, InverseViewProjection)
		== KVsmMarkingParamsOffset_InvViewProj
		&& offsetof(FVsmMarkingUniforms, ScreenParams) == KVsmMarkingParamsOffset_ScreenParams
		&& offsetof(FVsmMarkingUniforms, DilationParams) == KVsmMarkingParamsOffset_DilationParams
		&& offsetof(FVsmMarkingUniforms, Meta) == KVsmMarkingParamsOffset_MarkingMeta,
	"every `FVsmMarkingUniforms` row must equal its generated std140 offset (0 / 64 / 80 / 96)");
static_assert(KVsmMarkingParamsBinding == 0u && KVsmMarkingParamsSet == 0u,
	"the marking block is Set 0 uniform slot 0 (`binding = 0`), which is the ONE uniform descriptor the "
	"marking pipeline declares");

/// @brief The uniforms the SMRT kernel declares (`std140`, 288 B).
///
/// There is no receiver-normal row: the normal is a per-pixel G-buffer input (`Desc.NormalTexture`, sampled
/// at Set 0 slot 2). A uniform normal would lift every cone off the same wrong plane.
struct FVsmSmrtUniforms
{
	float         InverseViewProjection[16] = {};
	float         WorldToShadowUv[16] = {};
	float         ShadowViewToClip[16] = {};
	float         ScreenParams[4] = {};
	float         RayParams[4] = {};
	float         ProjectionParams[4] = {};
	float         LightParams[4] = {};
	/// @brief `xyz` = the directional light's unit direction toward the light,
	///        `w` = the LOCAL light's `SourceRadius` in metres (`0` for a clipmap record).
	///
	/// The `w` lane carries the record's `Params[3]` so the kernel can build the SAME projection record the
	/// consumer sees: the local cone's angular size (`SourceRadius / DistToLight`) is what its per-ray
	/// distance clamp is a function of (`ProjectionSpot.ush:305, 384`).
	float         LightDirection[4] = {};
	std::uint32_t Meta[4] = {};
};

static_assert(sizeof(FVsmSmrtUniforms) == 288, "the SMRT uniform block must match its std140 mirror");

// Same contract as the marking block: `Shaders/Blocks/VsmSmrtParams.block` owns the field list, and these
// asserts are the only thing that can compare a GLSL offset with the C++ row it is uploaded from.
static_assert(sizeof(FVsmSmrtUniforms) == KVsmSmrtParamsBlockBytes,
	"`FVsmSmrtUniforms` must be exactly `KVsmSmrtParamsBlockBytes` (288 B: three `mat4` + five `vec4` + "
	"one `uvec4`)");
static_assert(offsetof(FVsmSmrtUniforms, InverseViewProjection) == KVsmSmrtParamsOffset_InvViewProj
		&& offsetof(FVsmSmrtUniforms, WorldToShadowUv) == KVsmSmrtParamsOffset_WorldToShadowUV
		&& offsetof(FVsmSmrtUniforms, ShadowViewToClip) == KVsmSmrtParamsOffset_ShadowViewToClip
		&& offsetof(FVsmSmrtUniforms, ScreenParams) == KVsmSmrtParamsOffset_ScreenParams
		&& offsetof(FVsmSmrtUniforms, RayParams) == KVsmSmrtParamsOffset_RayParams
		&& offsetof(FVsmSmrtUniforms, ProjectionParams) == KVsmSmrtParamsOffset_ProjectionParams
		&& offsetof(FVsmSmrtUniforms, LightParams) == KVsmSmrtParamsOffset_LightParams
		&& offsetof(FVsmSmrtUniforms, LightDirection) == KVsmSmrtParamsOffset_LightDirection
		&& offsetof(FVsmSmrtUniforms, Meta) == KVsmSmrtParamsOffset_SmrtMeta,
	"every `FVsmSmrtUniforms` row must equal its generated std140 offset "
	"(0 / 64 / 128 / 144 / 160 / 176 / 192 / 208 / 224)");

/// @brief The page raster's push constant (`mat4`, 64 B).
struct FVsmRasterPushConstants
{
	float WorldToPageClip[16] = {};
};

static_assert(sizeof(FVsmRasterPushConstants) == 64, "the raster push constant must stay one mat4");
// The push range's size is NOT a second spelling of `sizeof`: `KVsmRasterPushBlockBytes` comes from the
// `.block` that also emits the vertex stage's `layout(push_constant, std430) uniform VsmRasterPush`, so the
// pipeline layout and the shader declaration read the same number by construction.
static_assert(sizeof(FVsmRasterPushConstants) == KVsmRasterPushBlockBytes,
	"the pushed `FVsmRasterPushConstants` must be exactly the generated `KVsmRasterPushBlockBytes` (64 B)");
static_assert(KVsmRasterPushOffset_WorldToPageClip == 0u && KVsmRasterPushSpan_WorldToPageClip == 64u,
	"the raster push is ONE `mat4` at byte 0: the recording site `memcpy`s 16 floats into it");

// ── The `ndc -> uv` scale-bias lives in `VsmMath.h`, not here ──────────────────────────────────────
//
// `VsmMakeUvScaleBias` used to be a private helper of this anonymous namespace. It is the step that
// decides the DEPTH space: it remaps `x` / `y` into `[0, 1]` and deliberately leaves `z` untouched, which
// is what makes the page raster's `gl_FragCoord.z` and the sampler's `ShadowUvz.z` the SAME quantity
// (`VsmMath.h` section 1b states that chain once). The consumer of that contract -- the
// `Vsm.SamplingDepthSpaceContract` case, which has to build the very `WorldToShadowUV` this file uploads --
// cannot reach a private helper, and a second copy in the test would be exactly the "two spellings of one
// formula" drift this repository forbids. So it is ONE public function in the CPU reference, and this TU
// only calls it.

// ── `uv -> page clip` for one page lives in `VsmMath.h` (`VsmMakePageClipFromUvForMip`), not here ──────
//
// The local three-argument copy that used to sit in this anonymous namespace was the OLD form
// (`Scale = 2 * KVsmPageSize`, a mip-0 constant), so it disagreed with the shader side's
// `VsmMakePageClipFromUv` for every `Mip > 0`: the page grid at that mip is `128 >> Mip` pages per edge, one
// page therefore spans `1 / PageDim` of the level's uv, and the clip span must be `2 * PageDim`
// (`VsmMath.h`'s derivation). Two spellings of one formula is how the coarse pages ended up rasterising only
// their bottom-right corner. This TU keeps NO copy: the single call site below calls the shared function, so
// the CPU page clip and `KVsmCoreGlsl`'s `VsmMakePageClipFromUv` are the same arithmetic.

/// @brief A `+Z`-forward **Reverse-Z** perspective projection (near -> 1, far -> 0).
///
/// The clipmap is orthographic; a local light's cube face / spot cone needs a perspective projection, and it
/// must obey the SAME Reverse-Z convention so the physical pool's `atomicMax` keeps the nearest occluder in
/// both cases. `TanHalfFov == 1` is exactly a `90` degree cube face.
[[nodiscard]] FVsmMat4D VsmMakeReverseZPerspective(double TanHalfFov, double ZNear, double ZFar) noexcept
{
	const double SafeTan = (TanHalfFov > 1.0e-4) ? TanHalfFov : 1.0e-4;
	const double SafeNear = (ZNear > 1.0e-5) ? ZNear : 1.0e-5;
	double SafeFar = ZFar;
	if (!(SafeFar > SafeNear + 1.0e-6))
	{
		SafeFar = SafeNear + 1.0e-6;
	}
	const double Focal = 1.0 / SafeTan;
	const double Range = SafeFar - SafeNear;

	// clip.w = z; clip.z = A * z + B, with z_ndc = 1 at zNear and 0 at zFar (Reverse-Z).
	const double A = -SafeNear / Range;
	const double B = (SafeNear * SafeFar) / Range;

	FVsmMat4D Projection{};
	Projection.Set(0, 0, Focal);
	Projection.Set(1, 1, Focal);
	Projection.Set(2, 2, A);
	Projection.Set(2, 3, 1.0);
	Projection.Set(3, 2, B);
	Projection.Set(3, 3, 0.0);
	return Projection;
}

/// @brief The six cube-face axes a point light's faces use (a fixed, deterministic order).
[[nodiscard]] FVec3 VsmGetCubeFaceDirection(std::uint32_t Face) noexcept
{
	switch (Face % KVsmPointLightFaceCount)
	{
	case 0u: return FVec3{ 1.0f, 0.0f, 0.0f };
	case 1u: return FVec3{ -1.0f, 0.0f, 0.0f };
	case 2u: return FVec3{ 0.0f, 1.0f, 0.0f };
	case 3u: return FVec3{ 0.0f, -1.0f, 0.0f };
	case 4u: return FVec3{ 0.0f, 0.0f, 1.0f };
	default: return FVec3{ 0.0f, 0.0f, -1.0f };
	}
}

/// @brief The virtual-page key the resident map is indexed by (VsmIndex / mip / page x / page y).
[[nodiscard]] std::uint64_t VsmMakeVirtualPageKey(std::uint32_t VsmIndex, std::uint32_t MipLevel,
	std::uint32_t PageX, std::uint32_t PageY) noexcept
{
	return (static_cast<std::uint64_t>(VsmIndex) << 40) | (static_cast<std::uint64_t>(MipLevel) << 32)
		| (static_cast<std::uint64_t>(PageY) << 16) | static_cast<std::uint64_t>(PageX);
}

/// @brief `ceil(Value / Divisor)` — the dispatch group count.
[[nodiscard]] constexpr std::uint32_t VsmDivUp(std::uint32_t Value, std::uint32_t Divisor) noexcept
{
	return (Divisor == 0u) ? 0u : ((Value + Divisor - 1u) / Divisor);
}

/// @brief Uploads only the DIRTY entries of a host-visible mirror (`CpuToGpu`: a memcpy, no submit).
///
/// A page table is `21 845` entries per virtual shadow map, so re-uploading it wholesale every frame would
/// be megabytes of PCIe traffic for a handful of changed pages. The dirty list is what keeps a steady-state
/// frame at a few hundred 4-byte copies.
template <typename T>
[[nodiscard]] bool VsmUploadDirtyEntries(IRHI& InRhi, FRHIBufferHandle Buffer,
	std::vector<std::uint32_t>& Dirty, const std::vector<T>& Source)
{
	if (!Buffer.IsValid() || Dirty.empty())
	{
		return true;
	}
	std::sort(Dirty.begin(), Dirty.end());
	Dirty.erase(std::unique(Dirty.begin(), Dirty.end()), Dirty.end());
	bool bOk = true;
	for (const std::uint32_t Index : Dirty)
	{
		if (static_cast<std::size_t>(Index) >= Source.size())
		{
			continue;
		}
		const std::uint64_t Offset = static_cast<std::uint64_t>(Index) * sizeof(T);
		const auto* Bytes = reinterpret_cast<const std::byte*>(&Source[Index]);
		if (!InRhi.UploadBuffer(Buffer, std::span<const std::byte>(Bytes, sizeof(T)), Offset))
		{
			bOk = false;
			break;
		}
	}
	Dirty.clear();
	return bOk;
}

} // namespace

namespace Maho
{

/// @brief The `VirtualShadowMap` module: `IModule` plus the whole `IVirtualShadowMapService`.
class FVirtualShadowMapModule final
	: public IModule
	, public IVirtualShadowMapService
{
public:
	FVirtualShadowMapModule() = default;
	~FVirtualShadowMapModule() override = default;

	// ── IModule ─────────────────────────────────────────────────────────────────────────────────

	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── Lifetime ────────────────────────────────────────────────────────────────────────────────

	bool Initialize(const FVsmConfig& InConfig) override;
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] bool IsGpuInitialized() const noexcept override { return bGpuInitialized; }
	[[nodiscard]] FVsmConfig GetConfig() const noexcept override { return Config; }
	[[nodiscard]] FVsmStats GetStats() const noexcept override { return BuildStats(); }

	// ── S2 ──────────────────────────────────────────────────────────────────────────────────────

	bool SetDirectionalLight(const FVsmDirectionalLightDesc& Desc) override;
	void ClearDirectionalLight() override;
	[[nodiscard]] const FVsmDirectionalClipmap& GetClipmap() const noexcept override { return Clipmap; }
	[[nodiscard]] const std::vector<FVsmClipmapScroll>& GetClipmapScrolls() const noexcept override
	{
		return ClipmapScrolls;
	}
	[[nodiscard]] std::uint32_t GetClipmapLevelIndexForDistance(float Distance) const noexcept override;
	[[nodiscard]] float GetNearLevelRadius() const noexcept override { return NearLevelRadius; }

	// ── S5 ──────────────────────────────────────────────────────────────────────────────────────

	bool SetLocalLights(std::span<const FVsmLocalLightDesc> Lights) override;
	[[nodiscard]] FVsmLocalMipResult GetMipLevelLocalFromReceiver(
		const FVsmLocalMipInput& Input) const noexcept override;

	// ── The projection table ───────────────────────────────────────────────────────────────────

	[[nodiscard]] std::uint32_t GetProjectionCount() const noexcept override
	{
		return static_cast<std::uint32_t>(Projections.size());
	}
	[[nodiscard]] const std::vector<FVsmLightProjectionGpu>& GetProjectionRecords() const noexcept override
	{
		return Projections;
	}

	// ── S3 + S4 ────────────────────────────────────────────────────────────────────────────────

	bool MarkPagesCPU(std::span<const FVsmReceiverSample> Samples,
		std::vector<FVsmPageMark>& OutMarked) override;
	std::uint32_t UploadMarks(const std::vector<FVsmPageMark>& Marks) override
	{
		// Which producer this frame's page table comes from is an acceptance question, so it is answered
		// here rather than inferred from a screenshot — see the method for the two conditions that decide it.
		ReportCpuPagePathWhileChainLive();
		// The frame boundary: age the PREVIOUS frame's cache state, reset the per-frame counters, then apply
		// this frame's requests. `InvalidatePrimitive` and `UploadMarks` share one frame index, which is why
		// the index only advances at the very end.
		Cache.EndFrame(FrameIndex);
		Cache.ResetFrameStats();
		const std::uint32_t Rendered = UploadMarksInternal(Marks);
		++FrameIndex;
		++FramesRendered;
		return Rendered;
	}
	[[nodiscard]] const std::vector<FVsmPageRasterItem>& GetRasterItems() const noexcept override
	{
		return RasterItems;
	}

	// ── S6 ──────────────────────────────────────────────────────────────────────────────────────

	std::uint32_t InvalidatePrimitive(const FVsmPrimitiveBounds& Bounds,
		EVsmInvalidationReasonType Reason) override;
	[[nodiscard]] FVsmPageCacheStats GetPageCacheStats() const noexcept override
	{
		return Cache.GetStats();
	}
	[[nodiscard]] std::uint32_t GetResidentPageCount() const noexcept override;

	// ── The GPU half ───────────────────────────────────────────────────────────────────────────

	bool RecordPageMarking(IRHI& InRhi, IRHICommandList& List, const FVsmPageMarkingDesc& Desc) override;
	bool RecordPhysicalPoolClear(IRHI& InRhi, IRHICommandList& List) override;
	bool RecordPhysicalPageRaster(IRHI& InRhi, IRHICommandList& List,
		const FVsmPageRasterDesc& Desc) override;
	bool RecordMeshPhysicalPageRaster(IRHI& InRhi, IRHICommandList& List,
		const FVsmMeshPageRasterDesc& Desc) override;
	[[nodiscard]] FVsmMeshRasterStats GetMeshRasterStats() const noexcept override
	{
		return MeshRasterStats;
	}
	bool RecordSmrtSampling(IRHI& InRhi, IRHICommandList& List,
		const FVsmSmrtSamplingDesc& Desc) override;

	/// @brief Records a readback of the whole physical pool into `DestinationBuffer`.
	bool RecordPhysicalPoolReadback(IRHI& InRhi, IRHICommandList& List,
		FRHIBufferHandle DestinationBuffer) override;

	// ── M4: the GPU page chain (APPENDED; marking -> allocation -> work items) ─────────────────
	//
	// Each entry point is a straight forward to its own stage (`FVsmGpuPageMarker`,
	// `FVsmGpuPageAllocator`, `FVsmGpuPageWorkItems`); the module adds exactly three things the stage cannot
	// know: (1) the per-frame CPU coarse pages of M4-A, written BEFORE the GPU kernel so the kernel's plain
	// stores can overwrite them; (2) the `PageTablePrev` mirror that a caller-owned table pair needs;
	// (3) the frame boundary of the request-flag table. The REQUIRED recording order is stated in Section 6a.

	bool RecordGpuPageMarking(IRHI& InRhi, IRHICommandList& List,
		const FVsmGpuPageMarkingPassDesc& Desc) override;
	bool RecordGpuPageAllocation(IRHI& InRhi, IRHICommandList& List,
		const FVsmGpuPageAllocationPassDesc& Desc) override;
	bool RecordGpuPageWorkItems(IRHI& InRhi, IRHICommandList& List,
		const FVsmGpuPageWorkItemPassDesc& Desc) override;

	// ── Read-only GPU queries ──────────────────────────────────────────────────────────────────

	[[nodiscard]] FRHITextureHandle GetPhysicalPoolTexture() const noexcept override { return PoolTexture; }
	[[nodiscard]] std::uint32_t GetPhysicalPoolDimTexels() const noexcept override { return PoolDimTexels; }
	[[nodiscard]] std::uint32_t GetPhysicalPoolDimPages() const noexcept override { return PoolDimPages; }
	[[nodiscard]] FRHIBufferHandle GetPageTableBuffer() const noexcept override { return PageTableBuffer; }
	[[nodiscard]] FRHIBufferHandle GetPageFlagsBuffer() const noexcept override { return PageFlagsBuffer; }
	[[nodiscard]] FRHIBufferHandle GetReceiverMaskBuffer() const noexcept override { return MaskBuffer; }
	[[nodiscard]] FRHIBufferHandle GetProjectionBuffer() const noexcept override { return ProjectionBuffer; }
	[[nodiscard]] FRHIBufferHandle GetGpuPageRequestFlagsBuffer() const noexcept override
	{
		return PageRequestFlagsBuffer;
	}
	[[nodiscard]] FRHIBufferHandle GetGpuPageRasterListBuffer() const noexcept override
	{
		return PageRasterListBuffer;
	}
	[[nodiscard]] FRHIBufferHandle GetGpuPageIndirectArgsBuffer() const noexcept override
	{
		return PageIndirectArgsBuffer;
	}

	/// @brief `false`: no pass consumes the GPU chain's own page list yet, so arming the chain would clear the
	///        pool and redraw no page (see the interface's own documentation of this method).
	///
	/// WHY IT IS A QUERY AND NOT A CONSTANT AT THE CALL SITE. The host's arming gate
	/// (`SceneShadowFeeder::RecordVsmPass`) ANDs this with the live depth format and the live buffer handles, so
	/// the day a page raster consumes `GetGpuPageRasterListBuffer()` the gate opens with no edit in the host —
	/// and until then the reason it stays closed is one readable predicate instead of a comment.
	///
	/// WHAT IS MISSING, precisely: a pass that turns the DEVICE-resident page list into page raster work. The
	/// mesh raster cannot do it, because every caster is its own GPU-resident vertex/index buffer with its own
	/// `LocalToWorld`, so the host must name each `(page, caster)` draw — a page list that only exists on the
	/// device gives it nothing to name. UE solves this with `CullPerPageDrawCommandsCs`
	/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapBuildPerPageDrawCommands.usf:150-430`), which
	/// writes the per-page instance list ON the device; `docs/ue_distill/vsm_o6_page_draw_commands.md` states
	/// the exact records that pass has to emit and why the frozen `[FirstIndex, IndexCount)` shape cannot
	/// express them for per-caster geometry.
	[[nodiscard]] bool IsGpuPageRasterAvailable() const noexcept override
	{
		return false;
	}
	[[nodiscard]] std::uint32_t GetPageTableEntryCount() const noexcept override
	{
		return static_cast<std::uint32_t>(PageTable.size());
	}
	[[nodiscard]] const std::vector<std::uint32_t>& GetPageTableMirror() const noexcept override
	{
		return PageTable;
	}
	[[nodiscard]] const std::vector<std::uint32_t>& GetPageFlagsMirror() const noexcept override
	{
		return PageFlags;
	}
	[[nodiscard]] const std::vector<FVsmReceiverMask>& GetReceiverMaskMirror() const noexcept override
	{
		return ReceiverMasks;
	}
	[[nodiscard]] const std::vector<std::uint32_t>& GetPhysicalPoolMirror() const noexcept override
	{
		return PhysicalPoolMirror;
	}

private:
	/// @brief The real teardown: `Shutdown()` and the module's `Shutdown` hook both funnel through it.
	void ShutdownService();

	// ── The CPU half ───────────────────────────────────────────────────────────────────────────

	void ResetCpuState();
	void RebuildPageTableSize();
	void RebuildProjectionTable();
	void AppendClipmapProjections();
	void AppendLocalLightProjections(const FVsmLocalLightDesc& Light, std::uint32_t VsmIndexBase);

	[[nodiscard]] bool MarkPageForProjection(const FVsmLightProjectionGpu& Record,
		std::uint32_t VsmIndex, const FVec3& WorldPosition, double DilationBorderSize,
		double PixelRadiusWorld, std::vector<FVsmPageMark>& OutMarks) const;

	void WritePageTableEntry(std::uint32_t EntryIndex, const FVsmPageTableEntry& Entry);

	/// @brief `true` when a page is RESIDENT (rendered) at this address, i.e. a chain may stop here.
	///
	/// A hierarchical POINTER does not answer yes: it names a page at another level, so treating one as
	/// resident would end a chain on a page nobody rendered.
	[[nodiscard]] bool IsPageResidentAt(std::uint32_t VsmIndex, std::uint32_t MipLevel,
		std::uint32_t PageX, std::uint32_t PageY, std::uint32_t& OutPhysPageX,
		std::uint32_t& OutPhysPageY) const noexcept;

	/// @brief The `FVsmPageResidentFn` trampoline handed to the pure chain builders in `VsmMath.h`.
	static bool PageResidentThunk(const void* Context, std::uint32_t VsmIndex, std::uint32_t MipLevel,
		std::uint32_t PageX, std::uint32_t PageY, std::uint32_t& OutPhysPageX,
		std::uint32_t& OutPhysPageY);

	/// @brief Writes the CROSS-CLIPMAP-LEVEL hierarchical pointers for one REQUESTED directional page
	///        (`PropagateMappedMips`'s clipmap branch, `VirtualShadowMapPageManagement.usf:298-333`).
	///
	/// `VsmIndex` is the RECEIVER's own level and `(PageX, PageY)` its page there; the pointer is written
	/// into THAT entry and points at the nearest coarser level's resident page. A page that is itself
	/// resident needs no pointer and is skipped by the caller.
	void PropagateClipmapLevels(std::uint32_t VsmIndex, std::uint32_t PageX, std::uint32_t PageY);

	/// @brief Writes the WITHIN-VSM mip pointers for one REQUESTED local-light page
	///        (`PropagateMappedMips`'s local branch, `VirtualShadowMapPageManagement.usf:337-380`).
	void PropagateMappedMipsLocal(std::uint32_t VsmIndex, std::uint32_t MipLevel, std::uint32_t PageX,
		std::uint32_t PageY);

	/// @brief Writes one chain's entries, refusing any address that already answers (§"resident beats a
	///        pointer, and the finest pointer beats a coarser one").
	void WriteMappedPageChain(const FVsmMappedPageChain& Chain);

	/// @brief Zeroes every page-table entry WRITTEN THIS FRAME that points at `PhysPage` (`SlotIndex`'s page).
	void InvalidateEntriesForPhysicalPage(std::uint32_t PhysPageX, std::uint32_t PhysPageY);

	void MarkFlagDirty(std::uint32_t Index);
	void MarkMaskDirty(std::uint32_t Index);
	void ClearLastFramePageFlags();
	/// @brief Zeroes the page-table entries written by the PREVIOUS frame: the table is REBUILT every frame
	///        (`PropagateMappedMips` / `AllocateNewPageMappings` in UE rebuild it from the request flags), so
	///        a page nobody asked for this frame must not keep answering with last frame's physical page.
	void ClearLastFramePageTable();

	/// @brief Rebuilds the `virtual page -> pool slot` map from the pool's live slots.
	///
	/// Required after an eviction: `FVsmPhysicalPagePool::EvictOldest` frees a slot, so a stale map entry
	/// would keep pointing at it and a later allocation would ALIAS two virtual pages onto one physical page
	/// — a shadow that silently appears in the wrong place. Rebuilding is O(pool pages), which is a few
	/// hundred, and it can only run on an allocation failure.
	void RebuildResidentSlots();

	/// @brief The body of `UploadMarks` (the frame ageing happens in the public entry point).
	[[nodiscard]] std::uint32_t UploadMarksInternal(const std::vector<FVsmPageMark>& Marks);

	[[nodiscard]] FVsmStats BuildStats() const noexcept;

	// ── The GPU half ───────────────────────────────────────────────────────────────────────────

	[[nodiscard]] bool InitializeGpu(IRHI& InRhi, IRenderService& InRender);
	void ReleaseGpu(IRHI& InRhi);
	[[nodiscard]] bool CompilePipelines();
	void EnsurePoolState(IRHICommandList& List, ERHITextureState NewState);
	void EnsurePoolDepthState(IRHICommandList& List, ERHITextureState NewState);
	[[nodiscard]] bool UploadDirtyBuffers(IRHI& InRhi);
	[[nodiscard]] bool UploadProjectionRecords(IRHI& InRhi);

	// ── M4: the GPU page chain's lifetime and its one CPU half ─────────────────────────────────

	/// @brief Creates the M4 chain: the module-owned page buffers, then the three stage objects.
	///
	/// Order matters and is load-bearing: the buffers exist before any stage is initialized (each stage is
	/// handed its sizes from them), and the first-frame ZERO state is uploaded here, because the allocator's
	/// cross-frame witness (`PageTablePrev`) and its four list counters are read before anything writes them.
	/// A failure releases whatever this call already created, so `bGpuPagePipeline == false` always means
	/// "nothing of M4 is owned".
	[[nodiscard]] bool InitializeGpuPagePipeline(IRHI& InRhi, IRenderService& InRender);

	/// @brief Releases the three stages and every page buffer (idempotent; safe after a partial init).
	void ReleaseGpuPagePipeline(IRHI& InRhi);

	/// @brief Says ONCE, on the first frame the CPU path produced while the GPU page chain was INITIALIZED,
	///        which producer ran and why the other one did not.
	///
	/// "Chain live" (logged by `InitializeGpuPagePipeline`) is a fact about INITIALIZATION, not about the
	/// frame: the three stages only ever produce pages when the CALLER arms them, and a caller that refuses
	/// arms nothing and logs nothing of its own here. Without this line a log reads "M4 GPU page chain live"
	/// directly above "page producer CPU page path" and answers neither "which one really ran" nor "why".
	/// The definition carries the two conditions a consumer must satisfy before it may arm.
	void ReportCpuPagePathWhileChainLive();

	/// @brief M4-A's CPU half: writes this frame's COARSE page flags into the request-flag table.
	///
	/// `VsmMarkCoarsePages` is the SAME reference `MarkPagesCPU` uses (`VsmMath.h`), evaluated here against
	/// the frame's projection table instead of against receiver samples. The write is a plain store at one
	/// page-table index, uploaded through the host-visible table, and it happens BEFORE the GPU kernel is
	/// recorded — UE's mandatory order (`VirtualShadowMapArray.cpp:2076-2081`), because the kernel's stores
	/// must be able to overwrite a coarse page that lands on the same address.
	///
	/// @return `false` only when a coarse page falls outside the page table (a broken projection record) or
	///         the upload fails; a frame with no projection has nothing coarse to write and answers `true`.
	[[nodiscard]] bool UploadGpuPageCoarseFlags(IRHI& InRhi, FRHIBufferHandle RequestFlags);

	// ── The real-mesh raster's culling tables (Gap #4 / 4.1) ───────────────────────────────────

	/// @brief Rebuilds the frame's page -> caster buckets and their `[FirstIndex, IndexCount)` ranges.
	///
	/// Cost control, in one sentence: `VsmBuildPageCasterBuckets` (the public O6 reference) rejects a caster for
	/// every clipmap level whose span cannot reach it and for every light that cannot illuminate it, and only
	/// the survivors pay the eight-corner projection — ONCE per projection, not once per page.
	[[nodiscard]] bool BuildMeshCasterCulling(const FVsmMeshPageRasterDesc& Desc,
		std::span<const FVsmPageRasterItem> Pages);

	/// @brief Writes every page of `Pages` to the far plane inside the pool (the per-page init draw).
	///
	/// The replacement for the whole-pool clear (`RecordPhysicalPoolClear`): a page that is about to be
	/// rasterised starts at "nothing occludes anything", while every page the cache kept keeps its depth. One
	/// `Draw(3)` per page with `PageInitPipeline`, inside the page's own viewport/scissor.
	void RecordPageInitDraws(IRHICommandList& List, std::span<const FVsmPageRasterItem> Pages);

	std::vector<std::uint32_t>        MeshPageCasterIndices; ///< the flat per-page caster list
	std::vector<FVsmPageCasterRange>  MeshPageCasterRanges;  ///< one `[FirstIndex, IndexCount)` per page
	std::vector<FVsmMeshCasterDraw>   MeshCasterDrawable;    ///< the drawable subset the bucket indices name
	FVsmPageCasterBucketStats         MeshBucketStats;
	/// @brief `true` once the O6 bucket histogram was reported (one line per run, not per frame).
	bool                              bO6HistogramLogged = false;
	/// @brief `true` once the per-page draw cap was reported (a cap is a real, quantified loss).
	bool                              bO6CapWarned = false;
	FVsmMeshRasterStats               MeshRasterStats;
	std::uint32_t                     MeshCasterCount = 0;

	// ── Configuration and CPU state ────────────────────────────────────────────────────────────

	FVsmConfig Config;
	bool       bInitialized = false;
	bool       bGpuInitialized = false;

	FVsmDirectionalClipmap         Clipmap;
	FVsmDirectionalClipmap         PreviousClipmap;
	std::vector<FVsmClipmapScroll> ClipmapScrolls;
	FVsmDirectionalLightDesc       DirectionalDesc;
	bool                           bHasDirectional = false;
	float                          NearLevelRadius = KVsmDefaultNearLevelRadius;

	std::vector<FVsmLocalLightDesc>     LocalLights;
	std::vector<FVsmLightProjectionGpu> Projections;
	std::uint32_t                       VsmCount = 0;

	FVsmPhysicalPagePool Pool;
	FVsmPageCacheManager Cache;
	std::uint64_t        FrameIndex = 0;

	/// @brief `virtual page key -> physical pool slot index` (ordered: deterministic by construction).
	std::map<std::uint64_t, std::uint32_t> ResidentSlots;

	std::vector<std::uint32_t>      PageTable;
	std::vector<std::uint32_t>      PageFlags;
	std::vector<FVsmReceiverMask>   ReceiverMasks;
	std::vector<std::uint32_t>      PhysicalPoolMirror; ///< always empty on a GPU host (documented)
	std::vector<FVsmPageRasterItem> RasterItems;

	std::vector<std::uint32_t> DirtyPageTableIndices;
	std::vector<std::uint32_t> DirtyFlagIndices;
	std::vector<std::uint32_t> DirtyMaskIndices;
	std::vector<std::uint32_t> LastFrameFlagIndices;

	/// @brief Every page-table entry THIS frame wrote (resident pages AND hierarchical pointers).
	///
	/// It is the rebuild's whole bookkeeping: at the start of the next frame these entries are zeroed, which
	/// is what makes the page table a PER-FRAME structure (`PropagateMappedMips` / `AllocateNewPageMappings`
	/// rebuild it from the request flags every frame in UE) instead of an ever-growing cache that keeps
	/// answering with pages nobody asked for. It is also the set an eviction / a pool clear scans, so a freed
	/// physical page can never stay referenced.
	std::vector<std::uint32_t> LastFrameTableIndices;

	bool                       bProjectionBufferDirty = true;

	/// @brief How many projection records the GPU table currently carries a LIVE prefix of.
	///
	/// The table is allocated for `VsmCount` records and the marker walks it up to that CAPACITY (see
	/// `InitializeGpuPagePipeline`), so a record that is no longer live must read as the zero record the
	/// kernel skips. When the projection table shrinks, `UploadProjectionRecords` therefore zeroes the
	/// vacated tail; this is the size that tail is computed from.
	std::uint32_t UploadedProjectionCount = 0;

	// ── GPU objects ────────────────────────────────────────────────────────────────────────────

	IRHI*                     Rhi = nullptr;
	IRenderService*           Render = nullptr;
	FRHITextureHandle         PoolTexture{};
	FRHITextureHandle         PoolDepth{};
	FRHIBufferHandle          PageTableBuffer{};
	FRHIBufferHandle          PageFlagsBuffer{};
	FRHIBufferHandle          MaskBuffer{};
	FRHIBufferHandle          ProjectionBuffer{};
	FRHIBufferHandle          MarkingUniformBuffer{};
	FRHIBufferHandle          SmrtUniformBuffer{};
	FRHIComputePipelineHandle MarkingPipeline{};
	FRHIComputePipelineHandle SmrtPipeline{};
	FRHIPipelineHandle        RasterPipeline{};
	/// @brief The per-page init pipeline (full-page triangle + the raster's own fragment stage).
	///
	/// It exists so the pool can PERSIST: only the pages a frame actually rasterises are re-initialised to the
	/// far plane, and every cached page keeps its depth (see `RecordPageInitDraws`).
	FRHIPipelineHandle        PageInitPipeline{};
	ERHITextureState          PoolState = ERHITextureState::Undefined;
	ERHITextureState          PoolDepthState = ERHITextureState::Undefined;
	std::uint32_t             PoolDimPages = 0;
	std::uint32_t             PoolDimTexels = 0;

	// ── M4: the GPU page chain (marking -> allocation -> work items) ───────────────────────────
	//
	// `bGpuPagePipeline` is the ONE selector between the mechanism's two frame paths, and there is no third:
	//   - `true`  — the three `RecordGpuPage*` entry points record the GPU chain of Section 6a (M4-A marking,
	//               M4-B allocation, M4-C work items). The request-flag table, the page table and the
	//               "pages to raster" list are all produced ON THE GPU, in this frame, with no readback.
	//   - `false` — the CPU path is the frame's producer: `MarkPagesCPU` -> `UploadMarks` ->
	//               `RecordPhysicalPageRaster` / `RecordMeshPhysicalPageRaster`, i.e. exactly the pre-M4
	//               behaviour, unchanged. It is selected when the device or any of the three stages could not
	//               be initialized, and each of the three `RecordGpuPage*` entry points answers `false`
	//               (with a log) instead of recording into a chain that does not exist.
	//
	// The flag starts `true` because the GPU chain is the intended path; `Initialize` clears it instead of
	// guessing, so a headless host never reaches a half-initialized chain.
	//
	// NOT gated by this flag, on purpose: `RecordPhysicalPageRaster` / `RecordMeshPhysicalPageRaster` (they
	// are the shared page-raster stage and take their page list from the caller / `GetRasterItems`), and
	// `UploadMarks` (it is the CPU path's bookkeeping whether or not the GPU chain is live). Gating them would
	// blank the physical pool in the window where the GPU chain exists but no GPU-driven page raster consumes
	// M4-C's outputs yet.
	FVsmGpuPageMarker    GpuPageMarker;
	FVsmGpuPageAllocator GpuPageAllocator;
	FVsmGpuPageWorkItems GpuPageWorkItems;
	bool                 bGpuPagePipeline = true;

	/// @brief Set by the first CPU-path `UploadMarks` that ran while the GPU page chain was initialized.
	///
	/// One line, once per `Initialize`: the two producers must never be silent about which of them produced
	/// a frame's pages. Cleared again by `ReleaseGpuPagePipeline`, so a re-initialized service reports again.
	bool bCpuPagePathWhileChainLiveReported = false;

	/// @brief The pool pages the chain was built for (`PoolDimPages * PoolDimPages`, the pool's REAL count).
	///
	/// It is `>= Config.PhysicalPoolPages` and is the only value the allocator may be configured with: a
	/// physical page index becomes a pool address through the grid's own arithmetic
	/// (`FVsmPhysicalPagePool::Initialize`), so a smaller number would leave the last pages unusable and a
	/// larger one would encode addresses outside the pool.
	std::uint32_t PagePipelineMaxPhysicalPages = 0;

	/// @brief The page-table entry count the chain was built for (`PageTable.size()`).
	std::uint32_t PagePipelinePageTableEntries = 0;

	/// @brief M4-A's OUTPUT: one `uint` request-flag word per page-table entry (the page table's shape).
	///
	/// Cleared once per frame at the END of `RecordGpuPageAllocation` — the moment its only consumer has
	/// read it (see that function for why the clear cannot sit at the head of the frame), and zeroed once
	/// here at `Initialize` for the first frame.
	FRHIBufferHandle PageRequestFlagsBuffer{};

	/// @brief M4-B's OUTPUT: this frame's pages to raster, one `VsmEncodePageToRaster` word per entry.
	FRHIBufferHandle PageRasterListBuffer{};

	/// @brief M4-B's OUTPUT: one `uint` — the raster list's length.
	FRHIBufferHandle PageRasterCountBuffer{};

	/// @brief M4-C's OUTPUT: one `FRHIDispatchIndirectCommand` (12 B), accumulated on the GPU.
	FRHIBufferHandle PageIndirectArgsBuffer{};

	/// @brief M4-C's OUTPUT: `MaxPhysicalPages x mat4` (`PageClip[gl_InstanceIndex]`).
	FRHIBufferHandle PageClipBuffer{};

	/// @brief M4-C's OUTPUT: `MaxPhysicalPages x FRHIDrawIndexedIndirectCommand` (`20 B` each).
	FRHIBufferHandle PageDrawCommandsBuffer{};

	/// @brief M4-B's cross-frame witness: the PREVIOUS frame's page table (the `PageTablePrev` role).
	///
	/// The allocator mirrors a table pair it OWNS itself; this pair is the module's
	/// (`PageTableBuffer` is the table the sampler reads), so the mirror is recorded here — see
	/// `RecordGpuPageAllocation`, which does exactly what the allocator does for its own pair.
	FRHIBufferHandle PageTablePrevBuffer{};

	/// @brief M4-B's four page lists: `4 * (MaxPhysicalPages + 1)` `int32`, the counter LAST in each.
	FRHIBufferHandle PageListBuffer{};

	/// @brief M4-B's per-physical-page metadata: `MaxPhysicalPages * 24 B` (`KVsmPhysicalPageMetaWords`).
	FRHIBufferHandle PageMetaBuffer{};

	// ── Counters ───────────────────────────────────────────────────────────────────────────────

	std::uint64_t MarkedPagesThisFrame = 0;
	std::uint64_t MarkedMaskBitsThisFrame = 0;
	std::uint32_t RenderedPagesThisFrame = 0;
	std::uint32_t ReusedPagesThisFrame = 0;
	std::uint64_t InvalidationCount = 0;
	std::uint64_t FramesRendered = 0;
	std::uint64_t SmrtRaysTraced = 0;
	std::uint64_t SmrtSamplesTaken = 0;
	std::uint64_t ScreenRayHits = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Section 1 — lifetime and configuration
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVirtualShadowMapModule::Startup(FModuleContext& Context)
{
	if (Maho::GetVirtualShadowMap() != nullptr)
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"an IVirtualShadowMapService is already registered; refusing a second");
		return false;
	}
	if (!Context.Services.Register<Maho::IVirtualShadowMapService>(
			static_cast<Maho::IVirtualShadowMapService*>(this)))
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the IVirtualShadowMapService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("VirtualShadowMap",
		"installed (S1 {}x{} page space -> {}^2 virtual; S2 {} levels {}..{}; "
		"S3 page marking, no HZB cull (no per-page screen rectangle is ever received); "
		"S5 2x2x8x8 receiver masks; S6 static/dynamic page cache; S7 SMRT + KVsmSamplingGlsl)",
		KVsmPageSize, KVsmPageSize, KVsmVirtualMaxResolutionXY, KVsmClipmapLevelCount,
		KVsmClipmapFirstLevel, KVsmClipmapLastLevel);
	return true;
}

void FVirtualShadowMapModule::Shutdown(FModuleContext& Context)
{
	ShutdownService();
	// The service slot MUST be withdrawn here, not left to the module manager: a host that uninstalls and
	// re-installs this DLL (the `--test-vsm` suites do exactly that, and so does a hot reload) would
	// otherwise find the previous registration still live and this module's `Startup` would refuse the
	// second install. The unregister is the last thing that happens, after every GPU object is gone.
	if (Context.Services.Unregister<Maho::IVirtualShadowMapService>(
			static_cast<Maho::IVirtualShadowMapService*>(this)))
	{
		MAHO_LOG_INFO("VirtualShadowMap", "uninstalled (the IVirtualShadowMapService slot was withdrawn)");
	}
	else
	{
		MAHO_LOG_WARN("VirtualShadowMap",
			"uninstall did not find its own IVirtualShadowMapService registration");
	}
}

bool FVirtualShadowMapModule::Initialize(const FVsmConfig& InConfig)
{
	if (bInitialized)
	{
		MAHO_LOG_WARN("VirtualShadowMap", "Initialize called twice; the second call is ignored");
		return false;
	}
	Config = InConfig;
	Config.ClipmapLastLevel = (Config.ClipmapLastLevel >= Config.ClipmapFirstLevel)
		? Config.ClipmapLastLevel : Config.ClipmapFirstLevel;
	Config.PhysicalPoolPages = (Config.PhysicalPoolPages > 0u) ? Config.PhysicalPoolPages : 1u;
	NearLevelRadius = (Config.NearLevelRadius > 0.0f) ? Config.NearLevelRadius
		: KVsmDefaultNearLevelRadius;

	VsmCount = (Config.ClipmapLastLevel - Config.ClipmapFirstLevel + 1u)
		+ (Config.MaxLocalLights * KVsmPointLightFaceCount);
	PoolDimPages = FVsmPhysicalPagePool::ComputeDim(Config.PhysicalPoolPages);
	PoolDimTexels = PoolDimPages * KVsmPageSize;

	ResetCpuState();
	RebuildPageTableSize();

	Rhi = Maho::GetRHI();
	Render = Maho::GetRenderService();
	if (Rhi != nullptr && Render != nullptr && Rhi->IsInitialized() && Render->IsInitialized())
	{
		bGpuInitialized = InitializeGpu(*Rhi, *Render);
	}
	if (!bGpuInitialized)
	{
		// The CPU half is the mechanism; the device is an accelerator. A headless cook process still gets the
		// whole S1..S7 mathematics, and every `Record*` call answers `false` (a counted degrade, not a
		// fault).
		//
		// With no device there is no GPU page chain either, so the frame's producer is the CPU path
		// (`MarkPagesCPU` -> `UploadMarks` -> the raster) — the `bGpuPagePipeline == false` branch, set here
		// instead of being inferred from `bGpuInitialized` at every call site.
		bGpuPagePipeline = false;
		MAHO_LOG_INFO("VirtualShadowMap",
			"no device / renderer available: the CPU half is live ({} page-table entries), GPU half off "
			"(the CPU page path is the frame's producer)",
			PageTable.size());
	}
	bInitialized = true;
	return true;
}

void FVirtualShadowMapModule::ShutdownService()
{
	if (!bInitialized && !bGpuInitialized)
	{
		return;
	}
	if (bGpuInitialized && Rhi != nullptr)
	{
		ReleaseGpu(*Rhi);
	}
	Rhi = nullptr;
	Render = nullptr;
	bGpuInitialized = false;
	bInitialized = false;
	Clipmap = FVsmDirectionalClipmap{};
	PreviousClipmap = FVsmDirectionalClipmap{};
	ClipmapScrolls.clear();
	LocalLights.clear();
	Projections.clear();
	ResidentSlots.clear();
	RasterItems.clear();
	PageTable.clear();
	PageFlags.clear();
	ReceiverMasks.clear();
	PhysicalPoolMirror.clear();
	DirtyPageTableIndices.clear();
	DirtyFlagIndices.clear();
	DirtyMaskIndices.clear();
	LastFrameFlagIndices.clear();
	LastFrameTableIndices.clear();
	Pool = FVsmPhysicalPagePool{};
	Cache.Reset();
}

void FVirtualShadowMapModule::Shutdown()
{
	ShutdownService();
}

void FVirtualShadowMapModule::ResetCpuState()
{
	if (!Pool.Initialize(Config.PhysicalPoolPages))
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the physical page pool could not be initialized");
	}
	Cache.Initialize(Config);
	FrameIndex = 0;
	MarkedPagesThisFrame = 0;
	MarkedMaskBitsThisFrame = 0;
	RenderedPagesThisFrame = 0;
	ReusedPagesThisFrame = 0;
	InvalidationCount = 0;
	FramesRendered = 0;
	SmrtRaysTraced = 0;
	SmrtSamplesTaken = 0;
	ScreenRayHits = 0;
}

void FVirtualShadowMapModule::RebuildPageTableSize()
{
	const std::uint32_t Entries = VsmCount * KVsmPageTableEntriesPerVsm;
	PageTable.assign(Entries, 0u);
	PageFlags.assign(Entries, 0u);
	ReceiverMasks.assign(Entries, FVsmReceiverMask{});
	PhysicalPoolMirror.clear();
	ResidentSlots.clear();
	DirtyPageTableIndices.clear();
	DirtyFlagIndices.clear();
	DirtyMaskIndices.clear();
	LastFrameFlagIndices.clear();
	LastFrameTableIndices.clear();
	bProjectionBufferDirty = true;
}

void FVirtualShadowMapModule::MarkFlagDirty(std::uint32_t Index)
{
	DirtyFlagIndices.push_back(Index);
}

void FVirtualShadowMapModule::MarkMaskDirty(std::uint32_t Index)
{
	DirtyMaskIndices.push_back(Index);
}

void FVirtualShadowMapModule::ClearLastFramePageFlags()
{
	for (const std::uint32_t Index : LastFrameFlagIndices)
	{
		if (Index < PageFlags.size() && PageFlags[Index] != 0u)
		{
			PageFlags[Index] = 0u;
			MarkFlagDirty(Index);
		}
	}
	LastFrameFlagIndices.clear();
}

void FVirtualShadowMapModule::RebuildResidentSlots()
{
	ResidentSlots.clear();
	const std::vector<FVsmPhysicalPagePool::FSlot>& Slots = Pool.GetSlots();
	for (std::uint32_t Index = 0u; Index < Slots.size(); ++Index)
	{
		const FVsmPhysicalPagePool::FSlot& Slot = Slots[Index];
		if (Slot.State == EVsmPageStateType::Free)
		{
			continue;
		}
		ResidentSlots.emplace(VsmMakeVirtualPageKey(Slot.VsmIndex, Slot.MipLevel, Slot.VirtualPageX,
			Slot.VirtualPageY), Index);
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Section 2 — S2 and S5: the projection table
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FVirtualShadowMapModule::RebuildProjectionTable()
{
	Projections.clear();
	std::uint32_t NextVsm = 0;

	if (bHasDirectional && Clipmap.IsValid())
	{
		DirectionalDesc.VsmIndexBase = NextVsm;
		AppendClipmapProjections();
		NextVsm += Clipmap.GetLevelCount();
	}

	for (const FVsmLocalLightDesc& Light : LocalLights)
	{
		if (!Light.bCastShadow)
		{
			continue;
		}
		const std::uint32_t Faces = Light.GetFaceCount();
		const std::uint32_t Remaining = (VsmCount > NextVsm) ? (VsmCount - NextVsm) : 0u;
		if (Faces > Remaining)
		{
			// A host that configured more lights than capacity gets a counted degrade, never an overrun.
			MAHO_LOG_WARN("VirtualShadowMap",
				"local light {} needs {} VSM slots but only {} remain; the light is skipped",
				Light.LightId, Faces, Remaining);
			continue;
		}
		AppendLocalLightProjections(Light, NextVsm);
		NextVsm += Faces;
	}
	bProjectionBufferDirty = true;
}

void FVirtualShadowMapModule::AppendClipmapProjections()
{
	const FMat4 UvScaleBias = VsmMakeUvScaleBias();
	const std::uint32_t Base = DirectionalDesc.VsmIndexBase;
	for (std::size_t Index = 0; Index < Clipmap.Levels.size(); ++Index)
	{
		const FVsmClipmapLevel& Level = Clipmap.Levels[Index];
		const std::uint32_t VsmIndex = Base + static_cast<std::uint32_t>(Index);

		FVsmLightProjectionGpu Record;
		Record.WorldToShadowUv = UvScaleBias * Level.WorldToClipFloat;
		Record.ShadowViewToClip = Level.ViewToClip.ToFloat();
		Record.Meta[0] = VsmIndex * KVsmPageTableEntriesPerVsm;
		Record.Meta[1] = 0u;
		Record.Meta[2] = KVsmVirtualMaxResolutionXY;
		Record.Meta[3] = KVsmProjectionFlagClipmap
			| (Config.bEnableReceiverMasks ? KVsmProjectionFlagReceiverMask : 0u)
			| (VsmIsCoarseClipLevel(Level.Level, Index + 1u == Clipmap.Levels.size())
					? KVsmProjectionFlagCoarseClipLevel : 0u);
		Record.Params[0] = static_cast<float>(Clipmap.ResolutionLodBias) + Config.ResolutionLodBias;
		Record.Params[1] = Config.GlobalResolutionLodBias;
		// The RELATIVE level index (0-based from `FirstLevel`), because that is exactly what the marker and
		// the invalidator compute from `log2(distance)`: storing the absolute level here would make every
		// comparison miss by `FirstLevel` and nothing would ever be marked.
		Record.Params[2] = static_cast<float>(Level.Level - Clipmap.FirstLevel);
		// `0`: a clipmap record has no emitting sphere, and UE's ray-distance clamp
		// (`VirtualShadowMapProjectionSpot.ush:278-287`) is called from `TraceLocalLight` alone. The ray
		// length a clipmap trace marches is the pass's own `RayParams.x`, never a per-record copy -- the
		// pre-remediation code published `Config.MaxShadowRayLength` here a SECOND time, to nobody.
		Record.Params[3] = 0.0f;
		Record.LightParams[0] = DirectionalDesc.ViewOrigin.X;
		Record.LightParams[1] = DirectionalDesc.ViewOrigin.Y;
		Record.LightParams[2] = DirectionalDesc.ViewOrigin.Z;
		Record.LightParams[3] = NearLevelRadius;
		Projections.push_back(Record);
	}
}

void FVirtualShadowMapModule::AppendLocalLightProjections(const FVsmLocalLightDesc& Light,
	std::uint32_t VsmIndexBase)
{
	const FMat4 UvScaleBias = VsmMakeUvScaleBias();
	const double Radius = static_cast<double>((Light.Radius > 0.05f) ? Light.Radius : 0.05f);
	const double ZNear = Radius * 0.002;
	const double ZFar = Radius * 1.05;
	const std::uint32_t Faces = Light.GetFaceCount();

	for (std::uint32_t Face = 0; Face < Faces; ++Face)
	{
		// A point light owns the six cube axes; a spot light owns ONE perspective face down its own axis.
		const FVec3 FaceDirection = (Light.Type == EVsmLightType::Point) ? VsmGetCubeFaceDirection(Face)
			: Light.Direction;
		const double TanHalfFov = (Light.Type == EVsmLightType::Point) ? 1.0
			: std::tan(std::clamp(static_cast<double>(Light.SpotHalfAngleRadians), 1.0e-3, 1.5));

		// Light view: a rotation (which puts `+Z` along the face direction) then the translation that brings
		// the light to the origin. The translation is applied in LIGHT space, so it is `T * R`.
		const FVsmMat4D Rotation = VsmMakeLightViewMatrix(FaceDirection);
		const std::array<double, 4> LightInView = Rotation.TransformPoint(
			static_cast<double>(Light.Position.X), static_cast<double>(Light.Position.Y),
			static_cast<double>(Light.Position.Z));
		const FVsmMat4D View = VsmMakeTranslation(LightInView[0], LightInView[1], LightInView[2])
			* Rotation;
		const FVsmMat4D Projection = VsmMakeReverseZPerspective(TanHalfFov, ZNear, ZFar);

		const std::uint32_t VsmIndex = VsmIndexBase + Face;
		FVsmLightProjectionGpu Record;
		Record.WorldToShadowUv = UvScaleBias * (Projection * View).ToFloat();
		Record.ShadowViewToClip = Projection.ToFloat();
		Record.Meta[0] = VsmIndex * KVsmPageTableEntriesPerVsm;
		Record.Meta[1] = 0u;
		Record.Meta[2] = KVsmVirtualMaxResolutionXY;
		Record.Meta[3] = (Config.bEnableReceiverMasks ? KVsmProjectionFlagReceiverMask : 0u)
			| ((Light.Type == EVsmLightType::Point) ? KVsmProjectionFlagCubeFace : KVsmProjectionFlagSpot);
		Record.Params[0] = Config.ResolutionLodBias;
		Record.Params[1] = Config.GlobalResolutionLodBias;
		Record.Params[2] = 0.0f;
		// `w` = the lamp's `SourceRadius`: the angular size its cone is drawn inside
		// (`ConeSin = SourceRadius / DistToLight`, `VirtualShadowMapProjectionSpot.ush:305`) and therefore the
		// input of UE's per-ray distance clamp (`:384`, `:278-287`). The ray length is NOT published here: it
		// is the pass's own tuning, and a second copy in every record was a truth source nothing read.
		Record.Params[3] = Light.SourceRadius;
		Record.LightParams[0] = Light.Position.X;
		Record.LightParams[1] = Light.Position.Y;
		Record.LightParams[2] = Light.Position.Z;
		Record.LightParams[3] = Light.Radius;
		Projections.push_back(Record);
	}
}

bool FVirtualShadowMapModule::SetDirectionalLight(const FVsmDirectionalLightDesc& Desc)
{
	if (!bInitialized)
	{
		return false;
	}
	const FVsmDirectionalLightDesc PreviousDesc = DirectionalDesc;
	const bool bHadDirectional = bHasDirectional;
	DirectionalDesc = Desc;
	NearLevelRadius = (Desc.NearLevelRadius > 0.0f) ? Desc.NearLevelRadius : Config.NearLevelRadius;

	if (Clipmap.IsValid())
	{
		PreviousClipmap = Clipmap;
	}
	Clipmap = FVsmDirectionalClipmap{};
	if (!VsmBuildDirectionalClipmap(Config, Desc, Clipmap,
			PreviousClipmap.IsValid() ? &PreviousClipmap : nullptr, &ClipmapScrolls))
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the directional clipmap could not be built");
		bHasDirectional = false;
		return false;
	}
	bHasDirectional = true;

	// ── A MOVED SUN INVALIDATES EVERY CACHED PAGE ─────────────────────────────────────────────────
	//
	// The pool now PERSISTS across frames (see `PageInitPipeline`), so a page the cache kept answers "no
	// re-render needed" and keeps its depth. That is only true while the projection it was rendered with is
	// the SAME projection: a sun whose direction, origin or near-level radius changed re-projects every page,
	// and a scrolled clipmap re-addresses them (`ClipmapScrolls`), so every cached depth would be the OLD
	// sun's. The picture must follow the sun, so this is where the cache is dropped — ONCE per light change,
	// not per frame (the whole-pool clear this replaced did it every frame, which is what made the shadow
	// frame-budget dependent).
	const bool bSunMoved = (PreviousDesc.LightDirection.X != Desc.LightDirection.X)
		|| (PreviousDesc.LightDirection.Y != Desc.LightDirection.Y)
		|| (PreviousDesc.LightDirection.Z != Desc.LightDirection.Z)
		|| (PreviousDesc.ViewOrigin.X != Desc.ViewOrigin.X)
		|| (PreviousDesc.ViewOrigin.Y != Desc.ViewOrigin.Y)
		|| (PreviousDesc.ViewOrigin.Z != Desc.ViewOrigin.Z)
		|| (PreviousDesc.NearLevelRadius != Desc.NearLevelRadius)
		|| (PreviousDesc.FirstLevel != Desc.FirstLevel)
		|| (PreviousDesc.LastLevel != Desc.LastLevel)
		|| (PreviousDesc.ZRangeScale != Desc.ZRangeScale);
	if (bHadDirectional && (bSunMoved || !ClipmapScrolls.empty()))
	{
		(void)Cache.InvalidateAll(FrameIndex);
	}
	RebuildProjectionTable();
	return true;
}

void FVirtualShadowMapModule::ClearDirectionalLight()
{
	if (!bHasDirectional)
	{
		return;
	}
	bHasDirectional = false;
	Clipmap = FVsmDirectionalClipmap{};
	ClipmapScrolls.clear();
	// No light means no page can be reused: the next light's projections are unrelated to these depths.
	(void)Cache.InvalidateAll(FrameIndex);
	RebuildProjectionTable();
}

std::uint32_t FVirtualShadowMapModule::GetClipmapLevelIndexForDistance(float Distance) const noexcept
{
	if (!Clipmap.IsValid())
	{
		return 0u;
	}
	const std::uint32_t Level = VsmGetBiasedClipmapLevel(Clipmap, static_cast<double>(Distance),
		static_cast<double>(NearLevelRadius), 0.0f, Config.GlobalResolutionLodBias);
	return (Level >= Clipmap.FirstLevel)
		? std::min(Level - Clipmap.FirstLevel, Clipmap.GetLevelCount() - 1u) : 0u;
}

bool FVirtualShadowMapModule::SetLocalLights(std::span<const FVsmLocalLightDesc> Lights)
{
	if (!bInitialized)
	{
		return false;
	}
	if (Lights.size() > static_cast<std::size_t>(Config.MaxLocalLights))
	{
		MAHO_LOG_WARN("VirtualShadowMap",
			"{} local lights requested but MaxLocalLights is {}; the extra lights are dropped",
			Lights.size(), Config.MaxLocalLights);
	}
	const std::size_t Kept = std::min<std::size_t>(Lights.size(),
		static_cast<std::size_t>(Config.MaxLocalLights));

	// A CHANGED light list re-projects 6-faces-per-light, so every cached local page is stale: drop the cache
	// (once, when the list really changed — a host that republishes the same lights every frame keeps it).
	bool bLightsChanged = (LocalLights.size() != Kept);
	for (std::size_t Index = 0; Index < Kept && !bLightsChanged; ++Index)
	{
		const FVsmLocalLightDesc& Old = LocalLights[Index];
		const FVsmLocalLightDesc& New = Lights[Index];
		bLightsChanged = (Old.Type != New.Type)
			|| (Old.Position.X != New.Position.X) || (Old.Position.Y != New.Position.Y)
			|| (Old.Position.Z != New.Position.Z)
			|| (Old.Direction.X != New.Direction.X) || (Old.Direction.Y != New.Direction.Y)
			|| (Old.Direction.Z != New.Direction.Z)
			|| (Old.Radius != New.Radius) || (Old.SourceRadius != New.SourceRadius);
	}
	LocalLights.assign(Lights.begin(), Lights.begin() + static_cast<std::ptrdiff_t>(Kept));
	if (bLightsChanged)
	{
		(void)Cache.InvalidateAll(FrameIndex);
	}
	RebuildProjectionTable();
	return true;
}

FVsmLocalMipResult FVirtualShadowMapModule::GetMipLevelLocalFromReceiver(
	const FVsmLocalMipInput& Input) const noexcept
{
	FVsmLocalMipResult Result;
	Result.bUsedReceiverMask = Input.bUseReceiverMask && Config.bEnableReceiverMasks;
	if (!Result.bUsedReceiverMask)
	{
		// The S5 gate: with no receiver mask a coarser page may cover texels the primary view never saw, so
		// sampling one would read another surface's depth -- exactly how a local light leaks through a wall.
		return Result;
	}

	const double NearZ = (Input.ViewNear > 1.0e-5) ? static_cast<double>(Input.ViewNear) : 1.0e-5;
	const double Depth = std::clamp(static_cast<double>(Input.SceneDepth), 1.0e-6, 1.0);
	// Reverse-Z with an effectively infinite far plane: `linear == near / depth`.
	const double LinearDepth = NearZ / Depth;
	const double TanHalfFov = (Input.TanHalfFov > 1.0e-4) ? static_cast<double>(Input.TanHalfFov)
		: 1.0e-4;
	const double ViewportHeight = (Input.ViewportHeight > 1.0)
		? static_cast<double>(Input.ViewportHeight) : 1.0;
	const double PixelRadiusWorld = (LinearDepth * 2.0 * TanHalfFov) / ViewportHeight;

	// `VirtualShadowMapCalcPixelFootprintLocal` (`VirtualShadowMapProjectionCommon.ush:53-57`): the pixel's
	// WORLD radius through the record's OWN `ShadowViewToClip` and the receiver's shadow clip `w`, then
	// `* 2 * 16384`. No "1 / z" shortcut and no hand-picked scale factor: the projection is the record's.
	Result.FootprintTexels = static_cast<float>(VsmCalcPixelFootprintLocal(PixelRadiusWorld,
		Input.ShadowViewToClip, static_cast<double>(Input.ShadowClipW)));
	Result.MipLevel = VsmGetMipLevelLocalFromReceiver(Result.bUsedReceiverMask,
		static_cast<double>(Result.FootprintTexels), EVsmMipModeType::FromFootprint,
		Input.ResolutionLodBias, Input.GlobalResolutionLodBias);
	return Result;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Section 3 — S3: page marking (the CPU reference of the kernel)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVirtualShadowMapModule::MarkPageForProjection(const FVsmLightProjectionGpu& Record,
	std::uint32_t VsmIndex, const FVec3& WorldPosition, double DilationBorderSize,
	double PixelRadiusWorld, std::vector<FVsmPageMark>& OutMarks) const
{
	const std::uint32_t Flags = Record.Meta[3];
	const bool bClipmap = (Flags & KVsmProjectionFlagClipmap) != 0u;
	const bool bMarkReceiver = (Flags & KVsmProjectionFlagReceiverMask) != 0u;

	if (bClipmap)
	{
		// S2: the level is a function of the receiver's `log2(distance)` from the clipmap origin. A record
		// answers only when the receiver's biased level IS this record's level, which is exactly
		// `MarkPageClipmap`'s `ClipmapIndex` test.
		const double Base = static_cast<double>(Record.LightParams[3]);
		const double SafeBase = (Base > 1.0e-6) ? Base : 1.0;
		const double DeltaX = static_cast<double>(WorldPosition.X)
			- static_cast<double>(Record.LightParams[0]);
		const double DeltaY = static_cast<double>(WorldPosition.Y)
			- static_cast<double>(Record.LightParams[1]);
		const double DeltaZ = static_cast<double>(WorldPosition.Z)
			- static_cast<double>(Record.LightParams[2]);
		const double Distance = std::sqrt((DeltaX * DeltaX) + (DeltaY * DeltaY) + (DeltaZ * DeltaZ));
		const double AbsoluteLevel = std::floor(std::log2(((Distance > SafeBase) ? Distance : SafeBase)
			/ SafeBase));
		const double Wanted = std::floor(AbsoluteLevel + static_cast<double>(Record.Params[0])
			+ static_cast<double>(Record.Params[1]));
		if (static_cast<float>(Wanted) != Record.Params[2])
		{
			return false;
		}
	}
	else
	{
		const double Radius = static_cast<double>(Record.LightParams[3]);
		const double DeltaX = static_cast<double>(WorldPosition.X)
			- static_cast<double>(Record.LightParams[0]);
		const double DeltaY = static_cast<double>(WorldPosition.Y)
			- static_cast<double>(Record.LightParams[1]);
		const double DeltaZ = static_cast<double>(WorldPosition.Z)
			- static_cast<double>(Record.LightParams[2]);
		if (((DeltaX * DeltaX) + (DeltaY * DeltaY) + (DeltaZ * DeltaZ)) > (Radius * Radius))
		{
			return false;
		}
	}

	const FVec4 Clip = Record.WorldToShadowUv
		* FVec4{ WorldPosition.X, WorldPosition.Y, WorldPosition.Z, 1.0f };
	if (!(Clip.W > 0.0f))
	{
		return false;
	}
	const double U = static_cast<double>(Clip.X) / static_cast<double>(Clip.W);
	const double V = static_cast<double>(Clip.Y) / static_cast<double>(Clip.W);
	const double Z = static_cast<double>(Clip.Z) / static_cast<double>(Clip.W);
	if (U < 0.0 || U > 1.0 || V < 0.0 || V > 1.0 || Z < 0.0 || Z > 1.0)
	{
		return false;
	}

	// ── The MIP this page is marked at (`VirtualShadowMapPageMarking.usf:741-742`) ─────────────────
	//
	// A LOCAL light is marked at `GetMipLevelLocal(VirtualShadowMapId, Primary.TranslatedWorldPosition,
	// Primary.SceneDepth)`, i.e. from the RECEIVER's own screen footprint (`:55-62`, whose footprint is the
	// one `VirtualShadowMapGetMipLevelLocalFromReceiver` takes). A CLIPMAP level is always marked at mip 0
	// (`MarkPageClipmap` -> `MarkPage(..., 0, ...)`, `:144-157`): every clipmap level is its own virtual
	// shadow map, so there is no mip chain to drop into.
	//
	// Marking every local light at mip 0 -- which is what this line used to do -- is what saturated the
	// pool: 44 faces of mip-0 detail took 1843 of 2048 slots and the 2249 requests that did not fit were
	// pages the sampler then looked for and did not find, which a sampler answers as "fully lit".
	std::uint32_t MipLevel = 0u;
	if (!bClipmap)
	{
		const double RadiusWorld = (PixelRadiusWorld > 0.0)
			? static_cast<double>(PixelRadiusWorld) : 0.0;
		// `Params[2]` is the record's `MinMipLevel` (see `FVsmLightProjectionGpu`). Clamped into the mip
		// chain's own range, and a non-finite value answers `0`: the field is a float on a GPU ABI, so a
		// producer that wrote a NaN must not become an out-of-range cast here.
		const float RawMinMip = Record.Params[2];
		const auto MinMipLevel = static_cast<std::uint32_t>(
			(std::isfinite(RawMinMip) && RawMinMip > 0.0f)
				? (std::min)(RawMinMip, static_cast<float>(KVsmMaxMipLevels - 1u)) : 0.0f);
		MipLevel = VsmSelectLocalPageMip(bMarkReceiver, RadiusWorld, Record.ShadowViewToClip,
			static_cast<double>(Clip.W), EVsmMipModeType::FromFootprint, Record.Params[0],
			Record.Params[1], MinMipLevel);
	}

	// The texel / page address AT THAT MIP (`CalcLevelDimsTexels(MipLevel)`), never at mip 0.
	const FVsmPageMarkAddress Address = VsmCalcPageMarkAddress(MipLevel, U, V);

	FVsmPageMark Mark;
	Mark.VsmIndex = VsmIndex;
	Mark.MipLevel = MipLevel;
	Mark.PageX = Address.PageX;
	Mark.PageY = Address.PageY;
	Mark.Flags = KVsmPageFlagAllocated | KVsmPageFlagDetailGeometry;
	if (bMarkReceiver)
	{
		Mark.ReceiverMask.Mark(Address.GetInPageX(), Address.GetInPageY());
	}
	OutMarks.push_back(Mark);

	// ── The page-dilation border (`VirtualShadowMapPageMarking.usf:118-141`) ─────────────────────
	//
	// The offset is added to the FLOAT PAGE ADDRESS along ONE diagonal (`PageDilationDither`), both signs
	// are tried, and a candidate that truncates back onto the marked page is dropped. `0` disables the whole
	// thing. The dither sign comes from the page's own parity -- the CPU analogue of UE's per-2x2-pixel-
	// group `GroupIndex & 1 / & 2` (`PageMarking.usf:606-612`) -- so neighbouring pages pick different
	// diagonals and the four corners are covered collectively instead of per-pixel.
	const double DitherX = ((Address.PageX & 1u) != 0u) ? 1.0 : -1.0;
	const double DitherY = ((Address.PageY & 1u) != 0u) ? 1.0 : -1.0;
	std::array<std::array<std::uint32_t, 2>, 2> Dilated{};
	const std::uint32_t DilatedCount = VsmCalcPageDilation(MipLevel, U, V, DilationBorderSize,
		DitherX, DitherY, Dilated);
	for (std::uint32_t Index = 0u; Index < DilatedCount; ++Index)
	{
		FVsmPageMark DilationMark = Mark;
		DilationMark.PageX = Dilated[Index][0];
		DilationMark.PageY = Dilated[Index][1];
		// A dilation page is rendered but carries NO receiver: no on-screen pixel landed in it, and a mask
		// bit there would make S5 over-estimate coverage and blur a shadow with no receiver behind it.
		DilationMark.ReceiverMask = FVsmReceiverMask{};
		OutMarks.push_back(DilationMark);
	}
	return true;
}

bool FVirtualShadowMapModule::MarkPagesCPU(std::span<const FVsmReceiverSample> Samples,
	std::vector<FVsmPageMark>& OutMarked)
{
	OutMarked.clear();
	if (!bInitialized || Projections.empty())
	{
		return false;
	}

	const double DilationDirectional = static_cast<double>(Config.PageDilationBorderSizeDirectional);
	const double DilationLocal = static_cast<double>(Config.PageDilationBorderSizeLocal);

	std::vector<FVsmPageMark> Raw;
	Raw.reserve((Samples.size() * 2u) + (Projections.size() * 4u));

	// ── 1) The COARSE pages, FIRST ────────────────────────────────────────────────────────────
	//
	// UE 5.6 `VirtualShadowMapArray.cpp:2076-2081`: "Mark coarse pages ... NOTE: Must do this *first* ... We
	// avoid writing with atomics since that is much slower." The per-pixel pass below therefore runs after
	// them, and `VsmMergePageMarks` ORs a coarse page with a pixel page that happens to land on it (the
	// pixel page's `DETAIL_GEOMETRY` bit is a strict superset of the coarse page's `ALLOCATED`, which is the
	// same outcome UE's plain-store overwrite produces).
	(void)VsmMarkCoarsePages(Projections, Config.bEnableReceiverMasks, Raw);

	// ── 2) The per-receiver pixel pages ──────────────────────────────────────────────────────
	//
	// `Sample.PixelRadiusWorld` is the receiver's own screen footprint in WORLD units, which is the only
	// input a local light's page mip needs (`GetMipLevelLocal`, `VirtualShadowMapPageMarking.usf:55-62,
	// 741-742`). A clipmap level ignores it and marks mip 0.
	for (const FVsmReceiverSample& Sample : Samples)
	{
		for (const FVsmLightProjectionGpu& Record : Projections)
		{
			const std::uint32_t VsmIndex = Record.Meta[0] / KVsmPageTableEntriesPerVsm;
			const bool bClipmap = (Record.Meta[3] & KVsmProjectionFlagClipmap) != 0u;
			(void)MarkPageForProjection(Record, VsmIndex, Sample.WorldPosition,
				bClipmap ? DilationDirectional : DilationLocal,
				static_cast<double>(Sample.PixelRadiusWorld), Raw);
		}
	}
	OutMarked = VsmMergePageMarks(std::move(Raw));

	// ── No HZB page cull happens here, and nothing pretends otherwise ───────────────────────────
	//
	// A page can only be culled against its real SCREEN rectangle (`VirtualShadowMapPageOverlap.ush:214-253`
	// evaluates the page's 4x4 HZB block at exactly that rectangle), which needs the primary view's
	// view-projection -- an input this entry point does not take. The removed test used the WHOLE SCREEN for
	// every page, so it never asked "is this page hidden", it asked "is the screen hidden", and the pages it
	// dropped were exactly the ones whose receivers had just been marked. The S4 mathematics stays in
	// `VsmMath.h` as the graded CPU reference, but the service publishes neither a pyramid nor a cull count,
	// so there is no counter here that could only ever read `0`.
	std::uint64_t MaskBits = 0;
	for (const FVsmPageMark& Mark : OutMarked)
	{
		MaskBits += Mark.ReceiverMask.CountBits();
	}
	MarkedPagesThisFrame += static_cast<std::uint64_t>(OutMarked.size());
	MarkedMaskBitsThisFrame += MaskBits;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Section 4 — S1 / S6: the page table, the physical pool and the cache
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FVirtualShadowMapModule::WritePageTableEntry(std::uint32_t EntryIndex,
	const FVsmPageTableEntry& Entry)
{
	if (EntryIndex >= PageTable.size())
	{
		return;
	}
	const FVsmPackedPageTableEntry Packed = VsmEncodePageTableEntry(Entry);
	if (PageTable[EntryIndex] == Packed.Packed)
	{
		// Already exactly this value (e.g. re-written on a second `UploadMarks` of the same frame's mark
		// set): keep it tracked for the frame's rebuild but do not re-upload it.
		LastFrameTableIndices.push_back(EntryIndex);
		return;
	}
	PageTable[EntryIndex] = Packed.Packed;
	DirtyPageTableIndices.push_back(EntryIndex);
	LastFrameTableIndices.push_back(EntryIndex);
}

bool FVirtualShadowMapModule::PageResidentThunk(const void* Context, std::uint32_t VsmIndex,
	std::uint32_t MipLevel, std::uint32_t PageX, std::uint32_t PageY, std::uint32_t& OutPhysPageX,
	std::uint32_t& OutPhysPageY)
{
	const auto* const Self = static_cast<const FVirtualShadowMapModule*>(Context);
	return (Self != nullptr) && Self->IsPageResidentAt(VsmIndex, MipLevel, PageX, PageY, OutPhysPageX,
		OutPhysPageY);
}

bool FVirtualShadowMapModule::IsPageResidentAt(std::uint32_t VsmIndex, std::uint32_t MipLevel,
	std::uint32_t PageX, std::uint32_t PageY, std::uint32_t& OutPhysPageX,
	std::uint32_t& OutPhysPageY) const noexcept
{
	if (VsmIndex >= VsmCount)
	{
		return false;
	}
	const std::uint32_t EntryIndex = VsmCalcPageTableIndex(VsmIndex * KVsmPageTableEntriesPerVsm,
		MipLevel, PageX, PageY);
	if (EntryIndex >= PageTable.size())
	{
		return false;
	}
	const FVsmPageTableEntry Entry = VsmDecodePageTableEntry(FVsmPackedPageTableEntry{ PageTable[EntryIndex] });
	// `bValidForRendering` is the ONLY bit that means "a page is rendered here": a pointer also carries
	// `bAnyMipValid`, and a chain built on pointers would end on a physical slot nobody wrote.
	if (!Entry.bValidForRendering || Entry.LodOffset != 0u)
	{
		return false;
	}
	OutPhysPageX = Entry.PhysPageX;
	OutPhysPageY = Entry.PhysPageY;
	return true;
}

void FVirtualShadowMapModule::WriteMappedPageChain(const FVsmMappedPageChain& Chain)
{
	for (std::uint32_t Index = 0u; Index < Chain.Count; ++Index)
	{
		const FVsmMappedPagePointer& Pointer = Chain.Pointers[Index];
		if (Pointer.LodOffset == 0u || Pointer.VsmIndex >= VsmCount)
		{
			continue;
		}
		const std::uint32_t EntryIndex = VsmCalcPageTableIndex(
			Pointer.VsmIndex * KVsmPageTableEntriesPerVsm, Pointer.MipLevel, Pointer.PageX, Pointer.PageY);
		// A RESIDENT page always beats a pointer, and the finest pointer beats a coarser one: the chain is
		// built nearest-resident-first, so "already answers" is exactly "leave it alone".
		if (EntryIndex >= PageTable.size() || PageTable[EntryIndex] != 0u)
		{
			continue;
		}
		FVsmPageTableEntry Entry;
		Entry.PhysPageX = Pointer.PhysPageX;
		Entry.PhysPageY = Pointer.PhysPageY;
		Entry.LodOffset = Pointer.LodOffset;
		Entry.bAllocated = true;
		Entry.bAnyMipValid = true;
		// A pointer names a page rendered at ANOTHER mip / level, so it must never be rasterised into
		// (`VSM_PHYSICAL_PAGE_VALID_FOR_RENDERING_FLAG`'s whole reason).
		Entry.bValidForRendering = false;
		WritePageTableEntry(EntryIndex, Entry);
	}
}

void FVirtualShadowMapModule::PropagateMappedMipsLocal(std::uint32_t VsmIndex, std::uint32_t MipLevel,
	std::uint32_t PageX, std::uint32_t PageY)
{
	// `PropagateMappedMips`, LOCAL branch (`VirtualShadowMapPageManagement.usf:337-380`): the whole purpose
	// of the mip chain is that a lookup at a FINER mip answers with a HIERARCHICAL POINTER to the nearest
	// resident COARSER page. Without it a receiver whose page could not be made resident finds nothing and
	// falls back to "lit" -- the classic "shadows vanish with distance".
	//
	// DIRECTION. UE walks `Level` from `VSM_MAX_MIP_LEVELS - 1` DOWN to `MinLevel`, remembers the last
	// `bThisLODValid` mip, and writes `ShadowEncodePageTable(pPage.PhysicalAddress, MipOffset)` into the
	// entry at `Level` -- the FINER level -- with `MipOffset = MappedPageLevel - Level > 0`. The sampler
	// then reads `SampledMip = MinMip + LodOffset` (`ProjectionCommon.ush:203-229`), which only lands on
	// the resident page when the offset is a positive jump from the entry's own mip. The inverted version
	// this replaces wrote the offset into the COARSER entry, so the sampler jumped one level PAST the page
	// that exists, found nothing, and answered "lit".
	const FVsmMappedPageChain Chain = VsmBuildLocalMipPointerChain(VsmIndex, MipLevel, PageX, PageY,
		this, &FVirtualShadowMapModule::PageResidentThunk);
	WriteMappedPageChain(Chain);
}

void FVirtualShadowMapModule::PropagateClipmapLevels(std::uint32_t VsmIndex, std::uint32_t PageX,
	std::uint32_t PageY)
{
	// `PropagateMappedMips`, DIRECTIONAL branch (`VirtualShadowMapPageManagement.usf:298-333`): a
	// directional light has ONE mip per virtual shadow map and one virtual shadow map PER CLIPMAP LEVEL, so
	// `LodOffset` is a CLIPMAP LEVEL offset -- `ClipmapLevelId = VirtualShadowMapId + ClipmapLevelOffset`
	// (`ProjectionCommon.ush:203-204`).
	//
	// DIRECTION. UE reads the RECEIVER's own level-0 entry; when it is not `bThisLODValid` it searches
	// COARSER levels for the first resident page and writes the pointer into the RECEIVER's own entry.
	// The consumer has always read it that way (`KFragmentShaderBodyVsm.glsl`: `CoarseLevel = Level +
	// Entry.LodOffset`), so writing the pointer into the COARSER level's table -- which is what this
	// function used to do -- made the lookup one level too far and every non-resident directional page
	// answered "fully lit".
	if (!Clipmap.IsValid() || VsmIndex < Clipmap.VsmIndexBase)
	{
		return;
	}
	const std::uint32_t FineIndex = VsmIndex - Clipmap.VsmIndexBase;
	if (FineIndex >= Clipmap.GetLevelCount())
	{
		return;
	}
	const FVsmMappedPageChain Chain = VsmBuildClipmapPointerChain(Clipmap, FineIndex, PageX, PageY,
		this, &FVirtualShadowMapModule::PageResidentThunk);
	WriteMappedPageChain(Chain);
}

void FVirtualShadowMapModule::InvalidateEntriesForPhysicalPage(std::uint32_t PhysPageX,
	std::uint32_t PhysPageY)
{
	// The eviction / pool-clear half of the cache contract: `FVsmPhysicalPagePool::EvictOldest` FREES a
	// slot, and any page-table entry still naming it now aliases whatever the next allocation puts there --
	// a shadow that silently appears in the wrong place, which is the worst failure mode a shadow map has.
	// Scanning the entries written this frame is enough: the table is rebuilt from scratch every frame, so
	// no OTHER entry can point at this slot.
	std::size_t Cleared = 0;
	for (const std::uint32_t Index : LastFrameTableIndices)
	{
		if (Index >= PageTable.size() || PageTable[Index] == 0u)
		{
			continue;
		}
		const FVsmPageTableEntry Decoded = VsmDecodePageTableEntry(
			FVsmPackedPageTableEntry{ PageTable[Index] });
		if (Decoded.PhysPageX == PhysPageX && Decoded.PhysPageY == PhysPageY)
		{
			PageTable[Index] = 0u;
			DirtyPageTableIndices.push_back(Index);
			++Cleared;
		}
	}
	(void)Cleared;
}

void FVirtualShadowMapModule::ClearLastFramePageTable()
{
	for (const std::uint32_t Index : LastFrameTableIndices)
	{
		if (Index < PageTable.size() && PageTable[Index] != 0u)
		{
			PageTable[Index] = 0u;
			DirtyPageTableIndices.push_back(Index);
		}
	}
	LastFrameTableIndices.clear();
}

std::uint32_t FVirtualShadowMapModule::UploadMarksInternal(const std::vector<FVsmPageMark>& Marks)
{
	if (!bInitialized)
	{
		return 0u;
	}
	// ── The page table is REBUILT every frame ────────────────────────────────────────────────
	//
	// `PropagateMappedMips` / `AllocateNewPageMappings` write the table from THIS frame's request flags in
	// UE, i.e. a page nobody asked for this frame has no entry at all. Maho used to keep last frame's
	// entries, which is the second hole of the pre-remediation cache: a page that stopped being requested
	// (or whose physical slot was recycled) kept decoding to a stale physical page, and the S6 "static"
	// promotion then made that stale read permanent. Zeroing the previous frame's entries first makes
	// "resident" mean exactly "asked for this frame".
	ClearLastFramePageFlags();
	ClearLastFramePageTable();
	RasterItems.clear();
	RenderedPagesThisFrame = 0u;
	ReusedPagesThisFrame = 0u;

	for (const FVsmPageMark& Mark : Marks)
	{
		const std::uint32_t VsmIndex = Mark.VsmIndex;
		if (VsmIndex >= VsmCount)
		{
			continue;
		}
		const std::uint32_t PageIndex = VsmCalcPageTableIndex(VsmIndex * KVsmPageTableEntriesPerVsm,
			Mark.MipLevel, Mark.PageX, Mark.PageY);

		// 1) The request flags, exactly as the kernel would write them.
		PageFlags[PageIndex] |= Mark.Flags;
		LastFrameFlagIndices.push_back(PageIndex);
		MarkFlagDirty(PageIndex);
		if (!Mark.ReceiverMask.IsEmpty())
		{
			ReceiverMasks[PageIndex].Merge(Mark.ReceiverMask);
			MarkMaskDirty(PageIndex);
		}

		// 2) The S6 cache decides whether this page actually has to be rasterized.
		const bool bNeedsRender = Cache.RequestPage(VsmIndex, Mark.MipLevel, Mark.PageX, Mark.PageY,
			FrameIndex);

		const std::uint64_t Key = VsmMakeVirtualPageKey(VsmIndex, Mark.MipLevel, Mark.PageX, Mark.PageY);
		auto Resident = ResidentSlots.find(Key);
		if (Resident == ResidentSlots.end())
		{
			FVsmPhysicalPagePool::FSlot* Slot = Pool.Allocate(VsmIndex, Mark.MipLevel, Mark.PageX,
				Mark.PageY, FrameIndex);
			if (Slot == nullptr)
			{
				// The pool is exhausted: retire the oldest unrequested page, INVALIDATE every page-table
				// entry that named its physical page (a freed slot's address is handed to another virtual
				// page on the next allocation, and an entry still pointing at it would sample that page's
				// depth -- a shadow in the wrong place), rebuild the resident map and retry ONCE. A page
				// that still cannot be allocated is simply not rendered this frame (counted, never silent).
				FVsmPhysicalPagePool::FSlot Evicted;
				if (Pool.EvictOldest(FrameIndex, 1u, &Evicted)
					!= std::numeric_limits<std::uint32_t>::max())
				{
					InvalidateEntriesForPhysicalPage(static_cast<std::uint32_t>(Evicted.PageX),
						static_cast<std::uint32_t>(Evicted.PageY));
					// …and the CACHE must forget it too. A `Static` victim would answer "reuse, no
					// re-render" on the frame it is allocated again, so the page would be rasterised from
					// whatever occupied the slot last (or not at all) while the table claims it is fresh.
					std::vector<FVsmPageMark> Victim(1u);
					Victim[0].VsmIndex = Evicted.VsmIndex;
					Victim[0].MipLevel = Evicted.MipLevel;
					Victim[0].PageX = Evicted.VirtualPageX;
					Victim[0].PageY = Evicted.VirtualPageY;
					(void)Cache.InvalidatePages(Victim, EVsmInvalidationReasonType::Updated, FrameIndex);
				}
				RebuildResidentSlots();
				Slot = Pool.Allocate(VsmIndex, Mark.MipLevel, Mark.PageX, Mark.PageY, FrameIndex);
				if (Slot == nullptr)
				{
					continue;
				}
			}
			ResidentSlots.emplace(Key, Pool.IndexOf(Slot));
			Resident = ResidentSlots.find(Key);
		}

		const FVsmPhysicalPagePool::FSlot& Slot = Pool.GetSlots()[Resident->second];

		// 3) The page-table entry the sampler reads.
		FVsmPageTableEntry Entry;
		Entry.PhysPageX = static_cast<std::uint32_t>(Slot.PageX);
		Entry.PhysPageY = static_cast<std::uint32_t>(Slot.PageY);
		Entry.LodOffset = 0u;
		Entry.bAllocated = true;
		Entry.bAnyMipValid = true;
		Entry.bValidForRendering = true;
		Entry.bStaticCached = false;
		WritePageTableEntry(PageIndex, Entry);

		if (bNeedsRender)
		{
			FVsmPageRasterItem Item;
			Item.VsmIndex = VsmIndex;
			Item.MipLevel = Mark.MipLevel;
			Item.PageX = Mark.PageX;
			Item.PageY = Mark.PageY;
			Item.PhysPageX = Entry.PhysPageX;
			Item.PhysPageY = Entry.PhysPageY;
			if (!Projections.empty())
			{
				const FVsmLightProjectionGpu& Record = Projections[std::min<std::uint32_t>(VsmIndex,
					static_cast<std::uint32_t>(Projections.size()) - 1u)];
				// The MIP-SCALED form (`VsmMath.h`): `2 * PageDim` at `Mip`, which is
				// `2 * KVsmPageSize` only at mip 0. The local copy this TU used to carry was the mip-0
				// constant, so `Mip > 0` pages were rasterised into a corner of their own viewport --
				// the mip bug this line fixes (`VsmGpuPageWorkItemsShaders.h` builds the GPU twin of the
				// same matrix through `KVsmCoreGlsl::VsmMakePageClipFromUv`).
				Item.WorldToPageClip = Maho::VsmMakePageClipFromUvForMip(Mark.PageX, Mark.PageY,
					Mark.MipLevel) * Record.WorldToShadowUv;
			}
			RasterItems.push_back(Item);
			++RenderedPagesThisFrame;
		}
		else
		{
			++ReusedPagesThisFrame;
		}
	}

	// ── 4) The hierarchical pointers, AFTER every resident entry ─────────────────────────────
	//
	// Two readings of `LodOffset`, one per projection type: across CLIPMAP LEVELS for a directional light,
	// across MIPS inside one virtual shadow map for a local light
	// (`VirtualShadowMapPageManagement.usf:281-336` vs `:337-380`). This is the only place the sampler's
	// pointer chain is produced, which is why the sampler itself needs no search loop.
	//
	// The list is the frame's REQUEST list, not the resident list, and that is the whole point of the
	// direction: a pointer exists for a page that was ASKED FOR and did NOT become resident. Driving it
	// from the resident set (the previous shape) could only ever build chains out of pages that need no
	// fallback at all, which is why the sampler's pointer path never fired.
	//
	// UE scans every level-0 page of the map (`:285-288`); the request list is exactly the set of pages a
	// receiver can look up this frame, so the union of the two is the same answer at a fraction of the cost
	// -- a page nobody requested has no receiver and is never sampled.
	for (const FVsmPageMark& Mark : Marks)
	{
		const std::uint32_t VsmIndex = Mark.VsmIndex;
		if (VsmIndex >= VsmCount || Mark.MipLevel >= KVsmMaxMipLevels)
		{
			continue;
		}
		// A page that IS resident answers with its own entry: no pointer may shadow it.
		std::uint32_t ResidentPhysX = 0u;
		std::uint32_t ResidentPhysY = 0u;
		if (IsPageResidentAt(VsmIndex, Mark.MipLevel, Mark.PageX, Mark.PageY, ResidentPhysX, ResidentPhysY))
		{
			continue;
		}
		const bool bClipmap = (VsmIndex < Projections.size())
			&& ((Projections[VsmIndex].Meta[3] & KVsmProjectionFlagClipmap) != 0u);
		if (bClipmap)
		{
			// Clipmap pages are mip-0 only (`MarkPageClipmap` -> `MarkPage(..., 0, ...)`).
			if (Mark.MipLevel == 0u)
			{
				PropagateClipmapLevels(VsmIndex, Mark.PageX, Mark.PageY);
			}
		}
		else
		{
			PropagateMappedMipsLocal(VsmIndex, Mark.MipLevel, Mark.PageX, Mark.PageY);
		}
	}

	// A static page keeps the STATIC bit in its page-table entry, so a consumer can tell a cached page from a
	// freshly rendered one (the S6 acceptance gate reads that bit).
	for (const FVsmPageCacheEntry& Entry : Cache.GetEntries())
	{
		if (Entry.State != EVsmPageStateType::Static)
		{
			continue;
		}
		const std::uint32_t EntryIndex = VsmCalcPageTableIndex(
			Entry.VsmIndex * KVsmPageTableEntriesPerVsm, Entry.MipLevel, Entry.PageX, Entry.PageY);
		if (EntryIndex >= PageTable.size())
		{
			continue;
		}
		FVsmPageTableEntry Decoded = VsmDecodePageTableEntry(
			FVsmPackedPageTableEntry{ PageTable[EntryIndex] });
		if (Decoded.bAnyMipValid && !Decoded.bStaticCached)
		{
			Decoded.bStaticCached = true;
			WritePageTableEntry(EntryIndex, Decoded);
		}
	}

	// The GPU mirrors are flushed HERE, not only inside `RecordPageMarking`: a host may legitimately upload a
	// frame's page set and then rasterize (or sample) without running the marking kernel again, and a page
	// table that only reaches the device on the marking pass would leave the very next sample reading a
	// table from a PREVIOUS frame — the sample then finds no page and answers "lit", which is exactly how a
	// shadow silently disappears.
	if (bGpuInitialized && Rhi != nullptr)
	{
		(void)UploadDirtyBuffers(*Rhi);
	}

	return RenderedPagesThisFrame;
}

std::uint32_t FVirtualShadowMapModule::GetResidentPageCount() const noexcept
{
	return Pool.GetPageCount() - Pool.GetFreeCount();
}

std::uint32_t FVirtualShadowMapModule::InvalidatePrimitive(const FVsmPrimitiveBounds& Bounds,
	EVsmInvalidationReasonType Reason)
{
	if (!bInitialized || !Bounds.IsValid() || Projections.empty())
	{
		return 0u;
	}

	// The exact page intersection: the AABB's eight corners are projected into every configured projection
	// and the page rectangle is taken from them. A primitive that moves 10 cm therefore invalidates the
	// handful of pages it touches -- not the whole map, which is what a naive "invalidate everything" does
	// and what makes a moving object cost as much as a rotating sun.
	const float Corners[8][3] = {
		{ Bounds.Min.X, Bounds.Min.Y, Bounds.Min.Z }, { Bounds.Max.X, Bounds.Min.Y, Bounds.Min.Z },
		{ Bounds.Min.X, Bounds.Max.Y, Bounds.Min.Z }, { Bounds.Max.X, Bounds.Max.Y, Bounds.Min.Z },
		{ Bounds.Min.X, Bounds.Min.Y, Bounds.Max.Z }, { Bounds.Max.X, Bounds.Min.Y, Bounds.Max.Z },
		{ Bounds.Min.X, Bounds.Max.Y, Bounds.Max.Z }, { Bounds.Max.X, Bounds.Max.Y, Bounds.Max.Z },
	};

	std::vector<FVsmPageMark> Pages;
	constexpr std::uint32_t MaxPagesPerRecord = 4096u;
	constexpr double Texels = static_cast<double>(KVsmVirtualMaxResolutionXY);

	for (const FVsmLightProjectionGpu& Record : Projections)
	{
		const std::uint32_t VsmIndex = Record.Meta[0] / KVsmPageTableEntriesPerVsm;
		if (VsmIndex >= VsmCount)
		{
			continue;
		}
		if ((Record.Meta[3] & KVsmProjectionFlagClipmap) != 0u)
		{
			// A clipmap level only owns the receivers whose DISTANCE selects it: a 5 metre box must not
			// invalidate pages of the 200 km level, so the level index bounds the test.
			const double LevelIndex = static_cast<double>(Record.Params[2]);
			const double Base = static_cast<double>(Record.LightParams[3]);
			const double SafeBase = (Base > 1.0e-6) ? Base : 1.0;
			double MinLevel = 1.0e30;
			double MaxLevel = -1.0e30;
			for (const auto& Corner : Corners)
			{
				const double Dx = static_cast<double>(Corner[0])
					- static_cast<double>(Record.LightParams[0]);
				const double Dy = static_cast<double>(Corner[1])
					- static_cast<double>(Record.LightParams[1]);
				const double Dz = static_cast<double>(Corner[2])
					- static_cast<double>(Record.LightParams[2]);
				const double Distance = std::sqrt((Dx * Dx) + (Dy * Dy) + (Dz * Dz));
				const double Level = std::floor(std::log2(((Distance > SafeBase) ? Distance : SafeBase)
					/ SafeBase));
				MinLevel = std::min(MinLevel, Level);
				MaxLevel = std::max(MaxLevel, Level);
			}
			const double Bias = static_cast<double>(Record.Params[0])
				+ static_cast<double>(Record.Params[1]);
			if ((MinLevel + Bias) > LevelIndex || (MaxLevel + Bias) < LevelIndex)
			{
				continue;
			}
		}

		std::int32_t MinPageX = std::numeric_limits<std::int32_t>::max();
		std::int32_t MinPageY = std::numeric_limits<std::int32_t>::max();
		std::int32_t MaxPageX = -1;
		std::int32_t MaxPageY = -1;
		bool bAnyInside = false;
		for (const auto& Corner : Corners)
		{
			const FVec4 Clip = Record.WorldToShadowUv * FVec4{ Corner[0], Corner[1], Corner[2], 1.0f };
			if (!(Clip.W > 1.0e-9f))
			{
				continue;
			}
			const double U = static_cast<double>(Clip.X) / static_cast<double>(Clip.W);
			const double V = static_cast<double>(Clip.Y) / static_cast<double>(Clip.W);
			const double Z = static_cast<double>(Clip.Z) / static_cast<double>(Clip.W);
			if (U < 0.0 || U > 1.0 || V < 0.0 || V > 1.0 || Z < 0.0 || Z > 1.0)
			{
				continue;
			}
			bAnyInside = true;
			const auto PageXCoord = static_cast<std::int32_t>(
				std::clamp(U * Texels, 0.0, Texels - 1.0)) >> KVsmLog2PageSize;
			const auto PageYCoord = static_cast<std::int32_t>(
				std::clamp(V * Texels, 0.0, Texels - 1.0)) >> KVsmLog2PageSize;
			MinPageX = std::min(MinPageX, PageXCoord);
			MinPageY = std::min(MinPageY, PageYCoord);
			MaxPageX = std::max(MaxPageX, PageXCoord);
			MaxPageY = std::max(MaxPageY, PageYCoord);
		}
		if (!bAnyInside)
		{
			continue;
		}

		std::uint32_t Emitted = 0u;
		for (std::int32_t PageYCoord = MinPageY; PageYCoord <= MaxPageY
			&& Emitted < MaxPagesPerRecord; ++PageYCoord)
		{
			for (std::int32_t PageXCoord = MinPageX; PageXCoord <= MaxPageX
				&& Emitted < MaxPagesPerRecord; ++PageXCoord)
			{
				FVsmPageMark Mark;
				Mark.VsmIndex = VsmIndex;
				Mark.MipLevel = 0u;
				Mark.PageX = static_cast<std::uint32_t>(PageXCoord);
				Mark.PageY = static_cast<std::uint32_t>(PageYCoord);
				Mark.Flags = KVsmPageFlagAllocated;
				Pages.push_back(Mark);
				++Emitted;
			}
		}

		if ((Record.Meta[3] & KVsmProjectionFlagClipmap) == 0u)
		{
			// A local light's COARSE page (`MarkCoarsePages`'s mip-7 `(0, 0)`) is invalidated too.
			// Otherwise the page cache keeps promoting it to `Static` and a moving occluder's depth is
			// reused for ever -- a shadow that stays where the object used to be. UE says the same thing in
			// the coarse kernel's own comment ("Coarse pages are very large and tend to get invalidated a
			// lot due to anything in the scene moving", `PageMarking.usf:958-959`), and with a per-frame
			// page-table rebuild an un-invalidated coarse page is the ONE way a stale copy can survive.
			FVsmPageMark CoarseMark;
			CoarseMark.VsmIndex = VsmIndex;
			CoarseMark.MipLevel = KVsmMaxMipLevels - 1u;
			CoarseMark.PageX = 0u;
			CoarseMark.PageY = 0u;
			CoarseMark.Flags = KVsmPageFlagAllocated;
			Pages.push_back(CoarseMark);
		}
	}

	const std::uint32_t Invalidated = Cache.InvalidatePages(Pages, Reason, FrameIndex);
	if (Invalidated > 0u)
	{
		++InvalidationCount;
	}
	return Invalidated;
}

FVsmStats FVirtualShadowMapModule::BuildStats() const noexcept
{
	FVsmStats Result;
	Result.FrameIndex = FrameIndex;
	Result.FramesRendered = FramesRendered;
	Result.VsmCount = VsmCount;
	Result.ClipmapLevelCount = Clipmap.IsValid() ? Clipmap.GetLevelCount() : 0u;
	Result.LocalLightCount = static_cast<std::uint32_t>(LocalLights.size());
	Result.PageTableEntries = static_cast<std::uint32_t>(PageTable.size());
	Result.PhysicalPoolPages = Pool.GetPageCount();
	Result.ResidentPages = GetResidentPageCount();
	Result.StaticPages = Cache.CountStatic();
	Result.DynamicPages = (Result.ResidentPages >= Result.StaticPages)
		? (Result.ResidentPages - Result.StaticPages) : 0u;
	Result.MarkedPages = static_cast<std::uint32_t>(
		std::min<std::uint64_t>(MarkedPagesThisFrame, 0xFFFFFFFFull));
	Result.MarkedPagesWithMask = static_cast<std::uint32_t>(
		std::min<std::uint64_t>(MarkedMaskBitsThisFrame, 0xFFFFFFFFull));
	Result.RenderedPages = RenderedPagesThisFrame;
	Result.ReusedPages = ReusedPagesThisFrame;
	Result.ReceiverMaskBits = Result.MarkedPagesWithMask;
	Result.InvalidationCount = InvalidationCount;
	Result.StaticPromotions = Cache.GetStats().Promotions;
	Result.SmrtRaysTraced = SmrtRaysTraced;
	Result.SmrtSamplesTaken = SmrtSamplesTaken;
	Result.ScreenRayHits = ScreenRayHits;
	Result.bInitialized = bInitialized;
	Result.bGpuInitialized = bGpuInitialized;
	return Result;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Section 5 — the GPU half: resources, pipelines and the uploads
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVirtualShadowMapModule::InitializeGpu(IRHI& InRhi, IRenderService& InRender)
{
	Rhi = &InRhi;
	Render = &InRender;

	FRHITextureDesc PoolDesc;
	PoolDesc.Width = PoolDimTexels;
	PoolDesc.Height = PoolDimTexels;
	PoolDesc.MipLevels = 1;
	PoolDesc.Format = ERHIFormat::R32_UInt;
	// A COLOUR ATTACHMENT, not a storage image: the page raster writes `floatBitsToUint(gl_FragCoord.z)` as
	// its colour output and lets the HARDWARE depth test (Greater under Reverse-Z) keep the nearest
	// occluder. That needs no `fragmentStoresAndAtomics` device feature, and it is what a production VSM
	// does per page anyway.
	PoolDesc.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	PoolDesc.DebugName = "VSM.PhysicalPool";
	PoolTexture = Rhi->CreateTexture(PoolDesc);

	// The depth attachment the raster pass compares against (cleared to the far plane, `Greater` keeps the
	// nearest fragment). Same extent as the pool because a page's viewport is a rectangle inside it.
	FRHITextureDesc DepthDesc;
	DepthDesc.Width = PoolDimTexels;
	DepthDesc.Height = PoolDimTexels;
	DepthDesc.MipLevels = 1;
	DepthDesc.Format = ERHIFormat::D32_SFloat;
	DepthDesc.Usage = ERHITextureUsage::DepthStencilAttachment | ERHITextureUsage::Sampled;
	DepthDesc.DebugName = "VSM.PhysicalPoolDepth";
	PoolDepth = Rhi->CreateTexture(DepthDesc);

	const auto MakeStorage = [this](std::uint64_t Bytes, const char* Name)
	{
		FRHIBufferDesc BufferDesc;
		BufferDesc.SizeBytes = (Bytes > 0u) ? Bytes : 4u;
		BufferDesc.Usage = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::TransferSrc;
		BufferDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		BufferDesc.DebugName = Name;
		return Rhi->CreateBuffer(BufferDesc);
	};
	const auto MakeUniform = [this](std::uint64_t Bytes, const char* Name)
	{
		FRHIBufferDesc BufferDesc;
		BufferDesc.SizeBytes = Bytes;
		BufferDesc.Usage = ERHIBufferUsage::Uniform;
		BufferDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		BufferDesc.DebugName = Name;
		return Rhi->CreateBuffer(BufferDesc);
	};

	PageTableBuffer = MakeStorage(static_cast<std::uint64_t>(PageTable.size()) * sizeof(std::uint32_t),
		"VSM.PageTable");
	PageFlagsBuffer = MakeStorage(static_cast<std::uint64_t>(PageFlags.size()) * sizeof(std::uint32_t),
		"VSM.PageFlags");
	MaskBuffer = MakeStorage(static_cast<std::uint64_t>(ReceiverMasks.size()) * sizeof(FVsmReceiverMask),
		"VSM.ReceiverMasks");
	ProjectionBuffer = MakeStorage(static_cast<std::uint64_t>(VsmCount) * sizeof(FVsmLightProjectionGpu),
		"VSM.Projections");
	MarkingUniformBuffer = MakeUniform(sizeof(FVsmMarkingUniforms), "VSM.MarkingParams");
	SmrtUniformBuffer = MakeUniform(sizeof(FVsmSmrtUniforms), "VSM.SmrtParams");

	const bool bResourcesValid = PoolTexture.IsValid() && PoolDepth.IsValid()
		&& PageTableBuffer.IsValid() && PageFlagsBuffer.IsValid() && MaskBuffer.IsValid()
		&& ProjectionBuffer.IsValid() && MarkingUniformBuffer.IsValid() && SmrtUniformBuffer.IsValid();
	if (!bResourcesValid)
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the GPU resources could not be created; falling back to CPU-only");
		ReleaseGpu(InRhi);
		return false;
	}

	if (!UploadProjectionRecords(InRhi) || !UploadDirtyBuffers(InRhi))
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the page table / projection table could not be uploaded");
		ReleaseGpu(InRhi);
		return false;
	}

	PoolState = ERHITextureState::Undefined;
	PoolDepthState = ERHITextureState::Undefined;
	if (!CompilePipelines())
	{
		ReleaseGpu(InRhi);
		return false;
	}

	// ── M4: the GPU page chain ───────────────────────────────────────────────────────────────────
	//
	// Initialized LAST, after the pool, the SSBOs and the three S3/S6/S7 pipelines: it consumes the page
	// table's SIZE and the pool grid's page edge, both of which exist by now. A failure here does NOT take
	// the GPU half down with it — the S3/S6/S7 passes and the whole CPU mechanism stay live and the CPU page
	// path remains the frame's producer, which is exactly what `bGpuPagePipeline == false` means. That is a
	// narrow, NAMED degrade (one boolean, logged) instead of a half-initialized chain that would record a
	// marking pass into a page table nobody allocates.
	if (!InitializeGpuPagePipeline(InRhi, InRender))
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the M4 GPU page chain could not be initialized; it stays OFF (bGpuPagePipeline = false) and the "
			"CPU page path remains the frame's producer");
	}
	else
	{
		MAHO_LOG_INFO("VirtualShadowMap",
			"M4 GPU page chain live: {} physical pages ({}x{} grid), page table {} entries, {} projection "
			"records, {} B of page clip per page, 7 kernels (marking 1 + allocation 5 + work items 1); this "
			"is an INITIALIZATION fact: the chain only produces a frame's pages once a consumer arms it, so "
			"watch for the 'page producer' line to learn which path really ran",
			PagePipelineMaxPhysicalPages, PoolDimPages, PoolDimPages, PagePipelinePageTableEntries,
			VsmCount, VsmGetPageClipBytes(1u));
	}

	MAHO_LOG_INFO("VirtualShadowMap",
		"GPU half live: pool {}x{} ({} pages of {}), page table {} entries, 3 S3/S6/S7 pipelines",
		PoolDimTexels, PoolDimTexels, PoolDimPages, KVsmPageSize, PageTable.size());
	return true;
}

bool FVirtualShadowMapModule::CompilePipelines()
{
	// The four stages are acquired from the anonymous `IShaderProgramLibrary`, so the renderer service is
	// no longer part of this path: what gates it is the device and the library itself.
	if (Rhi == nullptr)
	{
		return false;
	}
	IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the shader-program library service is not installed: no VSM stage can be acquired");
		return false;
	}

	std::vector<std::uint32_t> Spirv;

	// ── 1. Page marking (compute) ───────────────────────────────────────────────────────────────
	if (!ShaderLib->AcquireGlslStage(KVsmPageMarkingGlsl, EShaderStageType::Compute,
			"VSM.PageMarking", Spirv)
		|| Spirv.empty())
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the page-marking kernel failed to compile");
		return false;
	}
	FRHIComputePipelineDesc MarkingDesc;
	MarkingDesc.ComputeSpirv = Spirv;
	MarkingDesc.UniformBindingCount        = 1; // binding 0
	MarkingDesc.SampledTextureBindingCount = 1; // binding 4
	MarkingDesc.StorageBufferBindingCount  = 3; // bindings 12..14
	MarkingDesc.StorageImageBindingCount   = 0;
	MarkingDesc.DebugName = "VSM.PageMarking";
	MarkingPipeline = Rhi->CreateComputePipeline(MarkingDesc);
	if (!MarkingPipeline.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the page-marking pipeline could not be created");
		return false;
	}

	// ── 2. SMRT evaluation (compute) ────────────────────────────────────────────────────────────
	if (!ShaderLib->AcquireGlslStage(KVsmSmrtEvaluateGlsl, EShaderStageType::Compute,
			"VSM.SmrtEvaluate", Spirv)
		|| Spirv.empty())
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the SMRT kernel failed to compile");
		return false;
	}
	FRHIComputePipelineDesc SmrtDesc;
	SmrtDesc.ComputeSpirv = Spirv;
	SmrtDesc.UniformBindingCount        = 1; // binding 0
	SmrtDesc.SampledTextureBindingCount = 3; // bindings 4 (depth), 5 (pool), 6 (world normal)
	SmrtDesc.StorageBufferBindingCount  = 8; // bindings 12..19 (the page table is at 19)
	SmrtDesc.StorageImageBindingCount   = 1; // binding 20
	SmrtDesc.DebugName = "VSM.SmrtEvaluate";
	SmrtPipeline = Rhi->CreateComputePipeline(SmrtDesc);
	if (!SmrtPipeline.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the SMRT pipeline could not be created");
		return false;
	}

	// ── 3. Physical page raster (graphics: R32_UINT colour + D32_SFloat depth, Greater) ────────
	std::vector<std::uint32_t> VertexSpirv;
	if (!ShaderLib->AcquireGlslStage(KVsmPageRasterVertexGlsl, EShaderStageType::Vertex,
			"VSM.PageRasterVertex", VertexSpirv)
		|| VertexSpirv.empty())
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the page-raster vertex stage failed to compile");
		return false;
	}
	if (!ShaderLib->AcquireGlslStage(KVsmPageRasterFragmentGlsl, EShaderStageType::Fragment,
			"VSM.PageRasterFragment", Spirv)
		|| Spirv.empty())
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the page-raster fragment stage failed to compile");
		return false;
	}

	const std::array<FRHIVertexBinding, 1> VertexBindings{
		FRHIVertexBinding{ 0u, static_cast<std::uint32_t>(sizeof(float) * 3u), false } };
	const std::array<FRHIVertexAttribute, 1> VertexAttributes{
		FRHIVertexAttribute{ 0u, 0u, ERHIVertexFormat::Float3, 0u } };

	FRHIGraphicsPipelineDesc RasterDesc;
	RasterDesc.VertexSpirv = VertexSpirv;
	RasterDesc.FragmentSpirv = Spirv;
	RasterDesc.VertexBindings = VertexBindings;
	RasterDesc.VertexAttributes = VertexAttributes;
	RasterDesc.ColorFormat = ERHIFormat::R32_UInt;
	RasterDesc.DepthFormat = ERHIFormat::D32_SFloat;
	RasterDesc.PushConstantBytes = KVsmRasterPushBlockBytes;
	RasterDesc.UniformBindingCount = 0;
	RasterDesc.SampledTextureBindingCount = 0;
	RasterDesc.StorageBufferBindingCount = 0;
	RasterDesc.StorageImageBindingCount = 1; // binding 20
	RasterDesc.CullMode = ERHICullMode::None;
	RasterDesc.FrontFace = ERHIFrontFace::CounterClockwise;
	// The page raster MUST depth-test. `bDepthTest = false` made every caster of a page overwrite the one
	// before it, so the depth a page finally stored was "whichever caster happened to be drawn last" --
	// arbitrary, and in a hall whose roof and walls are drawn after the floor that is an occluder NEARER to
	// the light than most receivers. Every SMRT sample then compared against that depth, read "occluded",
	// and returned 0 for the sun; `GDSkyVisibility` derives the sky term from the same factor, so a whole
	// sealed interior went black instead of shadowed (`Saved/SINGLETRACK_Factory.png` measured 51.6 % of
	// pixels below 2 % luma before this line). Reverse-Z `Greater` keeps the NEAREST occluder, which is the
	// contract `VsmSampleShadowSingleTap` / `VsmSmrtTrace` compare against.
	RasterDesc.bDepthTest = true;
	RasterDesc.bDepthWrite = true;
	RasterDesc.DepthCompareOp = ERHICompareOp::Greater;
	RasterDesc.bDepthBias = false;
	RasterDesc.BlendMode = ERHIBlendModeType::Opaque;
	RasterDesc.DebugName = "VSM.PageRaster";
	RasterPipeline = Rhi->CreateGraphicsPipeline(RasterDesc);
	if (!RasterPipeline.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the page-raster pipeline could not be created");
		return false;
	}

	// ── 3b. Per-page init (graphics: the SAME attachments, no vertex buffer, no push constant) ───
	//
	// One full-page triangle per page, at `z = 0` (the far plane under Reverse-Z), through the raster's own
	// fragment stage. This is what lets the pool persist across frames: the whole-pool clear it replaces wiped
	// every cached page's depth, and the page cache then answered "static, no re-render" for pages that no
	// longer existed — the frame-budget-dependent shadow flip. The vertex stage binds nothing, so the pipeline
	// declares no vertex bindings and no attributes at all.
	std::vector<std::uint32_t> InitVertexSpirv;
	if (!ShaderLib->AcquireGlslStage(KVsmPageInitVertexGlsl, EShaderStageType::Vertex,
			"VSM.PageInitVertex", InitVertexSpirv)
		|| InitVertexSpirv.empty())
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the page-init vertex stage failed to compile");
		return false;
	}

	FRHIGraphicsPipelineDesc InitDesc;
	InitDesc.VertexSpirv = InitVertexSpirv;
	InitDesc.FragmentSpirv = RasterDesc.FragmentSpirv;
	InitDesc.ColorFormat = ERHIFormat::R32_UInt;
	InitDesc.DepthFormat = ERHIFormat::D32_SFloat;
	InitDesc.PushConstantBytes = 0;
	InitDesc.UniformBindingCount = 0;
	InitDesc.SampledTextureBindingCount = 0;
	InitDesc.StorageBufferBindingCount = 0;
	InitDesc.StorageImageBindingCount = 0;
	InitDesc.CullMode = ERHICullMode::None;
	InitDesc.FrontFace = ERHIFrontFace::CounterClockwise;
	// ── THE INIT MUST WRITE **BOTH** ATTACHMENTS ────────────────────────────────────────────────────
	//
	// The page's depth field lives in TWO storages at once: the pool's `R32_UINT` texel (what the sampler
	// reads) and this `D32_SFloat` attachment (what decides which caster wins, `Greater` under Reverse-Z).
	// UE keeps only the first because its raster `InterlockedMax`es the pool UAV after the page was cleared
	// to `0` (`ShadowDepthPixelShader.usf:105-121`, `VirtualShadowMapPhysicalPageManagement.usf:868-892`);
	// a hardware depth test cannot atomic-max, so this pass has to reset both — and a HALF reset is worse
	// than none: the colour would go back to "far" while the depth attachment kept the PREVIOUS frame's
	// nearest occluder, every caster would then fail `Greater`, and the page would permanently read "far",
	// i.e. the sun fully lit from the second frame onward (`VsmMath.h` section 3c-2).
	//
	// `bDepthTest` therefore has to be TRUE. Vulkan disables depth WRITES whenever `depthTestEnable` is
	// `VK_FALSE` — "Depth writes are always disabled when depthTestEnable is VK_FALSE" — so the previous
	// `bDepthTest = false / bDepthWrite = true` pair wrote the colour and silently left the attachment
	// untouched. `CompareOp::Always` keeps the "the init can never be rejected" intent: it is a compare that
	// always passes, not an absent test.
	InitDesc.bDepthTest = true;
	InitDesc.bDepthWrite = true;
	InitDesc.DepthCompareOp = ERHICompareOp::Always;
	InitDesc.bDepthBias = false;
	InitDesc.BlendMode = ERHIBlendModeType::Opaque;
	InitDesc.DebugName = "VSM.PageInit";
	PageInitPipeline = Rhi->CreateGraphicsPipeline(InitDesc);
	if (!PageInitPipeline.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the per-page init pipeline could not be created");
		return false;
	}
	return true;
}

void FVirtualShadowMapModule::ReleaseGpu(IRHI& InRhi)
{
	// M4 first: the three stage objects destruct their own pipelines, and the page buffers this module owns
	// are released by the same call. Nothing else in the GPU half references them, but the ORDER keeps the
	// teardown readable: the newest owner goes first.
	ReleaseGpuPagePipeline(InRhi);

	if (MarkingPipeline.IsValid())
	{
		InRhi.DestroyComputePipeline(MarkingPipeline);
		MarkingPipeline = {};
	}
	if (SmrtPipeline.IsValid())
	{
		InRhi.DestroyComputePipeline(SmrtPipeline);
		SmrtPipeline = {};
	}
	if (RasterPipeline.IsValid())
	{
		InRhi.DestroyPipeline(RasterPipeline);
		RasterPipeline = {};
	}
	if (PageInitPipeline.IsValid())
	{
		InRhi.DestroyPipeline(PageInitPipeline);
		PageInitPipeline = {};
	}
	if (PageTableBuffer.IsValid())
	{
		InRhi.DestroyBuffer(PageTableBuffer);
		PageTableBuffer = {};
	}
	if (PageFlagsBuffer.IsValid())
	{
		InRhi.DestroyBuffer(PageFlagsBuffer);
		PageFlagsBuffer = {};
	}
	if (MaskBuffer.IsValid())
	{
		InRhi.DestroyBuffer(MaskBuffer);
		MaskBuffer = {};
	}
	if (ProjectionBuffer.IsValid())
	{
		InRhi.DestroyBuffer(ProjectionBuffer);
		ProjectionBuffer = {};
	}
	if (MarkingUniformBuffer.IsValid())
	{
		InRhi.DestroyBuffer(MarkingUniformBuffer);
		MarkingUniformBuffer = {};
	}
	if (SmrtUniformBuffer.IsValid())
	{
		InRhi.DestroyBuffer(SmrtUniformBuffer);
		SmrtUniformBuffer = {};
	}
	if (PoolDepth.IsValid())
	{
		InRhi.DestroyTexture(PoolDepth);
		PoolDepth = {};
	}
	if (PoolTexture.IsValid())
	{
		InRhi.DestroyTexture(PoolTexture);
		PoolTexture = {};
	}
	PoolState = ERHITextureState::Undefined;
	PoolDepthState = ERHITextureState::Undefined;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Section 5b — M4: the GPU page chain's resources and lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Ownership, in one sentence: each stage object owns its own kernels (the marker and the work-item build
// also own one small parameter buffer each, and the work-item build owns the zeroed `CasterRangePerPage`
// default), and THIS module owns every buffer of the page CHAIN — the request flags, the page table and its
// cross-frame witness, the four lists, the metadata, the raster list / count and M4-C's three outputs — so
// "0 leaked handles" is `ReleaseGpuPagePipeline` plus the three `Release` calls. The allocator additionally
// creates a private buffer set at `Initialize` because `FVsmGpuPageAllocator` exposes no getters; those
// buffers are never bound (every role is supplied explicitly below) and its `Release` destroys them, so the
// cost is VRAM, not a leak.
//
// The two sizes are derived, never typed:
//   - `MaxPhysicalPages = PoolDimPages * PoolDimPages` — the pool's REAL page count. `ComputeDim` is the
//     pool's own rule (`VsmMath.h`), so the allocator encodes exactly the addresses the raster draws into;
//     using `Config.PhysicalPoolPages` instead would leave the tail of the grid unusable.
//   - `PageTableEntries = PageTable.size()` (= `VsmCount * KVsmPageTableEntriesPerVsm`) — the table the
//     sampler reads and the marker writes must be the SAME table, down to its length.

bool FVirtualShadowMapModule::InitializeGpuPagePipeline(IRHI& InRhi, IRenderService& InRender)
{
	bGpuPagePipeline = false;

	PagePipelineMaxPhysicalPages = PoolDimPages * PoolDimPages;
	PagePipelinePageTableEntries = static_cast<std::uint32_t>(PageTable.size());
	if (PoolDimPages == 0u || PagePipelinePageTableEntries == 0u)
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the M4 page chain needs a pool grid and a page table (pool dim pages {}, {} entries)",
			PoolDimPages, PagePipelinePageTableEntries);
		return false;
	}

	const std::uint64_t PageTableBytes =
		static_cast<std::uint64_t>(PagePipelinePageTableEntries) * sizeof(std::uint32_t);
	const std::uint64_t PageListBytes = static_cast<std::uint64_t>(KVsmPageListCount)
		* (static_cast<std::uint64_t>(PagePipelineMaxPhysicalPages) + 1ull) * sizeof(std::int32_t);
	const std::uint64_t PageMetaBytes =
		static_cast<std::uint64_t>(PagePipelineMaxPhysicalPages) * sizeof(std::uint32_t)
		* KVsmPhysicalPageMetaWords;

	// ── The module-owned buffers ────────────────────────────────────────────────────────────────
	//
	// `CpuToGpu` for every one of them, and that is a requirement rather than a preference: M4-A's coarse
	// pages are a HOST write into the request-flag table (UE marks them on the CPU before the pixel kernel,
	// `VirtualShadowMapArray.cpp:2076-2081`), and it is also what makes the one-time zeroing below a memcpy
	// instead of a blocking staging round trip (`IRHI::UploadBuffer`).
	const auto MakePageStorage = [this](std::uint64_t Bytes, const char* Name, bool bIndirect)
	{
		ERHIBufferUsage Usage = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::TransferSrc;
		if (bIndirect)
		{
			// The dispatch size lives in the buffer (`DispatchIndirect` reads it), so the usage flag is part
			// of the M4-C contract even though this module never issues the consuming dispatch itself.
			Usage = Usage | ERHIBufferUsage::Indirect;
		}
		FRHIBufferDesc BufferDesc;
		BufferDesc.SizeBytes = (Bytes > 0u) ? Bytes : 4u;
		BufferDesc.Usage = Usage;
		BufferDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		BufferDesc.DebugName = Name;
		return Rhi->CreateBuffer(BufferDesc);
	};

	PageRequestFlagsBuffer = MakePageStorage(PageTableBytes, "VSM.GpuPage.RequestFlags", false);
	PageRasterListBuffer = MakePageStorage(
		static_cast<std::uint64_t>(PagePipelineMaxPhysicalPages) * sizeof(std::uint32_t),
		"VSM.GpuPage.RasterList", false);
	PageRasterCountBuffer = MakePageStorage(sizeof(std::uint32_t), "VSM.GpuPage.RasterCount", false);
	PageIndirectArgsBuffer = MakePageStorage(sizeof(FRHIDispatchIndirectCommand),
		"VSM.GpuPage.IndirectArgs", true);
	PageClipBuffer = MakePageStorage(VsmGetPageClipBytes(PagePipelineMaxPhysicalPages),
		"VSM.GpuPage.PageClip", false);
	PageDrawCommandsBuffer = MakePageStorage(VsmGetDrawCommandBytes(PagePipelineMaxPhysicalPages),
		"VSM.GpuPage.DrawCommands", false);
	PageTablePrevBuffer = MakePageStorage(PageTableBytes, "VSM.GpuPage.PageTablePrev", false);
	PageListBuffer = MakePageStorage(PageListBytes, "VSM.GpuPage.PageLists", false);
	PageMetaBuffer = MakePageStorage(PageMetaBytes, "VSM.GpuPage.PageMeta", false);

	const bool bBuffersCreated = PageRequestFlagsBuffer.IsValid() && PageRasterListBuffer.IsValid()
		&& PageRasterCountBuffer.IsValid() && PageIndirectArgsBuffer.IsValid() && PageClipBuffer.IsValid()
		&& PageDrawCommandsBuffer.IsValid() && PageTablePrevBuffer.IsValid() && PageListBuffer.IsValid()
		&& PageMetaBuffer.IsValid();
	if (!bBuffersCreated)
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the M4 page chain's buffers could not be created");
		ReleaseGpuPagePipeline(InRhi);
		return false;
	}

	// ── The first frame's truth ──────────────────────────────────────────────────────────────────
	//
	// Three of these are READ BEFORE ANY PASS WRITES THEM, which is why they are zeroed here and not on the
	// first frame:
	//   - `PageTablePrev` and `PageTable`: the allocator's cross-frame match corroborates a mapping against
	//     the previous table, and "nothing was mapped" is the only true witness before the first allocation.
	//     The module's pair is mirrored by `RecordGpuPageAllocation` itself, so the FIRST mirror must copy
	//     zeros — an uninitialized table here would corroborate a garbage mapping on frame 0.
	//   - `PageList` / `PageMeta`: the four list counters and every metadata record are cross-frame state
	//     (`VirtualShadowMapPageAccessCommon.ush:59-67`); a zero record is "free page, never requested".
	//   - `PageRequestFlags`: the coarse pages are written by the host and the pixel pages by the kernel, so
	//     the table must start clean; per-frame it is re-cleared at the tail of the allocation pass.
	const std::uint64_t ZeroFillBytes = (std::max)({ PageTableBytes, PageListBytes, PageMetaBytes });
	std::vector<std::byte> ZeroFill(static_cast<std::size_t>(ZeroFillBytes), std::byte{ 0 });
	const auto ZeroInit = [&InRhi, &ZeroFill](FRHIBufferHandle Buffer, std::uint64_t Bytes) -> bool
	{
		if (!Buffer.IsValid())
		{
			return false;
		}
		if (Bytes == 0u)
		{
			return true;
		}
		if (Bytes > static_cast<std::uint64_t>(ZeroFill.size()))
		{
			return false;
		}
		return InRhi.UploadBuffer(Buffer,
			std::span<const std::byte>(ZeroFill.data(), static_cast<std::size_t>(Bytes)), 0u);
	};

	if (!ZeroInit(PageTableBuffer, PageTableBytes) || !ZeroInit(PageTablePrevBuffer, PageTableBytes)
		|| !ZeroInit(PageRequestFlagsBuffer, PageTableBytes) || !ZeroInit(PageListBuffer, PageListBytes)
		|| !ZeroInit(PageMetaBuffer, PageMetaBytes)
		|| !ZeroInit(PageRasterListBuffer,
			static_cast<std::uint64_t>(PagePipelineMaxPhysicalPages) * sizeof(std::uint32_t))
		|| !ZeroInit(PageRasterCountBuffer, sizeof(std::uint32_t)))
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the M4 page chain's first-frame (all-zero) state could not be uploaded");
		ReleaseGpuPagePipeline(InRhi);
		return false;
	}

	// The projection table's WHOLE capacity is zeroed here, not just its live prefix, because the marker's
	// read bound is that capacity (`MarkerConfig.ProjectionCount` below): on the first frame the live prefix
	// is usually empty, and an uninitialized tail would be walked as if it held projection records. From
	// here on `UploadProjectionRecords` owns the invariant — it writes the live prefix and zeroes exactly the
	// tail a SHRINKING table vacates — so this is the one and only place the whole buffer is touched.
	const std::uint64_t ProjectionTableBytes =
		static_cast<std::uint64_t>(VsmCount) * sizeof(FVsmLightProjectionGpu);
	if (!ZeroInit(ProjectionBuffer, ProjectionTableBytes))
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the projection table's all-zero state could not be uploaded (the M4-A marker walks it up to its "
			"capacity and needs a zero record for a projection that does not exist)");
		ReleaseGpuPagePipeline(InRhi);
		return false;
	}
	UploadedProjectionCount = 0u;

	// ── M4-A: the pixel marker ──────────────────────────────────────────────────────────────────
	//
	// `ProjectionCount` is the table's CAPACITY (`VsmCount`), not today's `Projections.size()`, and the
	// reason is a hard property of the frozen class: its config is resolved once at `Initialize`, so a
	// per-frame light-count change must not require recompiling the kernel (a host that culls local lights
	// per frame would then recompile every frame). The kernel treats the count as a READ BOUND and skips a
	// record whose `LightParams.w == 0` — which is exactly the zero record — so the invariant this depends
	// on is established where it belongs: the projection table is zeroed at creation and
	// `UploadProjectionRecords` zeroes the tail of a table that SHRANK. A record that is no longer live then
	// marks nothing instead of marking for a light that no longer exists.
	FVsmGpuPageMarkerConfig MarkerConfig;
	MarkerConfig.PageTableEntries = PagePipelinePageTableEntries;
	MarkerConfig.ProjectionCount = VsmCount;
	// `PixelStride` keeps the frozen default `(2, 2)` = UE's `r.Shadow.Virtual.PageMarkingPixelStrideX/Y`,
	// and `bUseFroxels` stays `false` = UE's `r.Shadow.Virtual.MarkPagesUseFroxels = 0` (the pixel path this
	// stage implements; the froxel domain is O5, an alternative input to the same rule).
	if (!GpuPageMarker.Initialize(InRhi, InRender, MarkerConfig))
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the M4-A page marker could not be initialized");
		ReleaseGpuPagePipeline(InRhi);
		return false;
	}

	// ── M4-B: the four-list allocator ───────────────────────────────────────────────────────────
	FVsmGpuPageAllocatorConfig AllocatorConfig;
	AllocatorConfig.MaxPhysicalPages = PagePipelineMaxPhysicalPages;
	AllocatorConfig.PageTableEntries = PagePipelinePageTableEntries;
	if (!GpuPageAllocator.Initialize(InRhi, InRender, AllocatorConfig))
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the M4-B page allocator could not be initialized");
		ReleaseGpuPagePipeline(InRhi);
		return false;
	}

	// ── M4-C: the page -> work-item build ───────────────────────────────────────────────────────
	//
	// `MaxPages` is the same page count the allocator's raster list can name, because `PageClip` and
	// `DrawCommands` are indexed by the page SLOT the allocator produces.
	FVsmGpuPageWorkItemConfig WorkItemConfig;
	WorkItemConfig.MaxPages = PagePipelineMaxPhysicalPages;
	// `TileThreads` keeps the frozen default `KVsmTileThreadGroupSizeXY` (16): a different value would
	// change `TILES_PER_PAGE_1D` and therefore the `args[0] += 16` the consuming kernel relies on.
	if (!GpuPageWorkItems.Initialize(InRhi, InRender, WorkItemConfig))
	{
		MAHO_LOG_ERROR("VirtualShadowMap", "the M4-C page-work-item build could not be initialized");
		ReleaseGpuPagePipeline(InRhi);
		return false;
	}

	bGpuPagePipeline = true;
	return true;
}

void FVirtualShadowMapModule::ReleaseGpuPagePipeline(IRHI& InRhi)
{
	bGpuPagePipeline = false;
	// The once-per-lifetime report belongs to the chain that was released: a re-initialized service says it
	// again, so the line always describes the chain that is live NOW.
	bCpuPagePathWhileChainLiveReported = false;

	// The stage objects first: each owns only its own kernels and its own small buffers (see the section
	// comment), and each `Release` is idempotent, so this is safe on a partial `InitializeGpuPagePipeline`.
	GpuPageWorkItems.Release(InRhi);
	GpuPageAllocator.Release(InRhi);
	GpuPageMarker.Release(InRhi);

	const auto DestroyPageBuffer = [&InRhi](FRHIBufferHandle& Buffer)
	{
		if (Buffer.IsValid())
		{
			InRhi.DestroyBuffer(Buffer);
			Buffer = {};
		}
	};
	DestroyPageBuffer(PageRequestFlagsBuffer);
	DestroyPageBuffer(PageRasterListBuffer);
	DestroyPageBuffer(PageRasterCountBuffer);
	DestroyPageBuffer(PageIndirectArgsBuffer);
	DestroyPageBuffer(PageClipBuffer);
	DestroyPageBuffer(PageDrawCommandsBuffer);
	DestroyPageBuffer(PageTablePrevBuffer);
	DestroyPageBuffer(PageListBuffer);
	DestroyPageBuffer(PageMetaBuffer);

	PagePipelineMaxPhysicalPages = 0u;
	PagePipelinePageTableEntries = 0u;
}

bool FVirtualShadowMapModule::UploadGpuPageCoarseFlags(IRHI& InRhi, FRHIBufferHandle RequestFlags)
{
	if (!RequestFlags.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"M4-A's request-flag table is not a valid buffer; the coarse pages cannot be written");
		return false;
	}
	if (Projections.empty())
	{
		// No projection asked for a virtual shadow map this frame: there is no coarse page to mark, and
		// `VsmMarkCoarsePages` says so itself (`false` on an empty table). The marker will record nothing.
		return true;
	}

	// ── The coarse pages, in UE's order ─────────────────────────────────────────────────────────
	//
	// `VsmMarkCoarsePages` is the reference of `MarkCoarsePages` (`VirtualShadowMapPageMarking.usf:926-1011`)
	// and is the SAME function `MarkPagesCPU` calls first: the mip-0 pages around each coarse clipmap
	// level's origin plus the mip-7 `(0, 0)` page of every local light, each carrying `ALLOCATED` alone
	// (`:960`, no `DETAIL_GEOMETRY`) and the full receiver mask. Writing them here — instead of leaving
	// `MarkPagesCPU` to do it — is what makes the GPU chain self-contained: the request-flag table is
	// produced by THIS stage, so no frame of the GPU path depends on the CPU marking pass having run.
	//
	// The RECEIVER MASK is deliberately NOT written: M4-A carries no mask table at all (that is O1 in the
	// distillation, see `VsmGpuPageMarkerShaders.h`'s file comment), and `MaskBuffer` is the CPU path's
	// mirror. Writing a mask here would create a second truth for a table this stage does not own.
	std::vector<FVsmPageMark> Coarse;
	Coarse.reserve(Projections.size() * 4u);
	(void)VsmMarkCoarsePages(Projections, Config.bEnableReceiverMasks, Coarse);

	const std::uint32_t EntryCount = static_cast<std::uint32_t>(PageTable.size());
	for (const FVsmPageMark& Mark : Coarse)
	{
		const std::uint32_t EntryIndex = VsmCalcPageTableIndex(
			Mark.VsmIndex * KVsmPageTableEntriesPerVsm, Mark.MipLevel, Mark.PageX, Mark.PageY);
		if (EntryIndex >= EntryCount)
		{
			// Not a clampable case: the entry would be outside the table the kernel bounds itself against,
			// which means a projection record's page-table base does not belong to this service's table.
			MAHO_LOG_ERROR("VirtualShadowMap",
				"a coarse page (VSM {}, mip {}, page {}x{}) falls outside the {}-entry page table",
				Mark.VsmIndex, Mark.MipLevel, Mark.PageX, Mark.PageY, EntryCount);
			return false;
		}
		// A PLAIN STORE of this page's flag word, exactly the store the kernel will do for a pixel page: the
		// coarse pages are written first (this call), the pixel pages after (the dispatch), and a pixel page
		// landing on the same address therefore overwrites the coarse one -- UE's own reasoning
		// (`VirtualShadowMapArray.cpp:2076-2081`, "We avoid writing with atomics since that is much slower").
		const std::uint32_t Flags = Mark.Flags;
		if (!InRhi.UploadBuffer(RequestFlags,
				std::as_bytes(std::span<const std::uint32_t>(&Flags, 1u)),
				static_cast<std::uint64_t>(EntryIndex) * sizeof(std::uint32_t)))
		{
			MAHO_LOG_ERROR("VirtualShadowMap",
				"the coarse page flag for entry {} could not be uploaded", EntryIndex);
			return false;
		}
	}
	return true;
}

void FVirtualShadowMapModule::EnsurePoolState(IRHICommandList& List, ERHITextureState NewState)
{
	if (!PoolTexture.IsValid() || PoolState == NewState)
	{
		return;
	}
	List.TransitionTexture(PoolTexture, PoolState, NewState);
	PoolState = NewState;
}

void FVirtualShadowMapModule::EnsurePoolDepthState(IRHICommandList& List,
	ERHITextureState NewState)
{
	if (!PoolDepth.IsValid() || PoolDepthState == NewState)
	{
		return;
	}
	List.TransitionTexture(PoolDepth, PoolDepthState, NewState);
	PoolDepthState = NewState;
}

bool FVirtualShadowMapModule::UploadProjectionRecords(IRHI& InRhi)
{
	if (!ProjectionBuffer.IsValid())
	{
		return false;
	}
	const std::uint32_t Count = static_cast<std::uint32_t>(Projections.size());
	if (Count > 0u)
	{
		const std::size_t Bytes = Projections.size() * sizeof(FVsmLightProjectionGpu);
		const auto* Data = reinterpret_cast<const std::byte*>(Projections.data());
		if (!InRhi.UploadBuffer(ProjectionBuffer, std::span<const std::byte>(Data, Bytes), 0u))
		{
			return false;
		}
	}

	// ── A SHRINKING table must leave the zero record behind ─────────────────────────────────────
	//
	// The GPU page marker walks this table up to its CAPACITY (`VsmGpuPageMarkerConfig::ProjectionCount` is
	// resolved once, at `InitializeGpuPagePipeline`), and the kernel's read bound is the capacity — so an
	// unused record must be the ZERO record, which the kernel skips on `LightParams.w == 0`. The table is
	// zeroed at creation, but a table that once held more records than it does now would keep the records
	// the light set no longer has, and the marker would mark pages for a light that no longer exists. The
	// vacated tail is therefore zeroed here, on exactly the uploads that shrink the live prefix.
	if (Count < UploadedProjectionCount)
	{
		const std::uint64_t Offset = static_cast<std::uint64_t>(Count) * sizeof(FVsmLightProjectionGpu);
		const std::uint64_t Bytes = static_cast<std::uint64_t>(UploadedProjectionCount - Count)
			* sizeof(FVsmLightProjectionGpu);
		const std::vector<std::byte> Zeros(static_cast<std::size_t>(Bytes), std::byte{ 0 });
		if (!InRhi.UploadBuffer(ProjectionBuffer,
				std::span<const std::byte>(Zeros.data(), Zeros.size()), Offset))
		{
			return false;
		}
	}
	UploadedProjectionCount = Count;

	bProjectionBufferDirty = false;
	return true;
}

bool FVirtualShadowMapModule::UploadDirtyBuffers(IRHI& InRhi)
{
	if (!bGpuInitialized)
	{
		// A CPU-only host keeps the mirrors in memory; there is nothing to upload.
		DirtyPageTableIndices.clear();
		DirtyFlagIndices.clear();
		DirtyMaskIndices.clear();
		return true;
	}
	// OWNERSHIP NOTE (the one place the two paths touch the same buffer): `PageTableBuffer` is written here
	// from the CPU mirror, and `RecordGpuPageAllocation` rebuilds it ON THE GPU. Both are correct only while
	// they are not active in the same frame — which is exactly the `bGpuPagePipeline` contract:
	//   - chain live  -> the GPU allocator owns the table (it clears and rebuilds it from
	//                    `PageRequestFlagsBuffer` every frame). A caller that keeps calling
	//                    `MarkPagesCPU` + `UploadMarks` in that mode writes CPU entries into the table right
	//                    before the allocator clears it, AND into the cross-frame witness the mirror pass at
	//                    the head of `RecordGpuPageAllocation` copies, so it must stop doing so the moment it
	//                    starts recording the three GPU stages (the caller-side half of this wiring).
	//   - chain off   -> this upload is the table's only producer, i.e. exactly the pre-M4 behaviour.
	// No gate is added here on purpose: while the chain is live but nobody records it yet, THIS upload is
	// still the table the S7 sampler reads, and suppressing it would blank every shadow.
	const bool bTable = VsmUploadDirtyEntries(InRhi, PageTableBuffer, DirtyPageTableIndices, PageTable);
	const bool bFlags = VsmUploadDirtyEntries(InRhi, PageFlagsBuffer, DirtyFlagIndices, PageFlags);
	const bool bMasks = VsmUploadDirtyEntries(InRhi, MaskBuffer, DirtyMaskIndices, ReceiverMasks);
	return bTable && bFlags && bMasks;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Section 6 — the four recorded passes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVirtualShadowMapModule::RecordPageMarking(IRHI& InRhi, IRHICommandList& List,
	const FVsmPageMarkingDesc& Desc)
{
	if (!bGpuInitialized || !MarkingPipeline.IsValid() || !Desc.DepthTexture.IsValid()
		|| Desc.ScreenExtent.Width == 0u || Desc.ScreenExtent.Height == 0u)
	{
		return false;
	}
	if (bProjectionBufferDirty && !UploadProjectionRecords(InRhi))
	{
		return false;
	}

	FVsmMarkingUniforms Uniforms{};
	std::memcpy(Uniforms.InverseViewProjection, Desc.InvViewProj.M,
		sizeof(Uniforms.InverseViewProjection));
	Uniforms.ScreenParams[0] = static_cast<float>(Desc.ScreenExtent.Width);
	Uniforms.ScreenParams[1] = static_cast<float>(Desc.ScreenExtent.Height);
	Uniforms.ScreenParams[2] = 0.0f;
	Uniforms.ScreenParams[3] = 0.0f;
	Uniforms.DilationParams[0] = Config.PageDilationBorderSizeDirectional;
	Uniforms.DilationParams[1] = Config.PageDilationBorderSizeLocal;
	Uniforms.DilationParams[2] = Config.GlobalResolutionLodBias;
	Uniforms.DilationParams[3] = Config.ResolutionLodBias;
	Uniforms.Meta[0] = GetProjectionCount();
	Uniforms.Meta[1] = Config.bEnableReceiverMasks ? 1u : 0u;
	if (!InRhi.UploadBuffer(MarkingUniformBuffer,
			std::as_bytes(std::span<const FVsmMarkingUniforms>(&Uniforms, 1u))))
	{
		return false;
	}
	if (!UploadDirtyBuffers(InRhi))
	{
		return false;
	}

	if (Desc.bClearPageBuffers)
	{
		// A whole-buffer GPU-side fill: bandwidth-bound and recorded, never a stall. A production host that
		// manages the flag buffer incrementally passes `bClearPageBuffers == false` after the first frame.
		List.FillBuffer(PageFlagsBuffer, 0u,
			static_cast<std::uint64_t>(PageFlags.size()) * sizeof(std::uint32_t), 0u);
		List.FillBuffer(MaskBuffer, 0u,
			static_cast<std::uint64_t>(ReceiverMasks.size()) * sizeof(FVsmReceiverMask), 0u);
		List.BufferBarrier(PageFlagsBuffer, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
		List.BufferBarrier(MaskBuffer, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
	}
	else
	{
		List.BufferBarrier(PageFlagsBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::StorageReadWrite);
		List.BufferBarrier(MaskBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::StorageReadWrite);
	}

	List.BindComputePipeline(MarkingPipeline);
	List.BindUniformBuffer(0u, MarkingUniformBuffer);
	List.BindSampledTexture(0u, Desc.DepthTexture, ERHISamplerType::NearestClamp);
	List.BindStorageBuffer(0u, PageFlagsBuffer);
	List.BindStorageBuffer(1u, MaskBuffer);
	List.BindStorageBuffer(2u, ProjectionBuffer);
	List.Dispatch(VsmDivUp(Desc.ScreenExtent.Width, 8u), VsmDivUp(Desc.ScreenExtent.Height, 8u), 1u);
	return true;
}

bool FVirtualShadowMapModule::RecordPhysicalPoolClear(IRHI& InRhi, IRHICommandList& List)
{
	(void)InRhi;
	if (!bGpuInitialized || !PoolTexture.IsValid() || !PoolDepth.IsValid())
	{
		return false;
	}
	// A clear-only rendering pass: the pool's colour attachment is cleared to `0` (the far plane as raw
	// float bits) and its depth attachment to `0.0` (the far plane under Reverse-Z). No kernel, no storage
	// image, no device feature.
	EnsurePoolState(List, ERHITextureState::ColorAttachment);
	EnsurePoolDepthState(List, ERHITextureState::DepthStencilAttachment);

	FRHIRenderingColorAttachment Color;
	Color.Texture = PoolTexture;
	Color.LoadOp = ERHILoadOp::Clear;
	Color.StoreOp = ERHIStoreOp::Store;
	Color.ClearValue = FRHIClearColor{ 0.0f, 0.0f, 0.0f, 0.0f };
	const std::array<FRHIRenderingColorAttachment, 1> Colors{ Color };

	FRHIRenderingDepthAttachment Depth;
	Depth.Texture = PoolDepth;
	Depth.LoadOp = ERHILoadOp::Clear;
	Depth.StoreOp = ERHIStoreOp::Store;
	Depth.ClearDepth = 0.0f;

	FRHIRenderingInfo Info;
	Info.RenderArea = FRHIExtent2D{ PoolDimTexels, PoolDimTexels };
	Info.ColorAttachments = Colors;
	Info.DepthAttachment = &Depth;
	List.BeginRendering(Info);
	List.EndRendering();

	// ── The cache side of a WHOLE-POOL clear ─────────────────────────────────────────────────
	//
	// The pool is the mechanism's only physical storage, so this clear destroys the depth of EVERY page. A
	// page the cache still believed was `Static` would then be reused with no re-render, the sampler would
	// read the cleared far plane and its shadow would silently vanish -- the third hole of the
	// pre-remediation cache. Demoting every page here makes "the pool was wiped" and "nothing may be reused"
	// the same statement, and the next `UploadMarks` re-renders everything the caller still asks for.
	(void)Cache.InvalidateAll(FrameIndex);
	return true;
}

bool FVirtualShadowMapModule::RecordPhysicalPageRaster(IRHI& InRhi, IRHICommandList& List,
	const FVsmPageRasterDesc& Desc)
{
	// The analytic path records only into the caller's list (the per-page init draw and the page draws take no
	// upload and no device query), so the RHI reference is deliberately unused — spelled, so `/W4` stays at 0
	// (C4100) instead of silently growing a warning.
	(void)InRhi;
	if (!bGpuInitialized || !RasterPipeline.IsValid() || !Desc.CasterVertexBuffer.IsValid()
		|| Desc.VertexCount < 3u)
	{
		return false;
	}

	const std::vector<FVsmPageRasterItem>& Items = (Desc.Pages != nullptr) ? *Desc.Pages : RasterItems;
	if (Items.empty())
	{
		return true;
	}

	EnsurePoolState(List, ERHITextureState::ColorAttachment);
	EnsurePoolDepthState(List, ERHITextureState::DepthStencilAttachment);

	List.BindPipeline(RasterPipeline);
	List.BindVertexBuffer(0u, Desc.CasterVertexBuffer);

	FRHIRenderingColorAttachment Color;
	Color.Texture = PoolTexture;
	Color.LoadOp = ERHILoadOp::Load;
	Color.StoreOp = ERHIStoreOp::Store;
	const std::array<FRHIRenderingColorAttachment, 1> Colors{ Color };

	FRHIRenderingDepthAttachment Depth;
	Depth.Texture = PoolDepth;
	Depth.LoadOp = ERHILoadOp::Load;
	Depth.StoreOp = ERHIStoreOp::Store;
	Depth.ClearDepth = 0.0f;

	FRHIRenderingInfo Info;
	Info.RenderArea = FRHIExtent2D{ PoolDimTexels, PoolDimTexels };
	Info.ColorAttachments = Colors;
	Info.DepthAttachment = &Depth;
	List.BeginRendering(Info);

	// The pages of THIS call start at the far plane; every other page keeps its cached depth (see
	// `PageInitPipeline`). The whole-pool clear this replaces is what made a frame's shadow depend on the
	// frame budget.
	if (Desc.bClearPool)
	{
		RecordPageInitDraws(List, Items);
		List.BindPipeline(RasterPipeline);
		List.BindVertexBuffer(0u, Desc.CasterVertexBuffer);
	}

	const float PageEdge = static_cast<float>(KVsmPageSize);
	for (const FVsmPageRasterItem& Item : Items)
	{
		const float OriginX = static_cast<float>(Item.PhysPageX * KVsmPageSize);
		const float OriginY = static_cast<float>(Item.PhysPageY * KVsmPageSize);
		List.SetViewport(OriginX, OriginY, PageEdge, PageEdge, KVsmRasterViewportMinDepth,
			KVsmRasterViewportMaxDepth);
		List.SetScissor(static_cast<std::int32_t>(OriginX), static_cast<std::int32_t>(OriginY),
			KVsmPageSize, KVsmPageSize);
		FVsmRasterPushConstants Push;
		std::memcpy(Push.WorldToPageClip, Item.WorldToPageClip.M, sizeof(Push.WorldToPageClip));
		List.PushConstants(RasterPipeline, 0u, KVsmRasterPushBlockBytes, &Push);
		List.Draw(Desc.VertexCount);
	}
	List.EndRendering();
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Section 6a — M4: the GPU page chain (marking -> allocation -> work items)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// **THE FRAME ORDER BELOW IS A HARD CORRECTNESS CONSTRAINT, NOT A PREFERENCE.** It is the same contract
// the interface states (`IVirtualShadowMap.h:611-641`), repeated here because this is the file that records
// the passes and therefore the file a caller reads before wiring a frame:
//
//   DepthPrepass -> GpuPageMarking -> GpuPageAllocation -> GpuPageWorkItems -> PhysicalPageRaster -> Draw
//
//   1. **AFTER `DepthPrepass`.** The marker samples the primary view's depth and reprojects every sample, so
//      it must read THIS frame's `SceneDepth` (`VirtualShadowMapPageMarking.usf:444-473, 492`). Recording it
//      before the prepass would reproject last frame's depth, which is a diffused shadow edge rather than an
//      error — the worst kind of failure to debug, which is why the ordering is written down.
//   2. **Coarse pages BEFORE pixel pages.** Both are plain stores, and the pixel page must be able to
//      overwrite a coarse page that lands on the same address
//      (`VirtualShadowMapArray.cpp:2076-2081`). `RecordGpuPageMarking` honours it in that order: the CPU
//      coarse write first, then the dispatch.
//   3. **`GpuPageMarking -> GpuPageAllocation`.** The allocator consumes THIS frame's request flags; a
//      one-frame lag is exactly "marked but never mapped", i.e. the hard-edged square of missing shadow
//      (`VirtualShadowMapArray.cpp:2339-2392`).
//   4. **`GpuPageAllocation -> GpuPageWorkItems`.** The build pass reads `PagesToRaster` and `RasterCount`,
//      both produced by the allocator in the same frame; it writes neither.
//   5. **`GpuPageWorkItems -> PhysicalPageRaster`.** The build pass produces `DispatchArgs`, `PageClip` and
//      `DrawCommands`. `DispatchArgs` is published through `GetGpuPageIndirectArgsBuffer`; `PageClip` /
//      `DrawCommands` stay this module's own (`MaxPhysicalPages` records each), because the pass that
//      consumes them — the instanced page raster that reads `PageClip[gl_InstanceIndex]` and draws
//      `DrawCommands` with `FirstInstance = pageSlot` — is NOT part of this step. The two raster entry points
//      that exist today still take their page list from the caller / from `GetRasterItems`, i.e. they render
//      the pages the CPU scheduled: that is the CPU path's raster, not a third path.
//   6. **`PhysicalPageRaster -> Draw`.** Shading samples the page table the allocation wrote, so a page must
//      have been rasterised before it is sampled.
//
// All three are RECORDED into the caller's command list, never submitted: no `WaitIdle`, no readback, and
// the render graph keeps ownership of the barriers and of the frame's ordering (R16).
//
// ── The two paths, and nothing in between ───────────────────────────────────────────────────────
//
// `bGpuPagePipeline` (see its declaration) is the ONE selector:
//   - `true`  — these three entry points are the frame's page producer;
//   - `false` — the CPU path (`MarkPagesCPU` -> `UploadMarks` -> the raster) is, and these three answer
//               `false` with a log instead of recording into a chain that does not exist. `MarkPagesCPU` is
//               therefore NOT dead code: it is the fallback, and it is no longer called by any per-frame
//               code in this file — the GPU chain replaced it there.
//
// ── Who owns what ──────────────────────────────────────────────────────────────────────────────
//
// Every buffer role is resolved the same way in all three entry points: the caller's handle when the desc
// carries one, this module's own buffer otherwise. That is the contract the three stage classes already
// state for their own descs (`FVsmGpuPageAllocatorDesc`: "Every handle may be left invalid to use the
// buffer `Initialize` created"), so a host may own every buffer, some of them, or none.

void FVirtualShadowMapModule::ReportCpuPagePathWhileChainLive()
{
	if (!bGpuPagePipeline || bCpuPagePathWhileChainLiveReported)
	{
		return;
	}
	bCpuPagePathWhileChainLiveReported = true;

	// WHY THIS LINE EXISTS. `InitializeGpuPagePipeline` logs that the chain is LIVE, and that fact is true
	// for the whole lifetime of the service — but live means only "the seven kernels exist and the nine page
	// buffers are published". WHICH producer fills a given frame's page table is decided per frame by the
	// CALLER, and a caller that refuses arms nothing, calls none of the three `RecordGpuPage*` entry points
	// and therefore prints no reason of its own. Reaching this function means the CPU producer is running
	// (`UploadMarks` rebuilds the page table from `Marks`): either the caller never armed the chain, or its
	// marking was refused — the refusal carries its own ERROR line, the arming gate does not.
	// THE GATE IS CURRENTLY CLOSED FOR ONE REASON, and it is NOT a bug in this file:
	//   **The chain has no page-raster consumer.** M4-C produces `DispatchArgs` / `PageClip` / `DrawCommands`
	//   from a page list that only exists on the DEVICE (M4-B's `PagesToRaster`). Maho's mesh page raster draws
	//   per `(page, caster)` pair — every caster is its own GPU-resident vertex/index buffer with its own
	//   `LocalToWorld` — so the HOST must name each draw, and a device-only page list gives it nothing to name.
	//   While that is true, arming the chain is WORSE than the CPU path: the allocation owns the page table, so
	//   the caller must hand the page raster an EMPTY page list (a CPU list would name slots the allocator may
	//   have reassigned), and the pool is then initialised with no page redrawn — the frame carries no shadow
	//   depth at all. `IVirtualShadowMapService::IsGpuPageRasterAvailable()` is that fact, as a query.
	//   (The depth-carrier half is SOLVED: M4-A compiles a `D32_SFloat` `sampler2D` variant next to the
	//   `R32_UInt` one and picks per frame from `FVsmGpuPageMarkingPassDesc::DepthFormat`, so the live
	//   `D32_SFloat` scene depth is a legal carrier. `ReportCpuPagePathWhileChainLive` used to name the format
	//   as the blocker; it no longer is one.)
	//
	// RECOVERY, all of it outside this module: add the GPU-side per-page culling pass that consumes
	// `PagesToRaster` and writes the per-page caster instance lists (UE `CullPerPageDrawCommandsCs`,
	// `VirtualShadowMapBuildPerPageDrawCommands.usf:150-430`), make `IsGpuPageRasterAvailable()` answer `true`,
	// and let the consumer arm. The moment it does, this line stops appearing and the caller's own "page
	// producer" line names the GPU chain — no edit in this file is needed, because this function is a report,
	// not a switch: it never influences which path runs.
	MAHO_LOG_WARN("VirtualShadowMap",
		"page producer CPU page path (MarkPagesCPU -> UploadMarks -> page raster): the GPU page chain is "
		"initialized (bGpuPagePipeline = true) but it does not own this frame's page table, because the arming "
		"gate is closed. THE ONE REMAINING CONDITION: no pass consumes M4-C's DispatchArgs / PageClip / "
		"DrawCommands from the device-resident page list "
		"(IsGpuPageRasterAvailable() = false), and arming without it initialises the pool and redraws no page. "
		"Reported once per Initialize; this line does not change the path that runs.");
}

bool FVirtualShadowMapModule::RecordGpuPageMarking(IRHI& InRhi, IRHICommandList& List,
	const FVsmGpuPageMarkingPassDesc& Desc)
{
	if (!bGpuPagePipeline || !GpuPageMarker.IsInitialized())
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the M4-A page marker was asked to record, but the GPU page chain is off "
			"(bGpuPagePipeline = {}, marker initialized = {}); the CPU page path is the frame's producer",
			bGpuPagePipeline, GpuPageMarker.IsInitialized());
		return false;
	}
	if (!Desc.DepthTexture.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the M4-A page marker needs the primary view's depth texture (R32_UInt float bits)");
		return false;
	}

	const FRHIBufferHandle RequestFlags = Desc.RequestFlags.IsValid()
		? Desc.RequestFlags : PageRequestFlagsBuffer;
	const FRHIBufferHandle ProjectionTable = Desc.ProjectionBuffer.IsValid()
		? Desc.ProjectionBuffer : ProjectionBuffer;
	if (!RequestFlags.IsValid() || !ProjectionTable.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the M4-A page marker needs a request-flag table and the projection table (flags {}, "
			"projections {})", RequestFlags.IsValid(), ProjectionTable.IsValid());
		return false;
	}
	// A CALLER-SUPPLIED request-flag table must be HOST VISIBLE (`CpuToGpu`): the coarse pages below are a
	// host write in this stage — that is what "the CPU marks the coarse pages first" means
	// (`VirtualShadowMapArray.cpp:2076-2081`) — so a device-local table would turn that write into a staging
	// round trip every frame. The interface's own wording is the contract: "The CALLER clears it, and the
	// coarse pages are written BEFORE this pass".
	if (bProjectionBufferDirty && !UploadProjectionRecords(InRhi))
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the projection table could not be uploaded before the M4-A page marker");
		return false;
	}

	// ── 1. The CPU coarse pages FIRST (UE's order; see the section comment, point 2) ──────────────
	//
	// This is a HOST write into the request-flag table, so it must happen at RECORD time — before the
	// command list is submitted — and it must come before the kernel's dispatch in the table's timeline.
	// It does: the table is cleared at the END of the previous frame's allocation pass (see
	// `RecordGpuPageAllocation`), so it is empty when this write lands, and the kernel's plain stores are
	// recorded after it in the same list.
	if (!UploadGpuPageCoarseFlags(InRhi, RequestFlags))
	{
		return false;
	}

	// ── 2. Then the GPU pixel pages, which OVERWRITE a coarse page on the same address ───────────
	FVsmGpuPageMarkerDesc MarkerDesc;
	MarkerDesc.DepthTexture = Desc.DepthTexture;
	// The LIVE format, forwarded verbatim: the marker picks its `usampler2D` (R32_UInt float bits) or
	// `sampler2D` (D32_SFloat) variant from it, and refuses any other format instead of mismatching the
	// descriptor. The default (`R32_UInt`) keeps a caller that predates the field on the frozen contract.
	MarkerDesc.DepthFormat = Desc.DepthFormat;
	MarkerDesc.ProjectionBuffer = ProjectionTable;
	MarkerDesc.InvViewProj = Desc.InvViewProj;
	MarkerDesc.ViewToClip = Desc.ViewToClip;
	MarkerDesc.ViewSizeAndInvSize = Desc.ViewSizeAndInvSize;
	MarkerDesc.ScreenParams = Desc.ScreenParams;
	MarkerDesc.CameraOrigin = Desc.CameraOrigin;
	MarkerDesc.RequestFlags = RequestFlags;
	return GpuPageMarker.Record(InRhi, List, MarkerDesc);
}

bool FVirtualShadowMapModule::RecordGpuPageAllocation(IRHI& InRhi, IRHICommandList& List,
	const FVsmGpuPageAllocationPassDesc& Desc)
{
	if (!bGpuPagePipeline || !GpuPageAllocator.IsInitialized())
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the M4-B page allocator was asked to record, but the GPU page chain is off");
		return false;
	}

	const FRHIBufferHandle RequestFlags = Desc.RequestFlags.IsValid()
		? Desc.RequestFlags : PageRequestFlagsBuffer;
	if (!RequestFlags.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the M4-B page allocator needs M4-A's request flags; no request-flag table is available");
		return false;
	}

	// ── The page table pair: BOTH from the desc, or BOTH from this module ───────────────────────
	//
	// The allocator requires all-or-nothing (`FVsmGpuPageAllocator::Record` refuses a lone table), so the
	// substitution is only made when the caller supplied neither. `PageTableBuffer` is the module's, because
	// that is the table the sampler reads (`GetPageTableBuffer`) and the allocator must rebuild THAT one.
	FRHIBufferHandle PageTableHandle     = Desc.PageTable;
	FRHIBufferHandle PageTablePrevHandle = Desc.PageTablePrev;
	if (!PageTableHandle.IsValid() && !PageTablePrevHandle.IsValid())
	{
		PageTableHandle = PageTableBuffer;
		PageTablePrevHandle = PageTablePrevBuffer;
		if (!PageTableHandle.IsValid() || !PageTablePrevHandle.IsValid())
		{
			MAHO_LOG_ERROR("VirtualShadowMap",
				"the M4-B page allocator has no page-table pair (the GPU page chain's own pair is absent)");
			return false;
		}

		// The cross-frame witness, recorded by the pair's OWNER (`FVsmGpuPageAllocator.h`: "a host-supplied
		// pair is the host's to mirror, because the RHI offers no way to check that a foreign buffer carries
		// `TransferSrc` / `TransferDst`"). It is the allocator's own mirroring step, at the head of the frame
		// and before the clear: next frame's `PageTablePrev` is THIS frame's table, i.e. the state that is
		// still in the table right now. The length is the service's page-table length (`PageTable.size()`),
		// which is the length the allocator was configured with — one number, not a second guess.
		const std::uint64_t PageTableBytes = static_cast<std::uint64_t>(PageTable.size())
			* sizeof(std::uint32_t);
		List.BufferBarrier(PageTableHandle, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferSrc);
		List.BufferBarrier(PageTablePrevHandle, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferDst);
		List.CopyBuffer(PageTableHandle, PageTablePrevHandle, PageTableBytes);
		List.BufferBarrier(PageTableHandle, ERHIBufferState::TransferSrc,
			ERHIBufferState::StorageReadWrite);
		List.BufferBarrier(PageTablePrevHandle, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
	}

	FVsmGpuPageAllocatorDesc AllocatorDesc;
	AllocatorDesc.RequestFlags = RequestFlags;
	AllocatorDesc.PageTable = PageTableHandle;
	AllocatorDesc.PageTablePrev = PageTablePrevHandle;
	AllocatorDesc.PageLists = Desc.PageLists.IsValid() ? Desc.PageLists : PageListBuffer;
	AllocatorDesc.PageMeta = Desc.PageMeta.IsValid() ? Desc.PageMeta : PageMetaBuffer;
	AllocatorDesc.PagesToRaster = Desc.PagesToRaster.IsValid() ? Desc.PagesToRaster : PageRasterListBuffer;
	AllocatorDesc.RasterCount = Desc.RasterCount.IsValid() ? Desc.RasterCount : PageRasterCountBuffer;
	AllocatorDesc.FrameIndex = Desc.FrameIndex;
	if (!GpuPageAllocator.Record(InRhi, List, AllocatorDesc))
	{
		return false;
	}

	// ── The request-flag table's frame boundary: cleared AFTER its only reader ──────────────────
	//
	// UE produces the request flags per frame, so a page nobody asked for this frame must not carry last
	// frame's flag. The clear cannot sit at the head of the frame, and the reason is this RHI's upload
	// semantics rather than a preference: on a `CpuToGpu` buffer `IRHI::UploadBuffer` is a persistent-mapped
	// memcpy that happens at RECORD time (`VulkanResources.cpp:920-936`), i.e. before the command list is
	// submitted. A `FillBuffer` recorded ahead of the marker would therefore execute AFTER the coarse pages
	// were uploaded and wipe them, and the coarse pages would never reach the GPU. Clearing at the tail of
	// the allocation pass — the one and only consumer of the table — makes "consumed" and "zeroed" the same
	// moment, which is exactly what the next frame's coarse write needs.
	//
	// Only the module's OWN table is cleared here: a caller-supplied table is the caller's to clear, which is
	// what `FVsmGpuPageMarkingPassDesc::RequestFlags` documents ("The CALLER clears it").
	if (!Desc.RequestFlags.IsValid() && PageRequestFlagsBuffer.IsValid())
	{
		const std::uint64_t RequestFlagBytes = static_cast<std::uint64_t>(PageTable.size())
			* sizeof(std::uint32_t);
		List.BufferBarrier(PageRequestFlagsBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferDst);
		List.FillBuffer(PageRequestFlagsBuffer, 0u, RequestFlagBytes, 0u);
		List.BufferBarrier(PageRequestFlagsBuffer, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
	}
	return true;
}

bool FVirtualShadowMapModule::RecordGpuPageWorkItems(IRHI& InRhi, IRHICommandList& List,
	const FVsmGpuPageWorkItemPassDesc& Desc)
{
	if (!bGpuPagePipeline || !GpuPageWorkItems.IsInitialized())
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the M4-C page-work-item build was asked to record, but the GPU page chain is off");
		return false;
	}
	if (bProjectionBufferDirty && !UploadProjectionRecords(InRhi))
	{
		MAHO_LOG_ERROR("VirtualShadowMap",
			"the projection table could not be uploaded before the M4-C page-work-item build");
		return false;
	}

	FVsmGpuPageWorkItemDesc WorkDesc;
	WorkDesc.PagesToRaster = Desc.PagesToRaster.IsValid() ? Desc.PagesToRaster : PageRasterListBuffer;
	WorkDesc.RasterCount = Desc.RasterCount.IsValid() ? Desc.RasterCount : PageRasterCountBuffer;
	WorkDesc.ProjectionBuffer = Desc.ProjectionBuffer.IsValid()
		? Desc.ProjectionBuffer : ProjectionBuffer;
	WorkDesc.DispatchArgs = Desc.DispatchArgs.IsValid()
		? Desc.DispatchArgs : PageIndirectArgsBuffer;
	WorkDesc.PageClip = Desc.PageClip.IsValid() ? Desc.PageClip : PageClipBuffer;
	WorkDesc.DrawCommands = Desc.DrawCommands.IsValid() ? Desc.DrawCommands : PageDrawCommandsBuffer;
	// The reserved O6 input is forwarded verbatim: leaving it invalid is the DOCUMENTED state of this build
	// (`FVsmGpuPageWorkItemDesc::CasterRangePerPage`), and the unit then binds its own zeroed buffer, i.e. a
	// legal zero-work indirect command. Nothing here invents a caster range.
	WorkDesc.CasterRangePerPage = Desc.CasterRangePerPage;
	return GpuPageWorkItems.Record(InRhi, List, WorkDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Section 6b — Gap #4 / 4.1: the REAL-MESH indexed page raster
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The analytic path above re-draws ONE caller-packed world-space triangle stream per page. That is exactly
// right for sixteen boxes and structurally wrong for a converted level: a caller that owns 11 002 real
// meshes can neither flatten them into one buffer (a second copy of the whole level) nor afford one draw
// per (page x mesh). This path exists to close both holes WITHOUT touching `RecordPhysicalPageRaster`:
//
//   1. **Zero geometry duplication.** A caster names the caller's own resident position stream and index
//      buffer (for this engine, the buffers `IRenderService::GetMeshGeometry` already handed out), so the
//      pool receives the very triangles the opaque pass draws -- no upload, no repack, no extra VRAM.
//   2. **The transform rides the existing push constant.** The recorder folds
//      `WorldToPageClip * LocalToWorld` and pushes the product, so `KVsmPageRasterVertexGlsl` -- and
//      therefore the pipeline, the vertex binding (stride 12, `Float3 @ 0`) and the depth state -- is
//      reused byte for byte. No second shader, no second PSO, nothing new to validate.
//   3. **Culling in TWO stages, so the per-frame cost is linear in VISIBLE casters.** A caster is first
//      rejected by every projection whose coverage ball (a clipmap level's own world span, or a local
//      light's radius) it cannot reach; the survivors pay ONE eight-corner projection that yields a
//      conservative page rectangle per projection. A page then only walks the casters whose rectangle
//      covers it -- never the whole list -- and the two budgets (`MaxDrawsPerPage`, `MaxPagesPerFrame`)
//      bound the command list no matter what the caller publishes.

// ── O6: the page -> caster bucket, and the per-page init that lets the pool persist ────────────────
//
// The conservative page-rectangle projection and the projection coverage ball used to live HERE, as two
// private statics. They ARE the O6 contract -- "which casters can touch this page" -- so every consumer and
// the contract test have to agree on them; both now live in the ONE public reference
// (`VirtualShadowMap/VsmMath.h` §3d: `VsmProjectWorldBoundsToPageRect`, `VsmGetProjectionCoverageBall`,
// `VsmBuildPageCasterBuckets`) and this file only USES them. Nothing is re-derived here: a page rect that
// disagreed with `VsmMath.h` would be a second opinion on the one number the whole draw list is built from.

void FVirtualShadowMapModule::RecordPageInitDraws(IRHICommandList& List,
	std::span<const FVsmPageRasterItem> Pages)
{
	if (!PageInitPipeline.IsValid() || Pages.empty())
	{
		return;
	}
	// ONE pipeline bind for every page: the init stage takes no vertex buffer and no push constant, so the
	// only per-page state is the viewport / scissor that selects the page's rectangle inside the pool.
	List.BindPipeline(PageInitPipeline);
	const float PageEdge = static_cast<float>(KVsmPageSize);
	for (const FVsmPageRasterItem& Item : Pages)
	{
		const float OriginX = static_cast<float>(Item.PhysPageX * KVsmPageSize);
		const float OriginY = static_cast<float>(Item.PhysPageY * KVsmPageSize);
		List.SetViewport(OriginX, OriginY, PageEdge, PageEdge, KVsmRasterViewportMinDepth,
			KVsmRasterViewportMaxDepth);
		List.SetScissor(static_cast<std::int32_t>(OriginX), static_cast<std::int32_t>(OriginY),
			KVsmPageSize, KVsmPageSize);
		List.Draw(3u);
	}
}

bool FVirtualShadowMapModule::BuildMeshCasterCulling(const FVsmMeshPageRasterDesc& Desc,
	std::span<const FVsmPageRasterItem> Pages)
{
	MeshPageCasterIndices.clear();
	MeshPageCasterRanges.clear();
	MeshCasterCount = 0u;

	const std::uint32_t CasterCap = (std::min)(Desc.MaxCasters > 0u ? Desc.MaxCasters
																  : KVsmMeshRasterMaxCasters,
		KVsmMeshRasterMaxCasters);
	const std::uint32_t CasterCount = static_cast<std::uint32_t>((std::min)(
		Desc.Casters.size(), static_cast<std::size_t>(CasterCap)));
	MeshRasterStats.CastersOffered = CasterCount;
	MeshRasterStats.CastersFullyCulled = 0u;
	MeshRasterStats.PageCandidates = 0u;
	MeshRasterStats.CastersRejectedStride = 0u;

	if (CasterCount == 0u || Projections.empty())
	{
		return false;
	}
	if (Desc.VertexStrideBytes != KVsmMeshCasterVertexStrideBytes)
	{
		// The pipeline's vertex binding is the engine's `Float3` (12 B) contract; a caster with a different
		// layout would be rasterised from mis-strided memory, so the whole call is REJECTED (and reported)
		// rather than silently drawing garbage. `RecordMeshPhysicalPageRaster` refuses the call on this.
		return false;
	}

	// The DRAWABLE subset: the list the bucket indices name, in the caller's own order (so a bucket entry is a
	// direct subscript, no second lookup table).
	std::vector<FVsmMeshCasterDraw> Drawable;
	Drawable.reserve(CasterCount);
	for (std::uint32_t Index = 0u; Index < CasterCount; ++Index)
	{
		const FVsmMeshCasterDraw& Caster = Desc.Casters[Index];
		if (Caster.IsDrawable())
		{
			Drawable.push_back(Caster);
		}
	}
	MeshCasterCount = static_cast<std::uint32_t>(Drawable.size());
	if (Drawable.empty())
	{
		MeshCasterDrawable.clear();
		MeshPageCasterIndices.clear();
		MeshPageCasterRanges.assign(Pages.size(), FVsmPageCasterRange{});
		MeshBucketStats = FVsmPageCasterBucketStats{};
		MeshBucketStats.Pages = static_cast<std::uint32_t>(Pages.size());
		return false;
	}

	// ── O6: the page -> caster buckets, through the mechanism's ONE reference ─────────────────────
	//
	// The buckets are built by `VsmBuildPageCasterBuckets` (`VsmMath.h` §3d) — the same function the contract
	// test grades — so the raster, the report and the test cannot disagree about which casters a page needs.
	// The output is exactly the data shape a page draw command reads: `[FirstIndex, IndexCount)` per page into
	// one flat caster list (`FVsmPageCasterRange`, field for field `FVsmCasterRangePerPage`).
	std::vector<FVec3> BoundsMin;
	std::vector<FVec3> BoundsMax;
	BoundsMin.reserve(MeshCasterCount);
	BoundsMax.reserve(MeshCasterCount);
	for (const FVsmMeshCasterDraw& Caster : Drawable)
	{
		BoundsMin.push_back(Caster.WorldBoundsMin);
		BoundsMax.push_back(Caster.WorldBoundsMax);
	}

	const std::uint32_t DrawsPerPageCap = (Desc.MaxDrawsPerPage > 0u) ? Desc.MaxDrawsPerPage
																	  : KVsmMeshRasterMaxDrawsPerPage;
	const bool bAnyCaster = VsmBuildPageCasterBuckets(BoundsMin, BoundsMax, Projections, Pages,
		DrawsPerPageCap, MeshPageCasterIndices, MeshPageCasterRanges, MeshBucketStats);
	MeshRasterStats.PageCandidates = MeshBucketStats.CasterEntries;
	MeshRasterStats.CastersFullyCulled = (MeshCasterCount > MeshBucketStats.CastersBucketed)
		? (MeshCasterCount - MeshBucketStats.CastersBucketed) : 0u;
	MeshCasterDrawable = std::move(Drawable);

	// ── The O6 report: one line per run, with the distribution that proves the buckets are PER PAGE ──
	if (bAnyCaster && !bO6HistogramLogged)
	{
		bO6HistogramLogged = true;
		MAHO_LOG_INFO("VirtualShadowMap",
			"O6 page caster buckets: {} page(s), {} with casters, {} (page, caster) entry(ies); {} of {} "
			"drawable caster(s) bucketed ({} fully culled, {} out of the projection's reach); per-page caster "
			"histogram [0]={} [1]={} [2-3]={} [4-7]={} [8-15]={} [16-31]={} [32-63]={} [64+]={}",
			MeshBucketStats.Pages, MeshBucketStats.PagesWithCasters, MeshBucketStats.CasterEntries,
			MeshBucketStats.CastersBucketed, MeshCasterCount,
			MeshCasterCount - MeshBucketStats.CastersBucketed, MeshBucketStats.CastersOutOfReach,
			MeshBucketStats.PageCasterHistogram[0], MeshBucketStats.PageCasterHistogram[1],
			MeshBucketStats.PageCasterHistogram[2], MeshBucketStats.PageCasterHistogram[3],
			MeshBucketStats.PageCasterHistogram[4], MeshBucketStats.PageCasterHistogram[5],
			MeshBucketStats.PageCasterHistogram[6], MeshBucketStats.PageCasterHistogram[7]);
	}
	if (MeshBucketStats.PagesCapped > 0u && !bO6CapWarned)
	{
		bO6CapWarned = true;
		MAHO_LOG_WARN("VirtualShadowMap",
			"O6 page caster buckets: {} page(s) hit the per-page draw cap of {} caster(s); those pages are "
			"rasterised with a truncated caster list (the cap is the mechanism's draw budget, not a bug)",
			MeshBucketStats.PagesCapped, DrawsPerPageCap);
	}
	return bAnyCaster;
}

bool FVirtualShadowMapModule::RecordMeshPhysicalPageRaster(IRHI& InRhi, IRHICommandList& List,
	const FVsmMeshPageRasterDesc& Desc)
{
	// Recorded only: the per-page init draw and the per-(page, caster) draws take no upload and no device
	// query, so the RHI reference is deliberately unused (`/W4` C4100).
	(void)InRhi;
	if (!bGpuInitialized || !RasterPipeline.IsValid())
	{
		return false;
	}
	// NO whole-pool clear. The pool PERSISTS across frames and the pages THIS call rasterises are initialised
	// to the far plane by `RecordPageInitDraws` (see `PageInitPipeline`), so a page the cache kept keeps its
	// depth and one frame's shadow no longer depends on how many frames came before it. `Desc.bClearPool`
	// therefore means "initialise the pages of this call" — it used to mean "wipe the whole pool", which is
	// exactly the statement a page CACHE can never survive. The wholesale clear remains available to a host
	// that really wants a reset (`RecordPhysicalPoolClear`); this raster no longer calls it.

	const std::vector<FVsmPageRasterItem>& Items = (Desc.Pages != nullptr) ? *Desc.Pages : RasterItems;
	if (Items.empty())
	{
		MeshRasterStats = FVsmMeshRasterStats{};
		return true;
	}

	const std::uint32_t PageCap = (std::min)(
		Desc.MaxPagesPerFrame > 0u ? Desc.MaxPagesPerFrame : KVsmMeshRasterMaxPagesPerFrame,
		KVsmMeshRasterMaxPagesPerFrame);
	const std::uint32_t PageBudget = (std::min)(static_cast<std::uint32_t>(Items.size()), PageCap);

	MeshRasterStats = FVsmMeshRasterStats{};
	MeshRasterStats.CastersOffered = static_cast<std::uint32_t>((std::min)(Desc.Casters.size(),
		static_cast<std::size_t>(KVsmMeshRasterMaxCasters)));
	MeshRasterStats.PagesOverBudget = static_cast<std::uint32_t>(Items.size()) - PageBudget;

	if (Desc.VertexStrideBytes != KVsmMeshCasterVertexStrideBytes)
	{
		// Reported and REFUSED rather than drawing from mis-strided memory (see the culling builder).
		MeshRasterStats.CastersRejectedStride = MeshRasterStats.CastersOffered;
		return false;
	}

	const std::span<const FVsmPageRasterItem> Pages(Items.data(), PageBudget);

	// The O6 buckets. A `false` answer is NOT a reason to skip the pass: the pages still have to be
	// initialised to the far plane, which is the legal "nothing occludes anything" frame.
	(void)BuildMeshCasterCulling(Desc, Pages);

	EnsurePoolState(List, ERHITextureState::ColorAttachment);
	EnsurePoolDepthState(List, ERHITextureState::DepthStencilAttachment);

	FRHIRenderingColorAttachment Color;
	Color.Texture = PoolTexture;
	Color.LoadOp = ERHILoadOp::Load;
	Color.StoreOp = ERHIStoreOp::Store;
	const std::array<FRHIRenderingColorAttachment, 1> Colors{ Color };

	FRHIRenderingDepthAttachment Depth;
	Depth.Texture = PoolDepth;
	Depth.LoadOp = ERHILoadOp::Load;
	Depth.StoreOp = ERHIStoreOp::Store;
	Depth.ClearDepth = 0.0f;

	FRHIRenderingInfo Info;
	Info.RenderArea = FRHIExtent2D{ PoolDimTexels, PoolDimTexels };
	Info.ColorAttachments = Colors;
	Info.DepthAttachment = &Depth;
	List.BeginRendering(Info);

	// ── (a) The per-page init: every page of THIS call starts at the far plane ────────────────────
	if (Desc.bClearPool)
	{
		RecordPageInitDraws(List, Pages);
	}

	// ── (b) The casters, page by page, straight out of the O6 bucket ranges ─────────────────────────
	//
	// `MeshPageCasterRanges[PageIndex]` and `Pages` share one order (both are `RasterItems` order), so a page's
	// caster list is ONE contiguous run — no per-page scan of the whole caster list, and the same
	// `[FirstIndex, IndexCount)` shape a GPU page draw command reads.
	if (!MeshCasterDrawable.empty() && !MeshPageCasterRanges.empty())
	{
		List.BindPipeline(RasterPipeline);
		const float PageEdge = static_cast<float>(KVsmPageSize);
		FRHIBufferHandle BoundVertex{};
		std::uint64_t    BoundVertexOffset = 0u;
		FRHIBufferHandle BoundIndex{};

		for (std::size_t PageIndex = 0; PageIndex < Pages.size() && PageIndex < MeshPageCasterRanges.size();
			++PageIndex)
		{
			const FVsmPageRasterItem& Item = Pages[PageIndex];
			const FVsmPageCasterRange& Range = MeshPageCasterRanges[PageIndex];
			if (Range.IndexCount == 0u)
			{
				continue;
			}

			const float OriginX = static_cast<float>(Item.PhysPageX * KVsmPageSize);
			const float OriginY = static_cast<float>(Item.PhysPageY * KVsmPageSize);
			List.SetViewport(OriginX, OriginY, PageEdge, PageEdge, KVsmRasterViewportMinDepth,
				KVsmRasterViewportMaxDepth);
			List.SetScissor(static_cast<std::int32_t>(OriginX), static_cast<std::int32_t>(OriginY),
				KVsmPageSize, KVsmPageSize);

			std::uint32_t Draws = 0u;
			const std::uint32_t RangeEnd = Range.FirstIndex + Range.IndexCount;
			for (std::uint32_t Cursor = Range.FirstIndex;
				Cursor < RangeEnd && Cursor < MeshPageCasterIndices.size(); ++Cursor)
			{
				const std::uint32_t CasterIndex = MeshPageCasterIndices[Cursor];
				if (CasterIndex >= MeshCasterDrawable.size())
				{
					continue;
				}
				const FVsmMeshCasterDraw& Caster = MeshCasterDrawable[CasterIndex];
				// `WorldToPageClip * LocalToWorld`: the ONE per-(page, caster) arithmetic this path costs, and
				// the reason the analytic vertex stage needs no `LocalToWorld` of its own.
				const FMat4 PageClip = Item.WorldToPageClip * Caster.LocalToWorld;
				FVsmRasterPushConstants Push;
				std::memcpy(Push.WorldToPageClip, PageClip.M, sizeof(Push.WorldToPageClip));
				List.PushConstants(RasterPipeline, 0u, KVsmRasterPushBlockBytes, &Push);

				if (BoundVertex != Caster.VertexBuffer || BoundVertexOffset != Caster.VertexBufferOffset)
				{
					List.BindVertexBuffer(0u, Caster.VertexBuffer, Caster.VertexBufferOffset);
					BoundVertex       = Caster.VertexBuffer;
					BoundVertexOffset = Caster.VertexBufferOffset;
				}
				if (BoundIndex != Caster.IndexBuffer)
				{
					List.BindIndexBuffer(Caster.IndexBuffer, 0u, Caster.bIndex32);
					BoundIndex = Caster.IndexBuffer;
				}
				List.DrawIndexed(Caster.IndexCount, 1u, Caster.FirstIndex, Caster.VertexOffset);
				++Draws;
			}
			if (Draws > 0u)
			{
				++MeshRasterStats.PagesRasterised;
				MeshRasterStats.DrawsRecorded += Draws;
			}
		}
	}

	List.EndRendering();
	MeshRasterStats.PagesDrawCapped = MeshBucketStats.PagesCapped;
	++MeshRasterStats.FramesRasterised;
	return true;
}

bool FVirtualShadowMapModule::RecordSmrtSampling(IRHI& InRhi, IRHICommandList& List,
	const FVsmSmrtSamplingDesc& Desc)
{
	if (!bGpuInitialized || !SmrtPipeline.IsValid() || !Desc.DepthTexture.IsValid()
		|| !Desc.NormalTexture.IsValid() || !Desc.OutputTexture.IsValid()
		|| Desc.ProjectionIndex >= Projections.size()
		|| Desc.ScreenExtent.Width == 0u || Desc.ScreenExtent.Height == 0u)
	{
		return false;
	}
	const FVsmLightProjectionGpu& Record = Projections[Desc.ProjectionIndex];

	FVsmSmrtUniforms Uniforms{};
	std::memcpy(Uniforms.InverseViewProjection, Desc.InvViewProj.M,
		sizeof(Uniforms.InverseViewProjection));
	std::memcpy(Uniforms.WorldToShadowUv, Record.WorldToShadowUv.M, sizeof(Uniforms.WorldToShadowUv));
	std::memcpy(Uniforms.ShadowViewToClip, Record.ShadowViewToClip.M,
		sizeof(Uniforms.ShadowViewToClip));
	Uniforms.ScreenParams[0] = static_cast<float>(Desc.ScreenExtent.Width);
	Uniforms.ScreenParams[1] = static_cast<float>(Desc.ScreenExtent.Height);
	Uniforms.RayParams[0] = Desc.MaxRayLength;
	Uniforms.RayParams[1] = Desc.FootprintTexels;
	Uniforms.RayParams[2] = Desc.FootprintWorldRadius;
	Uniforms.RayParams[3] = Desc.DepthBias;
	Uniforms.ProjectionParams[0] = Record.Params[0];
	Uniforms.ProjectionParams[1] = Record.Params[1];
	Uniforms.ProjectionParams[2] = Record.Params[2];
	Uniforms.ProjectionParams[3] = Desc.ExtrapolateSlope;
	std::memcpy(Uniforms.LightParams, Record.LightParams, sizeof(Uniforms.LightParams));
	// No receiver-normal row: the kernel reads the normal from `Desc.NormalTexture` per pixel (Set 0 slot 2).
	Uniforms.LightDirection[0] = Desc.LightDirectionTowardLight.X;
	Uniforms.LightDirection[1] = Desc.LightDirectionTowardLight.Y;
	Uniforms.LightDirection[2] = Desc.LightDirectionTowardLight.Z;
	// The record's own `SourceRadius` (`Params[3]`): the local cone's angular size. `0` for a clipmap
	// record, where the clamp does not apply.
	Uniforms.LightDirection[3] = Record.Params[3];
	Uniforms.Meta[0] = Record.Meta[0];
	Uniforms.Meta[1] = (Desc.RayCount > 0u) ? Desc.RayCount : 1u;
	Uniforms.Meta[2] = (Desc.NumSteps > 0u) ? Desc.NumSteps : 1u;
	Uniforms.Meta[3] = Record.Meta[3];
	if (!InRhi.UploadBuffer(SmrtUniformBuffer,
			std::as_bytes(std::span<const FVsmSmrtUniforms>(&Uniforms, 1u))))
	{
		return false;
	}

	EnsurePoolState(List, ERHITextureState::ShaderRead);
	// Entering from the caller's declared state (never a guessed one) and leaving in `TransferSrc` is what a
	// readback needs with no extra transition.
	List.TransitionTexture(Desc.OutputTexture, Desc.OutputCurrentState,
		ERHITextureState::StorageWrite);
	List.BindComputePipeline(SmrtPipeline);
	List.BindUniformBuffer(0u, SmrtUniformBuffer);
	List.BindSampledTexture(0u, Desc.DepthTexture, ERHISamplerType::NearestClamp);
	List.BindSampledTexture(1u, PoolTexture, ERHISamplerType::NearestClamp);
	// Slot 2 = the primary view's per-pixel WORLD NORMAL (`R16G16B16A16_SFloat`). Nearest is right: a
	// bilinear tap across a geometric edge would average two different surfaces' normals into a third that
	// belongs to neither.
	List.BindSampledTexture(2u, Desc.NormalTexture, ERHISamplerType::NearestClamp);
	List.BindStorageBuffer(7u, PageTableBuffer);
	List.BindStorageTexture(0u, Desc.OutputTexture);
	List.Dispatch(VsmDivUp(Desc.ScreenExtent.Width, 8u), VsmDivUp(Desc.ScreenExtent.Height, 8u), 1u);
	List.TransitionTexture(Desc.OutputTexture, ERHITextureState::StorageWrite,
		ERHITextureState::TransferSrc);

	const std::uint64_t Pixels = static_cast<std::uint64_t>(Desc.ScreenExtent.Width)
		* static_cast<std::uint64_t>(Desc.ScreenExtent.Height);
	SmrtRaysTraced += Pixels * Uniforms.Meta[1];
	SmrtSamplesTaken += Pixels * Uniforms.Meta[1] * (Uniforms.Meta[2] + 1u);
	return true;
}

bool FVirtualShadowMapModule::RecordPhysicalPoolReadback(IRHI& InRhi, IRHICommandList& List,
	FRHIBufferHandle DestinationBuffer)
{
	if (!bGpuInitialized || !PoolTexture.IsValid() || !DestinationBuffer.IsValid())
	{
		return false;
	}
	const std::uint64_t Bytes = static_cast<std::uint64_t>(PoolDimTexels) * PoolDimTexels
		* sizeof(std::uint32_t);
	(void)InRhi;

	// The pool's layout is restored exactly, so the service's own state cursor stays truthful and the next
	// pass transitions from a layout the image really is in.
	const ERHITextureState PreviousState = PoolState;
	List.TransitionTexture(PoolTexture, PoolState, ERHITextureState::TransferSrc);
	List.CopyTextureToBuffer(PoolTexture, DestinationBuffer, {}, 0u);
	List.TransitionTexture(PoolTexture, ERHITextureState::TransferSrc, PreviousState);
	PoolState = PreviousState;
	(void)Bytes;
	return true;
}

} // namespace Maho

// No runtime dependency of its own: `RHI` / `Render` are probed anonymously at `Initialize`, and a process
// with neither still gets the whole CPU half. That keeps `dumpbin /DEPENDENTS VirtualShadowMap.dll` at
// MahoCore + CRT + KERNEL32.
static constexpr const char* KVirtualShadowMapDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(Maho::FVirtualShadowMapModule, "VirtualShadowMap", KVirtualShadowMapDependencies)
