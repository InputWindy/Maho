/// @file Host log routing is fixed before installation diagnostics, independent of the process CVar.
#include "TestFramework.h"

#include <Config/IConfig.h>
#include <Log/ILog.h>
#include <Paths/IPaths.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace
{
using namespace Maho;

void CheckLogStartupOptions(Test::FCaseContext& Context)
{
	const auto Path = std::filesystem::temp_directory_path()
		/ ("MahoLog-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	MAHO_TEST_REQUIRE(Context, std::filesystem::create_directory(Path));
	struct FScratch
	{
		std::filesystem::path Root;
		~FScratch()
		{
			std::error_code Ignored;
			std::filesystem::remove_all(Root, Ignored);
		}
	} Scratch{Path};

	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = {"Paths", "Config"};
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	MAHO_TEST_REQUIRE(Context, GetPaths() && GetCVarRegistry());
	GetPaths()->SetRoot("Saved", Path);
	auto* Stream = GetCVarRegistry()->RegisterString("Log.ConsoleStream", "none", "Console stream test");
	MAHO_TEST_REQUIRE(Context, Stream && Stream->SetString("none"));

	FLogStartupOptions Policy{ELogConsoleStreamType::Stderr, false};
	auto& Registry = GetServiceRegistry();
	MAHO_TEST_REQUIRE(Context, Registry.Register(&Policy));
	const bool bInstalled = Runtime.GetModules().Install("Log");
	MAHO_TEST_REQUIRE(Context, Registry.Unregister(&Policy));
	MAHO_TEST_REQUIRE(Context, bInstalled && GetLog());
	Policy = {}; // Neither a retained pointer nor a service lookup may change the live selection.
	MAHO_TEST_CHECK(Context, GetLog()->GetConsoleStream() == ELogConsoleStreamType::Stderr);
	MAHO_TEST_CHECK(Context, Stream->GetString() == "none");
	GetLog()->LogRaw(ELogLevel::Info, "Check", "policy probe");
	GetLog()->Flush();
	std::vector<FLogEntry> Recent;
	GetLog()->CopyRecentEntries(0, Recent);
	MAHO_TEST_CHECK(Context, std::any_of(Recent.begin(), Recent.end(),
		[](const FLogEntry& Entry) { return Entry.Message == "policy probe"; }));
	MAHO_TEST_REQUIRE(Context, Runtime.GetModules().Uninstall("Log"));
	MAHO_TEST_CHECK(Context, !std::filesystem::exists(Path / "Logs"));

	// With no policy the previously registered configuration and default rotating file both apply.
	MAHO_TEST_REQUIRE(Context, !GetService<FLogStartupOptions>() && Runtime.GetModules().Install("Log"));
	MAHO_TEST_REQUIRE(Context, GetLog() != nullptr);
	MAHO_TEST_CHECK(Context, GetLog()->GetConsoleStream() == ELogConsoleStreamType::None);
	GetLog()->LogRaw(ELogLevel::Info, "Check", "ordinary host probe");
	GetLog()->Flush();
	MAHO_TEST_REQUIRE(Context, Runtime.GetModules().Uninstall("Log"));
#if MAHO_WITH_LOGGING
	std::ifstream File(Path / "Logs" / "Maho.log", std::ios::binary);
	MAHO_TEST_REQUIRE(Context, File.is_open());
	const std::string Text(std::istreambuf_iterator<char>(File), {});
	MAHO_TEST_CHECK(Context, Text.find("ordinary host probe") != std::string::npos);
	MAHO_TEST_CHECK(Context, Text.find("policy probe") == std::string::npos);
#else
	MAHO_TEST_CHECK(Context, !std::filesystem::exists(Path / "Logs"));
#endif
}
} // namespace

MAHO_TEST_CASE("Log.StartupOptions", CheckLogStartupOptions)
