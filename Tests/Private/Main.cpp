/// @file
/// @brief The single test host of `Tests/`: selects ONE case by name, runs it and maps the result
///        onto the process exit code CTest reads.
///
/// EXIT CODES (the whole contract CTest depends on):
///   0  the selected case ran and every assertion held
///   1  the selected case ran and at least one assertion failed (`--self-test-assertion` too)
///   2  NO case was selected: no argument at all, or a name no case carries
///
/// Code 2 is what makes an EMPTY selection a failure rather than a silent pass: a mis-typed filter,
/// a renamed case or a build that lost its cases can never be mistaken for a green run. CTest's
/// `execution.noTestsAction = "error"` (the presets in `CMakePresets.json`) closes the same hole one
/// level up, for a suite that registered no test at all.
///
/// ONE CASE PER PROCESS, on purpose: a mechanism test starts from a clean service registry, a clean
/// plugin set and a clean allocator, so a case can never pass because a previous case left state
/// behind. CTest registers one test per case name (`Tests/CMakeLists.txt`) and gets one row per
/// mechanism, which is what makes a regression name the mechanism it broke.
#include "TestFramework.h"

#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

namespace
{

constexpr int KExitPassed          = 0;
constexpr int KExitCaseFailed      = 1;
constexpr int KExitSelectionFailed = 2;

void PrintUsage()
{
	std::fputs("usage: MahoEngineContractTests <case> [--list]\n", stderr);
	std::fputs("       MahoEngineContractTests --list\n", stderr);
	std::fputs("       MahoEngineContractTests --self-test-assertion\n", stderr);
}

void PrintCaseList()
{
	for (const Maho::Test::FTestCase& Case : Maho::Test::GetRegisteredCases())
	{
		std::printf("case %s\n", Case.Name);
	}
	std::printf("cases=%d\n", static_cast<int>(Maho::Test::GetRegisteredCaseCount()));
}

void PrintFailures(const std::vector<Maho::Test::FFailure>& Failures)
{
	for (const Maho::Test::FFailure& Failure : Failures)
	{
		if (Failure.Detail.empty())
		{
			std::printf("%s(%d): CHECK failed: %s\n", Failure.File.c_str(), Failure.Line,
				Failure.Expression.c_str());
		}
		else
		{
			std::printf("%s(%d): CHECK failed: %s -- %s\n", Failure.File.c_str(), Failure.Line,
				Failure.Expression.c_str(), Failure.Detail.c_str());
		}
	}
}

/// @brief Runs one case body and reports it. Returns the process exit code.
int RunCase(const Maho::Test::FTestCase& Case, int Argc, char** Argv)
{
	std::vector<Maho::Test::FFailure> Failures;
	Maho::Test::FCaseContext          Context(Failures);
	Context.SetArguments(Argc, Argv);

	std::printf("[ RUN      ] %s\n", Case.Name);
	std::fflush(stdout);

	Case.Run(Context);

	const std::size_t FailureCount = Context.GetFailureCount();
	PrintFailures(Failures);

	if (FailureCount == 0)
	{
		std::printf("[       OK ] %s (failures=0)\n", Case.Name);
		std::fflush(stdout);
		return KExitPassed;
	}

	std::printf("[  FAILED  ] %s (failures=%d)\n", Case.Name, static_cast<int>(FailureCount));
	std::fflush(stdout);
	return KExitCaseFailed;
}

/// @brief Proves the assertion path is LIVE: it records one failing check and must exit non-zero.
///
/// `Tests/CMakeLists.txt` registers it with `WILL_FAIL TRUE`, so the suite fails if this ever starts
/// "passing" -- which is exactly what a framework whose assertions silently do nothing would do.
int RunAssertionSelfTest()
{
	std::vector<Maho::Test::FFailure> Failures;
	Maho::Test::FCaseContext          Context(Failures);

	// Both conditions are false at RUN time through values the compiler cannot fold, so this file
	// stays `/W4`-clean (a literal `1 + 1 == 3` would be C4127 "conditional expression is constant").
	const std::size_t FailuresBefore = Failures.size();
	MAHO_TEST_CHECK(Context, FailuresBefore == 3);
	MAHO_TEST_CHECK_MSG(Context, Failures.size() == FailuresBefore + 2,
		"the framework must report this second failure too");

	PrintFailures(Failures);

	const bool bRecorded = Context.GetFailureCount() == 2;
	std::printf("[  SELFTEST ] recorded=%d failures=%d\n", bRecorded ? 1 : 0,
		static_cast<int>(Context.GetFailureCount()));
	std::fflush(stdout);

	return bRecorded ? KExitCaseFailed : KExitPassed;
}

} // namespace

int main(int Argc, char** Argv)
{
	for (int Index = 1; Index < Argc; ++Index)
	{
		if (Argv[Index] == nullptr)
		{
			continue;
		}
		const std::string_view Argument(Argv[Index]);
		if (Argument == "--list")
		{
			PrintCaseList();
			return KExitPassed;
		}
		if (Argument == "--self-test-assertion")
		{
			return RunAssertionSelfTest();
		}
	}

	std::string_view CaseName;
	for (int Index = 1; Index < Argc; ++Index)
	{
		if (Argv[Index] == nullptr)
		{
			continue;
		}
		const std::string_view Argument(Argv[Index]);
		if (!Argument.empty() && Argument.front() == '-')
		{
			continue;
		}
		CaseName = Argument;
		break;
	}

	if (CaseName.empty())
	{
		std::fputs("maho tests: no case selected -- an empty selection is an error, never a pass\n",
			stderr);
		PrintUsage();
		PrintCaseList();
		return KExitSelectionFailed;
	}

	const Maho::Test::FTestCase* Case = Maho::Test::FindCase(CaseName);
	if (Case == nullptr)
	{
		std::printf("maho tests: no case named '%.*s'\n", static_cast<int>(CaseName.size()),
			CaseName.data());
		PrintCaseList();
		return KExitSelectionFailed;
	}

	return RunCase(*Case, Argc, Argv);
}
