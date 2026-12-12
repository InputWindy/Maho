/// @file
/// @brief `RuntimePluginLifecycle` -- `FEngineRuntime` installs its plugins ANONYMOUSLY, discovers
///        their services in-process, and unloads all of them again, with nothing left behind.
///
/// This is the mechanism the whole zero-cross-plugin-`.lib` architecture rests on: the executable
/// imports only `MahoRuntime.dll` (which imports `MahoCore.dll`) and every capability arrives at run
/// time through `FModuleManager::InstallBatch` + `GetService<T>()`. `dumpbin /DEPENDENTS` proves the
/// link half; THIS test proves the runtime half:
///
///   positive       `{"Paths", "Config", "Log"}` installs, `ILog` is discoverable, `Run()` frames
///                  advance, teardown uninstalls everything and the service slot is empty again.
///   negative (a)   a module name that no DLL answers to must make `Initialize` FAIL instead of
///                  leaving a half-initialised runtime.
///   negative (b)   a batch with a declared dependency missing (`{"Log"}` alone -- `Log` declares
///                  `Paths` and `Config`) must be refused at the topological gate, and the refusal
///                  must leave ZERO modules installed.
///
/// Both negatives are the failure modes that a "just try to load it" implementation hides: a
/// silently degraded runtime that reports success and then crashes on the first service lookup.
#include "TestFramework.h"

#include <Log/ILog.h>
#include <Runtime/EngineRuntime.h>

namespace
{

using namespace ::Maho;

/// @brief A host configuration that boots the three foundation modules a real host boots first.
[[nodiscard]] FEngineConfig MakeFoundationConfig()
{
	FEngineConfig Config;
	Config.NumWorkers     = 1;
	Config.MaxFrames      = 2;
	Config.StartupModules = { "Paths", "Config", "Log" };
	return Config;
}

/// @brief A runtime that must be shut down even when an assertion bails out of the case body.
class FScopedRuntime
{
public:
	FScopedRuntime() = default;

	FScopedRuntime(const FScopedRuntime&)            = delete;
	FScopedRuntime& operator=(const FScopedRuntime&) = delete;

	~FScopedRuntime() { Runtime.Shutdown(); }

	[[nodiscard]] FEngineRuntime& Get() noexcept { return Runtime; }

private:
	FEngineRuntime Runtime;
};

void CheckPositiveLifecycle(::Maho::Test::FCaseContext& Context)
{
	FScopedRuntime Scoped;
	FEngineRuntime& Runtime = Scoped.Get();

	const FEngineConfig Config = MakeFoundationConfig();
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	MAHO_TEST_CHECK(Context, Runtime.IsInitialized());
	MAHO_TEST_REQUIRE(Context, Runtime.GetTaskSystem() != nullptr);
	MAHO_TEST_REQUIRE(Context, Runtime.GetWorkerPool() != nullptr);

	// Anonymous install: the batch really started all three, in dependency order.
	MAHO_TEST_CHECK(Context, Runtime.GetModules().InstalledCount() == 3);
	MAHO_TEST_CHECK(Context, Runtime.GetModules().IsInstalled("Paths"));
	MAHO_TEST_CHECK(Context, Runtime.GetModules().IsInstalled("Config"));
	MAHO_TEST_CHECK(Context, Runtime.GetModules().IsInstalled("Log"));

	// Service discovery across the DLL boundary: no import library was linked to reach this.
	ILog* LogService = GetService<ILog>();
	MAHO_TEST_REQUIRE(Context, LogService != nullptr);
	LogService->LogRaw(ELogLevel::Info, "ContractTest", "anonymous plugin lifecycle probe");
	LogService->Flush();

	// The frame loop is a pure clock + task advance; two frames and an unmodified shutdown.
	Runtime.Run(nullptr);

	MAHO_TEST_CHECK(Context, !Runtime.IsInitialized());
	MAHO_TEST_CHECK(Context, Runtime.GetModules().InstalledCount() == 0);
	MAHO_TEST_CHECK(Context, Runtime.GetTaskSystem() == nullptr);
	MAHO_TEST_CHECK(Context, Runtime.GetWorkerPool() == nullptr);
	MAHO_TEST_CHECK_MSG(Context, GetService<ILog>() == nullptr,
		"an unloaded module must not leave a dangling service pointer behind");

	// Teardown is idempotent: a second shutdown on an already-shut-down runtime is a no-op.
	Runtime.Shutdown();
	MAHO_TEST_CHECK(Context, Runtime.GetModules().InstalledCount() == 0);
}

void CheckMissingModuleIsRejected(::Maho::Test::FCaseContext& Context)
{
	FScopedRuntime Scoped;
	FEngineRuntime& Runtime = Scoped.Get();

	FEngineConfig Config;
	Config.NumWorkers     = 1;
	Config.StartupModules = { "MahoContractTestsNoSuchModule" };

	MAHO_TEST_CHECK(Context, !Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	MAHO_TEST_CHECK(Context, !Runtime.IsInitialized());
	MAHO_TEST_CHECK(Context, Runtime.GetModules().InstalledCount() == 0);
	MAHO_TEST_CHECK(Context, Runtime.GetTaskSystem() == nullptr);
	MAHO_TEST_CHECK(Context, GetService<ILog>() == nullptr);
}

void CheckMissingDependencyIsRejected(::Maho::Test::FCaseContext& Context)
{
	FScopedRuntime Scoped;
	FEngineRuntime& Runtime = Scoped.Get();

	// `Log` declares `Paths` and `Config`; the batch names neither, so the topological gate must
	// refuse the batch BEFORE any module starts.
	FEngineConfig Config;
	Config.NumWorkers     = 1;
	Config.StartupModules = { "Log" };

	MAHO_TEST_CHECK(Context, !Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	MAHO_TEST_CHECK(Context, !Runtime.IsInitialized());
	MAHO_TEST_CHECK_MSG(Context, Runtime.GetModules().InstalledCount() == 0,
		"a refused batch must not leave a partially started module set");
	MAHO_TEST_CHECK(Context, GetService<ILog>() == nullptr);
}

void RunRuntimePluginLifecycle(::Maho::Test::FCaseContext& Context)
{
	// Order matters: the positive case proves the mechanism works, the negatives prove it REFUSES
	// the shapes that would otherwise degrade silently.
	CheckPositiveLifecycle(Context);
	CheckMissingModuleIsRejected(Context);
	CheckMissingDependencyIsRejected(Context);
}

} // namespace

MAHO_TEST_CASE("Runtime.PluginLifecycle", RunRuntimePluginLifecycle)
