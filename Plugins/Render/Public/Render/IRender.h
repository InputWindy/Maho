/// @file
/// @brief Flat RDG render facade (`IRDGPassBuilder` / `IRDGBuilder` / `IRenderFeature` / `IRenderService`)
///        built directly on the HOST's single flat `FTaskSystem` — no nested task graph, no private
///        worker pool, no direct third-party dependency for feature plugins.
///
/// This header is PURE MECHANISM. It knows:
///   - the flat frame graph (passes, transient textures, barriers derived from declarations);
///   - **named persistent render targets** — a name -> per-ring-slot texture registry the OWNER drives
///     (`CreateOrResizeRenderTarget` / `ImportRenderTarget`), so the engine preset has no idea what
///     "SceneColor", "GameCompositeColor" or "EditorCanvasColor" mean (or that they exist at all);
///   - the multi-stream geometry pool, the extensible `IVertexFactory` registry, the PSO cache and the
///     GLSL -> SPIR-V bridge.
/// It knows NOTHING about assets, concrete meshes, concrete vertex layouts, a viewport / composite
/// topology or a clear colour: every one of those is a project-side concern
/// (`Projects/DefaultGame/Plugins/RenderKit`).
///
/// @note A feature plugin declares RDG resource reads/writes; the RDG builder converts each one into a
///       `TRead`/`TWrite` claim on the underlying resource, so the host's memory access ledger derives
///       the exact per-pass ordering and every pass records its own command list in parallel.
/// @note The RDG ALSO derives every image barrier from those same declarations: a feature states the
///       state it wants (e.g. `ColorAttachment`) instead of hand-recording
///       `IRHICommandList::TransitionTexture` calls, which is what makes multi-core pass recording free
///       of state races — the exact `OldState -> NewState` list is fixed in the SERIAL setup phase.
#pragma once

#include <Core/Base/UniqueFunction.h>
#include <Core/Task/TaskSystem.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <Render/VertexFactory.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief Sentinel `MeshId` returned by `IRenderService::UploadMeshGeometry` when the upload failed.
///
/// A failed upload MUST NOT return `0`: a project-side built-in table may own slot `0`, so "0 means
/// failure" would silently hand out that first mesh to every caller whose upload broke.
inline constexpr std::uint32_t KInvalidMeshId = 0xFFFFFFFFu;

/// @brief Which shader stage a GLSL string compiles as.
///
/// Declared HERE (not in the private `ShaderCompiler.h`) because a consumer has to name it: the
/// `IRenderService` bridge and the renderer's own compute path both take a stage. It is a plain enum —
/// no shaderc type leaks through it, and the public header stays third-party free.
enum class EShaderStageType : std::uint8_t
{
	Vertex   = 0,
	Fragment = 1,
	Compute  = 2,
};

/// @brief Human-readable stage name (`"Vertex"` / `"Fragment"` / `"Compute"`).
[[nodiscard]] constexpr const char* ToString(EShaderStageType Stage) noexcept
{
	switch (Stage)
	{
	case EShaderStageType::Vertex:   return "Vertex";
	case EShaderStageType::Fragment: return "Fragment";
	case EShaderStageType::Compute:  return "Compute";
	}
	return "Unknown";
}

/// @brief One RDG pass's REAL GPU duration, as measured by `VkQueryPool(TIMESTAMP)`.
///
/// The pair of queries is written by `RDGBuilder` around the pass's command list (start before the
/// derived barriers, end after the pass body), and the duration is computed one ring cycle later from
/// the ticks `IRHI::ReadFrameTimestamps` copied out AFTER the slot fence was waited. Nothing here is a
/// CPU-side estimate: `DurationMs` is the interval the GPU itself spent executing that pass's commands.
struct FRDGPassGpuTiming
{
	/// @brief The pass name as it was submitted (`"MeshFeature.DrawMeshes"`, ...).
	std::string PassName;

	/// @brief GPU milliseconds between the pass's start and end timestamps (`>= 0.0`).
	double      DurationMs = 0.0;
};

