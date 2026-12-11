/// @file
/// @brief Anonymous `SpatialAccel.dll`: the pure spatial-acceleration mechanism behind `ISpatialAccelService`.
///
/// Structure (why it is shaped this way):
///   - **The module is a THIN ADAPTER.** Every builder and every query lives in `BvhBuilder.h` as a pure
///     function over value types, so the algorithms are unit-testable through the same header the plugin
///     installs and the service only forwards to them. There is no cached tree, no lock and no state a
///     query could observe: a caller owns its `FSpatialBvh` (a value) and this plugin owns nothing but
///     the small ledger + retire queue below.
///   - **The GPU ledger is the only state.** `UploadBvhToGpu` reuses a buffer that is already large
///     enough, so the ledger maps a live handle to the bytes it was created with. A generation bump (a
///     destroyed handle recycled by the RHI) makes the key miss, which is exactly the behaviour we want:
///     a stale entry can never make the plugin believe a fresh buffer is big enough.
///   - **No device at Startup.** The plugin installs in a CLI / server process with no RHI at all, which
///     is why the upload pair takes the device as an argument instead of resolving `GetRHI()` itself.
///
/// Wave 0 / W0-4 resource safety (SA-12), and why it is written the way it is:
///   - `EnsureBuffer` CREATES the replacement FIRST and only retires the old handle once the new one is
///     live. The previous order (`Release` then `Create`) destroyed a working buffer and then cleared the
///     caller's handle when the allocation failed, so one OOM on a mid-size scene left the consumer with
///     NO tree and no way to tell "not resident" from "never uploaded".
///   - A retired handle goes into `FRHIDeferredDestroyQueue`, never straight into `DestroyBuffer`: the
///     submission that last referenced it may still be in flight, and freeing underneath it is the
///     classic Vulkan validation error / GPU fault. The queue gates on a monotonic frame epoch with three
///     epochs of slack, so a steady-state `Flush` never waits.
///   - `Shutdown` flushes the queue after `WaitIdle`, so "0 leaked handles" is a fact the module can log
///     instead of a promise.
///
/// Diagnostics (red line §0.6, "zero silent failure"): every `return false` path below increments a
/// `Diag` counter and, for a condition that could repeat every frame, emits ONE throttled warning.
/// Counter mapping of this subsystem:
///   - `StackOverflow`  -> a tree too deep for the standard GPU traversal stack (`MaxDepth > 60`).
///   - `Overflow`       -> a resource/contract refusal: an empty tree handed to the upload, a device
///                         buffer that could not be created, an upload the device rejected, a full build /
///                         dynamic-tree handle table, an unusable serialization blob.
///   - `UploadedBytes`  -> the bytes that actually reached the device (nodes + indices + exact AABBs).
///   - `Micros`         -> the wall-clock time the time-sliced builder spent (task SA-04 observability).
///   - `DirtyCount`     -> how many 64 KB node segments are waiting for their incremental upload (SA-08).
/// The throttle event id distinguishes the `Overflow` cases, so a log line is never ambiguous.
///
/// Wave 2 / Task W2-3 additions (SA-04 / SA-06 / SA-07 / SA-08 / SA-09 / SA-10):
///   - `FStaticBvhBuild` handles (`BeginStaticBvhBuildAsync` / `ProgressStaticBvhBuild` /
///     `FinalizeStaticBvhBuild`) hold a resumable state machine, NOT a thread: nothing here ever builds on
///     a worker, and the optional `FTaskSystem` only ever receives short-lived SLICE closures with no
///     memory claims (each slice writes its own private buffer, which is what keeps the build deterministic).
///   - `FDynamicBvh` handles own the incremental trees; their 64 KB dirty segments are uploaded through the
///     same create-first / retire-last buffer discipline as the static upload, but a partial
///     `UploadBuffer(offset)` per dirty span instead of one whole-array copy.
///   - Handles are plain nonzero counters (`0` == "no handle"), so a stale handle is a miss in the table and
///     never a dangling pointer.
#include "BvhBuilder.h"
#include "BvhSerialize.h"
#include "DynamicBvh.h"

