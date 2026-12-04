/// @file
/// @brief The GPU-Driven **builtin pipeline's stage contract**: the fixed stage sequence, the value that
///        one stage hands to the next (`FGPUDrivenFramePayload`), and the hook interface a consumer
///        specializes per stage.
///
/// Why this header exists separately from `IGPUDriven.h`: the service header stays GPU-type free (it only
/// speaks about meshes / instances / counters), while a hook necessarily names RHI handles. Keeping them
/// apart means a consumer that only publishes instances never pulls `<RHI/IRHI.h>` in, and a consumer that
/// implements a stage hook does — the same split the engine already uses between mechanism headers.
///
/// The model is the HARDWARE RAY-TRACING PIPELINE (`VK_KHR_ray_tracing_pipeline`), not a bag of RDG passes:
///   - the TRAVERSAL is fixed (in RT: the hardware; here: the engine's own frustum / HZB walk),
///   - the per-stage SLOTS are fixed (RayGen / Intersect / AnyHit / ClosestHit / Miss;
///     here: Gather / Prepare / Cull / Classify / Args / Draw / Post),
///   - what a consumer supplies is a **hook per slot** (in RT: an SBT entry), plus the payload that flows
///     between slots (in RT: `RayPayload`).
///
/// @warning A hook MUST NOT introduce CPU↔GPU synchronization: no `ReadbackBuffer`, no `WaitIdle`, no
///          blocking upload. The payload hands out GPU handles and GPU-side counters only; anything the CPU
///          must observe goes through the `Post` stage's delayed counter history. The stage machine asserts
///          this in `MAHO_DO_CHECK` builds (`bInHook`), because a single sync inside a hook turns the whole
///          pipeline back into a CPU-driven one with extra steps.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <RHI/IRHI.h>
// The engine's multi-stream vertex ABI (`FMeshGeometry` + `IVertexFactory`). Header-only: this header
// declares the pool-geometry snapshot and the factory swap, and NOTHING here links `Render.lib` (see
// `Plugins/GPUDriven/CMakeLists.txt`: `Render.Interfaces` is an INTERFACE target).
#include <Render/VertexFactory.h>

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>
#include <type_traits>

namespace Maho
{

// Forward-declared on purpose: a hook only ever receives these by reference, so this header does not pull
// `<Render/IRender.h>` (and its whole frame-graph surface) into every consumer of the stage contract.
class IRenderService;
class IRDGBuilder;

/// @brief The builtin pipeline's execution stages, in the ONLY legal order.
///
/// The ordinal is the execution order (a frozen `std::uint8_t`, like every other engine enum a script or a
/// tool may read), so the stage machine never sorts: `Gather` runs before `Prepare`, `Cull` before `Args`,
/// and a hook is inserted into its own slot. `Count` is the sentinel and is never a legal hook stage.
enum class EGPUDrivenStageType : std::uint8_t
{
	/// @brief Publish this frame's instances and mesh ranges (the "RayGen" of the pipeline).
	Gather = 0,
	/// @brief Engine-owned: dirty uploads, pool growth, HZB build chain, per-frame constants.
	Prepare = 1,
	/// @brief Engine-owned traversal (frustum / HZB). Hooks may only ADD predicates or REJECT instances.
	Cull = 2,
	/// @brief Bucket the visible set (opaque / alpha / per-PSO) for state-sorted submission.
	Classify = 3,
	/// @brief Engine-owned: compress the visible set into indirect draw arguments.
	Args = 4,
	/// @brief The consumer's shading (the "ClosestHit" of the pipeline).
	Draw = 5,
	/// @brief Engine-owned statistics / timing; the only stage allowed to touch the CPU (delayed).
	Post = 6,
	Count = 7,
};

/// @brief Number of real stages (`Count` excluded).
inline constexpr std::size_t KGPUDrivenStageCount = static_cast<std::size_t>(EGPUDrivenStageType::Count);

/// @brief How many hooks one stage may hold (a predicate list: extra tests, not a replacement).
///
/// `Cull` needs several independent predicates (LOD bias, gameplay visibility, material culling), and `Draw`
/// can be split per bucket, so four slots per stage are the practical ceiling; the stage machine rejects a
/// fifth at REGISTRATION time instead of silently dropping it at frame time.
inline constexpr std::size_t KGPUDrivenMaxHooksPerStage = 4;

/// @brief Human-readable stage name (`"Cull"`, ...); `"Unknown"` for an out-of-range ordinal.
[[nodiscard]] constexpr const char* ToString(EGPUDrivenStageType Stage) noexcept
{
	switch (Stage)
	{
	case EGPUDrivenStageType::Gather:   return "Gather";
	case EGPUDrivenStageType::Prepare:  return "Prepare";
	case EGPUDrivenStageType::Cull:     return "Cull";
	case EGPUDrivenStageType::Classify: return "Classify";
	case EGPUDrivenStageType::Args:     return "Args";
	case EGPUDrivenStageType::Draw:     return "Draw";
	case EGPUDrivenStageType::Post:     return "Post";
	default:                            return "Unknown";
	}
}

/// @brief `true` when `Stage` is a real stage a hook may claim (`Count` and beyond are not).
[[nodiscard]] constexpr bool IsValidStage(EGPUDrivenStageType Stage) noexcept
{
	return static_cast<std::uint8_t>(Stage) < static_cast<std::uint8_t>(EGPUDrivenStageType::Count);
}

/// @brief Everything one stage hands to the next: GPU handles + counts, NEVER a CPU pointer.
///
/// The layout is the ABI between stages, so it is a plain value: every member is 8 bytes or a scalar, and a
/// stale handle is detectable (`IsValid`) rather than dangling. A field is `{}` until the stage that owns it
/// has run — `VisibleCount` is invalid in `Prepare`, `Commands` is invalid before `Args`.
struct FGPUDrivenFramePayload
{
	/// @brief Instance table written by `Gather` / `Prepare` (112 B per instance).
	FRHIBufferHandle Instances{};

