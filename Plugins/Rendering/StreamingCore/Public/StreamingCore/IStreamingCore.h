/// @file
/// @brief The anonymous `StreamingCore` service (`IStreamingCoreService`): the process-wide owner of the
///        four Wave 1 shared bases (B2 binding registry, B3 streaming feedback, B4 page pools, B5 instance
///        table) plus their GPU half (feedback compaction and instance delta scatter).
///
/// HOW A CONSUMER USES IT (zero cross-plugin `.lib`):
/// ```cpp
/// #include <StreamingCore/IStreamingCore.h>
/// if (Maho::IStreamingCoreService* Core = Maho::GetStreamingCore()) {
///     Maho::FShaderBindingRegistry& Bindings = Core->GetBindingRegistry();
/// }
/// else {
///     // No StreamingCore.dll: every base class above is HEADER-ONLY, so a consumer keeps its own local
///     // instance and simply loses the process-wide conflict checking. That is a graceful degradation, not
///     // a failure -- exactly the contract the other five mechanisms follow.
/// }
/// ```
///
/// WHY THE SERVICE ALSO OWNS GPU STATE
///   The GPU half is not a convenience wrapper: the compaction pass and the instance scatter pass must run
///   on ONE set of resident buffers (a per-consumer copy would duplicate a 16 MB feedback ring and a
///   1.6 MB instance table per subsystem), and their pipelines must come from ONE GLSL compile. So the DLL
///   owns the buffers and the two kernels, and a consumer records `RunFeedbackCompactionBurst` /
///   `UploadInstanceTable` into its own command list. Nothing here creates a second thread, a second device
///   or a private queue: it is pure recording on the caller's list, which is what keeps the
///   "no blocking upload / no blocking readback in a steady-state frame" gate satisfiable.
///
/// @note Every method is `noexcept` unless it can legitimately allocate or fail; the two "Run"/"Upload"
///       entry points return `false` (and count the reason) rather than throwing.
#pragma once

#include <StreamingCore/InstanceTable.h>
#include <StreamingCore/PageAllocator.h>
#include <StreamingCore/ShaderBindingRegistry.h>
#include <StreamingCore/StreamingFeedback.h>

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) GPU entry-point descriptions / results
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What one feedback compaction burst must simulate and how large its hash table is.
struct FStreamingFeedbackCompactionDesc
{
	/// @brief The simulated pixel flood (CPU twin: `SimulateStreamingFeedbackRequest`).
	FStreamingFeedbackSimulation Simulation;

	/// @brief Buckets in the GPU open-addressing table; rounded up to a power of two by the module.
	///
	/// Must be `>= Simulation.GetUniqueRequestCount()` with some headroom, or the probe budget is what
	/// decides who overflows. The module refuses a table that cannot hold the burst (counted, not clamped).
	std::uint32_t BucketCount = 8192u;

	/// @brief Linear-probe budget per thread (`32`, UE's `MaxLinearProbingSteps`).
	std::uint32_t MaxProbeSteps = 32u;
};

/// @brief What one feedback compaction burst produced (filled by `LockFeedbackCompaction`).
struct FStreamingFeedbackCompactionResult
{
	std::vector<FStreamingRequestGpu> Requests;
	/// @brief The GPU hash key of each emitted request, in the same order (diagnostics / a CPU audit).
	std::vector<std::uint32_t>        RequestKeys;
	std::uint32_t                     TotalHits           = 0;
	std::uint32_t                     OverflowCount       = 0;
	std::uint32_t                     LostPages           = 0;
	std::uint32_t                     ClaimedBuckets      = 0;
	std::uint32_t                     ExpectedUniqueCount = 0;
	std::uint32_t                     DrainFrames         = 0;
	std::uint64_t                     Epoch               = 0;
};

/// @brief What one instance-table readback produced.
struct FInstanceTableReadback
{
	std::vector<FUnifiedInstanceBoundsGpu> Bounds;
	std::vector<FUnifiedInstanceMetaGpu>   Meta;
	std::uint32_t                          Capacity  = 0;
	std::uint32_t                          LiveCount = 0;
	std::uint64_t                          Epoch     = 0;
	std::uint32_t                          DrainFrames = 0;
};

/// @brief The plugin's GPU-side observable counters (plain words: they cross the DLL boundary as bytes).
struct FStreamingCoreGpuStats
{
	// ── W1-2: feedback compaction ────────────────────────────────────────────────────────
	std::uint64_t FeedbackBursts           = 0;
	std::uint64_t FeedbackRequestsProduced = 0;
	std::uint64_t FeedbackUniqueRequests   = 0;
	std::uint64_t FeedbackOverflow         = 0;
	std::uint64_t FeedbackLostPages        = 0;
	std::uint64_t FeedbackDispatches       = 0;
	std::uint64_t FeedbackBytesReadBack    = 0;