/// @brief Generation-checked RDG texture handle owned by the renderer's frame graph.
struct FRDGTextureHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Generation != 0;
	}

	[[nodiscard]] constexpr bool operator==(const FRDGTextureHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FRDGTextureHandle&) const noexcept = default;
};

/// @brief Generation-checked RDG buffer handle owned/tracked by the renderer's frame graph.
struct FRDGBufferHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Generation != 0;
	}

	[[nodiscard]] constexpr bool operator==(const FRDGBufferHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FRDGBufferHandle&) const noexcept = default;
};

/// @brief Everything a pass needs at execution time.
struct FRDGPassContext
{
	IRHICommandList& CommandList;
	FRHIExtent2D     ViewportExtent{};
	std::size_t      Slot        = 0;
	std::uint64_t    FrameNumber = 0;

	/// @brief Resolves an RDG texture handle to its underlying RHI texture handle.
	FRHITextureHandle (*ResolveTexture)(const void* UserData, FRDGTextureHandle Handle) = nullptr;
	const void* ResolveUserData = nullptr;
	/// @brief Resolves an RDG buffer handle to its underlying RHI buffer handle.
	FRHIBufferHandle (*ResolveBuffer)(const void* UserData, FRDGBufferHandle Handle) = nullptr;

	[[nodiscard]] FRHITextureHandle GetRHITexture(FRDGTextureHandle Handle) const noexcept
	{
		return (ResolveTexture != nullptr) ? ResolveTexture(ResolveUserData, Handle) : FRHITextureHandle{};
	}

	[[nodiscard]] FRHIBufferHandle GetRHIBuffer(FRDGBufferHandle Handle) const noexcept
	{
		return (ResolveBuffer != nullptr) ? ResolveBuffer(ResolveUserData, Handle) : FRHIBufferHandle{};
	}
};

/// @brief The body produced by a pass `SetupFn`; executed on a worker thread.
using FRDGExecuteFn = TUniqueFunction<void(const FRDGPassContext&)>;

/// @brief Setup-time view of one pass: declares RDG reads/writes and exposes the task builder.
class IRDGPassBuilder
{
public:
	virtual ~IRDGPassBuilder() = default;

	/// @brief Declares that this pass READS the RDG texture at `DesiredState`.
	///
	/// The RDG converts the declaration into a `TRead` claim on the resource's ledger token AND, when the
	/// resource's tracked state differs, into one exact `TrackedState -> DesiredState` image barrier that
	/// this pass records first — the feature never writes a `TransitionTexture` call of its own.
	/// @param DesiredState The image layout this pass needs on entry (default `ShaderRead`).
	virtual void ReadTexture(FRDGTextureHandle Handle,
		ERHITextureState DesiredState = ERHITextureState::ShaderRead) = 0;

	/// @brief Declares that this pass WRITES the RDG texture at `DesiredState`.
	///
	/// When `DesiredState == ERHITextureState::Undefined` the RDG derives it from the texture format:
	/// a depth format becomes `DepthStencilAttachment`, anything else `ColorAttachment`.
	/// @param DesiredState The image layout this pass needs on entry (default: derived from the format).
	virtual void WriteTexture(FRDGTextureHandle Handle,
		ERHITextureState DesiredState = ERHITextureState::Undefined) = 0;

	/// @brief Declares that this pass READS the RDG buffer in `DesiredState` (`TRead` + derived barrier).
	virtual void ReadBuffer(FRDGBufferHandle Handle,
		ERHIBufferState DesiredState = ERHIBufferState::ShaderRead) = 0;

	/// @brief Declares that this pass WRITES the RDG buffer in `DesiredState` (`TWrite` + derived barrier).
	virtual void WriteBuffer(FRDGBufferHandle Handle,
		ERHIBufferState DesiredState = ERHIBufferState::StorageReadWrite) = 0;

	/// @brief Exposes the underlying `FTaskBuilder` so a feature can also declare CPU data dependencies.
	///
	/// Valid only inside the setup callback: any claim added here lives on the same task as the pass, so
	/// a pass that reads a game-side structure (a scene snapshot pointer, a counter) is ordered against
	/// the task that publishes it with zero extra machinery.
	[[nodiscard]] virtual FTaskBuilder& GetTaskBuilder() noexcept = 0;
};