	/// @brief Mesh range table (80 B per range: the pool window + the Cluster-LOD payload), owned by the pool.
	FRHIBufferHandle MeshRanges{};

	/// @brief Dense list of VISIBLE instance indices, written by `Cull`.
	FRHIBufferHandle VisibleList{};

	/// @brief One `uint32` holding the visible count, written by `Cull`.
	FRHIBufferHandle VisibleCount{};

	/// @brief Indirect draw arguments, written by `Args` (20 B per command).
	FRHIBufferHandle Commands{};

	/// @brief Per-bucket `[firstCommand, count]` pairs, written by `Classify` (8 B per bucket).
	FRHIBufferHandle Buckets{};

	/// @brief The ring slot this frame is recording into.
	std::size_t Slot = 0;

	/// @brief The monotonic frame number (matches `FTaskSystem::Frame()`).
	std::uint64_t Frame = 0;

	/// @brief How many instances `Gather` published (the cull dispatch's upper bound).
	std::uint32_t InstanceCount = 0;

	/// @brief How many mesh ranges the pool holds (the validity bound for `Instances[i].MeshRange`).
	std::uint32_t MeshRangeCount = 0;

	/// @brief How many buckets `Classify` produced (`0` before it runs).
	std::uint32_t BucketCount = 0;
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenFramePayload>,
	"the stage payload is passed by const reference and memcpy'd by nobody: it must stay a plain value");

/// @brief One consumer-supplied stage specialization (the "SBT entry" of this pipeline).
///
/// Registration rules the stage machine enforces at `RegisterHook` time (never at frame time):
///   - `GetStageType()` must be a REAL stage (`IsValidStage`), and `Count` is rejected;
///   - `GetName()` must be non-empty and UNIQUE across the whole table (a diagnostic needs one owner);
///   - a stage may hold at most `KGPUDrivenMaxHooksPerStage` hooks;
///   - a hook registered while a frame is being recorded is rejected (the table is frame-static).
///
/// `Cull` hooks may only ADD a test or REJECT an instance — they cannot replace the traversal, reorder it,
/// or write the payload's engine-owned buffers. That restriction is what keeps the pipeline's barriers and
/// indirect arguments correct without the consumer having to know about them (the same reason an RT pipeline
/// does not let you replace traversal).
class IGPUDrivenStageHook
{
public:
	virtual ~IGPUDrivenStageHook() = default;

	/// @brief Which slot this hook occupies.
	[[nodiscard]] virtual EGPUDrivenStageType GetStageType() const noexcept = 0;