#include <Core/Module/Module.h>
#include <Core/Task/TaskSystem.h>
#include <Diag/IDiag.h>
#include <Log/ILog.h>
#include <RHI/RHIDeferredDestroy.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Maho::SpatialAccel
{

namespace
{

/// @brief The byte size of one `FSpatialBvhNode` (`static_assert`ed in the public header).
inline constexpr std::uint64_t KNodeBytes = sizeof(FSpatialBvhNode);

/// @brief The byte size of one primitive index.
inline constexpr std::uint64_t KPrimBytes = sizeof(std::uint32_t);

/// @brief The byte size of one exact per-primitive AABB (`2 x vec4`).
inline constexpr std::uint64_t KPrimAabbBytes = sizeof(FSpatialPrimAabbGpu);

/// @brief The `Diag` subsystem name every counter / warning of this plugin is filed under.
inline constexpr std::string_view KDiagSubsystem = "SpatialAccel";

/// @brief `Diag` event ids (the throttle key is `(Subsystem, EventId)`).
inline constexpr std::uint32_t KDiagEventDepthRejected  = 1u;
inline constexpr std::uint32_t KDiagEventCreateFailed   = 2u;
inline constexpr std::uint32_t KDiagEventUploadFailed   = 3u;
inline constexpr std::uint32_t KDiagEventEmptyTree      = 4u;
inline constexpr std::uint32_t KDiagEventBuildPoolFull  = 5u;
inline constexpr std::uint32_t KDiagEventBuildRejected  = 6u;
inline constexpr std::uint32_t KDiagEventTreePoolFull   = 7u;
inline constexpr std::uint32_t KDiagEventTreeRejected   = 8u;
inline constexpr std::uint32_t KDiagEventSerializeFailed = 9u;
inline constexpr std::uint32_t KDiagEventDeserializeFailed = 10u;
inline constexpr std::uint32_t KDiagEventPairsRejected  = 11u;

/// @brief Frames between two emissions of the same throttled warning (about 10 s at 60 fps).
inline constexpr std::uint64_t KDiagThrottleFrames = 600u;

/// @brief How many concurrent time-sliced builds one process may keep alive (a small, honest ceiling).
inline constexpr std::size_t KMaxAsyncBuilds = 64u;

/// @brief How many incremental dynamic trees one process may keep alive.
inline constexpr std::size_t KMaxDynamicTrees = 64u;

/// @brief The handle value that means "none" (`0` is never handed out).
inline constexpr std::uint32_t KNoHandle = 0u;

/// @brief Packs a live RHI handle into a ledger key (`Index | Generation << 32`).
[[nodiscard]] std::uint64_t MakeHandleKey(FRHIBufferHandle Handle) noexcept
{
	return static_cast<std::uint64_t>(Handle.Index)
		| (static_cast<std::uint64_t>(Handle.Generation) << 32u);
}

/// @brief The bridge between `Detail::FSpatialParallelExecutor` and the host's single `FTaskSystem`.
///
/// The builder never sees `FTaskSystem`: it sees a C function pointer plus an opaque user value, which keeps
/// `BvhBuilder.h` a pure-CPU, dependency-free header and makes the parallel path testable with a trivial
/// "run them in reverse order" launcher (the merge is in slice-INDEX order, so the result cannot change).
///
/// Two hard rules are enforced here, not documented and hoped for:
///   1. **Never a private thread pool.** Every slice is an `FTaskSystem::AddTask` closure, so it runs on the
///      host's workers under the host's frame accounting.
///   2. **Never a silent serial fallback that changes the answer.** Without a task system, or before its
///      first `Advance` (`Frame() == 0`, where `AddTask` would trip the host's own contract check), the loop
///      below executes the slices IN ORDER on the calling thread -- the same work, the same merge order,
///      the same bytes.
void LaunchParallelSlices(void* LaunchUser, std::size_t ChunkCount, Detail::FSpatialParallelChunkFn Body,
	void* BodyUser)
{
	FTaskSystem* const Tasks = static_cast<FTaskSystem*>(LaunchUser);
	if (Tasks == nullptr || Tasks->Frame() == 0u || ChunkCount == 0u)
	{
		for (std::size_t Chunk = 0; Chunk < ChunkCount; ++Chunk)
		{
			Body(BodyUser, Chunk);
		}
		return;
	}

	std::vector<Maho::FTaskHandle> Handles;
	Handles.reserve(ChunkCount);
	for (std::size_t Chunk = 0; Chunk < ChunkCount; ++Chunk)
	{
		// Mode-2 dynamic task with NO memory claims: each slice writes only its own private slot of the
		// caller's chunk array, so two slices can never conflict and the host ledger has nothing to order.
		Handles.push_back(Tasks->AddTask("SpatialAccel.BuildSlice",
			[Body, BodyUser, Chunk](FTaskBuilder&)
			{
				return [Body, BodyUser, Chunk]() { Body(BodyUser, Chunk); };
			}));
	}
	for (const Maho::FTaskHandle Handle : Handles)
	{
		Tasks->Wait(Handle);
	}
}

} // namespace

/// @brief The anonymous `SpatialAccel` module: `IModule` + `ISpatialAccelService`.
class FSpatialAccelModule final
	: public Maho::IModule
	, public Maho::ISpatialAccelService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── ISpatialAccelService: builders ────────────────────────────────────────────────────────
	bool BuildStaticBvh(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh) override;
	bool BuildDynamicLBVH(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh) override;
	bool RefitBvh(FSpatialBvh& Bvh) override;
	bool RefitBvh(FSpatialBvh& Bvh, std::span<const FSpatialAabb> UpdatedPrimBounds) override;

	// ── ISpatialAccelService: queries ─────────────────────────────────────────────────────────
	bool QueryRay(const FSpatialBvh& Bvh, const FSpatialRay& Ray, FSpatialHit& OutHit) const override;
	bool QueryFrustum(const FSpatialBvh& Bvh, std::span<const FVec4> Planes,
		std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats) const override;
	bool QuerySphere(const FSpatialBvh& Bvh, const FVec3& Center, float Radius,
		std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats) const override;

	// ── ISpatialAccelService: GPU (legacy cull-only pair) ─────────────────────────────────────
	bool UploadBvhToGpu(IRHI& Device, const FSpatialBvh& Bvh, FRHIBufferHandle& InOutNodeBuffer,
		FRHIBufferHandle& InOutPrimBuffer) override;
	void DestroyGpuBvh(IRHI& Device, FRHIBufferHandle& NodeBuffer, FRHIBufferHandle& PrimBuffer) override;

	// ── ISpatialAccelService: the appended W0-4 ABI ───────────────────────────────────────────
	/// @brief Drains the deferred GPU-buffer queue while the device is still alive (idempotent).
	void Shutdown() override;
	bool QueryRayEx(const FSpatialBvh& Bvh, const FSpatialRay& Ray, FSpatialHit& OutHit,
		FSpatialQueryStats* OutStats, ESpatialTraversalOrderType Order) const override;
	bool UploadBvhToGpu(IRHI& Device, const FSpatialBvh& Bvh, FSpatialGpuBvh& InOutGpu,
		bool bUploadExactPrimAabbs) override;
	void DestroyGpuBvh(IRHI& Device, FSpatialGpuBvh& InOutGpu) override;
	[[nodiscard]] bool HasExactPrimAabbs(const FSpatialBvh& Bvh) const noexcept override;
	[[nodiscard]] std::uint32_t GetPendingDestroyCount() const noexcept override;

	// ── ISpatialAccelService: the appended W2-3 ABI (SA-04 / SA-06 / SA-07 / SA-08 / SA-09 / SA-10) ──
	[[nodiscard]] bool BeginStaticBvhBuildAsync(std::span<const FSpatialAabb> Bounds,
		std::uint32_t& OutBuild) override;
	[[nodiscard]] bool ProgressStaticBvhBuild(std::uint32_t Build, double BudgetMs,
		FSpatialBuildProgress& OutProgress) override;
	[[nodiscard]] bool FinalizeStaticBvhBuild(std::uint32_t Build, FSpatialBvh& OutBvh) override;
	void AbortStaticBvhBuild(std::uint32_t Build) override;
	void SetTaskSystem(FTaskSystem* Tasks) noexcept override;

	[[nodiscard]] std::uint32_t CreateDynamicBvh(std::span<const FSpatialAabb> Bounds,
		const FSpatialFatAabbConfig& Config) override;
	void DestroyDynamicBvh(std::uint32_t DynamicBvh) override;
	[[nodiscard]] std::uint32_t DynamicInsert(std::uint32_t DynamicBvh,
		const FSpatialAabb& Bounds) override;
	[[nodiscard]] bool DynamicUpdate(std::uint32_t DynamicBvh, std::uint32_t Primitive,
		const FSpatialAabb& Bounds) override;
	[[nodiscard]] bool DynamicRemove(std::uint32_t DynamicBvh, std::uint32_t Primitive) override;
	[[nodiscard]] const FSpatialBvh* GetDynamicBvhTree(std::uint32_t DynamicBvh) const override;
	[[nodiscard]] FSpatialDynamicBvhStats GetDynamicBvhStats(std::uint32_t DynamicBvh) const override;
	[[nodiscard]] std::uint32_t GetDirtySegmentCount(std::uint32_t DynamicBvh) const override;
	bool UploadDirtyBvhSegmentsToGpu(IRHI& Device, std::uint32_t DynamicBvh, FSpatialGpuBvh& InOutGpu,
		bool bUploadExactPrimAabbs, bool bForceFullUpload,
		FSpatialSegmentUploadStats* OutStats) override;

	[[nodiscard]] bool QuerySweep(const FSpatialBvh& Bvh, const FVec3& BoxHalfExtents,
		const FVec3& RayOrigin, const FVec3& RayDir, float MaxDist, FSpatialHit& OutHit,
		FSpatialQueryStats* OutStats) const override;
	[[nodiscard]] bool QueryPairs(const FSpatialBvh& BvhA, const FSpatialBvh& BvhB,
		std::vector<std::uint32_t>& OutPairs, bool bIncludeGlobalPayloads) const override;
	[[nodiscard]] bool QueryRayStackless(const FSpatialBvh& Bvh, const FSpatialRay& Ray,
		FSpatialHit& OutHit, FSpatialQueryStats* OutStats) const override;
	[[nodiscard]] bool ValidateBvh(const FSpatialBvh& Bvh,
		std::uint32_t* OutFirstBadNode) const override;
	[[nodiscard]] bool SerializeBvh(const FSpatialBvh& Bvh,
		std::vector<std::byte>& OutBytes) const override;
	[[nodiscard]] bool DeserializeBvh(std::span<const std::byte> Bytes,
		FSpatialBvh& OutBvh) const override;
	[[nodiscard]] std::uint32_t GetGlobalPayloadCount(const FSpatialBvh& Bvh) const noexcept override;

private:
	/// @brief The shared upload body (both entry points land here, so they cannot drift).
	///
	/// On `false` the handles in `InOutGpu` are either UNCHANGED or still valid: a create that fails
	/// leaves the previous buffer alive (the whole point of the create-first order).
	/// @param Memory How the two (or three) buffers are written: `CpuToGpu` for the per-frame-refit scene
	///        TLAS, `GpuOnly` for a structure that is uploaded once. See `EnsureBuffer`.
	[[nodiscard]] bool UploadBuffers(IRHI& Device, const FSpatialBvh& Bvh, FSpatialGpuBvh& InOutGpu,
		bool bUploadExactPrimAabbs, ERHIMemoryUsage Memory);

	/// @brief The live dynamic tree of a handle (`nullptr` for an unknown / destroyed handle).
	///
	/// One const overload that hands out a MUTABLE tree on purpose: the accessor is what refreshes the
	/// derived state (`MissLink`, `MaxDepth`) an incremental edit leaves behind, and that refresh is part of
	/// reading the tree -- not an unrelated mutation. The API contract is "the reference dies with the
	/// handle", which constness on this table would not express anyway.
	[[nodiscard]] Detail::FDynamicBvh* FindDynamicTree(std::uint32_t DynamicBvh) const noexcept;

	/// @brief Hands the next nonzero handle out (`0` is reserved for "no handle").
	[[nodiscard]] std::uint32_t NextHandle() noexcept { return NextHandleId++; }

	/// @brief Creates (or keeps) one device buffer holding at least `Bytes`.
	///
	/// @param Memory How the buffer will be WRITTEN. `GpuOnly` (+ `TransferDst`) is for a structure
	///        uploaded once (a static BVH: one blocking staging round trip at build time is the documented
	///        cost). `CpuToGpu` is for a structure that is REWRITTEN EVERY FRAME -- the `GPUDriven` scene
	///        TLAS, which a moving scene refits per frame -- so the write is a `memcpy` into persistently
	///        mapped memory and NEVER a fence wait (R16: no blocking transfer on the per-frame path).
	/// Create-first / retire-last (SA-12): the OLD handle is pushed to the deferred-destroy queue only
	/// after the new buffer exists, and a failed creation returns `false` with `InOutBuffer` untouched.
	[[nodiscard]] bool EnsureBuffer(IRHI& Device, std::uint64_t Bytes, std::string_view DebugName,
		FRHIBufferHandle& InOutBuffer, ERHIMemoryUsage Memory);

	/// @brief The bytes a live handle was created with (`0` when the ledger has no entry).
	[[nodiscard]] std::uint64_t GetBufferBytes(FRHIBufferHandle Buffer) const noexcept;

	/// @brief Retires one handle (when valid) through the deferred-destroy queue and clears it.
	void RetireBuffer(IRHI& Device, FRHIBufferHandle& Buffer);

	/// @brief Live GPU buffer handle -> the bytes it was created with (see the file header).
	std::unordered_map<std::uint64_t, std::uint64_t> GpuBufferBytes;

	/// @brief Buffers this plugin created and retired, waiting for their epoch gate (0 leak policy).
	FRHIDeferredDestroyQueue DeferredDestroy;

	/// @brief The in-flight time-sliced builds, keyed by handle (`unique_ptr`: a stable address, no moves).
	std::unordered_map<std::uint32_t, std::unique_ptr<Detail::FStaticBvhBuild>> AsyncBuilds;

	/// @brief The live incremental dynamic trees, keyed by handle.
	std::unordered_map<std::uint32_t, std::unique_ptr<Detail::FDynamicBvh>> DynamicTrees;

	/// @brief The optional host task system the parallel bin / partition slices run on.
	FTaskSystem* Tasks = nullptr;

	/// @brief The C-ABI view of `Tasks` the pure-CPU builder consumes.
	Detail::FSpatialParallelExecutor Executor;

	/// @brief The next handle to hand out (`0` is never used).
	std::uint32_t NextHandleId = 1u;
};

