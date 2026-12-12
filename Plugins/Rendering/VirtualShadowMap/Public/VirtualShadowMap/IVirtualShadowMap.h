/// @file
/// @brief The INDEPENDENT virtual-shadow-map mechanism (`IVirtualShadowMapService`): S1's 16 384^2 page
///        address space and physical pool, S2's 17-level directional clipmap, S3's page marking (CPU
///        reference + a GLSL 450 compute pass) with UE's page-dilation border and the coarse pages, S4's
///        page HZB arithmetic as a CPU-only reference (no page cull: a page's real screen rectangle is a
///        caller input this service never receives, so it publishes neither a pyramid nor a cull count),
///        S5's `2x2 x 8x8` receiver mask with local point / spot light projection, S6's static / dynamic
///        page cache and S7's SMRT soft shadows — plus the read-only GPU resource queries a consumer
///        (`GPUDriven`) needs to sample the result.
///
/// Why this is a PLUGIN and not part of `Render`: the mechanism is a policy-free function of
/// (light, primary view, casters) to (a pool of shaded depth pages + a page table). It never names a
/// material, a mesh format or a project concept, so it installs in a headless CLI, runs its whole CPU half
/// with no device at all, and disappears from the process (with every consumer falling back to its own CSM
/// path) when `VirtualShadowMap.dll` is not loaded.
///
/// Two halves, one contract:
///   - **CPU** (`BuildClipmap` / `MarkPagesCPU` / `InvalidatePrimitive` and the value types in
///     `VsmTypes.h` / `VsmMath.h`) needs NO device and is 100% deterministic: the S1..S7
///     acceptance suite runs it twice and asserts `memcmp == 0`.
///   - **GPU** (`RecordPageMarking` / `RecordPhysicalPageRaster` / `RecordSmrtSampling`) records into the
///     CALLER's command list — never a `WaitIdle`, never a blocking upload. Every one of those passes
///     obeys the Wave 0 Set 0 slot table (`Uniform 0..3`, `SampledTexture 4..11`, `StorageBuffer 12..19`,
///     `StorageImage 20..23`).
///
/// The mechanism's texture contract is `R32_UInt` carrying `floatBitsToUint(ReverseZDepth)` for every
/// depth carrier it reads or writes (see `VsmShaders.h` for why one format has to serve both an
/// `imageAtomicMax` target and a `usampler2D` source).
///
/// @note This header is PURE MECHANISM and leaks no Vulkan / Win32 type: it names `Math` (`FVec3` / `FMat4`)
///       and the header-only `RHI.Interfaces` value handles (`FRHITextureHandle` / `FRHIBufferHandle` /
///       `IRHICommandList`), both of which are include-path-only targets. `VirtualShadowMap.dll` therefore
///       imports nothing but `MahoCore.dll + CRT + KERNEL32.dll`.
#pragma once

#include <VirtualShadowMap/VsmTypes.h>
#include <VirtualShadowMap/VsmMath.h>
#include <VirtualShadowMap/VsmShaders.h>

#include <RHI/IRHI.h>

#include <cstdint>
#include <span>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The GPU-pass descriptors
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One page-marking dispatch's inputs (S3).
struct FVsmPageMarkingDesc
{
	/// @brief The primary view's Reverse-Z depth as `R32_UInt` float bits (`Sampled` usage).
	FRHITextureHandle DepthTexture;

	/// @brief The primary view's inverse view-projection (clip -> world), the exact inverse of the matrix
	///        the depth was rendered with.
	FMat4 InvViewProj = FMat4::Identity();

	/// @brief The primary view's pixel extent.
	FRHIExtent2D ScreenExtent{ 0u, 0u };

	/// @brief Clears the page flags / receiver masks before marking (`true` = a fresh frame).
	bool bClearPageBuffers = true;
};

/// @brief One physical-page raster pass's inputs (S3 -> pool).
struct FVsmPageRasterDesc
{
	/// @brief The caster vertex buffer: a non-indexed triangle list of WORLD-space `vec3` positions.
	///
	/// A single shared caster buffer is enough because the pass re-draws it once per page with that page's
	/// own `WorldToPageClip` pushed: the geometry is page-independent, only the projection is not.
	FRHIBufferHandle CasterVertexBuffer;

	/// @brief Vertices in `CasterVertexBuffer` (three per triangle).
	std::uint32_t VertexCount = 0;

	/// @brief The pages to render; `nullptr` means "the pages this frame marked" (`GetRasterItems()`).
	const std::vector<FVsmPageRasterItem>* Pages = nullptr;

	/// @brief Initialise each page of `Pages` to the far plane before rasterising it (the per-page init draw).
	///
	/// It is NOT a whole-pool clear: every page this call rasterises starts at "nothing occludes anything",
	/// while every page the cache kept keeps its depth. That distinction is load-bearing — a wholesale clear
	/// destroys exactly the content the page cache exists to preserve, which made a frame's shadow depend on
	/// how many frames had been rendered before it (the frame-budget shadow flip). A host that really wants the
	/// pool reset (device reset, scene swap) calls `RecordPhysicalPoolClear` instead.
	bool bClearPool = true;
};