	/// @brief A stable, human-readable, TABLE-UNIQUE name (`"RenderKit.OpaqueDraw"`).
	[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

	/// @brief One-time GPU/PSO creation for this stage (called once, after the renderer is up).
	virtual bool OnStageResources(IRenderService& Render, IRHI& RHI) = 0;

	/// @brief Releases whatever `OnStageResources` created (idempotent, safe after a failed init).
	virtual void OnStageRelease(IRHI& RHI) = 0;

	/// @brief Records this stage's extra work inside the frame graph.
	///
	/// @param RDG     The frame's builder: add ONE pass per call (the stage machine nests it under the
	///                stage's own pass so the trace reads `GPUDriven.<Stage>.<Hook>`).
	/// @param Payload What the previous stages produced. Read-only: the hook must not write an engine-owned
	///                buffer (the stage machine hands out the writes itself).
	/// @warning Called on the frame thread during setup. No GPU sync, no blocking upload, no allocation of a
	///          per-frame GPU object that the stage machine cannot see.
	virtual void OnStageRecord(IRDGBuilder& RDG, const FGPUDrivenFramePayload& Payload) = 0;
};

/// @brief Why a `RegisterHook` call was rejected (so a caller can log the exact reason).
enum class EGPUDrivenHookResult : std::uint8_t
{
	Accepted          = 0,
	InvalidStage      = 1, ///< `Count` (or an ordinal beyond it) is not a hook slot.
	EmptyName         = 2, ///< `GetName()` answered empty.
	DuplicateName     = 3, ///< another hook already owns that name.
	StageFull         = 4, ///< the stage already holds `KGPUDrivenMaxHooksPerStage` hooks.
	RegistryNotReady  = 5, ///< the service is not installed / initialized yet.
	NotRegistered     = 6, ///< `UnregisterHook` on a hook that is not in the table.
};

/// @brief The stage-hook registry (implemented by `GPUDriven.dll`, resolved anonymously).
///
/// A separate service from `IGPUDrivenService` on purpose: publishing instances must not force a consumer to
/// pull `<RHI/IRHI.h>` in, and a hook author must not be able to drive the pipeline's lifetime.
class IGPUDrivenStageRegistry
{
public:
	virtual ~IGPUDrivenStageRegistry() = default;

	[[nodiscard]] virtual bool IsRegistryReady() const noexcept = 0;

	/// @brief Inserts `Hook` into its stage's slot list. The table is frame-static, so this is a setup-time call.
	[[nodiscard]] virtual EGPUDrivenHookResult RegisterHook(IGPUDrivenStageHook& Hook) = 0;

	/// @brief Removes `Hook` (it is never destroyed here — the registering module owns it and MUST remove it
	///        before unloading, because its vtable lives in that module).
	[[nodiscard]] virtual EGPUDrivenHookResult UnregisterHook(IGPUDrivenStageHook& Hook) = 0;

	/// @brief How many hooks a stage holds right now.
	[[nodiscard]] virtual std::size_t GetHookCount(EGPUDrivenStageType Stage) const noexcept = 0;

	/// @brief Name of the `Index`-th hook of `Stage` (`""` when out of range) — for logs / tools.
	[[nodiscard]] virtual std::string_view GetHookName(EGPUDrivenStageType Stage,
		std::size_t Index) const noexcept = 0;