// ── IModule ──────────────────────────────────────────────────────────────────────────────────────

bool FSpatialAccelModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetSpatialAccel() != nullptr)
	{
		MAHO_LOG_ERROR("SpatialAccel",
			"an ISpatialAccelService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::ISpatialAccelService>(this))
	{
		MAHO_LOG_ERROR("SpatialAccel", "the ISpatialAccelService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("SpatialAccel",
		"spatial acceleration installed (64 B BVH2: 16-bin SAH / Morton LBVH / in-place refit + exact "
		"ray, frustum and sphere queries; TOI near-first traversal; exact GPU ray with per-primitive "
		"AABBs; deferred GPU buffer destruction; 1 ms time-sliced SAH build with optional host-task "
		"parallel slices; incremental fat-AABB dynamic tree with 64 KB dirty-segment uploads; stackless "
		"MissLink ray walk; GlobalPayloads bypass; swept and pair queries; versioned serialization)");
	return true;
}

void FSpatialAccelModule::Shutdown()
{
	// The QUEUE, not the caller, owns every retired handle (`DestroyGpuBvh` cleared the caller's copy).
	// `WaitIdle` first: the epoch gate below is a proof, but the device is about to be reused by the
	// caller's next phase, and one synchronous wait at a teardown boundary is the correct trade. The
	// flush then releases everything -- `Pending` AND `Quarantine` -- so the live handle count is 0.
	if (!DeferredDestroy.IsEmpty())
	{
		if (IRHI* const Device = Maho::GetRHI())
		{
			Device->WaitIdle();
			const std::size_t Released = DeferredDestroy.FlushAllAfterWaitIdle(*Device);
			MAHO_LOG_INFO("SpatialAccel", "released {} retired GPU buffer(s) at shutdown", Released);
			(void)Released; // a Shipping build compiles the log away; the count is still drained above
		}
		else
		{
			// No device means no GPU object left to free: the handles refer to a destroyed device.
			MAHO_LOG_WARN("SpatialAccel",
				"{} retired GPU buffer(s) outlived the device; there is nothing to destroy without an RHI",
				DeferredDestroy.GetPendingCount());
		}
	}
	GpuBufferBytes.clear();
}

void FSpatialAccelModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::ISpatialAccelService>(this);
	// Every handle this module handed out dies with it: a build that was still mid-flight and every
	// incremental tree. Their GPU handles were never owned by these tables (the caller holds each
	// `FSpatialGpuBvh`), so this releases CPU state only -- and the log says how much of it there was.
	if (!AsyncBuilds.empty() || !DynamicTrees.empty())
	{
		MAHO_LOG_INFO("SpatialAccel", "dropping {} in-flight build(s) and {} dynamic tree(s) at unload",
			AsyncBuilds.size(), DynamicTrees.size());
	}
	AsyncBuilds.clear();
	DynamicTrees.clear();
	Tasks           = nullptr;
	Executor.Launch = nullptr;
	Executor.User   = nullptr;
	// Idempotent: a consumer that already called the service-level `Shutdown` at a frame boundary has
	// drained the queue, so this is a no-op. If it did NOT, this is still the last chance while the RHI
	// service may be alive -- and the log says exactly how many handles it had to reclaim.
	Shutdown();
	MAHO_LOG_INFO("SpatialAccel", "shut down");
}

// ── Builders / queries: straight forwarding to the pure functions ───────────────────────────────

bool FSpatialAccelModule::BuildStaticBvh(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh)
{
	return Detail::BuildStaticBvh(Bounds, OutBvh);
}

bool FSpatialAccelModule::BuildDynamicLBVH(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh)
{
	return Detail::BuildDynamicLbvh(Bounds, OutBvh);
}

bool FSpatialAccelModule::RefitBvh(FSpatialBvh& Bvh)
{
	return Detail::RefitBvh(Bvh);
}

bool FSpatialAccelModule::RefitBvh(FSpatialBvh& Bvh, std::span<const FSpatialAabb> UpdatedPrimBounds)
{
	return Detail::RefitBvh(Bvh, UpdatedPrimBounds);
}

bool FSpatialAccelModule::QueryRay(const FSpatialBvh& Bvh, const FSpatialRay& Ray,
	FSpatialHit& OutHit) const
{
	return Detail::QueryRay(Bvh, Ray, OutHit);
}

bool FSpatialAccelModule::QueryRayEx(const FSpatialBvh& Bvh, const FSpatialRay& Ray,
	FSpatialHit& OutHit, FSpatialQueryStats* OutStats, ESpatialTraversalOrderType Order) const
{
	return Detail::QueryRay(Bvh, Ray, OutHit, OutStats, Order);
}

bool FSpatialAccelModule::QueryFrustum(const FSpatialBvh& Bvh, std::span<const FVec4> Planes,
	std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats) const
{
	return Detail::QueryFrustum(Bvh, Planes, OutPrimitiveIds, OutStats);
}

bool FSpatialAccelModule::QuerySphere(const FSpatialBvh& Bvh, const FVec3& Center, float Radius,
	std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats) const
{
	return Detail::QuerySphere(Bvh, Center, Radius, OutPrimitiveIds, OutStats);
}

bool FSpatialAccelModule::HasExactPrimAabbs(const FSpatialBvh& Bvh) const noexcept
{
	// The CPU always holds one exact bound per primitive, so the capability is "is there a tree at all".
	return !Bvh.PrimBounds.empty();
}

std::uint32_t FSpatialAccelModule::GetPendingDestroyCount() const noexcept
{
	return static_cast<std::uint32_t>(DeferredDestroy.GetPendingCount());
}

// ── GPU upload ──────────────────────────────────────────────────────────────────────────────────

std::uint64_t FSpatialAccelModule::GetBufferBytes(FRHIBufferHandle Buffer) const noexcept
{
	if (!Buffer.IsValid())
	{
		return 0;
	}
	const auto Found = GpuBufferBytes.find(MakeHandleKey(Buffer));
	return (Found != GpuBufferBytes.end()) ? Found->second : 0;
}

bool FSpatialAccelModule::EnsureBuffer(IRHI& Device, std::uint64_t Bytes, std::string_view DebugName,
	FRHIBufferHandle& InOutBuffer, ERHIMemoryUsage Memory)
{
	if (Bytes == 0)
	{
		return false;
	}
	if (InOutBuffer.IsValid() && GetBufferBytes(InOutBuffer) >= Bytes)
	{
		return true;
	}

	// CREATE FIRST (SA-12). The replacement is live before the old handle is touched, so a failed
	// allocation leaves a working buffer -- and the caller's handle -- exactly as it was.
	FRHIBufferDesc Desc{};
	Desc.SizeBytes = Bytes;
	// A persistently mapped buffer is written by the CPU (`UploadBuffer` == memcpy + flush), so it needs
	// no `TransferDst`: staging a copy INTO it would be the very round trip this usage exists to avoid.
	Desc.Usage     = (Memory == ERHIMemoryUsage::CpuToGpu)
		? ERHIBufferUsage::Storage
		: (ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst);
	Desc.Memory    = Memory;
	Desc.DebugName = DebugName;
	const FRHIBufferHandle NewBuffer = Device.CreateBuffer(Desc);
	if (!NewBuffer.IsValid())
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventCreateFailed, KDiagThrottleFrames,
			"a SpatialAccel device buffer could not be created; the previous buffer stays live");
		MAHO_LOG_ERROR("SpatialAccel", "device buffer creation failed ({} bytes)", Bytes);
		return false;
	}

	const FRHIBufferHandle OldBuffer = InOutBuffer;
	InOutBuffer                      = NewBuffer;
	GpuBufferBytes[MakeHandleKey(NewBuffer)] = Bytes;
	if (OldBuffer.IsValid())
	{
		// RETIRE LAST: the handle is only queued once its replacement exists, and the queue waits for the
		// epoch of the submission that last read it instead of freeing underneath the GPU.
		GpuBufferBytes.erase(MakeHandleKey(OldBuffer));
		DeferredDestroy.EnqueueBuffer(OldBuffer, 0, Device);
	}
	return true;
}