/// @brief One SMRT evaluation dispatch's inputs (S7).
///
/// The receiver NORMAL is a per-pixel G-buffer input (`NormalTexture`), never a uniform: a shadow ray that
/// marches along one fixed normal for the whole screen leaves every surface whose normal differs from it
/// self-shadowed or fully lit, and the cone's own surface lift (`Normal * footprint * 0.5`) then lifts the
/// ray off the WRONG plane. UE reads the same normal out of the G-buffer before it ever traces
/// (`VirtualShadowMapProjection*`, `GetScreenSpaceNormal`), and the light direction it marches along is
/// DERIVED from the geometry -- `normalize(LightPos - WorldPos)` for a local light
/// (`VirtualShadowMapProjectionSpot.ush`), the record's own light direction for a directional one -- so this
/// descriptor carries no per-dispatch direction for a local light at all.
struct FVsmSmrtSamplingDesc
{
	/// @brief The primary view's Reverse-Z depth as `R32_UInt` float bits (`Sampled` usage).
	FRHITextureHandle DepthTexture;

	/// @brief The primary view's per-pixel world normal (`sampler2D`, `R16G16B16A16_SFloat`:
	///        `xyz` = the unit world normal in `[-1, 1]`, `R8G8B8A8` encodings do NOT work here).
	///
	/// Producer for this engine: `IRenderKitService::GetNormalRoughnessTexture(0)` /
	/// `FGPUDrivenViewDesc::ThinNormalRoughnessTarget` (`KNormalRoughnessFormat`).
	FRHITextureHandle NormalTexture;

	/// @brief The output: `R32_SFloat`, `Storage | Sampled | TransferSrc`; one shadow factor per pixel.
	FRHITextureHandle OutputTexture;

	/// @brief The layout `OutputTexture` is in RIGHT NOW (`Undefined` on the first use).
	///
	/// The pass always LEAVES the output in `TransferSrc` (ready for a readback), so a caller that samples
	/// twice must declare `TransferSrc` on the second call. Making the entry state explicit is what keeps a
	/// `TransitionTexture` from asserting a layout the image is not in.
	ERHITextureState OutputCurrentState = ERHITextureState::Undefined;

	FMat4       InvViewProj = FMat4::Identity();
	FRHIExtent2D ScreenExtent{ 0u, 0u };

	/// @brief Which projection record to trace against (`0` = the first clipmap level).
	std::uint32_t ProjectionIndex = 0;

	/// @brief The direction from the receiver TOWARD the light (unit, world) -- used ONLY by a DIRECTIONAL
	///        projection (a clipmap level has no position to derive a direction from). A local light
	///        ignores it and marches along `normalize(LightParams.xyz - WorldPosition)` instead.
	FVec3 LightDirectionTowardLight = { 0.0f, 1.0f, 0.0f };

	/// @brief The receiver's pixel footprint in level-0 virtual texels (drives the S5 mip and the penumbra).
	float FootprintTexels = 2.0f;

	/// @brief The receiver's pixel footprint in WORLD units (drives the ray spread / penumbra width).
	float FootprintWorldRadius = 0.05f;

	/// @brief Cones per pixel (`4`): the penumbra resolution.
	std::uint32_t RayCount = 4;

	/// @brief Steps per cone (`8`).
	std::uint32_t NumSteps = 8;

	/// @brief The shadow ray's LENGTH — its far end — in world units: the DIRECTIONAL (clipmap) evaluation's
	///        cone length.
	///
	/// A LOCAL light ignores it: its ray ends at `DistToLight * VsmGetClampedRayDistanceScaleLocal(CosTheta)`
	/// — UE's per-ray cone clamp (`VirtualShadowMapProjectionSpot.ush:384, 278-287`), which is a function of
	/// the lamp's own angular size and of the ray's angle to the cone axis, and therefore of neither the
	/// screen nor a tuning constant.
	///
	/// @note The SMRT ladder is UE's `Pow2` -- the SQUARE, not `2^x` (`Common.ush:1130-1133`,
	///       `VirtualShadowMapSMRTTemplate.ush:55`) -- applied to a normalized time, so its interior sample
	///       times are in `(0, 1)` and the last one is `0`. A sample at `t` sits at `MaxRayLength * t`, which
	///       makes this length the cone's actual FAR END: the trace explores `[0, MaxRayLength]` and never
	///       beyond it. A length shorter than the nearest expected caster therefore stops every step in
	///       front of that caster and the trace answers "lit".
	///
	/// @note **It carries NO default on purpose.** This is a QUANTITY the trace's caller derives, never a
	///       setting of its own: UE computes it per receiver as
	///       `RayLength = SMRTRayLengthScale * DistanceFromViewOrigin`
	///       (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:224-229`,
	///       with the scale's default `1.5` at
	///       `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:499-506`).
	///       The `100.0f` that used to live here was a second, invented truth source for a length UE always
	///       derives from the pixel -- so it is deleted, and a caller that traces must state the number it
	///       computed (the SMRT kernel's own `MaxRayLength` parameter stays exactly where it was: that
	///       parameter is the computed quantity, this field is its transport).
	float MaxRayLength;

	/// @brief The normalized Reverse-Z bias applied to every compare.
	float DepthBias = 1.0e-4f;

	/// @brief The `±ExtrapolateSlope` ceiling of the SMRT depth-history slope.
	float ExtrapolateSlope = 1.0f;
};

/// @brief The S5 local-light mip query (the CPU reference of `GetMipLevelLocalFromReceiver`).
struct FVsmLocalMipInput
{
	FVec3 LightPosition = { 0.0f, 0.0f, 0.0f };
	FVec3 WorldPosition = { 0.0f, 0.0f, 0.0f };

	/// @brief The light's reach in metres (the perspective face's far plane scale).
	float LightRadius = 10.0f;

	/// @brief The receiver's primary-view Reverse-Z depth in `[0, 1]`.
	float SceneDepth = 1.0f;