	/// @brief `true` once a hook occupies `Stage` (a `Draw` hook is optional: the builtin minimal draw runs).
	[[nodiscard]] virtual bool HasHook(EGPUDrivenStageType Stage) const noexcept = 0;
};

/// @brief The `RegisterMaterial` failure sentinel (`>= 0` is a valid id).
inline constexpr std::uint32_t KGPUDrivenInvalidMaterialId = 0xFFFFFFFFu;

/// @brief One registered material: the surface parameters the fragment stage reads.
///
/// The GPU side is a 64 B SSBO record addressed by the instance's `MaterialId`. P2.1a carries the scalar
/// parameters (base colour / roughness / metalness / emission); P2.1b adds the BINDLESS albedo slot, which
/// the plugin resolves at registration time through `IRHI::RegisterBindlessTexture`.
///
/// @warning The albedo slot travels to the GPU as a `uint32`, NEVER as a `float`: `0xFFFFFFFFu` (the "no
///          texture" sentinel) is not representable in a 32-bit float, so storing it through a float
///          rounds it to 2^32 and the shader reads back `0` -- i.e. the first live texture of the table.
struct FGPUDrivenMaterialDesc
{
	/// @brief Linear RGBA base colour.
	FVec4 BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief `rgb` = linear emission, `a` = intensity (added to the lit colour).
	FVec4 Emissive{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief Roughness / metalness (carried for the shading model).
	float Roughness = 0.5f;
	float Metalness = 0.0f;

	/// @brief Optional albedo texture, sampled through the bindless Set 1 table (P2.1b).
	///
	/// An INVALID handle means "no texture": the material stays a flat `BaseColor` surface and the record
	/// carries the `KInvalidBindlessIndex` sentinel, which the fragment stage tests before sampling. The
	/// texture must outlive the material registration.
	FRHITextureHandle Albedo{};

	/// @brief Sampler paired with `Albedo` at `RegisterBindlessTexture` time.
	ERHISamplerType Sampler = ERHISamplerType::LinearRepeat;

	/// @brief Diagnostic name (`"Concrete"`); never a lookup key.
	std::string_view DebugName;
};

/// @brief The material table (implemented by `GPUDriven.dll`, resolved anonymously).
class IGPUDrivenMaterialRegistry
{
public:
	virtual ~IGPUDrivenMaterialRegistry() = default;

	/// @brief Registers a material and returns its DENSE `MaterialId` (0 is the built-in default).
	/// @return `MaterialId >= 0`, or `KGPUDrivenInvalidMaterialId` when the table cannot grow.
	[[nodiscard]] virtual std::uint32_t RegisterMaterial(const FGPUDrivenMaterialDesc& Desc) = 0;

	/// @brief Releases a material id (safe to call twice); the record stays readable until reused.
	///
	/// The bindless albedo slot this material owned is released with it (`UnregisterBindlessTexture`), so a
	/// register / unregister cycle leaves the Set 1 table exactly as it found it.
	virtual void UnregisterMaterial(std::uint32_t MaterialId) = 0;

	/// @brief How many materials are live right now.
	[[nodiscard]] virtual std::size_t GetMaterialCount() const noexcept = 0;

	/// @brief `true` when the device really samples the bindless albedo table (HighEnd / Desktop).
	///
	/// `false` on Mobile (Vulkan 1.1), where the Set 1 descriptor-indexing table does not exist: a material
	/// registered there keeps its `BaseColor` and simply carries no albedo slot, so a caller can branch on
	/// this instead of guessing from the feature level.
	[[nodiscard]] virtual bool IsBindlessMaterialsSupported() const noexcept = 0;
};

/// @brief The mega pool as a standard engine `FMeshGeometry`, plus the vertex-binding policy in effect.
///
/// Why this is a SEPARATE service from `IGPUDrivenService`: the geometry snapshot and the factory are
/// render-side concepts (`<Render/VertexFactory.h>`), while the instance / range ABI stays GPU-type free.
/// A consumer that only publishes instances must not be forced to pull the vertex pipeline in.
///
/// The three calls are the whole contract of Part B's "the layout is DATA, the binding policy is an
/// INTERFACE" claim:
///   - `GetPoolGeometry()` answers what the GPU actually holds RIGHT NOW: one SoA stream per live
///     attribute (Position / Normal / UV0 always, Tangent / Color once a registered mesh carried them),
///     the shared index buffer and the counts. A depth prepass and the opaque pass receive the SAME value
///     and derive two different pipeline layouts from it.
///   - `GetActiveVertexFactory()` answers HOW those streams are bound. The built-in
///     `FGPUDrivenVertexFactory` binds `Position` only for `PositionOnly` and
///     Position + Normal + UV0 (+ Tangent / Color when present) for `Default`.
///   - `SetVertexFactory()` replaces that policy (`nullptr` restores the built-in one), so a project can
///     plug in a skinning / instancing / packed factory without this plugin changing.
///
/// @warning The factory is DYNAMIC state owned by the caller: `SetVertexFactory` stores the raw pointer
///          and never destroys it, so the registering module must call `SetVertexFactory(nullptr)` before
///          it unloads (its vtable lives in that module) -- the same contract `IVertexFactory` documents.
class IGPUDrivenVertexFactoryAccess
{
public:
	virtual ~IGPUDrivenVertexFactoryAccess() = default;