void FSpatialAccelModule::RetireBuffer(IRHI& Device, FRHIBufferHandle& Buffer)
{
	if (!Buffer.IsValid())
	{
		Buffer = {};
		return;
	}
	GpuBufferBytes.erase(MakeHandleKey(Buffer));
	DeferredDestroy.EnqueueBuffer(Buffer, 0, Device);
	Buffer = {};
}

bool FSpatialAccelModule::UploadBuffers(IRHI& Device, const FSpatialBvh& Bvh, FSpatialGpuBvh& InOutGpu,
	bool bUploadExactPrimAabbs, ERHIMemoryUsage Memory)
{
	if (Bvh.Nodes.empty() || Bvh.PrimIndices.empty() || Bvh.PrimBounds.empty())
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventEmptyTree, KDiagThrottleFrames,
			"UploadBvhToGpu refused an empty tree (build one first: nothing was uploaded)");
		return false;
	}

	// The upload gate (SA-02): a tree deeper than the standard GPU stack would make every traversal on
	// the device incomplete. Refuse it LOUDLY instead of letting the GPU answer a truncated visible set.
	if (!Bvh.IsGpuTraversable())
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::StackOverflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventDepthRejected, KDiagThrottleFrames,
			"a SpatialAccel tree is deeper than the GPU traversal stack (MaxDepth > 60); the upload was "
			"refused -- rebuild it with fewer primitives per leaf or a shallower builder path");
		MAHO_LOG_ERROR("SpatialAccel",
			"refused a {} -node tree of depth {} (the GPU stack holds {})", Bvh.Nodes.size(),
			Bvh.MaxDepth, KSpatialMaxGpuDepth);
		return false;
	}

	// An upload happens at a frame boundary, which is the natural point to give retired buffers back.
	(void)DeferredDestroy.Flush(Device);

	const std::uint64_t NodeBytes = KNodeBytes * Bvh.Nodes.size();
	const std::uint64_t PrimBytes = KPrimBytes * Bvh.PrimIndices.size();
	const std::uint64_t AabbBytes =
		bUploadExactPrimAabbs ? (KPrimAabbBytes * Bvh.PrimBounds.size()) : 0u;

	if (!EnsureBuffer(Device, NodeBytes, "SpatialAccel.BvhNodes", InOutGpu.NodeBuffer, Memory))
	{
		return false;
	}
	if (!EnsureBuffer(Device, PrimBytes, "SpatialAccel.BvhPrims", InOutGpu.PrimBuffer, Memory))
	{
		return false;
	}
	if (bUploadExactPrimAabbs)
	{
		if (!EnsureBuffer(Device, AabbBytes, "SpatialAccel.BvhPrimAabbs", InOutGpu.PrimAabbBuffer, Memory))
		{
			return false;
		}
	}
	else if (InOutGpu.PrimAabbBuffer.IsValid())
	{
		// A refit moves the primitives, so a stale exact-AABB buffer must NOT be advertised: retire it so
		// `bHasExactPrimAabbs` tells the truth (a consumer that then uses the conservative query is right).
		RetireBuffer(Device, InOutGpu.PrimAabbBuffer);
	}

	const auto NodeSpan = std::span<const FSpatialBvhNode>(Bvh.Nodes.data(), Bvh.Nodes.size());
	if (!Device.UploadBuffer(InOutGpu.NodeBuffer, std::as_bytes(NodeSpan)))
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventUploadFailed, KDiagThrottleFrames,
			"the SpatialAccel node upload was rejected by the device");
		MAHO_LOG_ERROR("SpatialAccel", "the {} -byte node upload failed", NodeBytes);
		return false;
	}
	const auto PrimSpan = std::span<const std::uint32_t>(Bvh.PrimIndices.data(), Bvh.PrimIndices.size());
	if (!Device.UploadBuffer(InOutGpu.PrimBuffer, std::as_bytes(PrimSpan)))
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventUploadFailed, KDiagThrottleFrames,
			"the SpatialAccel primitive-index upload was rejected by the device");
		MAHO_LOG_ERROR("SpatialAccel", "the {} -byte primitive upload failed", PrimBytes);
		return false;
	}
	if (bUploadExactPrimAabbs)
	{
		// Layout `FSpatialPrimAabbGpu`: `2 * Primitive + 0` = Min, `+ 1` = Max (std430, 32 B stride).
		std::vector<FSpatialPrimAabbGpu> PrimAabbs(Bvh.PrimBounds.size());
		for (std::size_t Index = 0; Index < Bvh.PrimBounds.size(); ++Index)
		{
			const FSpatialAabb& Box = Bvh.PrimBounds[Index];
			PrimAabbs[Index].Min    = FVec4{ Box.Min.X, Box.Min.Y, Box.Min.Z, 0.0f };
			PrimAabbs[Index].Max    = FVec4{ Box.Max.X, Box.Max.Y, Box.Max.Z, 0.0f };
		}
		const auto AabbSpan = std::span<const FSpatialPrimAabbGpu>(PrimAabbs.data(), PrimAabbs.size());
		if (!Device.UploadBuffer(InOutGpu.PrimAabbBuffer, std::as_bytes(AabbSpan)))
		{
			MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
			MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventUploadFailed, KDiagThrottleFrames,
				"the SpatialAccel per-primitive AABB upload was rejected by the device");
			MAHO_LOG_ERROR("SpatialAccel", "the {} -byte primitive AABB upload failed", AabbBytes);
			return false;
		}
	}

	InOutGpu.NodeCount = Bvh.GetNodeCount();
	InOutGpu.PrimCount = Bvh.GetPrimCount();
	InOutGpu.MaxDepth  = Bvh.MaxDepth;
	InOutGpu.bHasExactPrimAabbs   = bUploadExactPrimAabbs && InOutGpu.PrimAabbBuffer.IsValid();
	InOutGpu.bSupportsExactGpuRay = InOutGpu.bHasExactPrimAabbs;
	MahoDiagAdd(KDiagSubsystem, EDiagCounterType::UploadedBytes,
		NodeBytes + PrimBytes + (InOutGpu.bHasExactPrimAabbs ? AabbBytes : 0u));
	return true;
}