	// ── W1-2: the 4-deep readback ring ───────────────────────────────────────────────────
	std::uint64_t ReadbackQueued       = 0;
	std::uint64_t ReadbackDrained      = 0;
	std::uint64_t ReadbackDeferred     = 0;
	std::uint64_t ReadbackRingFull     = 0;
	std::uint64_t ReadbackBlocking     = 0; ///< always `0`: every slot is persistently mapped
	std::uint64_t ReadbackBytesDrained = 0;

	// ── W1-4: the instance table ─────────────────────────────────────────────────────────
	std::uint64_t InstanceScatterPasses      = 0;
	std::uint64_t InstanceRowsScattered      = 0;
	std::uint64_t InstanceDeltaBytes         = 0;
	std::uint64_t InstanceFullBytes          = 0;
	std::uint64_t InstanceGrowthReallocations = 0;
	std::uint64_t InstanceOverflowRows       = 0;
	std::uint64_t InstanceBlockingUploads    = 0; ///< `CpuToGpu` memcpy only: stays `0`

	// ── Resource accounting (0 leaked handles is asserted against `GpuBufferLeaks == 0`) ──
	std::uint64_t GpuBuffersCreated    = 0;
	std::uint64_t GpuBuffersReleased   = 0;
	std::uint64_t GpuPipelinesCreated  = 0;
	std::uint64_t GpuPipelinesReleased = 0;
	std::uint32_t GpuBufferLeaks       = 0;
	std::uint32_t GpuPipelineLeaks     = 0;
};

static_assert(std::is_trivially_copyable_v<FStreamingCoreGpuStats>,
	"the GPU stats block is copied out by value across the DLL boundary");

/// @brief The GPU handles the plugin currently owns (diagnostics / a consumer's own BDA plumbing).
struct FStreamingCoreGpuHandles
{
	FRHIBufferHandle InstanceBoundsBuffer{};
	FRHIBufferHandle InstanceMetaBuffer{};
	FRHIBufferHandle InstanceCustomDataBuffer{};
	FRHIBufferHandle InstanceDeltaBuffer{};
	std::uint32_t    InstanceCapacity = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The anonymous `StreamingCore` service (implemented by `StreamingCore.dll`).
class IStreamingCoreService
{
public:
	virtual ~IStreamingCoreService() = default;

	// ── B2: the binding registry ─────────────────────────────────────────────────────────

	/// @brief The ONE process-wide binding registry (see `FShaderBindingRegistry`).
	[[nodiscard]] virtual FShaderBindingRegistry& GetBindingRegistry() noexcept = 0;
	[[nodiscard]] virtual const FShaderBindingRegistry& GetBindingRegistry() const noexcept = 0;

	/// @brief The ABI revision of every shared structure this plugin owns.
	[[nodiscard]] virtual std::uint32_t GetAbiVersion() const noexcept = 0;

	/// @brief Fills the unified Set 0 block from the CURRENT GPU state (`0` addresses when no device).
	/// @param RHI Nullable: passing `nullptr` is legal and is exactly how a CPU-only host asks for the
	///            no-device form (every address `0`, every bindless slot `KInvalidBindlessIndex`).
	/// @param SubmitEpoch The epoch the block will be consumed in (recorded in `Reserved` for stale gating).
	/// @return `false` when no device is available; `Out` is still filled with the ABI + table counts.
	virtual bool BuildSceneGlobalBindings(const IRHI* RHI, std::uint64_t SubmitEpoch,
		FSceneGlobalBindingsUbo& Out) const = 0;

	// ── B3: GPU feedback compaction ─────────────────────────────────────────────────────

	/// @brief Records the whole burst (produce -> hash -> finalize -> readback) into `List`.
	///
	/// The caller owns the submit; the module owns the buffers, the pipelines and the readback ring. Every
	/// dispatch is preceded by an explicit `BufferBarrier`, so the three passes never observe a partially
	/// cleared table.
	/// @return `false` when there is no device / the GLSL failed to compile / the table is too small.
	virtual bool RunFeedbackCompactionBurst(IRHI& RHI, IRHICommandList& List,
		const FStreamingFeedbackCompactionDesc& Desc, std::uint64_t SubmitEpoch) = 0;

	/// @brief Non-blocking drain of the most recent burst (`DeferredDrains++` when it is not ready yet).
	virtual bool LockFeedbackCompaction(IRHI& RHI, FStreamingFeedbackCompactionResult& OutResult) = 0;

	// ── B5: the instance table's GPU half ───────────────────────────────────────────────

	/// @brief Records the delta scatter for every dirty row of `Table` and CLEARS the dirty set.
	///
	/// The first call after a grow reallocates the resident `GpuOnly` tables (the old handles are retired
	/// through `FRHIDeferredDestroyQueue`, never freed in flight) and performs a full upload; every later
	/// call uploads only the dirty rows (`176 B` each) into the `CpuToGpu` delta buffer and scatters them.
	virtual bool UploadInstanceTable(IRHI& RHI, IRHICommandList& List, FUnifiedInstanceTable& Table,
		std::uint64_t SubmitEpoch) = 0;