/// @brief The frame's flat RDG builder (one instance per `IRenderService::BuildFrame`).
class IRDGBuilder
{
public:
	virtual ~IRDGBuilder() = default;

	/// @brief Adds one render pass task to the host's single flat `FTaskSystem`.
	/// @param Name    Pass name (trace / debug label).
	/// @param SetupFn Called immediately with an `IRDGPassBuilder`; returns the execute body that runs on
	///                a worker thread with an EXCLUSIVELY owned command list.
	/// @return The task handle (usable as an explicit predecessor / for `Wait`).
	virtual FTaskHandle AddPass(std::string_view Name,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn) = 0;

	/// @brief Declares a frame-local texture in the RDG transient pool.
	///
	/// A transient texture is reused ACROSS FRAMES by descriptor, so a steady-state frame allocates no
	/// `VkImage` at all; its `Generation` is bumped at every frame start so a handle captured from a
	/// previous frame can never alias the recycled texture.
	/// @return An invalid handle when the per-slot transient budget is exhausted.
	virtual FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc) = 0;

	/// @brief Imports a NAMED PERSISTENT render target into this frame's graph.
	///
	/// The target must have been registered through `IRenderService::CreateOrResizeRenderTarget` with
	/// exactly this `Name`; the RDG binds this ring slot's texture and hands back a handle whose
	/// generation is stable for the whole frame. Calling it twice in one frame is idempotent and returns
	/// the SAME handle (the shared ledger token and tracked state are never reset mid-frame).
	/// @return An invalid handle when no target with that name is registered this frame.
	[[nodiscard]] virtual FRDGTextureHandle ImportRenderTarget(std::string_view Name) = 0;

	/// @brief Imports an EXTERNALLY owned RHI texture (a baked PCG texture, a cross-frame history
	///        buffer, an auto-exposure ping-pong target, ...) into this frame's graph.
	///
	/// Unlike `ImportRenderTarget`, nothing is registered with the renderer: the caller keeps ownership
	/// and lifetime, the RDG only tracks the texture for this frame so its automatic barriers and the
	/// host's `FMemoryAccessLedger` ordering apply to it exactly like to a transient or a named target.
	///
	/// @param Name         Diagnostics / pass-order label only (never a lookup key).
	/// @param Texture      The live RHI texture (must have been created by the same device).
	/// @param Desc         Its descriptor (extent / format / mips) so `GetTextureExtent`/`GetTextureFormat`
	///                     answer for it; `DebugName` is ignored.
	/// @param InitialState The layout the texture is in on entry. Unlike a named target, this is NOT reset
	///                     to `Undefined`: a history buffer really is in `ShaderRead` when the frame starts.
	/// @return A frame-local RDG handle. Importing the SAME texture twice in one frame is idempotent and
	///         returns the same handle; an invalid texture / budget exhaustion returns an invalid handle.
	/// @note Setup-phase only; the RDG never destroys an external texture.
	[[nodiscard]] virtual FRDGTextureHandle ImportExternalTexture(std::string_view Name,
		FRHITextureHandle Texture, const FRHITextureDesc& Desc,
		ERHITextureState InitialState = ERHITextureState::ShaderRead) = 0;

	/// @brief The size of an imported / transient texture this frame (`{}` for a stale handle).
	[[nodiscard]] virtual FRHIExtent2D GetTextureExtent(FRDGTextureHandle Handle) const noexcept = 0;

	/// @brief The format of an imported / transient texture this frame (`Unknown` for a stale handle).
	[[nodiscard]] virtual ERHIFormat GetTextureFormat(FRDGTextureHandle Handle) const noexcept = 0;

	/// @brief Declares a frame-local buffer in the RDG transient pool (reused across frames by descriptor).
	virtual FRDGBufferHandle CreateTransientBuffer(const FRHIBufferDesc& Desc) = 0;

	/// @brief Imports an externally owned RHI buffer (a persistent GPU buffer an upper layer owns, an
	///        indirect argument list, a readback target, ...) into this frame's graph so its barriers
	///        and ledger dependencies are derived automatically.
	[[nodiscard]] virtual FRDGBufferHandle ImportExternalBuffer(std::string_view Name,
		FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc,
		ERHIBufferState InitialState = ERHIBufferState::ShaderRead) = 0;

	/// @brief Byte size of an imported / transient RDG buffer (`0` for a stale handle).
	[[nodiscard]] virtual std::uint64_t GetBufferSize(FRDGBufferHandle Handle) const noexcept = 0;

	/// @brief Names the RDG texture THIS frame's present pass has to blit to the swapchain.
	///
	/// The source starts INVALID every frame: a feature that owns the final picture names it (the game
	/// composite pass names its output, the editor shell pass names its canvas). When no feature names
	/// one, no present is issued at all — the frame is still submitted, so a headless / off-screen
	/// renderer keeps running instead of presenting an arbitrary image.
	/// @note Setup-phase only (it mutates this frame's builder state on the submitting thread).
	virtual void SetPresentSource(FRDGTextureHandle Handle) noexcept = 0;

	/// @brief The RDG texture this frame's present pass will blit (`{}` when nobody named one).
	[[nodiscard]] virtual FRDGTextureHandle GetPresentSource() const noexcept = 0;

	/// @brief The current window / swapchain size (the headless fallback when there is none).
	[[nodiscard]] virtual FRHIExtent2D GetSwapchainExtent() const noexcept = 0;
};