bool FSpatialAccelModule::UploadBvhToGpu(IRHI& Device, const FSpatialBvh& Bvh,
	FRHIBufferHandle& InOutNodeBuffer, FRHIBufferHandle& InOutPrimBuffer)
{
	// The legacy (cull-only) shape: the caller keeps owning its two handles, so they are the bundle's
	// storage for the duration of the call and written back afterwards.
	//
	// WHY `CpuToGpu` HERE AND NOT `GpuOnly`: this overload IS the `GPUDriven` scene TLAS -- the one
	// structure in this repository that is rebuilt or REFIT **every frame** on a moving scene. On a
	// `GpuOnly` buffer each of the two writes is a `CopyThroughStaging` round trip that WAITS a fence, so
	// a walking character paid two fence waits per frame on top of its own frame path (measured: exactly
	// `+2` blocking uploads on every steady-state frame of `MahoAgentHost --test-character`). The scene
	// TLAS is a per-frame writer by construction, so it belongs in persistently mapped memory -- the same
	// rule the bone palettes in `Render/GpuSkinning.h` follow, and the reason `IRHI`'s blocking-upload
	// counter exists. The build-once overload below keeps `GpuOnly` (one staged upload at build time is
	// the documented cost of a static structure).
	FSpatialGpuBvh Gpu;
	Gpu.NodeBuffer = InOutNodeBuffer;
	Gpu.PrimBuffer = InOutPrimBuffer;
	const bool bUploaded = UploadBuffers(Device, Bvh, Gpu, /*bUploadExactPrimAabbs=*/false,
		ERHIMemoryUsage::CpuToGpu);
	InOutNodeBuffer = Gpu.NodeBuffer;
	InOutPrimBuffer = Gpu.PrimBuffer;
	return bUploaded;
}

bool FSpatialAccelModule::UploadBvhToGpu(IRHI& Device, const FSpatialBvh& Bvh, FSpatialGpuBvh& InOutGpu,
	bool bUploadExactPrimAabbs)
{
	return UploadBuffers(Device, Bvh, InOutGpu, bUploadExactPrimAabbs, ERHIMemoryUsage::GpuOnly);
}

void FSpatialAccelModule::DestroyGpuBvh(IRHI& Device, FRHIBufferHandle& NodeBuffer,
	FRHIBufferHandle& PrimBuffer)
{
	RetireBuffer(Device, NodeBuffer);
	RetireBuffer(Device, PrimBuffer);
}

void FSpatialAccelModule::DestroyGpuBvh(IRHI& Device, FSpatialGpuBvh& InOutGpu)
{
	RetireBuffer(Device, InOutGpu.NodeBuffer);
	RetireBuffer(Device, InOutGpu.PrimBuffer);
	RetireBuffer(Device, InOutGpu.PrimAabbBuffer);
	InOutGpu.Reset();
}

// ── Wave 2 / Task W2-3 (SA-04 / SA-06 / SA-07 / SA-08 / SA-09 / SA-10) ──────────────────────

Detail::FDynamicBvh* FSpatialAccelModule::FindDynamicTree(std::uint32_t DynamicBvh) const noexcept
{
	if (DynamicBvh == KNoHandle)
	{
		return nullptr;
	}
	const auto Found = DynamicTrees.find(DynamicBvh);
	return (Found != DynamicTrees.end()) ? Found->second.get() : nullptr;
}