	/// @brief The primary view's near plane and half-FOV tangent and viewport height.
	float ViewNear = 0.1f;
	float TanHalfFov = 0.7f;
	float ViewportHeight = 1080.0f;

	/// @brief The projection record's own `ShadowViewToClip`
	///        (`FVsmLightProjectionGpu::ShadowViewToClip`), i.e. UE's
	///        `ProjectionData.ShadowViewToClipMatrix`.
	///
	/// The footprint is `mul(float4(RadiusWorld, 0, ShadowUVz.w, 1), ShadowViewToClipMatrix)`, so the
	/// projection's REAL scale must come from the record -- a hand-rolled "clip units per view unit is
	/// `1 / z`" shortcut is exactly what this field replaces.
	FMat4 ShadowViewToClip = FMat4::Identity();

	/// @brief The receiver's SHADOW clip `w` (`ShadowUVz.w`): for a perspective cube face / spot this is the
	///        view-space depth along the face axis, i.e. `dot(WorldPosition - LightPosition, FaceAxis)`.
	float ShadowClipW = 1.0f;

	/// @brief The S5 gate: with no receiver mask the answer is mip 0, unconditionally.
	bool bUseReceiverMask = true;

	float ResolutionLodBias = 0.0f;
	float GlobalResolutionLodBias = 0.0f;
};

/// @brief The S5 local-light mip answer.
struct FVsmLocalMipResult
{
	/// @brief The receiver's pixel size projected into level-0 shadow texels.
	float FootprintTexels = 0.0f;

	/// @brief The mip `VsmGetMipLevelLocalFromReceiver` selected.
	std::uint32_t MipLevel = 0;

	/// @brief `true` when the answer came from the receiver-mask path (i.e. mips were allowed at all).
	bool bUsedReceiverMask = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1b) The M4 GPU page pipeline's descriptors (APPENDED — flattened mirrors, see the note below)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The three passes of the GPU page chain (`docs/MAHO_M4_VSM_GPU_PIPELINE_EXECUTION_PLAN.md` §1.2 and
// §0: marking -> allocation -> work items -> page raster) are implemented by classes that live in
// `Private/` (`FVsmGpuPageMarker`, `FVsmGpuPageAllocator`, `FVsmGpuPageWorkItems`), so this PUBLIC header
// may not include their headers. Each descriptor below is therefore a FLATTENED copy of that pass's own
// descriptor — field for field, in the same order — typed ONLY with `IRHI`'s value handles and `Math`'s
// matrices / vectors. Nothing is embedded and no new type is introduced, so this header stays a pure
// mechanism header with no private dependency.
//
// The private descriptor remains the AUTHORITY for each field's meaning and for the refusal rules
// (`Initialize` / `Record` validate them there); a field changed in one place must be mirrored in the
// other in the same edit, because these three structs are the only copy a service CONSUMER can see.

/// @brief One GPU page-MARKING dispatch's inputs and output (M4-A; the flattened
///        `FVsmGpuPageMarkerDesc`).
///
/// This is the pass whose SAMPLING DOMAIN is the point: it walks the primary view's `PixelStride`
/// pixel grid (`r.Shadow.Virtual.PageMarkingPixelStrideX/Y`, default `2`), reprojects every sample from
/// the depth buffer, picks each light's level from the light's own geometry and writes one request-flag
/// word per page (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:444-473,
/// 492, 596-667`). It never writes the page TABLE and never allocates a physical page: that is
/// `RecordGpuPageAllocation`'s job, and a second writer of virtual -> physical is how a page silently
/// aliases another page's depth.
struct FVsmGpuPageMarkingPassDesc
{
	/// @brief INPUT: the primary view's Reverse-Z depth, `R32_UInt` holding `floatBitsToUint(depth)` OR the
	///        engine's own `D32_SFloat`, `Sampled` usage, row 0 = top. It must be in
	///        `ERHITextureState::ShaderRead` when the pass records — the render graph declares that read
	///        (`IRDGPassBuilder::ReadTexture`).
	FRHITextureHandle DepthTexture{};

	/// @brief INPUT: the LIVE format of `DepthTexture` (`IRenderKitService::GetSceneDepthFormat()`).
	///
	/// M4-A compiles BOTH sampling variants (`uniform usampler2D` for `R32_UInt` float bits, `uniform
	/// sampler2D` for `D32_SFloat`) and picks one from this field, because the descriptor's sampler type must
	/// match the image's format — the one thing a `D32_SFloat` depth attachment cannot be talked out of. Any
	/// other format is refused by the pass with a message instead of a mismatched descriptor.
	ERHIFormat DepthFormat = ERHIFormat::R32_UInt;

	/// @brief INPUT: the projection table the service already uploads (`FVsmLightProjectionGpu`, `176 B`
	///        per record).
	FRHIBufferHandle ProjectionBuffer{};

	/// @brief INPUT: the primary view's clip -> world matrix for THIS frame, in Vulkan's NDC convention
	///        (y DOWN, `z` in `[0, 1]`, Reverse-Z). The pixel -> world map; never inverted here.
	FMat4 InvViewProj{};