class IRenderService;

/// @brief The RENDER PHASE a feature's passes belong to (the renderer's analogue of a system phase).
///
/// Why this exists: a feature is registered while the module manager installs the plugin batch, and that
/// install order is a topological sort — it says nothing about who must DRAW first. The renderer used to
/// iterate `Features` in registration order, so a UI feature that happened to register before the mesh
/// feature contributed its composite pass BEFORE the 3D pass and sampled an undrawn (clear-only) target.
/// The stage makes the order a DECLARED property of the feature instead of a side effect of module
/// installation / hot-reload order.
///
/// Ordering contract (`IRenderService::BuildFrame`): every `Setup` feature runs first (target sizing,
/// clears, frame preparation), then every `Scene3D` feature, then every `PostProcess` feature, then
/// every `UI` feature. Within one stage, registration order is preserved.
///
/// @note Named `Stage`, never `Kind`: this is a scheduling phase, not the type of a render feature —
///       `GetName()` already carries the identity.
enum class ERenderFeatureStage : std::uint8_t
{
	Setup       = 0, ///< project-side RT sizing / clears / frame preparation (runs first)
	Scene3D     = 1, ///< 3D geometry / lighting into the 3D target
	PostProcess = 2, ///< post-processing over the 3D target
	UI          = 3, ///< UI composite passes (always runs AFTER every 3D/post pass)
};

/// @brief A renderer extension (e.g. `MeshFeature.dll`) pluggable at runtime.
class IRenderFeature
{
public:
	virtual ~IRenderFeature() = default;

	[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

	/// @brief The render stage this feature contributes passes to; drives `BuildFrame`'s pass order.
	///
	/// Defaults to `Scene3D` so a plain geometry writer changes nothing. A setup / UI / composite feature
	/// MUST override it, otherwise its pass can be scheduled before the content it prepares or samples —
	/// the very regression this stage exists to prevent.
	[[nodiscard]] virtual ERenderFeatureStage GetStage() const noexcept
	{
		return ERenderFeatureStage::Scene3D;
	}

	/// @brief Called when the feature is registered (or after the renderer initialized): create GPU objects.
	virtual bool InitializeResources(IRenderService& Render, IRHI& RHI) = 0;

	/// @brief Called when the feature is unregistered (or before the renderer shuts down): release GPU objects.
	virtual void ReleaseResources(IRHI& RHI) = 0;

	/// @brief Contributes this frame's passes to the flat RDG.
	virtual void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv) = 0;
};

