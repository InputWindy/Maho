#include <Runtime/EngineRuntime.h>

#include "ComputeHost.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

namespace
{

/// @brief Built-in fallback ring depth, used only when nothing above this module supplied a `K`.
constexpr std::size_t KDefaultFramesInFlight = 2;

} // namespace

FEngineRuntime::FEngineRuntime() = default;

FEngineRuntime::~FEngineRuntime()
{
	Shutdown();
}

bool FEngineRuntime::Initialize(int Argc, char** Argv, const FEngineConfig& Config)
{
	if (bInitialized || Compute)
	{
		ReportError("FEngineRuntime::Initialize called while already initialized");
		return false;
	}

	try
	{
		if (Start(Argc, Argv, Config))
		{
			return true;
		}
	}
	catch (...)
	{
		ReportError("FEngineRuntime::Initialize: startup threw");
	}
	// Leave the catch before unloading modules that may own the exception object.
	Shutdown();
	return false;
}

bool FEngineRuntime::Start(int Argc, char** Argv, const FEngineConfig& Config)
{
	bExitRequested.store(false, std::memory_order_release);
	Clock.SetMaxDeltaTime(Config.MaxDeltaTime);
	Clock.Reset();

	// 1. Install process-wide fatal handlers and parse CLI overrides.
	InstallFatalHandlers();
	CommandLine.Parse(Argc, Argv);

	MaxFrames = Config.MaxFrames;
	if (CommandLine.Has("frames"))
	{
		const std::int64_t CliFrames = CommandLine.GetInt64("frames", -1);
		if (CliFrames >= 0)
		{
			MaxFrames = static_cast<std::uint64_t>(CliFrames);
		}
	}

	std::uint32_t NumWorkers = Config.NumWorkers;
	if (CommandLine.Has("workers"))
	{
		const int CliWorkers = CommandLine.GetInt("workers", -1);
		if (CliWorkers >= 0)
		{
			NumWorkers = static_cast<std::uint32_t>(CliWorkers);
		}
	}

	// Modules can register candidates during startup. Admission opens only after the graph exists.
	auto Host = CreateComputeHost(*this, Config.ComputeCapacity);
	if (!GetServiceRegistry().Register<ICompute>(Host.get()))
	{
		return false;
	}
	Compute = std::move(Host);
	Modules.SetQuiescenceFence([this]() { CloseAndDrainCompute(); });

	// 2. Anonymously install startup plugin modules in topological dependency order.
	Modules.SetShadowCopyEnabled(Config.bEnableShadowCopy);
	if (!Config.StartupModules.empty())
	{
		std::vector<std::string_view> Batch;
		Batch.reserve(Config.StartupModules.size());
		for (const std::string& ModuleName : Config.StartupModules)
		{
			Batch.emplace_back(ModuleName);
		}
		if (!Modules.InstallBatch(Batch))
		{
			ReportError("FEngineRuntime::Initialize: startup module batch installation failed");
			return false;
		}
	}

	// 3. Resolve K, in this order: the explicit field, the CLI override, the host hook (which is how
	//    `r.FramesInFlight` reaches this module without a Config dependency), then the built-in default.
	//    The startup modules are already installed, so a hook reading a plugin-side CVar sees the file
	//    values those plugins just loaded -- `r.FramesInFlight` stays the single source of truth.
	std::size_t FramesInFlight = Config.FramesInFlight;
	if (FramesInFlight == 0 && CommandLine.Has("frames-in-flight"))
	{
		const std::int64_t CliFramesInFlight = CommandLine.GetInt64("frames-in-flight", -1);
		if (CliFramesInFlight > 0)
		{
			FramesInFlight = static_cast<std::size_t>(CliFramesInFlight);
		}
	}
	if (FramesInFlight == 0 && Config.ResolveFramesInFlight)
	{
		FramesInFlight = Config.ResolveFramesInFlight(*this);
	}
	if (FramesInFlight == 0)
	{
		FramesInFlight = KDefaultFramesInFlight;
	}

	// 4. Create worker pool and frame-aware task system, then open admission.
	WorkerPool = std::make_unique<FWorkerPool>(NumWorkers);
	TaskSystem = std::make_unique<FTaskSystem>(*WorkerPool, FramesInFlight);

	bInitialized = true;
	return true;
}

void FEngineRuntime::Run(FFrameCallback OnFrame)
{
	if (!bInitialized || TaskSystem == nullptr)
	{
		ReportError("FEngineRuntime::Run called before successful Initialize()");
		return;
	}

	// A pure frame loop. Everything application-shaped -- pumping an OS message queue, reacting to a
	// window close, submitting work -- belongs to the callback the application handed in.
	while (!bExitRequested.load(std::memory_order_acquire))
	{
		// The frame's scratch arena is rewound BEFORE anything can allocate from it: everything handed
		// out during the previous frame dies here, and the pages themselves are reused (O(1), zero
		// system allocation in the steady state).
		FrameArena.Reset();

		Clock.Tick();
		const std::uint64_t Frame = Clock.GetFrameNumber();
		const FFrameAdvance Adv   = TaskSystem->Advance(Frame);

		// The frame boundary is published around the application's own frame body, so the capture window
		// counts frames that really ran and every span of this frame is attributed to `Frame`.
		{
			FTaskTrace& Trace = GetTaskTrace();
			Trace.NotifyFrameBegin(Frame);
			Compute->Pump();

			{
				MAHO_TRACE_SCOPE("Runtime.OnFrame", ETraceSpanCategoryType::FrameScope);
				if (OnFrame)
				{
					OnFrame(*this, Adv, Clock.GetDeltaTime());
				}
			}

			Trace.NotifyFrameEnd(Frame);
		}

		if (bExitRequested.load(std::memory_order_acquire)
			|| (MaxFrames > 0 && Frame >= MaxFrames))
		{
			break;
		}
	}

	CloseAndDrainCompute();
	OnFrame = {}; // destroy captured plugin objects before uninstall
	Shutdown();
}

void FEngineRuntime::CloseAndDrainCompute()
{
	if (Compute)
	{
		Compute->CloseAndDrain();
	}
}

void FEngineRuntime::Shutdown()
{
	if (!Compute && !bInitialized && TaskSystem == nullptr && WorkerPool == nullptr && Modules.InstalledCount() == 0)
	{
		return;
	}

	CloseAndDrainCompute();

	// Uninstall all plugins while TaskSystem is still alive so QuiescenceFence stays valid. The sweep is
	// reverse dependency order, so whatever the host installed -- a window-owning `Platform` included --
	// tears its own resources down here; this module never calls into it.
	Modules.UninstallAll();
	Modules.SetQuiescenceFence({});
	if (Compute)
	{
		GetServiceRegistry().Unregister<ICompute>(Compute.get());
		Compute.reset();
	}

	if (TaskSystem != nullptr)
	{
		TaskSystem->Shutdown();
		TaskSystem.reset();
	}

	WorkerPool.reset();
	bInitialized = false;

	// Every frame-scoped pointer is dead by now, so the pages can go back to `FMemory`. (The arena
	// itself stays usable: a later `Initialize()` starts again from zero pages.)
	FrameArena.ReleaseAll();
}

} // namespace Maho