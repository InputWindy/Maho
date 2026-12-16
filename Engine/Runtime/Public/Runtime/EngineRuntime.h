/// @file
/// @brief Minimal, plugin-agnostic application runtime host (`FEngineRuntime`).
///
/// Design invariants:
///   - Zero link dependency on ANY plugin, and zero plugin header: this translation unit sees only
///     `MahoCore` plus its own `Runtime/` siblings. There is no `<Platform/...>`, `<Config/...>` or
///     `<Log/...>` include anywhere in `Engine/Runtime/`.
///   - All plugins are installed anonymously via `FModuleManager::InstallBatch`; the host owns its compute
///     service and carries no plugin concept at all (no window, no CVar, no logger).
///   - `Run()` pumps ready compute completions after frame advance and before application tasks.
///     It never polls or closes an OS window; a windowed application drives `Platform` (an ordinary
///     anonymous plugin) itself, inside the callback it hands to `Run()`.
///   - `FTaskSystem` is constructed AFTER startup modules load, because `K` is resolved by the layer
///     that OWNS it. `FEngineConfig::ResolveFramesInFlight` is the optional, type-erased hook through
///     which the host reads `r.FramesInFlight` from `Config` without this module ever knowing `Config`.
#pragma once

#include "MahoRuntimeApi.h"

#include <Core/MahoCore.h>
#include <Runtime/CommandLine.h>
#include <Runtime/FrameClock.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Maho
{

class FEngineRuntime;
class ICompute;

struct FEngineConfig
{
	std::uint32_t NumWorkers     = 0;     // 0 = auto (hardware_concurrency)
	std::size_t   FramesInFlight = 0;     // > 0 wins outright; 0 = CLI -> ResolveFramesInFlight -> 2

	/// @brief Optional host hook that resolves `K` (frames in flight) from a layer this module must not
	///        see -- typically the `Config` plugin's read-only `r.FramesInFlight` CVar.
	///
	/// Called exactly once, AFTER `StartupModules` are installed and BEFORE `FTaskSystem` is created,
	/// so the plugin-side CVar stays the single source of truth. Returning 0 falls through to the
	/// built-in default. Resolution order: `FramesInFlight` > `--frames-in-flight=N` > this hook > 2.
	std::function<std::size_t(FEngineRuntime&)> ResolveFramesInFlight;

	std::vector<std::string> StartupModules;            // anonymous plugin DLL names/paths for InstallBatch
	std::uint64_t            MaxFrames         = 0;     // 0 = unlimited
	double                   MaxDeltaTime      = 0.1;   // optional dt clamp in seconds (<= 0 disables)
	bool                     bEnableShadowCopy = false; // enables Shadow-Copy DLL loading for hot-reload
	std::size_t              ComputeCapacity   = 256;   // maximum accepted operations awaiting delivery
};

class MAHO_MAHORUNTIME_API FEngineRuntime
{
public:
	using FFrameCallback = std::function<void(FEngineRuntime&, const FFrameAdvance&, double DeltaTime)>;

	FEngineRuntime();
	~FEngineRuntime();

	FEngineRuntime(const FEngineRuntime&)            = delete;
	FEngineRuntime& operator=(const FEngineRuntime&) = delete;
	FEngineRuntime(FEngineRuntime&&)                 = delete;
	FEngineRuntime& operator=(FEngineRuntime&&)      = delete;

	/// @brief Installs fatal handlers, parses CLI, installs startup modules, resolves `K`, creates
	///        `FWorkerPool` and `FTaskSystem`, and binds the module quiescence fence.
	///
	/// It creates no window and touches no plugin: opening one is the host's own business, performed
	/// through whichever anonymous plugin it installed.
	///
	/// @param Argc       `main`'s argument count.
	/// @param Argv       `main`'s argument vector.
	/// @param Config     Host configuration (workers, startup modules, `K` resolver, frame budget).
	/// @return `false` if the module batch failed to install; the runtime is then left shut down.
	[[nodiscard]] bool Initialize(int Argc, char** Argv, const FEngineConfig& Config);

	/// @brief Drives the monotonic frame loop until exit is requested or `MaxFrames` is reached.
	///
	/// Each iteration ticks, advances the CPU graph, pumps compute once and enters OnFrame.
	/// The callback owns everything application-shaped -- pumping and closing a window, submitting
	/// tasks, requesting exit. Waits on `TaskSystem` and calls `Shutdown()` before returning.
	///
	/// @param OnFrame Per-frame callback; may be empty (a pure pacing loop).
	void Run(FFrameCallback OnFrame);

	/// @brief Close admission and settle compute plus the CPU graph before releasing host resources.
	void CloseAndDrainCompute();

	/// @brief Idempotent teardown: closes and drains compute, uninstalls all modules in reverse dependency
	///        order (which is what tears down whatever the host installed, `Platform` included), and
	///        resets `TaskSystem` & `WorkerPool`.
	void Shutdown();

	[[nodiscard]] const FCommandLine&   GetCommandLine() const noexcept { return CommandLine; }
	[[nodiscard]] FWorkerPool*          GetWorkerPool() noexcept { return WorkerPool.get(); }
	[[nodiscard]] const FWorkerPool*    GetWorkerPool() const noexcept { return WorkerPool.get(); }
	[[nodiscard]] FTaskSystem*          GetTaskSystem() noexcept { return TaskSystem.get(); }
	[[nodiscard]] const FTaskSystem*    GetTaskSystem() const noexcept { return TaskSystem.get(); }
	[[nodiscard]] FModuleManager&       GetModules() noexcept { return Modules; }
	[[nodiscard]] const FModuleManager& GetModules() const noexcept { return Modules; }
	[[nodiscard]] FFrameClock&          GetClock() noexcept { return Clock; }
	[[nodiscard]] const FFrameClock&    GetClock() const noexcept { return Clock; }

	/// @brief Per-frame scratch arena, rewound automatically at the HEAD of every frame.
	///
	/// Anything a frame needs only until the end of that frame -- transient arrays, scratch copies,
	/// per-frame command lists -- belongs here instead of on the heap: `Allocate` is a pointer bump and
	/// the rewind is O(1) with zero system allocation once the pages exist (see `FFrameArena`).
	///
	/// @warning The arena is owned by the frame driver and is NOT thread safe. Pointers from it are
	///          valid only until the next frame starts; a task that runs on a pool worker must not
	///          hand them to a later frame, and a worker that needs scratch of its own needs its own
	///          arena.
	[[nodiscard]] FFrameArena& GetFrameArena() noexcept { return FrameArena; }
	[[nodiscard]] const FFrameArena& GetFrameArena() const noexcept { return FrameArena; }

	void RequestExit() noexcept { bExitRequested.store(true, std::memory_order_release); }
	[[nodiscard]] bool IsExitRequested() const noexcept { return bExitRequested.load(std::memory_order_acquire); }
	[[nodiscard]] bool IsInitialized() const noexcept { return bInitialized; }
	[[nodiscard]] std::uint64_t GetMaxFrames() const noexcept { return MaxFrames; }

private:
	bool Start(int Argc, char** Argv, const FEngineConfig& Config);

	FCommandLine                 CommandLine;
	FFrameClock                  Clock;
	FFrameArena                  FrameArena;
	std::unique_ptr<FWorkerPool> WorkerPool;
	std::unique_ptr<FTaskSystem> TaskSystem;
	std::unique_ptr<ICompute>    Compute;
	FModuleManager               Modules;
	std::atomic<bool>            bExitRequested{ false };
	std::uint64_t                MaxFrames    = 0;
	bool                         bInitialized = false;
};

} // namespace Maho