void FSpatialAccelModule::SetTaskSystem(FTaskSystem* InTasks) noexcept
{
	Tasks = InTasks;
	Executor.Launch = (InTasks != nullptr) ? &LaunchParallelSlices : nullptr;
	Executor.User   = InTasks;
	MAHO_LOG_INFO("SpatialAccel",
		"time-sliced build parallel slices {}", (InTasks != nullptr) ? "attached to the host FTaskSystem"
																   : "detached (serial slices)");
}

bool FSpatialAccelModule::BeginStaticBvhBuildAsync(std::span<const FSpatialAabb> Bounds,
	std::uint32_t& OutBuild)
{
	OutBuild = KNoHandle;
	if (Bounds.empty())
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventBuildRejected, KDiagThrottleFrames,
			"BeginStaticBvhBuildAsync refused an empty bound array (nothing was started)");
		return false;
	}
	if (AsyncBuilds.size() >= KMaxAsyncBuilds)
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventBuildPoolFull, KDiagThrottleFrames,
			"the SpatialAccel build pool is full; finalize or abort a build before starting another");
		return false;
	}

	std::unique_ptr<Detail::FStaticBvhBuild> Build = std::make_unique<Detail::FStaticBvhBuild>();
	Build->SetExecutor(Executor);
	if (!Build->Begin(Bounds))
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventBuildRejected, KDiagThrottleFrames,
			"BeginStaticBvhBuildAsync refused a bound array with a non-finite or inverted box");
		return false;
	}
	const std::uint32_t Handle = NextHandle();
	AsyncBuilds.emplace(Handle, std::move(Build));
	OutBuild = Handle;
	return true;
}

bool FSpatialAccelModule::ProgressStaticBvhBuild(std::uint32_t Build, double BudgetMs,
	FSpatialBuildProgress& OutProgress)
{
	OutProgress = FSpatialBuildProgress{};
	const auto Found = AsyncBuilds.find(Build);
	if (Build == KNoHandle || Found == AsyncBuilds.end())
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventBuildRejected, KDiagThrottleFrames,
			"ProgressStaticBvhBuild was handed an unknown build handle (it was never begun or already "
			"finalized)");
		return false;
	}
	// Re-attaching the executor on every call is deliberate: a caller may begin a build before it attaches
	// the host task system (a loading screen that installs it later), and the very next slice picks it up.
	Found->second->SetExecutor(Executor);
	if (!Found->second->Progress(BudgetMs, OutProgress))
	{
		return false;
	}
	MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Micros,
		static_cast<std::uint64_t>(OutProgress.ElapsedMs * 1000.0));
	return true;
}

bool FSpatialAccelModule::FinalizeStaticBvhBuild(std::uint32_t Build, FSpatialBvh& OutBvh)
{
	const auto Found = AsyncBuilds.find(Build);
	if (Build == KNoHandle || Found == AsyncBuilds.end())
	{
		OutBvh.Clear();
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventBuildRejected, KDiagThrottleFrames,
			"FinalizeStaticBvhBuild was handed an unknown build handle");
		return false;
	}
	if (!Found->second->Finalize(OutBvh))
	{
		// Not an error the caller can ignore: it asked for the tree of a build that is still incomplete.
		OutBvh.Clear();
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventBuildRejected, KDiagThrottleFrames,
			"FinalizeStaticBvhBuild was called on a build that is not Complete yet (the handle stays valid)");
		return false;
	}
	AsyncBuilds.erase(Found);
	return true;
}

void FSpatialAccelModule::AbortStaticBvhBuild(std::uint32_t Build)
{
	if (Build == KNoHandle)
	{
		return;
	}
	const auto Found = AsyncBuilds.find(Build);
	if (Found != AsyncBuilds.end())
	{
		Found->second->Abort();
		AsyncBuilds.erase(Found);
	}
}

std::uint32_t FSpatialAccelModule::CreateDynamicBvh(std::span<const FSpatialAabb> Bounds,
	const FSpatialFatAabbConfig& Config)
{
	if (DynamicTrees.size() >= KMaxDynamicTrees)
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventTreePoolFull, KDiagThrottleFrames,
			"the SpatialAccel dynamic-tree pool is full; destroy a tree before creating another");
		return KNoHandle;
	}
	std::unique_ptr<Detail::FDynamicBvh> Tree = std::make_unique<Detail::FDynamicBvh>();
	if (!Tree->Init(Bounds, Config))
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventTreeRejected, KDiagThrottleFrames,
			"CreateDynamicBvh refused a bound array with a non-finite or inverted box");
		return KNoHandle;
	}
	const std::uint32_t Handle = NextHandle();
	DynamicTrees.emplace(Handle, std::move(Tree));
	return Handle;
}

void FSpatialAccelModule::DestroyDynamicBvh(std::uint32_t DynamicBvh)
{
	if (DynamicBvh == KNoHandle)
	{
		return;
	}
	// The GPU handles are NOT owned by this table: the caller owns its `FSpatialGpuBvh` and retires it with
	// `DestroyGpuBvh`, exactly like a static tree. Destroying the CPU tree here can therefore never leave a
	// dangling device handle behind.
	DynamicTrees.erase(DynamicBvh);
}

std::uint32_t FSpatialAccelModule::DynamicInsert(std::uint32_t DynamicBvh, const FSpatialAabb& Bounds)
{
	Detail::FDynamicBvh* const Tree = FindDynamicTree(DynamicBvh);
	if (Tree == nullptr)
	{
		return KSpatialInvalidIndex;
	}
	return Tree->Insert(Bounds);
}

bool FSpatialAccelModule::DynamicUpdate(std::uint32_t DynamicBvh, std::uint32_t Primitive,
	const FSpatialAabb& Bounds)
{
	Detail::FDynamicBvh* const Tree = FindDynamicTree(DynamicBvh);
	if (Tree == nullptr)
	{
		return false;
	}
	return Tree->Update(Primitive, Bounds);
}

bool FSpatialAccelModule::DynamicRemove(std::uint32_t DynamicBvh, std::uint32_t Primitive)
{
	Detail::FDynamicBvh* const Tree = FindDynamicTree(DynamicBvh);
	if (Tree == nullptr)
	{
		return false;
	}
	return Tree->Remove(Primitive);
}

const FSpatialBvh* FSpatialAccelModule::GetDynamicBvhTree(std::uint32_t DynamicBvh) const
{
	Detail::FDynamicBvh* const Tree = FindDynamicTree(DynamicBvh);
	if (Tree == nullptr)
	{
		return nullptr;
	}
	// A single call refreshes everything an incremental edit can leave stale (miss links after a shape
	// change, `MaxDepth` and `RootBounds`), so the view a caller receives is immediately queryable -- by the
	// STACKLESS walk in particular, which reads the miss links directly.
	Tree->RefreshDerivedState();
	return &Tree->GetTree();
}