/// @brief The renderer service (implemented by the anonymous `Render.dll` plugin).
///
/// Exactly TWO capabilities, both pure mechanism:
///   1. the flat frame graph (`BuildFrame` + the feature registry);
///   2. the GPU resource machinery a feature composes with (multi-stream meshes, vertex factories, the
///      PSO cache, the GLSL -> SPIR-V bridge) plus the NAMED PERSISTENT RENDER TARGET registry.
///
/// The named-target registry is what replaced every hard-coded topology: the engine does not know that
/// "Scene3DColor" exists. A project-side feature (`RenderKit`) creates / resizes the names it needs and
/// the RDG imports them per frame. A name owns ONE texture per ring slot; re-creating an identical
/// descriptor is an O(1) no-op, and a size / format change goes through the RHI's two-cycle deferred
/// destroy so a frame in flight can never sample a freed image.
class IRenderService
{
public:
	virtual ~IRenderService() = default;

	/// @brief Initializes the frame graph machinery.
	/// @param Pool          The HOST's worker pool (never a private pool).
	/// @param FramesInFlight The process's single `K`.
	virtual bool Initialize(FWorkerPool& Pool, std::size_t FramesInFlight) = 0;
	virtual void Shutdown() = 0;

	virtual bool RegisterFeature(IRenderFeature* Feature) = 0;
	virtual bool UnregisterFeature(IRenderFeature* Feature) = 0;

