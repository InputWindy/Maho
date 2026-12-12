/// @file
/// @brief M4-A — the GPU per-pixel page MARKER: one dispatch that turns the primary view's depth buffer
///        into the frame's `PageRequestFlags` table, page by page.
///
/// **Why a marker at all.** UE's page marking is NOT a world-space sampling of the scene: it walks the
/// screen's 1/4-density pixel grid, reprojects each pixel into each light's shadow space, picks the level
/// from the light's own geometry, and writes one flag word per page
/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:444-745`). The sampling
/// DOMAIN is the point: a world-space point set has a projection density unrelated to the pixel grid, so
/// near geometry covering a thousand pixels is under-marked (whole shadows disappear) while distant
/// geometry packing a thousand points into three pixels over-marks the same page (the pool is exhausted in
/// one frame). This class is the Maho half of that mechanism.
///
/// **Contract of this file** (frozen by `docs/MAHO_M4_VSM_GPU_PIPELINE_EXECUTION_PLAN.md` §1.2):
///   - `FVsmGpuPageMarkerConfig` / `FVsmGpuPageMarkerDesc` are the caller's whole interface: the type
///     names, the field names and the FIELD ORDER below are the contract, not a suggestion.
///   - the class owns exactly TWO GPU objects (the compute pipeline and the per-frame uniform buffer) and
///     `Release` destroys both. Every other resource named by the desc belongs to the CALLER: the depth
///     texture, the projection table and the request-flag table are the virtual-shadow-map service's.
///   - the pass is RECORDED, never submitted: it takes the caller's command list, so it composes with the
///     render graph's own pass ordering and its derived barriers.
///
/// **What the marker does not do** (each is a real boundary of M4-A, not a shortcut):
///   - it never writes the page TABLE and never allocates a physical page (that is M4-B's allocator, and a
///     second writer of "virtual -> physical" is how a page silently aliases another page's depth);
///   - it never writes the COARSE pages: those are still the CPU path's job (`VsmMarkCoarsePages` inside
///     `MarkPagesCPU`), and the reason is an ordering constraint the caller must honour — a coarse page's
///     flag word is `ALLOCATED` alone while a pixel page's is `ALLOCATED | DETAIL_GEOMETRY`, both written
///     with PLAIN stores, so the pixel pages must be written AFTER the coarse ones and overwrite them
///     (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2076-2081`,
///     "Must do this *first* ... We avoid writing with atomics since that is much slower");
///   - it does not read the froxel volume (`FVsmGpuPageMarkerConfig::bUseFroxels`): UE's froxel path is an
///     ALTERNATIVE input domain for the same marking (`GeneratePageFlagsFromFroxelsCS`, `:776-792`,
///     selected by `r.Shadow.Virtual.MarkPagesUseFroxels`), and the distillation lists it as O5. Running
///     the pixel path is exactly UE's behaviour with that cvar off — the same pages, restricted to the
///     receivers the primary view can actually see — so the flag is carried and reported, not silently
///     reinterpreted.
///
/// **Texture contract:** the depth carrier is `R32_UInt` holding `floatBitsToUint(ReverseZDepth)`, the same
/// carrier the mechanism's sampling pass and its page raster exchange (`VirtualShadowMap/VsmShaders.h:14-18`,
/// `VirtualShadowMap/IVirtualShadowMap.h:26`). A `D32_SFloat` attachment cannot be read as raw bits by a
/// compute stage without a copy, and a filtered `sampler2D` would let a bilinear tap invent a depth that is
/// nobody's surface.
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <VirtualShadowMap/VsmTypes.h>

#include <cstdint>

namespace Maho
{

class IRenderService;

/// @brief Everything the marker needs to know before the first frame (frozen; §1.2 of the plan).
struct FVsmGpuPageMarkerConfig
{
	/// @brief Entries in the request-flag table: `VsmCount * KVsmPageTableEntriesPerVsm`.
	///
	/// It is the kernel's WRITE BOUND. A compute store past the end of an SSBO is undefined behaviour, so
	/// the kernel rejects an index `>= PageTableEntries` instead of trusting that every projection record is
	/// in range — a stale record then loses a page instead of corrupting another buffer's memory.
	std::uint32_t PageTableEntries = 0;