FSpatialDynamicBvhStats FSpatialAccelModule::GetDynamicBvhStats(std::uint32_t DynamicBvh) const
{
	Detail::FDynamicBvh* const Tree = FindDynamicTree(DynamicBvh);
	if (Tree == nullptr)
	{
		return FSpatialDynamicBvhStats{};
	}
	// `MaxDepth` / the dirty counts are read through the accessor, so a caller can assert on them right
	// after an edit instead of having to remember an intermediate call.
	Tree->RefreshDerivedState();
	return Tree->GetStats();
}

std::uint32_t FSpatialAccelModule::GetDirtySegmentCount(std::uint32_t DynamicBvh) const
{
	Detail::FDynamicBvh* const Tree = FindDynamicTree(DynamicBvh);
	return (Tree != nullptr) ? Tree->GetDirtySegmentCount() : 0u;
}

bool FSpatialAccelModule::UploadDirtyBvhSegmentsToGpu(IRHI& Device, std::uint32_t DynamicBvh,
	FSpatialGpuBvh& InOutGpu, bool bUploadExactPrimAabbs, bool bForceFullUpload,
	FSpatialSegmentUploadStats* OutStats)
{
	FSpatialSegmentUploadStats Stats;
	Detail::FDynamicBvh* const Tree = FindDynamicTree(DynamicBvh);
	if (Tree == nullptr)
	{
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventEmptyTree, KDiagThrottleFrames,
			"UploadDirtyBvhSegmentsToGpu was handed an unknown dynamic-tree handle");
		return false;
	}
	Tree->RefreshDerivedState();
	const FSpatialBvh& Bvh = Tree->GetTree();
	Stats.FullUploadBytes  = Tree->GetFullUploadBytes(bUploadExactPrimAabbs);

	if (Bvh.Nodes.empty() || Bvh.PrimIndices.empty() || Bvh.PrimBounds.empty())
	{
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventEmptyTree, KDiagThrottleFrames,
			"UploadDirtyBvhSegmentsToGpu refused an empty dynamic tree (insert a primitive first)");
		return false;
	}
	if (!Bvh.IsGpuTraversable())
	{
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::StackOverflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventDepthRejected, KDiagThrottleFrames,
			"a dynamic SpatialAccel tree is deeper than the GPU traversal stack (MaxDepth > 60)");
		return false;
	}

	(void)DeferredDestroy.Flush(Device);

	const std::uint64_t NodeBytes = KNodeBytes * Bvh.Nodes.size();
	const std::uint64_t PrimBytes = KPrimBytes * Bvh.PrimIndices.size();
	const std::uint64_t AabbBytes = bUploadExactPrimAabbs ? (KPrimAabbBytes * Bvh.PrimBounds.size()) : 0u;

	const bool          bResident     = InOutGpu.NodeBuffer.IsValid();
	const std::uint64_t NodeCapacity  = GetBufferBytes(InOutGpu.NodeBuffer);
	const bool          bNodeGrew     = !bResident || NodeCapacity < NodeBytes;
	const bool          bPrimsChanged = InOutGpu.PrimCount != Bvh.GetPrimCount();

	if (!EnsureBuffer(Device, NodeBytes, "SpatialAccel.DynamicBvhNodes", InOutGpu.NodeBuffer, ERHIMemoryUsage::GpuOnly))
	{
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		return false;
	}
	if (!EnsureBuffer(Device, PrimBytes, "SpatialAccel.DynamicBvhPrims", InOutGpu.PrimBuffer, ERHIMemoryUsage::GpuOnly))
	{
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		return false;
	}
	if (bUploadExactPrimAabbs)
	{
		if (!EnsureBuffer(Device, AabbBytes, "SpatialAccel.DynamicBvhPrimAabbs", InOutGpu.PrimAabbBuffer, ERHIMemoryUsage::GpuOnly))
		{
			if (OutStats != nullptr)
			{
				*OutStats = Stats;
			}
			return false;
		}
	}
	else if (InOutGpu.PrimAabbBuffer.IsValid())
	{
		RetireBuffer(Device, InOutGpu.PrimAabbBuffer);
	}

	const bool bFullUpload = bForceFullUpload || bNodeGrew || bPrimsChanged
		|| !InOutGpu.PrimBuffer.IsValid();

	const auto UploadAll = [&]() -> bool
	{
		const auto NodeSpan = std::span<const FSpatialBvhNode>(Bvh.Nodes.data(), Bvh.Nodes.size());
		if (!Device.UploadBuffer(InOutGpu.NodeBuffer, std::as_bytes(NodeSpan)))
		{
			MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventUploadFailed, KDiagThrottleFrames,
				"the SpatialAccel dynamic-node upload was rejected by the device");
			return false;
		}
		const auto PrimSpan =
			std::span<const std::uint32_t>(Bvh.PrimIndices.data(), Bvh.PrimIndices.size());
		if (!Device.UploadBuffer(InOutGpu.PrimBuffer, std::as_bytes(PrimSpan)))
		{
			MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventUploadFailed, KDiagThrottleFrames,
				"the SpatialAccel dynamic primitive-index upload was rejected by the device");
			return false;
		}
		Stats.NodeCount      = static_cast<std::uint32_t>(Bvh.Nodes.size());
		Stats.UploadedBytes += NodeBytes + PrimBytes;
		if (bUploadExactPrimAabbs)
		{
			std::vector<FSpatialPrimAabbGpu> PrimAabbs(Bvh.PrimBounds.size());
			for (std::size_t Index = 0; Index < Bvh.PrimBounds.size(); ++Index)
			{
				const FSpatialAabb& Box = Bvh.PrimBounds[Index];
				PrimAabbs[Index].Min    = FVec4{ Box.Min.X, Box.Min.Y, Box.Min.Z, 0.0f };
				PrimAabbs[Index].Max    = FVec4{ Box.Max.X, Box.Max.Y, Box.Max.Z, 0.0f };
			}
			const auto AabbSpan =
				std::span<const FSpatialPrimAabbGpu>(PrimAabbs.data(), PrimAabbs.size());
			if (!Device.UploadBuffer(InOutGpu.PrimAabbBuffer, std::as_bytes(AabbSpan)))
			{
				MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventUploadFailed, KDiagThrottleFrames,
					"the SpatialAccel dynamic per-primitive AABB upload was rejected by the device");
				return false;
			}
			Stats.UploadedBytes += AabbBytes;
			Stats.PrimCount = static_cast<std::uint32_t>(Bvh.PrimBounds.size());
		}
		return true;
	};

	if (bFullUpload)
	{
		Stats.bFullUpload = true;
		if (!UploadAll())
		{
			if (OutStats != nullptr)
			{
				*OutStats = Stats;
			}
			return false;
		}
	}
	else
	{
		// The incremental path: one `UploadBuffer(offset)` per dirty 64 KB segment, trimmed to the nodes that
		// really changed. A frame in which every move stayed inside its fat box enters this branch with an
		// EMPTY span list and uploads nothing at all.
		const std::vector<FSpatialDirtySegmentSpan> Spans = Tree->CollectDirtySpans();
		Stats.SegmentCount = static_cast<std::uint32_t>(Spans.size());
		for (const FSpatialDirtySegmentSpan& Span : Spans)
		{
			if (Span.FirstNode >= Bvh.Nodes.size() || Span.LastNode < Span.FirstNode)
			{
				continue;
			}
			const std::size_t Count = static_cast<std::size_t>(Span.LastNode - Span.FirstNode) + 1u;
			const auto        NodeSpan =
				std::span<const FSpatialBvhNode>(Bvh.Nodes.data() + Span.FirstNode, Count);
			const std::uint64_t Offset = static_cast<std::uint64_t>(Span.FirstNode) * KNodeBytes;
			if (!Device.UploadBuffer(InOutGpu.NodeBuffer, std::as_bytes(NodeSpan), Offset))
			{
				MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventUploadFailed, KDiagThrottleFrames,
					"a dirty SpatialAccel node segment was rejected by the device");
				if (OutStats != nullptr)
				{
					*OutStats = Stats;
				}
				return false;
			}
			Stats.NodeCount += static_cast<std::uint32_t>(Count);
			Stats.UploadedBytes += static_cast<std::uint64_t>(Count) * KNodeBytes;
		}

		// The exact per-primitive AABBs move independently of the node segments: a box that stayed inside its
		// fat box changes NO node but still changes the primitive's own 32 B record, so an exact GPU ray must
		// see it. Uploading just the dirty id span keeps that at ~1% of the buffer for a 1% move rate.
		const std::uint32_t FirstPrim = Tree->GetFirstDirtyPrimitive();
		const std::uint32_t LastPrim  = Tree->GetLastDirtyPrimitive();
		if (bUploadExactPrimAabbs && FirstPrim != KSpatialInvalidIndex && FirstPrim <= LastPrim
			&& LastPrim < Bvh.PrimBounds.size())
		{
			const std::size_t Count = static_cast<std::size_t>(LastPrim - FirstPrim) + 1u;
			std::vector<FSpatialPrimAabbGpu> PrimAabbs(Count);
			for (std::size_t Index = 0; Index < Count; ++Index)
			{
				const FSpatialAabb& Box = Bvh.PrimBounds[FirstPrim + Index];
				PrimAabbs[Index].Min    = FVec4{ Box.Min.X, Box.Min.Y, Box.Min.Z, 0.0f };
				PrimAabbs[Index].Max    = FVec4{ Box.Max.X, Box.Max.Y, Box.Max.Z, 0.0f };
			}
			const auto AabbSpan = std::span<const FSpatialPrimAabbGpu>(PrimAabbs.data(), PrimAabbs.size());
			const std::uint64_t Offset = static_cast<std::uint64_t>(FirstPrim) * KPrimAabbBytes;
			if (!Device.UploadBuffer(InOutGpu.PrimAabbBuffer, std::as_bytes(AabbSpan), Offset))
			{
				MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventUploadFailed, KDiagThrottleFrames,
					"the dirty SpatialAccel per-primitive AABB span was rejected by the device");
				if (OutStats != nullptr)
				{
					*OutStats = Stats;
				}
				return false;
			}
			Stats.PrimCount = static_cast<std::uint32_t>(Count);
			Stats.UploadedBytes += static_cast<std::uint64_t>(Count) * KPrimAabbBytes;
		}
	}

	Tree->ClearDirty();
	InOutGpu.NodeCount            = Bvh.GetNodeCount();
	InOutGpu.PrimCount            = Bvh.GetPrimCount();
	InOutGpu.MaxDepth             = Bvh.MaxDepth;
	InOutGpu.bHasExactPrimAabbs   = bUploadExactPrimAabbs && InOutGpu.PrimAabbBuffer.IsValid();
	InOutGpu.bSupportsExactGpuRay = InOutGpu.bHasExactPrimAabbs;

	if (OutStats != nullptr)
	{
		*OutStats = Stats;
	}
	MahoDiagAdd(KDiagSubsystem, EDiagCounterType::UploadedBytes, Stats.UploadedBytes);
	MahoDiagSet(KDiagSubsystem, EDiagCounterType::DirtyCount, 0u);
	return true;
}