	/// @brief The current mega pool assembled into the engine's standard multi-stream geometry value.
	/// @note A pure snapshot: the handles are 8-byte values, so the result stays valid until the pool
	///       grows (which re-creates the buffers). Query it at setup time, never mid-pass.
	[[nodiscard]] virtual FMeshGeometry GetPoolGeometry() const noexcept = 0;

	/// @brief The factory every draw and every derived pipeline layout goes through (never `nullptr`).
	[[nodiscard]] virtual const IVertexFactory* GetActiveVertexFactory() const noexcept = 0;

	/// @brief Installs a custom factory. `nullptr` switches back to the built-in `FGPUDrivenVertexFactory`.
	///
	/// The next frame derives its pipeline layouts from the new policy (the PSO cache is keyed by the
	/// factory's type token, so switching never reuses another factory's layout).
	virtual void SetVertexFactory(const IVertexFactory* CustomFactory) = 0;
};

/// @brief Anonymous cross-DLL lookup of the pool-geometry / vertex-factory access surface.
[[nodiscard]] inline IGPUDrivenVertexFactoryAccess* GetGPUDrivenVertexFactoryAccess() noexcept
{
	return GetService<IGPUDrivenVertexFactoryAccess>();
}

/// @brief Read-only access to the Visibility Buffer and to the exact pool buffers a shader needs to resolve
///        it (implemented by `GPUDriven.dll`, resolved anonymously).
///
/// Why this is a SEPARATE, GPU-handle-only interface: the visibility buffer is only useful if a module that
/// does NOT depend on `GPUDriven` can shade it. Pass 2 of the built-in pipeline (`GPUDriven.VisResolve`) is
/// one consumer; a project's deferred / PBR / virtual-texture pass is another. Handing out the texture and
/// the six read-only pool buffers is the whole contract, so such a consumer links the header-only
/// `GPUDriven.Interfaces` target, resolves this service at run time, and never names a `GPUDriven` type.
///
/// Every handle is a plain 8-byte RHI value and stays valid until the pool grows or the module shuts down
/// (both are frame-boundary events), so a consumer must QUERY it per frame rather than cache it forever.
///
/// @note `GPUDriven` itself still knows zero about any shading module: this header names no VT / deferred /
///       game symbol, and the visibility texture is created and destroyed by `GPUDriven` alone.
class IGPUDrivenVisibilityAccess
{
public:
	virtual ~IGPUDrivenVisibilityAccess() = default;

	/// @brief The current frame's `R32G32_UInt` Visibility Buffer for `ViewIndex` (invalid when the view is
	///        not drawing with `bUseVisibilityBuffer` or the device cannot support the mode).
	///
	/// Encoding: `r = InstanceId + 1` (`0` = no geometry: sky / background), `g = (MeshRangeId << 16) |
	/// (gl_PrimitiveID & 0xFFFF)`. A consumer that only wants coverage tests `r != 0`.
	[[nodiscard]] virtual FRHITextureHandle GetVisibilityTexture(std::uint32_t ViewIndex = 0)
		const noexcept = 0;

	/// @brief The quantized object-space position pool (`FGPUDrivenQuantizedPosition`, 8 B per vertex).
	[[nodiscard]] virtual FRHIBufferHandle GetPoolPositionBuffer() const noexcept = 0;

	/// @brief The octahedral unit-normal pool (`FGPUDrivenQuantizedNormal`, 4 B per vertex).
	[[nodiscard]] virtual FRHIBufferHandle GetPoolNormalBuffer() const noexcept = 0;

	/// @brief The packed `UNORM16` x2 UV0 pool (4 B per vertex).
	[[nodiscard]] virtual FRHIBufferHandle GetPoolUV0Buffer() const noexcept = 0;

	/// @brief The shared 32-bit index pool (page / cluster windows are addressed by `FGPUDrivenMeshRangeGpu`).
	[[nodiscard]] virtual FRHIBufferHandle GetPoolIndexBuffer() const noexcept = 0;

	/// @brief The 80 B `FGPUDrivenMeshRangeGpu` table (per-cluster window + LOD errors + spheres).
	[[nodiscard]] virtual FRHIBufferHandle GetMeshRangeBuffer() const noexcept = 0;