	/// @brief INPUT: the primary view's view -> clip matrix, from the SAME frame and in the SAME
	///        convention as `InvViewProj` — they are the two halves of ONE camera.
	///
	/// The kernel reads two pieces of it and no more: the `(0,0)` / `(1,1)` diagonal, which turns a pixel
	/// COUNT into the screen fraction UE calls `RadiusScreen`, and the depth column, which turns the
	/// receiver's device depth into its `clip.w` (`DepthScale`)
	/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:33-55`). That pair
	/// is what makes the local-light footprint a world radius instead of a tuned constant.
	FMat4 ViewToClip{};

	/// @brief INPUT: `xy` = the primary view's extent in pixels, `zw` = its reciprocal — UE's
	///        `View.ViewSizeAndInvSize` (`VirtualShadowMapProjectionCommon.ush:42`).
	FVec4 ViewSizeAndInvSize{};

	/// @brief INPUT: `xy` = the primary view's extent in pixels, `zw` = `(1/width, 1/height)`; the
	///        pixel-centre mapping `(pixel + 0.5) * zw`.
	FVec4 ScreenParams{};

	/// @brief The primary view's world-space origin (carried as part of the frame's view description;
	///        the kernel derives every world position from `SvPosition`, never from an eye point —
	///        `VirtualShadowMapPageMarking.usf:403-422`).
	FVec3 CameraOrigin{};

	/// @brief OUTPUT: one `uint` per page-table entry, the same shape as the page table (`R32_UInt`,
	///        `PageTableEntries` long). The CALLER clears it, and the coarse pages are written BEFORE this
	///        pass: both write plain stores, so the pixel page must be able to overwrite a coarse page
	///        (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2076-2081`).
	FRHIBufferHandle RequestFlags{};
};

/// @brief One GPU page-ALLOCATION pass's buffers (M4-B; the flattened `FVsmGpuPageAllocatorDesc`).
///
/// The pass rebuilds the page table ON THE GPU from THIS frame's request flags, through UE's four-list
/// LRU allocator (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:29-105,
/// 616-735`; `VirtualShadowMapArray.cpp:2339-2433`), and publishes the frame's "pages to raster" as a 1D
/// list so no host readback is needed. Every handle may be left invalid to let the implementation use the
/// buffer it created at `Initialize`; `PageTable` and `PageTablePrev` are supplied as a PAIR or not at all
/// (the head-of-frame clear would otherwise destroy the cross-frame witness).
struct FVsmGpuPageAllocationPassDesc
{
	/// @brief INPUT: M4-A's request flags for THIS frame. This stage never writes or clears it.
	FRHIBufferHandle RequestFlags{};

	/// @brief OUTPUT: the page table, rebuilt in place (cleared, then written with the existing 32-bit
	///        encoding — `[0:9] x`, `[10:19] y`, `[20:25] LODOffset`, `[30] valid-for-rendering`,
	///        `[31] any-mip-valid`).
	FRHIBufferHandle PageTable{};

	/// @brief INPUT: the PREVIOUS frame's page table, for the cross-frame cache match (a page still
	///        requested this frame keeps its physical page).
	FRHIBufferHandle PageTablePrev{};

	/// @brief `4 * (MaxPhysicalPages + 1)` `int32`: LRU / AVAILABLE / EMPTY / REQUESTED, the counter being
	///        the LAST element of each list.
	FRHIBufferHandle PageLists{};

	/// @brief `MaxPhysicalPages * 24 B`: `Flags, LastFrame, VSMId, Mip, PageAddr.xy` — the only cross-frame
	///        page state (`...PageAccessCommon.ush:59-67`).
	FRHIBufferHandle PageMeta{};

	/// @brief OUTPUT: one packed word per page to raster this frame, `(VsmId, Mip, PageX, PageY)` in the
	///        bit fields of `VsmPageRasterPacking.h` (`VsmEncodePageToRaster`).
	FRHIBufferHandle PagesToRaster{};

	/// @brief OUTPUT: one `uint` — the pages-to-raster cursor (`[0]`).
	FRHIBufferHandle RasterCount{};

	/// @brief The frame number the metadata's `LastRequestedSceneFrameNumber` is stamped with.
	std::uint32_t FrameIndex = 0;
};

/// @brief One page -> work-item build pass's buffers (M4-C; the flattened
///        `FVsmGpuPageWorkItemDesc`).
///
/// One page is `4 x 4 = 16` thread groups of `16 x 16` threads (every thread owns a `2 x 2` texel block),
/// which is what the GPU itself accumulates into `DispatchArgs` (`args[0] += 16` per page,
/// `...PhysicalPageManagement.usf:749-779`). `PageClip` and `DrawCommands` turn the same page slot into the
/// instanced page raster's per-page projection and command (`FirstInstance = pageSlot`), so the page list
/// stays GPU-resident.
struct FVsmGpuPageWorkItemPassDesc
{
	/// @brief INPUT: M4-B's compact list, one `VsmEncodePageToRaster` word per page.
	FRHIBufferHandle PagesToRaster{};

	/// @brief INPUT: M4-B's page count, one `uint` (`[0]` = pages to raster this frame).
	FRHIBufferHandle RasterCount{};

	/// @brief INPUT: the projection SSBO, indexed by the decoded word's `VsmId`.
	FRHIBufferHandle ProjectionBuffer{};

	/// @brief OUTPUT: one `FRHIDispatchIndirectCommand` (`12 B`, 3 dwords). The group count is accumulated
	///        on the GPU and is never read back on the host.
	FRHIBufferHandle DispatchArgs{};

	/// @brief OUTPUT: `MaxPages x mat4` — `VsmMakePageClipFromUvForMip(PageX, PageY, Mip) *
	///        WorldToShadowUV` per page slot, read by the raster vertex stage as
	///        `PageClip[gl_InstanceIndex]`.
	FRHIBufferHandle PageClip{};