	/// @brief Schedules every registered feature's passes (in `ERenderFeatureStage` order) + the present.
	///
	/// The feature passes run in stage order (`Setup` -> `Scene3D` -> `PostProcess` -> `UI`), and within
	/// one stage in registration order. The order is therefore a property of the features, NOT of the
	/// module install / hot-reload order.
	///
	/// @warning The host contract is the same frame boundary the RHI's per-slot command pools need:
	///          `FTaskSystem::Wait(Render->GetLastSubmitTaskHandle())` before the NEXT `BuildFrame`.
	///          The RDG advances its per-slot resource ledger during the serial setup phase, so the
	///          previous frame's pass tasks must have completed for the same ring position.
	virtual void BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv) = 0;

	/// @brief Uploads one multi-stream mesh (any number of vertex streams + indices) and returns its
	///        `MeshId`.
	///
	/// This is the ONLY geometry entry point: a caller that already owns SoA CPU arrays wraps them in
	/// `FVertexStreamUploadDesc` with `std::as_bytes` and pays zero repacking. Each stream becomes its own
	/// `Vertex | TransferDst` `GpuOnly` buffer; the index buffer is always 32-bit.
	///
	/// @param Desc Streams + elements + indices + counts. `Desc.Streams[i].Data.size()` must be exactly
	///             `Desc.VertexCount * Stride`, and every element's `StreamIndex` must index a stream.
	/// @return A dense id `>= 0` (a project-side table may own the first slots), or `KInvalidMeshId` on
	///         failure (nothing is leaked: partially created buffers are destroyed before returning).
	/// @note Call from the frame thread: it creates GPU objects. Meshes live until the renderer shuts down
	///       OR until their owner releases them through `DestroyMeshGeometry`.
	virtual std::uint32_t UploadMeshGeometry(const FMeshGeometryUploadDesc& Desc) = 0;

	/// @brief Frees every GPU buffer of `MeshId` (all vertex streams + the index buffer) and recycles
	///        the slot.
	///
	/// This is the geometry pool's only release path, and it is what turns "a mesh mirror can be
	/// dropped" into "its VRAM is actually reclaimed": the buffers go through the RHI's two-cycle
	/// deferred destroy, so a frame in flight can never draw a mesh that was released this frame.
	///
	/// Slot recycling contract: the id is pushed onto a free list and the NEXT `UploadMeshGeometry`
	/// reuses it, so a long-running streamer does not grow the pool monotonically. A recycled id is
	/// still a plain `uint32_t` value, so an ECS `FMeshRenderComponent` that kept the old id observes an
	/// EMPTY geometry (`GetMeshGeometry` returns `{}`) instead of a stale buffer — the same "invalid, not
	/// aliased" property the value handles give every other GPU resource.
	///
	/// @param MeshId The id `UploadMeshGeometry` handed out.
	/// @return `false` for an out-of-range / already-released id (nothing is destroyed twice).
	/// @note Frame thread. Releasing a mesh a recorded-but-unsubmitted frame still references is a caller
	///       bug; the RHI's deferred destroy keeps it from becoming a GPU fault.
	virtual bool DestroyMeshGeometry(std::uint32_t MeshId) = 0;

	/// @brief The GPU geometry of an uploaded mesh (`{}` when `MeshId` is out of range or RELEASED).
	[[nodiscard]] virtual FMeshGeometry GetMeshGeometry(std::uint32_t MeshId) const noexcept = 0;

	/// @brief How many mesh slots hold live GPU buffers right now (`DestroyMeshGeometry` decrements it).
	///
	/// The observable that proves a release actually reclaimed VRAM rather than only dropping a mapping:
	/// a renderer that leaks geometry answers the same number forever.
	[[nodiscard]] virtual std::size_t GetLiveMeshGeometryCount() const noexcept = 0;

	// ── Vertex factories (the extensible vertex-binding policy) ─────────────────────────────
	//
	// A factory is a POLICY object, not a GPU resource. The renderer registers NO factory of its own:
	// a project-side plugin owns its factories and registers them, so the engine preset never assumes a
	// particular vertex layout. Registration stores the raw pointer and never owns it, so the
	// registering module MUST unregister before it unloads.

	/// @brief Registers a factory. `false` when it is null or already registered.
	virtual bool RegisterVertexFactory(IVertexFactory* Factory) = 0;

	/// @brief Unregisters a factory (it is never destroyed here). `false` when it was not registered.
	virtual bool UnregisterVertexFactory(IVertexFactory* Factory) = 0;

	/// @brief Finds a registered factory by its `TypeId` (`TypeToken<Tag>()`), or `nullptr`.
	[[nodiscard]] virtual const IVertexFactory* FindVertexFactory(const void* TypeId) const noexcept = 0;

	/// @brief Number of registered vertex factories (0 on a renderer with no project-side policy).
	[[nodiscard]] virtual std::size_t GetVertexFactoryCount() const noexcept = 0;

	// ── Named persistent render targets (the generic replacement for a hard-coded topology) ──

	/// @brief Creates or re-sizes the named target so every ring slot owns a matching texture.
	///
	/// @param Name  Stable project-side name (`"Scene3DColor"`, `"GameCompositeColor"`, ...).
	/// @param Desc  Descriptor every ring slot is created with. `DebugName` is read ONLY while creating.
	/// @return `true` when the target exists with exactly this descriptor on return. An identical
	///         descriptor is an O(1) no-op; a changed one creates the new per-slot set FIRST and only then
	///         destroys the previous one (RHI two-cycle deferred destroy), so a failure never leaves the
	///         renderer without a target.
	/// @note Frame thread (it creates GPU objects). Empty name / zero extent is rejected.
	virtual bool CreateOrResizeRenderTarget(std::string_view Name, const FRHITextureDesc& Desc) = 0;

	/// @brief Destroys every per-slot texture of `Name` (safe while frames are in flight).
	/// @return `false` when no target of that name existed.
	virtual bool DestroyRenderTarget(std::string_view Name) = 0;

	[[nodiscard]] virtual bool HasRenderTarget(std::string_view Name) const noexcept = 0;

	[[nodiscard]] virtual FRHIExtent2D GetRenderTargetExtent(std::string_view Name) const noexcept = 0;
	[[nodiscard]] virtual ERHIFormat   GetRenderTargetFormat(std::string_view Name) const noexcept = 0;

	/// @brief This ring slot's texture for `Name` (an INVALID handle when the target does not exist).
	[[nodiscard]] virtual FRHITextureHandle GetRenderTargetTexture(std::string_view Name,
		std::size_t Slot) const noexcept = 0;

	/// @brief Number of registered named targets (diagnostics / hot-reload assertions).
	[[nodiscard]] virtual std::size_t GetRenderTargetCount() const noexcept = 0;

	/// @brief Compiles GLSL to SPIR-V inside the renderer, so feature plugins stay third-party-free.
	[[nodiscard]] virtual bool CompileGlslToSpirv(std::string_view Source, bool bIsFragment,
		std::vector<std::uint32_t>& OutSpirv) const = 0;

	/// @brief Compiles ONE GLSL stage (including a COMPUTE stage) to SPIR-V 1.3 words.
	///
	/// The stage-explicit form of the bridge above. A compute shader is compiled with the same
	/// Vulkan-1.1 target as a vertex / fragment one, so the bytecode is accepted by BOTH device tracks
	/// (Mobile 1.1 and Desktop 1.3).
	[[nodiscard]] virtual bool CompileGlslStageToSpirv(std::string_view Source, EShaderStageType Stage,
		std::vector<std::uint32_t>& OutSpirv) const = 0;

	/// @brief Creates or reuses a graphics pipeline by content hash.
	///
	/// The key covers the SPIR-V bytecode of both stages, the vertex layout, the colour/depth formats,
	/// the push-constant size and the depth/cull/winding state — everything that changes the created
	/// `VkPipeline`. The cached handle is owned by the renderer and released in `Shutdown()`, so a
	/// feature must NOT destroy it (a feature that needs exclusive ownership calls
	/// `IRHI::CreateGraphicsPipeline` directly instead).
	[[nodiscard]] virtual FRHIPipelineHandle GetOrCreateGraphicsPipeline(
		const FRHIGraphicsPipelineDesc& Desc) = 0;

	/// @brief Creates or reuses a COMPUTE pipeline by content hash.
	///
	/// Same ownership contract as the graphics cache: the handle belongs to the renderer and is released
	/// in `Shutdown()`, so a feature must NOT destroy it. The key covers the SPIR-V bytecode, the push
	/// constant size and the four Set 0 binding counts — everything that changes the created
	/// `VkComputePipeline`.
	[[nodiscard]] virtual FRHIComputePipelineHandle GetOrCreateComputePipeline(
		const FRHIComputePipelineDesc& Desc) = 0;

	/// @brief Number of cached COMPUTE pipelines (regression assertions for the compute PSO cache).
	[[nodiscard]] virtual std::size_t GetCachedComputePipelineCount() const noexcept = 0;

	/// @brief Copies the GPU timings of the most recently completed profiled frame.
	///
	/// Filled from the timestamps `RDGBuilder` records around every pass: the ticks are read back
	/// asynchronously when their ring slot is reused (`IRHI::ReadFrameTimestamps`, after that slot's
	/// fence was waited), then converted with `IRHI::GetTimestampPeriodNs`. There is NO
	/// `vkDeviceWaitIdle` anywhere on this path.
	///
	/// @param OutTimings Cleared, then filled with one entry per pass of that frame, in submission order.
	///        An empty result means "no frame has completed a full profiling round yet" (or the device
	///        cannot write timestamps at all), never "timing failed".
	/// @return `true` when at least one pass timing is available.
	/// @note Thread safe: the published list is swapped under a lock, and the vector is copied out.
	virtual bool GetLastFrameGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const = 0;

	/// @brief The present pass handle of the last `BuildFrame`.
	///
	/// The host waits it at the end of its own frame: the next `BeginFrameSlot` for the same ring
	/// position recycles that slot's command pools, which is only legal once this frame's submit (and
	/// therefore every recorded list) has been issued.
	[[nodiscard]] virtual FTaskHandle GetLastSubmitTaskHandle() const noexcept = 0;

	/// @brief Whether `Initialize` has completed.
	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief The single-sourced `K`, so a feature can size its own per-slot ring identically.
	[[nodiscard]] virtual std::size_t GetFramesInFlight() const noexcept = 0;

	/// @brief Number of registered render features (hot-reload verification).
	[[nodiscard]] virtual std::size_t GetFeatureCount() const noexcept = 0;

	/// @brief Number of cached graphics pipelines (regression assertions for the PSO cache).
	[[nodiscard]] virtual std::size_t GetCachedPipelineCount() const noexcept = 0;

	/// @brief The window / swapchain size used by the CURRENT frame (the headless fallback otherwise).
	[[nodiscard]] virtual FRHIExtent2D GetSwapchainExtent() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the renderer service (`nullptr` when `Render` is not installed).
[[nodiscard]] inline IRenderService* GetRenderService() noexcept
{
	return GetService<IRenderService>();
}

} // namespace Maho