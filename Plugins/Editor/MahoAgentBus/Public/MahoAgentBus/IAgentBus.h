/// @file
/// @brief The `MahoAgentBus.dll` (`TYPE Editor`) service contract: ONE native Windows IOCP transport
///        carrying the `MASP/1` binary multiplexed protocol, plus a frame-safety-point scheduler.
///
/// Layering rules this header encodes (the same purity bar `MahoMCP/IMCP.h` holds):
///   - **Zero `<Windows.h>`, zero `<winsock2.h>`, zero third-party header, zero `Delegate`, zero `Kind`.**
///     The entire IOCP machinery lives in `Private/IocpServer.h`; this header is three plain value
///     structs, one pure interface and one anonymous accessor. `ws2_32` is linked PRIVATE, so
///     `dumpbin /DEPENDENTS MahoAgentBus.dll` is `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll`.
///   - **The transport threads never touch the world.** An IOCP worker only reassembles `MASP/1` frames
///     and appends them to a queue; `PumpFrame` executes them on the host's frame thread at its FRAME
///     SAFETY POINT. That is why 100 concurrent agents need no lock around the ECS or the terrain: the
///     concurrency lives on the wire, and the simulation stays single-owner.
///   - **`FTaskSystem` / `FWorkerPool` are only POINTERS here.** They are forward-declared, so this
///     header carries no task-system include and no plugin `.lib` -- the host passes its own instances
///     in `FAgentBusFrameContext`.
///   - **A `TYPE Editor` plugin is absent from a `Runtime` build by construction**, so a runtime output
///     directory can never contain an `*AgentBus*` artefact.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <MahoAgentBus/MaspProtocol.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace Maho
{

class FTaskSystem;
class FWorkerPool;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Configuration
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Everything `StartServer` needs. The defaults are the plan's local-development values.
struct FAgentBusConfig
{
	std::string   BindAddress        = "127.0.0.1"; ///< `"0.0.0.0"` to listen on every interface
	std::uint16_t Port               = 19900;       ///< `0` == let the OS assign a free port
	std::uint32_t IoWorkerThreads    = 0;           ///< `0` == auto (`min(4, max(2, hw / 2))`)
	std::uint32_t MaxConnections     = 256;
	std::uint32_t MaxQueuePerSession = 256;
	std::uint32_t CellTexels         = 32;          ///< terrain texels per spatial partition cell
	double        CommitBudgetMs     = 4.0;         ///< soft per-`PumpFrame` time budget
	std::uint32_t MaxOpsPerFrame     = 2048;        ///< hard per-frame cap (keeps a host frame smooth)
	std::string   AuthToken;                        ///< empty == no auth required (local development)
};

/// @brief Per-frame host context: the task system the pipeline fans out on, plus the host's exit latch.
///
/// M-F2 adds the PLAY / TELEMETRY half of the same contract: the host publishes the play clock it owns
/// (`CurrentFrameIndex`, `ElapsedPlaySeconds`) and the bus hands back the fixed-step requests a
/// `PlayControlReq` / `CaptureSequenceReq` armed (`PendingStepFrames` + `FixedStepDt`). Everything here is
/// still a plain value plus C function pointers, so `FAgentBusFrameContext` stays **trivially copyable**
/// and the `static_assert` below turns "somebody added a `std::function`" into a compile error.
struct FAgentBusFrameContext
{
	FTaskSystem* Tasks          = nullptr; ///< host's flat task system (the pipeline's `ParallelFor`)
	FWorkerPool* Pool           = nullptr; ///< host's worker pool (per-worker ECB slots)
	std::size_t  FrameSlot      = 0;
	bool         bExitRequested = false;   ///< set by `EngineShutdownReq`; the host decides what to do

	/// @brief Optional Phase 3 hook: submit one asynchronous offscreen capture.
	///
	/// A plain function pointer (never a `std::function`), so this struct stays a trivially copyable
	/// value and no ownership question crosses the DLL boundary.
	using FEnqueueCaptureFn = bool (*)(void* UserData, std::uint32_t SessionId, std::uint64_t RequestId,
		const float CameraPos[3], const float CameraTarget[3], std::uint32_t Width, std::uint32_t Height,
		std::uint8_t Format);

	FEnqueueCaptureFn EnqueueCaptureFn       = nullptr;
	void*             EnqueueCaptureUserData = nullptr;

	// ── M-F2: the play clock + the fixed-step latch (APPENDED, so no existing field moves) ────────
	//
	// Two directions of information travel through these five fields, and the host owns both edges:
	//   - the host WRITES `PendingStepFrames` / `FixedStepDt` / `ElapsedPlaySeconds` /
	//     `CurrentFrameIndex` before `PumpFrame`, so a `PlayControlReq (QueryState)` reply and a
	//     `CaptureSequenceReq`'s telemetry describe the REAL host clock instead of the bus's guess;
	//   - the bus WRITES `PendingStepFrames` / `FixedStepDt` when a `PlayControlReq (StepFrames)` or a
	//     `CaptureSequenceReq` with `stepDt > 0` arms a deterministic simulation step, and the host
	//     consumes (and decrements) it on its next frame.
	// A field therefore never means two things at once: `PumpFrame` first reads the host's value, then
	// OVERWRITES it with the value the client asked for.

	/// @brief Fixed simulation steps still owed to a remote `StepFrames` / `stepDt` request (`0` == free).
	std::uint32_t PendingStepFrames = 0;

	/// @brief The `dt` every one of those steps must use (`0.0` == "use the host's own default").
	double FixedStepDt = 0.0;

	/// @brief Seconds of play time the host has accumulated since `EnterPlayMode` (host-maintained).
	double ElapsedPlaySeconds = 0.0;

	/// @brief The host's monotonic frame counter, so a reply can name the frame it describes.
	std::uint64_t CurrentFrameIndex = 0;

	/// @brief Optional host hook: publish ONE injected input event into the host's own input model.
	///
	/// `IScriptBindingsService::UpdateInputSnapshot` is the path the plugin uses (so `Input.*` sees the
	/// event immediately); this hook exists for a host that keeps a SECOND consumer of the same events
	/// (its own preview camera, an input recorder, ...). `EventType` is `AgentBus::EMaspInputEventType`'s
	/// ordinal — deliberately the same integer as `Maho::EInputEventType`, so the host may
	/// `static_cast` it without a translation table. A plain function pointer, never a `std::function`.
	using FInjectInputFn = void (*)(void* UserData, std::uint8_t EventType, std::uint8_t Button,
		std::uint32_t KeyCode, float X, float Y, float WheelDelta);

	FInjectInputFn InjectInputFn       = nullptr;
	void*          InjectInputUserData = nullptr;
};

static_assert(std::is_trivially_copyable_v<FAgentBusFrameContext>,
	"FAgentBusFrameContext crosses the DLL boundary by value and is memcpy'd by the host; a member with "
	"a non-trivial copy (std::function, std::string, std::vector, ...) must never be added here");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Observables
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Live counters; every field is an observable a regression can assert on.
struct FAgentBusStats
{
	std::uint32_t ActiveSessions         = 0;
	std::uint32_t ActiveLeases           = 0;
	std::uint64_t TotalRequestsReceived  = 0;
	std::uint64_t TotalRequestsCompleted = 0;
	std::uint64_t TotalParallelOps       = 0;
	std::uint64_t TotalConflicts         = 0;
	std::uint64_t TotalBackpressureDrops = 0;
	std::uint64_t TotalTerrainEdits      = 0;
	std::uint64_t TotalEntityOps         = 0;
	std::uint64_t TotalUndoOps           = 0;
	std::uint64_t WorldEpoch             = 0;
	double        LastPumpMs             = 0.0;
};

/// @brief One active spatial lease, as reported by `CopyActiveLeases`.
struct FAgentBusLeaseInfo
{
	std::uint32_t                SessionId = 0;
	AgentBus::EMaspLeaseModeType Mode      = AgentBus::EMaspLeaseModeType::Additive;
	std::uint32_t                CellCount = 0;
	std::uint64_t                ExpireMs  = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The agent-bus mechanism implemented by the anonymous `MahoAgentBus.dll`.
///
/// Threading contract (documented rather than fought with locks):
///   - `StartServer` / `StopServer` / `PumpFrame` / `GetStats` / `CopyActiveLeases` are called from the
///     FRAME THREAD, like every other engine service that owns world state.
///   - `SendAsyncReply` is the one CROSS-THREAD entry point: an asynchronous job (Phase 3's capture pool)
///     may call it from any thread. It only enqueues bytes onto the IOCP connection's serialized send
///     queue, so it never touches scheduler state.
class IAgentBusService
{
public:
	virtual ~IAgentBusService() = default;

	/// @brief Binds, listens and starts the fixed IOCP worker pool.
	/// @return `false` when Winsock cannot start or the bind / listen fails (see the log).
	virtual bool StartServer(const FAgentBusConfig& Config) = 0;

	/// @brief Closes the listener and every client socket and joins all threads (idempotent, `< 100 ms`).
	virtual void StopServer() = 0;

	[[nodiscard]] virtual bool          IsRunning() const noexcept = 0;
	[[nodiscard]] virtual std::uint16_t GetBoundPort() const noexcept = 0;

	/// @brief Executes this frame's slice of the queue at the FRAME SAFETY POINT (three-phase pipeline).
	///
	/// Phase A runs every read-only op (`TerrainSampleReq` / `PcgScatterCellReq` / queries) in parallel
	/// on `Context.Tasks`; Phase B buckets the accepted terrain writes into disjoint spatial components
	/// and runs the buckets in parallel; Phase C commits the entity work, advances `WorldEpoch` and
	/// replies. No terrain texel is ever written from two threads at once.
	/// @return The number of requests processed this frame.
	virtual std::size_t PumpFrame(FAgentBusFrameContext& InOutContext) = 0;

	/// @brief Thread-safe reply path for an asynchronous job (Phase 3's offscreen capture pool).
	///
	/// M-F2 reuses this single entry point for the SEQUENCE capture: the bus hands its own synthesized
	/// `RequestId`s (bit 63 set, so a client-chosen id can never collide) to `EnqueueCaptureFn`, and this
	/// call recognizes them, collects one frame of the sequence and — once every frame of the sequence is
	/// in — assembles the packed reply and sends it to the ORIGINAL `(SessionId, RequestId)` pair. An
	/// asynchronous job therefore never learns that sequences exist, and no second reply channel is added.
	virtual void SendAsyncReply(std::uint32_t SessionId, std::uint64_t RequestId,
		AgentBus::EMaspStatusType Status, AgentBus::EMaspMessageType OpType,
		std::span<const std::byte> Body) = 0;

	[[nodiscard]] virtual FAgentBusStats GetStats() const = 0;

	/// @brief Copies the active lease table snapshot.
	/// @return The number of records written into `OutLeases`.
	virtual std::size_t CopyActiveLeases(std::span<FAgentBusLeaseInfo> OutLeases) const = 0;
};

/// @brief Anonymous lookup of the agent-bus service (`nullptr` when `MahoAgentBus` is not installed).
[[nodiscard]] inline IAgentBusService* GetAgentBus() noexcept
{
	return GetService<IAgentBusService>();
}

} // namespace Maho