	/// @brief OUTPUT: `MaxPages x FRHIDrawIndexedIndirectCommand` (`20 B` each), `FirstInstance = pageSlot`,
	///        `InstanceCount = 1`.
	FRHIBufferHandle DrawCommands{};

	/// @brief INPUT, RESERVED (O6): `MaxPages x 16 B` page caster ranges. Leaving it invalid is legal — the
	///        implementation then binds its own zeroed default, i.e. a legal zero-work indirect draw;
	///        when O6 lands it fills the same buffer and nothing in the command structure changes.
	FRHIBufferHandle CasterRangePerPage{};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The virtual-shadow-map service (implemented by the anonymous `VirtualShadowMap.dll` plugin).
///
/// Lifetime contract: `Initialize` is idempotent-safe (a second call while initialized is refused), and
/// every method other than the accessors answers `false` / `{}` when the service is not initialized —
/// a host that never calls `Initialize` still gets a well-defined "no shadow" answer instead of a crash.
class IVirtualShadowMapService
{
public:
	virtual ~IVirtualShadowMapService() = default;

	// ── Lifetime and configuration ───────────────────────────────────────────────────────────────

	/// @brief Creates the CPU mirrors, the physical pool texture, the four SSBOs and the three pipelines.
	///
	/// A CPU-ONLY host may never call this: `BuildClipmap` / `MarkPagesCPU` and all of `VsmMath.h` work
	/// with no device at all, which is what keeps the whole S1..S7 mathematics gradeable in a cook / CLI
	/// process.
	[[nodiscard]] virtual bool Initialize(const FVsmConfig& Config) = 0;

	/// @brief Idempotent teardown: destroys the pool, the buffers and the pipelines.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief `true` when the GPU half really exists (a device + renderer were present at `Initialize`).
	[[nodiscard]] virtual bool IsGpuInitialized() const noexcept = 0;

	[[nodiscard]] virtual FVsmConfig GetConfig() const noexcept = 0;

	/// @brief A consistent snapshot of every counter (never a reference into the live object).
	[[nodiscard]] virtual FVsmStats GetStats() const noexcept = 0;

	// ── S2: the directional clipmap ──────────────────────────────────────────────────────────────

	/// @brief (Re)builds the directional light's 17-level clipmap and its projection records.
	///
	/// The clipmap is rebuilt from the light direction and the view origin ONLY; the previous frame's page
	/// origins are the scroll baseline, so the reuse fraction the S6 gate measures is real.
	[[nodiscard]] virtual bool SetDirectionalLight(const FVsmDirectionalLightDesc& Desc) = 0;

	/// @brief Removes the directional light (its projection records are dropped).
	virtual void ClearDirectionalLight() = 0;

	/// @brief The current clipmap (`IsValid()` is `false` before the first `SetDirectionalLight`).
	[[nodiscard]] virtual const FVsmDirectionalClipmap& GetClipmap() const noexcept = 0;

	/// @brief The per-level scroll records of the most recent `SetDirectionalLight`.
	[[nodiscard]] virtual const std::vector<FVsmClipmapScroll>& GetClipmapScrolls() const noexcept = 0;

	/// @brief The clipmap level index (`0 .. GetClipmap().GetLevelCount()-1`) a distance selects.
	[[nodiscard]] virtual std::uint32_t GetClipmapLevelIndexForDistance(float Distance) const noexcept = 0;

	/// @brief The world radius of the first clipmap level, in metres (what the level ladder is based on).
	[[nodiscard]] virtual float GetNearLevelRadius() const noexcept = 0;

	// ── S5: the local lights ────────────────────────────────────────────────────────────────────

	/// @brief (Re)builds the local lights' projection records (a point light contributes 6, a spot 1).
	[[nodiscard]] virtual bool SetLocalLights(std::span<const FVsmLocalLightDesc> Lights) = 0;

	/// @brief The S5 mip selection for a local light receiver (the CPU reference of the GLSL rule).
	[[nodiscard]] virtual FVsmLocalMipResult GetMipLevelLocalFromReceiver(
		const FVsmLocalMipInput& Input) const noexcept = 0;

	// ── The projection table (shared by every pass and by the consumer) ─────────────────────────

	/// @brief Every projection record, in the order the GPU sees it (`GetProjectionCount()` entries).
	[[nodiscard]] virtual std::uint32_t GetProjectionCount() const noexcept = 0;

	[[nodiscard]] virtual const std::vector<FVsmLightProjectionGpu>& GetProjectionRecords() const noexcept = 0;

	// ── S3 (+ the S4 mathematics, which the Sandbox grades in `VsmMath.h`) ──────────────────────

	/// @brief Marks every page the receiver samples touch (the deterministic CPU reference of the kernel).
	///
	/// The mark list is produced in TWO passes, in UE's mandatory order
	/// (`VirtualShadowMapArray.cpp:2076-2081`, "Mark coarse pages ... Must do this *first*": the coarse pages
	/// are written before the per-pixel pages because the per-pixel pass must be able to overwrite them):
	///   1. `VsmMarkCoarsePages` -- the directional light's mip-0 pages on its `KVsmCoarseFirstLevel ..
	///      KVsmCoarseLastLevel` clip levels (plus the always-coarse last level), and the mip-7 `(0, 0)`
	///      page of every local-light projection;
	///   2. the per-receiver pixel pages, with UE's page-dilation border.
	///
	/// Marks are produced in a STABLE order (`FVsmPageMark::GetSortKey`) and duplicate pages are merged with
	/// their receiver masks OR-ed, so two calls on the same samples are byte-identical.
	///
	/// @note There is no HZB parameter, and no `SetHzbPyramid`: a page can only be culled if its real SCREEN
	///       rectangle is known, which needs the primary view's view-projection
	///       (`VirtualShadowMapPageOverlap.ush:214-253` evaluates the page's 4x4 HZB block against exactly
	///       that rectangle) and this entry point does not take one; the pre-remediation "cull every page
	///       against the WHOLE screen" test was not a cull, it muted pages whose receiver had already been
	///       marked. `FVsmStats` therefore carries no cull counter. The S4 mathematics in `VsmMath.h`
	///       stays (the Sandbox grades it as pure arithmetic), but it has no production producer and no
	///       production consumer, so the service publishes nothing for it.
	[[nodiscard]] virtual bool MarkPagesCPU(std::span<const FVsmReceiverSample> Samples,
		std::vector<FVsmPageMark>& OutMarked) = 0;