bool FSpatialAccelModule::QuerySweep(const FSpatialBvh& Bvh, const FVec3& BoxHalfExtents,
	const FVec3& RayOrigin, const FVec3& RayDir, float MaxDist, FSpatialHit& OutHit,
	FSpatialQueryStats* OutStats) const
{
	if (!(MaxDist > 0.0f) || BoxHalfExtents.X < 0.0f || BoxHalfExtents.Y < 0.0f
		|| BoxHalfExtents.Z < 0.0f)
	{
		OutHit = FSpatialHit{};
		if (OutStats != nullptr)
		{
			*OutStats = FSpatialQueryStats{};
		}
		return false;
	}
	FSpatialRay Ray;
	Ray.Origin    = RayOrigin;
	Ray.Direction = RayDir;
	Ray.TMin      = 0.0f;
	Ray.TMax      = MaxDist;
	return Detail::QuerySweep(Bvh, BoxHalfExtents, Ray, OutHit, OutStats);
}

bool FSpatialAccelModule::QueryPairs(const FSpatialBvh& BvhA, const FSpatialBvh& BvhB,
	std::vector<std::uint32_t>& OutPairs, bool bIncludeGlobalPayloads) const
{
	if (BvhA.PrimBounds.empty() || BvhB.PrimBounds.empty())
	{
		OutPairs.clear();
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventPairsRejected, KDiagThrottleFrames,
			"QueryPairs was handed an empty tree (an empty pair list is the honest answer)");
		return false;
	}
	return Detail::QueryPairs(BvhA, BvhB, OutPairs, bIncludeGlobalPayloads);
}

bool FSpatialAccelModule::QueryRayStackless(const FSpatialBvh& Bvh, const FSpatialRay& Ray,
	FSpatialHit& OutHit, FSpatialQueryStats* OutStats) const
{
	return Detail::QueryRayStackless(Bvh, Ray, OutHit, OutStats);
}

bool FSpatialAccelModule::ValidateBvh(const FSpatialBvh& Bvh, std::uint32_t* OutFirstBadNode) const
{
	return Detail::ValidateMissLinks(Bvh, OutFirstBadNode);
}

bool FSpatialAccelModule::SerializeBvh(const FSpatialBvh& Bvh, std::vector<std::byte>& OutBytes) const
{
	if (!Detail::SerializeBvh(Bvh, OutBytes))
	{
		OutBytes.clear();
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventSerializeFailed, KDiagThrottleFrames,
			"SerializeBvh refused a tree larger than the versioned format's node / primitive limits");
		return false;
	}
	return true;
}

bool FSpatialAccelModule::DeserializeBvh(std::span<const std::byte> Bytes, FSpatialBvh& OutBvh) const
{
	if (!Detail::DeserializeBvh(Bytes, OutBvh))
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventDeserializeFailed, KDiagThrottleFrames,
			"DeserializeBvh refused a blob with a bad magic / version / count / index / miss link "
			"(the output tree was left empty)");
		return false;
	}
	return true;
}

std::uint32_t FSpatialAccelModule::GetGlobalPayloadCount(const FSpatialBvh& Bvh) const noexcept
{
	return Bvh.GetGlobalPayloadCount();
}

} // namespace Maho::SpatialAccel

/// @brief The plugin's runtime dependencies: NONE. It speaks only to the header-only service registry and
///        to whatever `IRHI` the caller hands the upload pair, so it installs first in a CLI process.
static constexpr const char* KSpatialAccelDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(Maho::SpatialAccel::FSpatialAccelModule, "SpatialAccel", KSpatialAccelDependencies)