	/// @brief One ring slot's 112 B `FGPUDrivenInstanceGpu` table (`Slot >= 16` answers an invalid handle).
	[[nodiscard]] virtual FRHIBufferHandle GetInstanceBuffer(std::size_t Slot) const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the Visibility Buffer access surface (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenVisibilityAccess* GetGPUDrivenVisibilityAccess() noexcept
{
	return GetService<IGPUDrivenVisibilityAccess>();
}

/// @brief A frame-boundary DEBUG probe for the HZB pyramid (implemented by `GPUDriven.dll`).
///
/// Separate from the production service on purpose: it BLOCKS (build + readback) and its only caller is the
/// regression that compares the GPU kernel against `Hzb::BuildPyramid`.
class IGPUDrivenHzbProbe
{
public:
	virtual ~IGPUDrivenHzbProbe() = default;

	/// @brief Downsamples `Source` (RGBA8, depth in R) into `LevelCount` levels and reads every one back.
	/// @param Source      Level-0 texture. RGBA8 -- never a depth format: `ReadbackTexture` only accepts
	///                    RGBA8, and exact readback is what makes the comparison against the CPU exact.
	/// @param LevelCount  How many levels to build (level 0 is the source itself, so `>= 2`).
	/// @param OutLevels   One tightly packed RGBA8 buffer per level, index == level (`OutLevels[0]` = source).
	virtual bool BuildAndRead(FRHITextureHandle Source, std::uint32_t SourceWidth,
		std::uint32_t SourceHeight, std::uint32_t LevelCount,
		std::vector<std::vector<std::byte>>& OutLevels) = 0;

	/// @brief Arms (or disarms) the depth test the cull pass runs against a hierarchical-Z texture.
	///
	/// @param HzbTexture A sampled RGBA8 texture whose R channel holds the occluder depth (level 0 is what
	///                   the cull fetches today; level selection lands with the two-phase loop).
	/// @param bEnabled   `false` disables the test entirely -- the regression uses this as the A/B switch
	///                   that must leave the visible set untouched.
	virtual void SetOcclusionSource(FRHITextureHandle HzbTexture, bool bEnabled) = 0;

	/// @brief Converts a depth attachment into the RGBA8 encoding the pyramid + cull consume, and reads it back.
	///
	/// This is the bridge that lets the cull use the REAL frame depth instead of a synthetic pyramid. It
	/// leaves the sampled depth in `ShaderRead` on return.
	/// @return `false` when the device cannot record the conversion or the readback fails.
	virtual bool ConvertDepthAndRead(FRHITextureHandle Depth, std::uint32_t Width,
		std::uint32_t Height, std::vector<std::byte>& OutRgba8) = 0;

	/// @brief The texture of the most recently built level (`Level == 0` is the source).
	///
	/// Exposed so a caller can ARM the cull with the REAL pyramid instead of a synthetic one -- the
	/// production path embeds the same build in the frame graph, and this accessor is what lets the
	/// regression drive it without a second implementation.
	[[nodiscard]] virtual bool GetBuiltLevel(std::uint32_t Level, FRHITextureHandle& OutTexture,
		std::uint32_t& OutWidth, std::uint32_t& OutHeight) const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the HZB debug probe (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenHzbProbe* GetGPUDrivenHzbProbe() noexcept
{
	return GetService<IGPUDrivenHzbProbe>();
}

/// @brief Anonymous cross-DLL lookup of the material registry (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenMaterialRegistry* GetGPUDrivenMaterialRegistry() noexcept
{
	return GetService<IGPUDrivenMaterialRegistry>();
}

/// @brief Anonymous cross-DLL lookup of the stage-hook registry (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenStageRegistry* GetGPUDrivenStageRegistry() noexcept
{
	return GetService<IGPUDrivenStageRegistry>();
}

static_assert(sizeof(EGPUDrivenStageType) == 1, "EGPUDrivenStageType is a frozen std::uint8_t ordinal");
static_assert(static_cast<std::uint8_t>(EGPUDrivenStageType::Count) == 7,
	"the stage count is part of the ABI: appending a stage is a version change, reordering one is a bug");
static_assert(!std::is_polymorphic_v<FGPUDrivenFramePayload>,
	"the payload must stay vtable-free: it is copied by value into every stage call");

} // namespace Maho