	/// @brief Uploads the marks into the CPU page-table / flag / mask mirrors AND the GPU buffers.
	///
	/// Allocates physical pool slots for the pages that are new or invalidated, fills `PageTable`,
	/// `PageFlags`, `ReceiverMasks` and the raster item list, and returns how many pages must be RENDERED
	/// this frame (the S6 observable). Pages the static cache answers are not in the count.
	[[nodiscard]] virtual std::uint32_t UploadMarks(const std::vector<FVsmPageMark>& Marks) = 0;

	/// @brief The raster list of the most recent `UploadMarks` (one item per page to draw).
	[[nodiscard]] virtual const std::vector<FVsmPageRasterItem>& GetRasterItems() const noexcept = 0;

	// ── S6: the page cache ──────────────────────────────────────────────────────────────────────

	/// @brief `InvalidatePrimitive(Bounds, ReasonType)`: only the pages the AABB really intersects.
	///
	/// The intersection is exact: the AABB's eight corners are projected into every configured projection
	/// and the resulting page rectangle is taken, so a primitive that moves 10 cm invalidates the handful of
	/// pages it touches instead of the whole map.
	///
	/// @return How many pages were invalidated.
	virtual std::uint32_t InvalidatePrimitive(const FVsmPrimitiveBounds& Bounds,
		EVsmInvalidationReasonType Reason) = 0;

	[[nodiscard]] virtual FVsmPageCacheStats GetPageCacheStats() const noexcept = 0;

	[[nodiscard]] virtual std::uint32_t GetResidentPageCount() const noexcept = 0;

	// ── The GPU half ───────────────────────────────────────────────────────────────────────────

	/// @brief Records the S3 page-marking dispatch into `List` (non-blocking, no `WaitIdle`).
	[[nodiscard]] virtual bool RecordPageMarking(IRHI& Rhi, IRHICommandList& List,
		const FVsmPageMarkingDesc& Desc) = 0;

	/// @brief Records the physical-pool clear dispatch (the far plane into every texel).
	[[nodiscard]] virtual bool RecordPhysicalPoolClear(IRHI& Rhi, IRHICommandList& List) = 0;

	/// @brief Records the S3 page raster: one viewport per page, one draw of the caster list per page.
	[[nodiscard]] virtual bool RecordPhysicalPageRaster(IRHI& Rhi, IRHICommandList& List,
		const FVsmPageRasterDesc& Desc) = 0;

	/// @brief Records the S7 SMRT evaluation dispatch (one shadow factor per receiver pixel).
	[[nodiscard]] virtual bool RecordSmrtSampling(IRHI& Rhi, IRHICommandList& List,
		const FVsmSmrtSamplingDesc& Desc) = 0;

	/// @brief Records a readback of the WHOLE physical pool into a `TransferDst` buffer.
	///
	/// The pool is a storage image, so reading it back means a `CopyTextureToBuffer` inside a frame — and the
	/// service is the only owner that knows which layout the pool is currently in. Routing the copy through
	/// here is what keeps `TransitionTexture` honest; a caller that transitioned the pool itself would leave
	/// the service's own state cursor stale and the NEXT pass would assert a wrong old layout.
	[[nodiscard]] virtual bool RecordPhysicalPoolReadback(IRHI& Rhi, IRHICommandList& List,
		FRHIBufferHandle DestinationBuffer) = 0;

	// ── Read-only GPU resource queries ────────────────────────────────────────────────────────

	/// @brief The physical pool: `R32_UInt`, `Storage | Sampled | TransferSrc`, square.
	[[nodiscard]] virtual FRHITextureHandle GetPhysicalPoolTexture() const noexcept = 0;

	/// @brief The pool's texel edge (`PoolDimPages * KVsmPageSize`, e.g. `2048` for `256` pages).
	[[nodiscard]] virtual std::uint32_t GetPhysicalPoolDimTexels() const noexcept = 0;

	/// @brief The pool grid's page edge (`ceil(sqrt(PhysicalPoolPages))`).
	[[nodiscard]] virtual std::uint32_t GetPhysicalPoolDimPages() const noexcept = 0;

	/// @brief The page table SSBO (`uint32` per virtual page per mip; bind it at Set 0 slot 7 for the
	///        consumer snippet, whose page-table declaration lives at `binding = 19`).
	[[nodiscard]] virtual FRHIBufferHandle GetPageTableBuffer() const noexcept = 0;

	/// @brief The page-request-flag SSBO (one `uint32` per page-table entry).
	[[nodiscard]] virtual FRHIBufferHandle GetPageFlagsBuffer() const noexcept = 0;