	/// @brief Non-blocking readback of the resident bounds + meta tables (a spot-check / a tool).
	virtual bool LockInstanceTable(IRHI& RHI, FInstanceTableReadback& OutResult) = 0;

	/// @brief The resident instance-table handles (`Capacity` is what the GPU buffers are sized for).
	[[nodiscard]] virtual FStreamingCoreGpuHandles GetInstanceGpuHandles() const noexcept = 0;

	// ── Observation / lifetime ──────────────────────────────────────────────────────────

	[[nodiscard]] virtual const FStreamingCoreGpuStats& GetGpuStats() const noexcept = 0;
	[[nodiscard]] virtual bool IsGpuReady() const noexcept = 0;

	/// @brief Releases every GPU object this plugin owns (idempotent; call before the device goes away).
	/// @return How many handles were retired.
	virtual std::size_t ShutdownGpu(IRHI& RHI) = 0;
};

/// @brief Anonymous cross-DLL lookup of the streaming-core service (`nullptr` when it is not installed).
[[nodiscard]] inline IStreamingCoreService* GetStreamingCore() noexcept
{
	return GetService<IStreamingCoreService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The consumer-facing façade (header-only: zero `.lib`, works with no DLL installed)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What a consumer gets: the shared service, or a private fallback that behaves identically minus
///        the cross-plugin conflict checks.
///
/// A subsystem writes `FStreamingCoreAccess Core; Core.Bind();` once at startup and then uses
/// `Core.Bindings()` / `Core.Instances()` without a null check anywhere on the hot path. When
/// `StreamingCore.dll` is missing, `Bindings()` returns a private registry that still refuses duplicates
/// and ABI mismatches inside that subsystem -- a graceful degradation, never a crash.
class FStreamingCoreAccess
{
public:
	/// @brief Resolves the anonymous service (call once per frame boundary so a hot-reload is picked up).
	void Bind() noexcept { Service = GetStreamingCore(); }

	[[nodiscard]] IStreamingCoreService* GetService() const noexcept { return Service; }
	[[nodiscard]] bool IsShared() const noexcept { return Service != nullptr; }

	/// @brief The shared registry when installed, else this access object's private one.
	[[nodiscard]] FShaderBindingRegistry& Bindings() noexcept
	{
		return (Service != nullptr) ? Service->GetBindingRegistry() : LocalRegistry;
	}

	/// @brief This access object's instance table (the CPU half is always local by design: the SERVICE owns
	///        the resident GPU tables and `UploadInstanceTable` takes the consumer's table, so two consumers
	///        never fight over one CPU mirror).
	[[nodiscard]] FUnifiedInstanceTable& Instances() noexcept { return LocalInstances; }

private:
	IStreamingCoreService* Service = nullptr;
	FShaderBindingRegistry LocalRegistry;
	FUnifiedInstanceTable  LocalInstances;
};

/// @brief The engine's well-known shared-struct ABI table (registered by the module at startup).
///
/// Six subsystems reference these names; a build that changes one of the layouts without bumping
/// `KStreamingCoreAbiVersion` makes `FShaderBindingRegistry::ValidateAbi` fail at the FIRST consumer that
/// checks, instead of producing a silently mis-read buffer.
struct FEngineShaderAbiDesc
{
	std::string_view StructName;
	std::uint32_t    StructByteSize;
	std::uint32_t    OwnerScope; ///< `EShaderPassScopeType` as an integer (a plain word keeps this POD)
};

inline constexpr FEngineShaderAbiDesc KEngineShaderAbis[] = {
	{ "FSceneGlobalBindingsUbo", sizeof(FSceneGlobalBindingsUbo),
		static_cast<std::uint32_t>(EShaderPassScopeType::Global) },
	{ "FStreamingRequestGpu", sizeof(FStreamingRequestGpu),
		static_cast<std::uint32_t>(EShaderPassScopeType::StreamingCore) },
	{ "FUnifiedInstanceBoundsGpu", sizeof(FUnifiedInstanceBoundsGpu),
		static_cast<std::uint32_t>(EShaderPassScopeType::StreamingCore) },
	{ "FUnifiedInstanceMetaGpu", sizeof(FUnifiedInstanceMetaGpu),
		static_cast<std::uint32_t>(EShaderPassScopeType::StreamingCore) },
	{ "FUnifiedInstanceCustomDataGpu", sizeof(FUnifiedInstanceCustomDataGpu),
		static_cast<std::uint32_t>(EShaderPassScopeType::StreamingCore) },
	{ "FUnifiedInstanceScatterRowGpu", sizeof(FUnifiedInstanceScatterRowGpu),
		static_cast<std::uint32_t>(EShaderPassScopeType::StreamingCore) },
};

/// @brief How many engine-wide shared structs the ABI table carries.
inline constexpr std::size_t KEngineShaderAbiCount = sizeof(KEngineShaderAbis) / sizeof(KEngineShaderAbis[0]);

} // namespace Maho