	/// @brief Projection records in the table this frame (`= Projections.size()`).
	///
	/// Also the kernel's read bound (it is `min`'d with the SSBO's own `length()`), so a table that shrank
	/// between the upload and the dispatch cannot be walked past its end.
	std::uint32_t ProjectionCount = 0;

	/// @brief Screen pixels between two marked samples (`(2, 2)` = one sample per 4 pixels).
	///
	/// `r.Shadow.Virtual.PageMarkingPixelStrideX/Y` default to `2` and are clamped to `[1, 128]`
	/// (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:383-396,
	/// 2191-2193`); the same clamp is applied here, because a stride of `0` would make the dispatch
	/// unbounded and a stride above `128` marks so sparsely that whole pages go unrequested.
	///
	/// The type is the PUBLIC `FVec2U32` (`VirtualShadowMap/VsmTypes.h`): one `uint2` carrier shared by every
	/// stage that names an integral pixel / texel extent, not a marker-private duplicate.
	FVec2U32 PixelStride = { 2u, 2u };

	/// @brief Whether the host intends the froxel marking path (`r.Shadow.Virtual.MarkPagesUseFroxels`).
	///
	/// Recorded and reported by `Initialize`; this stage implements the pixel path (see the file comment).
	bool bUseFroxels = false;
};

/// @brief One frame's inputs and output for the marker (frozen; §1.2 of the plan).
struct FVsmGpuPageMarkerDesc
{
	/// @brief The primary view's Reverse-Z depth, `R32_UInt` float bits OR `D32_SFloat`, `Sampled` usage,
	///        row 0 = top. `DepthFormat` below says which, and it must be THIS texture's own format: the
	///        kernel is compiled in two sampler flavours (`usampler2D` for `R32_UInt`, `sampler2D` for
	///        `D32_SFloat`) and binding the wrong one is a descriptor-type mismatch (a validation error),
	///        which is exactly why the selection is a desc field and not a build flag.
	///
	/// It must be in `ERHITextureState::ShaderRead` when `Record` runs; the render-graph pass that owns the
	/// recording declares that read (`IRDGPassBuilder::ReadTexture`), exactly like every other sampled input
	/// of this mechanism — a pass object must not transition a resource the frame graph is tracking.
	FRHITextureHandle DepthTexture{};

	/// @brief The format of `DepthTexture`: `R32_UInt` (float bits) or `D32_SFloat`.
	///
	/// The host reads it from the LIVE renderer (`IRenderKitService::GetSceneDepthFormat()`) every frame, so
	/// the marker follows the frame's real depth carrier instead of asserting one. Any other format is
	/// REFUSED by `Record` rather than sampled through a mismatched sampler.
	ERHIFormat DepthFormat = ERHIFormat::R32_UInt;

	/// @brief The projection table the service already uploads: `FVsmLightProjectionGpu`, 176 B per record.
	FRHIBufferHandle ProjectionBuffer{};

	/// @brief The primary view's clip -> world matrix, for the CURRENT frame, in Vulkan's NDC convention.
	///
	/// Vulkan NDC is y DOWN with `z` in `[0, 1]`, and Maho's `FMat4::Perspective` already mirrors `M(1,1)`
	/// to match (`Math/IMath.h:504-548`), so the kernel maps a pixel to `ndc = uv * 2 - 1` with NO extra
	/// sign flip. The flip may happen exactly ONCE, in this matrix: applying it again in the shader mirrors
	/// every shadow about the screen's horizontal axis — the failure the distillation's conversion point 1
	/// exists to prevent.
	FMat4 InvViewProj{};