	/// @brief The receiver-mask SSBO (`4 x uint32` per page-table entry).
	[[nodiscard]] virtual FRHIBufferHandle GetReceiverMaskBuffer() const noexcept = 0;

	/// @brief The light projection SSBO (`FVsmLightProjectionGpu` records).
	[[nodiscard]] virtual FRHIBufferHandle GetProjectionBuffer() const noexcept = 0;

	/// @brief Entries in the page table (`KVsmMaxVsmCountDefault * KVsmPageTableEntriesPerVsm`, or fewer
	///        when `MaxLocalLights` is configured down).
	[[nodiscard]] virtual std::uint32_t GetPageTableEntryCount() const noexcept = 0;

	/// @brief The page-table mirror the GPU buffer was uploaded from (assertable, `memcmp`-able).
	[[nodiscard]] virtual const std::vector<std::uint32_t>& GetPageTableMirror() const noexcept = 0;

	/// @brief The page-flag mirror.
	[[nodiscard]] virtual const std::vector<std::uint32_t>& GetPageFlagsMirror() const noexcept = 0;

	/// @brief The receiver-mask mirror (one `FVsmReceiverMask` per page-table entry).
	[[nodiscard]] virtual const std::vector<FVsmReceiverMask>& GetReceiverMaskMirror() const noexcept = 0;

	/// @brief The physical pool's CPU mirror (`dim * dim` texels, `floatBitsToUint` Reverse-Z depth).
	///
	/// Filled by `GetPhysicalPoolMirrorCopy` on demand (a readback is the caller's job: this accessor only
	/// hands back the last mirror the service wrote, which for a GPU host is empty).
	[[nodiscard]] virtual const std::vector<std::uint32_t>& GetPhysicalPoolMirror() const noexcept = 0;

	// ── Gap #4 / 4.1: the REAL-MESH page raster (APPENDED) ────────────────────────────────────
	//
	// Appended at the very END of the interface on purpose: inserting a virtual anywhere above would shift
	// the vtable slot of every method declared after it, and every already-built consumer would dispatch
	// into the wrong body. `RecordPhysicalPageRaster` above is UNTOUCHED and keeps its exact contract --
	// the analytic single-stream path every Wave-2A test grades -- so the two entry points coexist and a
	// host picks whichever its geometry allows.

	/// @brief Records the S3 page raster from REAL indexed meshes (zero geometry duplication).
	///
	/// Where `RecordPhysicalPageRaster` re-draws ONE caller-packed world-space triangle stream once per
	/// page, this entry point draws the caller's OWN resident meshes: each `FVsmMeshCasterDraw` names an
	/// already-uploaded position stream + index buffer and its `LocalToWorld`, so the pool receives the
	/// real triangles of a real level (walls, roofs, beams, machines) at no extra VRAM and with no vertex
	/// copy anywhere.
	///
	/// The mechanism owns ALL of the per-frame cost control, so a caller can hand it a whole level:
	///   - every caster's `WorldBoundsMin..WorldBoundsMax` is tested against each projection's coverage
	///     sphere first (a clipmap level's own world span, or a local light's radius), so a caster is
	///     only ever considered by the 1..3 projections that can really see it;
	///   - the surviving `(caster, projection)` pairs get ONE conservatively projected page rectangle
	///     (the eight AABB corners through `WorldToShadowUv`), and a page then only walks the casters
	///     whose rectangle covers it -- never the whole list;
	///   - `MaxPagesPerFrame` / `MaxDrawsPerPage` / `MaxCasters` are hard budgets, so one frame's cost is
	///     bounded no matter what the scene contains (`GetMeshRasterStats` reports which budget ran out).
	///
	/// A caster is skipped (not mis-drawn) when it is not drawable, when its index range is degenerate, or
	/// when `Desc.VertexStrideBytes` is not the engine's `Float3` contract.
	///
	/// @return `false` when the GPU half is absent / a caster-list or page-list invariant is violated;
	///         `true` for "recorded" -- including the legal "no page needed a redraw" frame.
	[[nodiscard]] virtual bool RecordMeshPhysicalPageRaster(IRHI& Rhi, IRHICommandList& List,
		const FVsmMeshPageRasterDesc& Desc) = 0;

	/// @brief What the most recent `RecordMeshPhysicalPageRaster` really did (a value snapshot).
	[[nodiscard]] virtual FVsmMeshRasterStats GetMeshRasterStats() const noexcept = 0;

	// ── M4: the GPU page pipeline (APPENDED) ──────────────────────────────────────────────────
	//
	// Appended after `GetMeshRasterStats` for the same reason as the Gap #4 block above: a virtual inserted
	// anywhere earlier would shift the vtable slot of every method declared after it, and every already
	// built consumer would dispatch into the wrong body.
	//
	// **PASS ORDER IS A HARD CORRECTNESS CONSTRAINT, NOT A PREFERENCE:**
	//
	// ```
	// DepthPrepass -> GpuPageMarking -> GpuPageAllocation -> GpuPageWorkItems -> PhysicalPageRaster -> Draw
	// ```
	//
	// Every arrow is a data dependence with a UE line behind it:
	//   - `DepthPrepass -> GpuPageMarking`: the marker samples the primary view's depth and reprojects every
	//     sample, so it must read THIS frame's `SceneDepth`
	//     (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:444-473, 492`).
	//   - coarse pages BEFORE pixel pages: both are plain stores, and the pixel page must be able to
	//     overwrite a coarse page that lands on the same address
	//     (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2076-2081`).
	//   - `GpuPageMarking -> GpuPageAllocation`: the allocator consumes THIS frame's request flags. A
	//     one-frame lag is precisely "marked but never mapped", which reads as the hard-edged square of
	//     missing shadow (`VirtualShadowMapArray.cpp:2339-2392`).
	//   - `GpuPageAllocation -> GpuPageWorkItems`: the build pass reads `PagesToRaster` and `RasterCount`,
	//     both produced by the allocator in the same frame; it writes neither.
	//   - `GpuPageWorkItems -> PhysicalPageRaster`: the raster consumes `DispatchArgs` / `PageClip` /
	//     `DrawCommands`, which the build pass produces.
	//   - `PhysicalPageRaster -> Draw`: shading samples the page table the allocation wrote, so a page must
	//     have been rasterised before it is sampled.
	//
	// All three passes are RECORDED, never submitted: they take the caller's command list, so the render
	// graph owns submission, barriers and the frame's ordering (no `WaitIdle`, no readback, R16).