	/// @brief The primary view's view -> clip matrix this frame — UE's `View.ViewToClip`, the matrix the
	///        local-light footprint derives `RadiusWorld` from
	///        (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:42-46`).
	///
	/// Stored column-major exactly like `FMat4::M` (`M[c * 4 + r]`, `Math/IMath.h:349-373`) and expressed in
	/// the SAME convention as `InvViewProj` above (Vulkan NDC: y DOWN, `z` in `[0, 1]`, Reverse-Z), because
	/// the two matrices are the two halves of ONE camera — this one is the projection of the very view whose
	/// inverse `InvViewProj` carries. Filling one from one frame and the other from another describes a
	/// camera that never existed.
	///
	/// The kernel reads TWO pieces of it and no more:
	///   - the diagonal `(M(0,0), M(1,1))` — UE's `_m00_m11`, the projection scale that turns a pixel COUNT
	///     into the screen fraction `RadiusScreen` (`:42-43`);
	///   - the depth column `(M(2,2), M(3,2), M(2,3), M(3,3))` — the coefficient / constant pairs that turn
	///     the receiver's device depth into its `clip.w`, which is UE's `DepthScale` (`:44`).
	///
	/// `InvViewProj` remains the pixel -> world map; this matrix never replaces it and is never inverted.
	FMat4 ViewToClip{};

	/// @brief `xy` = the primary view's extent in pixels, `zw` = its reciprocal — UE's
	///        `View.ViewSizeAndInvSize` (`VirtualShadowMapProjectionCommon.ush:42`).
	///
	/// It carries the same numbers as `ScreenParams` below, under the name the footprint formula actually
	/// uses. Both spellings are kept because each is read at its own UE site — `:42` reads
	/// `View.ViewSizeAndInvSize.xy` for the radius, and the pixel-centre mapping reads the reciprocal — and
	/// collapsing them into one field would leave one of the two formulas untraceable to its line.
	FVec4 ViewSizeAndInvSize{};

	/// @brief `xy` = the primary view's extent in pixels, `zw` = its reciprocal (`1/width`, `1/height`).
	///
	/// The reciprocal is the desc's own carrier of the pixel-centre mapping (`(pixel + 0.5) / extent`),
	/// which is what turns a texel coordinate into UV without an extra division per thread.
	FVec4 ScreenParams{};

	/// @brief The primary view's world-space origin, for hosts that publish a translated-world split.
	///
	/// The kernel does NOT consume it: the world radius of one pixel comes from `ViewToClip` and
	/// `ViewSizeAndInvSize` above, exactly as UE computes it
	/// (`VirtualShadowMapProjectionCommon.ush:42-46`), a quantity that needs no eye point — UE's marking
	/// chain reaches the camera position nowhere else either (`VirtualShadowMapPageMarking.usf:403-422`
	/// builds every world position from `SvPosition`, not from an origin). It stays in the contract because
	/// the desc is the frame's whole view description and a later bias term (normal bias / DOF) may need it.
	FVec3 CameraOrigin{};

	/// @brief The output: one `uint` per page-table entry, the same shape as the page table
	///        (`R32_UInt`, `PageTableEntries` long), cleared by the caller before this pass.
	///
	/// It is written with PLAIN STORES (never atomics) and only after the coarse pages were written — UE's
	/// own reasoning (`VirtualShadowMapPageMarking.usf:70-74`,
	/// `VirtualShadowMapArray.cpp:2076-2081`): every pixel page carries the same flag word, so concurrent
	/// stores cannot disagree, and a coarse page (written first) is overwritten by the pixel page that
	/// lands on it.
	FRHIBufferHandle RequestFlags{};
};

/// @brief The per-pixel page marker (M4-A). One instance per device; `Record` once per view per frame.
class FVsmGpuPageMarker
{
public:
	/// @brief Compiles the kernel, creates the compute pipeline and the per-frame uniform buffer.
	///
	/// The Set 0 descriptor layout is derived by the RHI from the four slot counts this call passes
	/// (`FRHIComputePipelineDesc`), which are the Wave 0 table for this kernel:
	///
	/// | group                  | bindings | this kernel                                  |
	/// |------------------------|----------|----------------------------------------------|
	/// | `UniformBuffer`        | 0 .. 3   | `1`: the 192 B `VsmPageMarkParams`           |
	/// | `CombinedImageSampler` | 4 .. 11  | `1`: slot 0 = the primary view's depth        |
	/// | `StorageBuffer`        | 12 .. 19 | `3`: slot 0 = projections, slot 1 = request   |
	/// |                        |          | flags, slot 2 = RESERVED for the page-flags    |
	/// |                        |          | table the M4-B allocator owns                 |
	/// | `StorageImage`         | 20 .. 23 | `0`: this kernel writes no image              |
	///
	/// @return `false` (with the reason logged, and with NOTHING leaked) on a zero-sized page table, a
	///         failed shader compile or a failed pipeline / buffer creation.
	bool Initialize(IRHI& Rhi, IRenderService& Render, const FVsmGpuPageMarkerConfig& Config);