	/// @brief Records the M4-A per-pixel page-marking dispatch (writes `Desc.RequestFlags`).
	///
	/// Must be recorded after the depth prepass and after the CPU coarse pages of this frame (see the order
	/// contract above).
	///
	/// @return `false` when the GPU half is absent or the desc is refused — a non-view extent, an invalid
	///         handle, or an unfilled `InvViewProj` / `ViewToClip` / `ViewSizeAndInvSize` (without them
	///         there is no UE-legal `RadiusWorld`, and this pass has no approximation to fall back on).
	[[nodiscard]] virtual bool RecordGpuPageMarking(IRHI& Rhi, IRHICommandList& List,
		const FVsmGpuPageMarkingPassDesc& Desc) = 0;

	/// @brief Records the M4-B GPU four-list page allocation: rebuilds the page table and emits
	///        `Desc.PagesToRaster` + `Desc.RasterCount`.
	///
	/// @return `false` when the GPU half is absent, `RequestFlags` is invalid, or the resolved
	///         `PageTable` / `PageTablePrev` are one buffer (the head-of-frame clear would destroy the
	///         cross-frame witness). A pool that runs dry is NOT a failure: it is UE's legal "some requested
	///         pages got no physical backing this frame" state.
	[[nodiscard]] virtual bool RecordGpuPageAllocation(IRHI& Rhi, IRHICommandList& List,
		const FVsmGpuPageAllocationPassDesc& Desc) = 0;

	/// @brief Records the M4-C page -> work-item build: emits `DispatchArgs`, `PageClip`, `DrawCommands`.
	///
	/// @return `false` when the GPU half is absent or a required buffer handle is missing.
	[[nodiscard]] virtual bool RecordGpuPageWorkItems(IRHI& Rhi, IRHICommandList& List,
		const FVsmGpuPageWorkItemPassDesc& Desc) = 0;

	/// @brief M4-A's output: the GPU page-request-flag table, one `uint` per page-table entry (the same
	///        shape and ordering as `GetPageTableBuffer()`).
	///
	/// Published for two consumers that must NOT reach into the private pass: GPUDriven, which samples it to
	/// answer "did any receiver request this page" without a host round trip, and the host's own diagnostics
	/// (a page requested but never mapped is the signature of a broken chain).
	[[nodiscard]] virtual FRHIBufferHandle GetGpuPageRequestFlagsBuffer() const noexcept = 0;

	/// @brief M4-B's output: this frame's pages to raster, one packed
	///        `VsmEncodePageToRaster` word per entry (`VsmPageRasterPacking.h` is that word's ABI).
	[[nodiscard]] virtual FRHIBufferHandle GetGpuPageRasterListBuffer() const noexcept = 0;

	/// @brief M4-C's output: one `FRHIDispatchIndirectCommand` (`12 B`) whose `GroupCountX` the GPU
	///        accumulated (`16` groups per page) — the dispatch size of the per-tile consuming kernels.
	[[nodiscard]] virtual FRHIBufferHandle GetGpuPageIndirectArgsBuffer() const noexcept = 0;

	/// @brief `true` when a pass exists that CONSUMES this chain's own page list
	///        (`GetGpuPageRasterListBuffer()` / `GetGpuPageIndirectArgsBuffer()`) to rasterise the pages.
	///
	/// It is the ONE condition a host must read before letting the GPU chain own a frame's page table, and
	/// the reason it is a query rather than a constant: the chain's page list is only produced by the
	/// allocator, so a host that arms the chain while nothing consumes that list hands the page raster an
	/// EMPTY page set — the pool is then cleared and no page is redrawn, i.e. the frame carries no shadow at
	/// all. Arming is therefore legal only when this answers `true`.
	///
	/// TODAY it answers `false`, and the missing half is concrete: the per-caster mesh raster
	/// (`RecordMeshPhysicalPageRaster`) walks a page list the HOST can name, because every caster is its own
	/// GPU-resident vertex/index buffer with its own `LocalToWorld`; a page list that only exists on the
	/// device cannot be turned into those per-(page, caster) draws without a GPU-side per-page culling pass
	/// that writes them. `docs/ue_distill/vsm_o6_page_draw_commands.md` states exactly what that pass must
	/// produce. When it lands this method answers `true` and every host gate that reads it arms the chain with
	/// no edit at the call site.
	[[nodiscard]] virtual bool IsGpuPageRasterAvailable() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the virtual-shadow-map service (`nullptr` when not installed).
[[nodiscard]] inline IVirtualShadowMapService* GetVirtualShadowMap() noexcept
{
	return GetService<IVirtualShadowMapService>();
}

} // namespace Maho