	/// @brief Destroys every GPU object this instance owns. Idempotent.
	void Release(IRHI& Rhi);

	/// @brief Records one `VsmMarkPagesFromPixels` dispatch into `List`.
	///
	/// The dispatch is `(ceil(ceil(extent / PixelStride) / 8).xy, 1)`
	/// (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2238-2240,
	/// 2265-2270`), and it must be recorded AFTER the coarse pages were written (see the file comment).
	///
	/// @return `false` when the pass cannot be recorded: not initialized, a desc handle is invalid, the screen
	///         params are not a view extent, or `ViewToClip` / `ViewSizeAndInvSize` were not filled. The last
	///         case is a REFUSAL, not a downgrade — without the projection there is no UE-legal `RadiusWorld`
	///         and the marker has no approximation to fall back on (see `VsmGpuPageMarkerShaders.h`). A frame
	///         with no projections returns `true` having recorded nothing: there is nothing to mark, and a
	///         zero-group dispatch is not a legal Vulkan command.
	bool Record(IRHI& Rhi, IRHICommandList& List, const FVsmGpuPageMarkerDesc& Desc);

	FVsmGpuPageMarker() = default;
	~FVsmGpuPageMarker() = default;

	// Owning exactly two device objects: a copy would give two owners of one pipeline / buffer, and the
	// second `Release` would destroy a handle the first one already freed.
	FVsmGpuPageMarker(const FVsmGpuPageMarker&) = delete;
	FVsmGpuPageMarker& operator=(const FVsmGpuPageMarker&) = delete;
	FVsmGpuPageMarker(FVsmGpuPageMarker&&) = delete;
	FVsmGpuPageMarker& operator=(FVsmGpuPageMarker&&) = delete;

	/// @brief `true` when `Initialize` completed and no `Release` has run since.
	[[nodiscard]] bool IsInitialized() const noexcept
	{
		return bInitialized;
	}

	/// @brief The config `Initialize` accepted (with `PixelStride` already clamped to `[1, 128]`).
	[[nodiscard]] const FVsmGpuPageMarkerConfig& GetConfig() const noexcept
	{
		return MarkerConfig;
	}

	/// @brief The live compute pipeline for the `R32_UInt` depth variant (`{}` before `Initialize`).
	[[nodiscard]] FRHIComputePipelineHandle GetPipeline() const noexcept
	{
		return Pipeline;
	}

	/// @brief The live compute pipeline for the `D32_SFloat` depth variant (`{}` before `Initialize`).
	///
	/// Two pipelines, ONE kernel body: the only difference between them is the sampler flavour, so the
	/// arithmetic cannot drift between the two carriers.
	[[nodiscard]] FRHIComputePipelineHandle GetPipelineFloatDepth() const noexcept
	{
		return PipelineFloatDepth;
	}

	/// @brief `true` when this instance can sample `Format` (i.e. the matching variant is live).
	[[nodiscard]] bool SupportsDepthFormat(ERHIFormat Format) const noexcept
	{
		return (Format == ERHIFormat::R32_UInt) ? Pipeline.IsValid()
			: ((Format == ERHIFormat::D32_SFloat) ? PipelineFloatDepth.IsValid() : false);
	}

private:
	FVsmGpuPageMarkerConfig   MarkerConfig{};
	FRHIComputePipelineHandle Pipeline{};
	FRHIComputePipelineHandle PipelineFloatDepth{};
	FRHIBufferHandle          UniformBuffer{};
	bool                      bInitialized = false;
};

} // namespace Maho