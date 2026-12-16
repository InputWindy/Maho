/// @file
/// @brief The minimal, dependency-free core every `Tests/` case uses: assertion macros, per-case
///        failure collection and static case registration.
///
/// WHY THIS EXISTS (R0): `Tests/` is the engine's LONG-LIVED regression entry point, not a one-off
/// acceptance harness. A later task must be able to add a mechanism test by dropping ONE file into
/// `Tests/Private/` and appending it to the target's source list -- no central case table, no
/// framework to install, no test runner binary. Registration is a static initialiser, and CTest
/// learns one test per case from `Tests/CMakeLists.txt`.
///
/// Deliberately NOT a third-party framework: a test binary may link `MahoRuntime` + `Math` +
/// header-only `*.Interfaces` and nothing else (R3). Every symbol here lives in the test executable.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::Test
{

/// @brief One recorded assertion failure: where it is, and what did not hold.
struct FFailure
{
	std::string File;
	std::string Expression;
	std::string Detail;
	int         Line = 0;
};

/// @brief The running state of ONE case: failure sink + the process arguments a case may need.
///
/// A case receives exactly one of these. `MAHO_TEST_CHECK` never throws and never aborts, so a case
/// reports every broken expectation instead of only the first; `MAHO_TEST_REQUIRE` latches the abort
/// flag and returns from the case body when continuing would dereference a null pointer.
class FCaseContext
{
public:
	explicit FCaseContext(std::vector<FFailure>& InFailures) noexcept
		: Failures(InFailures)
	{
	}

	FCaseContext(const FCaseContext&)            = delete;
	FCaseContext& operator=(const FCaseContext&) = delete;

	/// @brief Records a non-fatal failure and keeps the case running.
	void RecordFailure(const char* File, int Line, std::string_view Expression, std::string_view Detail);

	/// @brief Records a failure and latches the abort flag (used by `MAHO_TEST_REQUIRE`).
	void RecordFatalFailure(const char* File, int Line, std::string_view Expression,
		std::string_view Detail);

	/// @brief Prints an informational line (prefixed `# `) -- evidence, never a result.
	void Report(std::string_view Message);

	[[nodiscard]] bool        IsAborted() const noexcept { return bAborted; }
	[[nodiscard]] std::size_t GetFailureCount() const noexcept { return Failures.size(); }

	/// @brief The host's own `argc` / `argv`, so a case can drive `FEngineRuntime::Initialize`.
	void                 SetArguments(int InArgc, char** InArgv) noexcept
	{
		Argc = InArgc;
		Argv = InArgv;
	}
	[[nodiscard]] int    GetArgc() const noexcept { return Argc; }
	[[nodiscard]] char** GetArgv() const noexcept { return Argv; }

private:
	std::vector<FFailure>& Failures;
	int                    Argc     = 0;
	char**                 Argv     = nullptr;
	bool                   bAborted = false;
};

/// @brief A case body. The parameter is the `Context` the assertion macros take.
using FCaseFunction = void (*)(FCaseContext&);

/// @brief One registered case: a stable CTest-visible name plus its body.
struct FTestCase
{
	const char*    Name = nullptr;
	FCaseFunction  Run  = nullptr;
};

/// @brief Static-initialiser registration record (`MAHO_TEST_CASE`).
struct FCaseRegistrar
{
	FCaseRegistrar(const char* Name, FCaseFunction Run);
};

/// @brief Every case registered in this process, in static-initialisation order.
[[nodiscard]] const std::vector<FTestCase>& GetRegisteredCases();

/// @brief Looks a case up by name; `nullptr` when no case carries it.
[[nodiscard]] const FTestCase* FindCase(std::string_view Name);

/// @brief How many cases this binary carries (`0` means the suite is empty and must not pass).
[[nodiscard]] std::size_t GetRegisteredCaseCount();

} // namespace Maho::Test

/// @brief Registers a case body. Put it once per body, at file scope, after the function.
#define MAHO_TEST_CASE(Name, Function)                                                             \
	namespace                                                                                     \
	{                                                                                             \
		const ::Maho::Test::FCaseRegistrar MahoTestCaseRegistrar_##Function{ Name, &Function };    \
	}

/// @brief Non-fatal assertion: records the failure and CONTINUES the case.
#define MAHO_TEST_CHECK(Context, Expression)                                                       \
	do                                                                                             \
	{                                                                                              \
		if (!(Expression))                                                                         \
		{                                                                                          \
			(Context).RecordFailure(__FILE__, __LINE__, #Expression, {});                          \
		}                                                                                          \
	} while (false)

/// @brief Non-fatal assertion carrying a human-readable detail (what the values actually were).
#define MAHO_TEST_CHECK_MSG(Context, Expression, Detail)                                           \
	do                                                                                             \
	{                                                                                              \
		if (!(Expression))                                                                         \
		{                                                                                          \
			(Context).RecordFailure(__FILE__, __LINE__, #Expression, (Detail));                    \
		}                                                                                          \
	} while (false)

/// @brief Fatal assertion: records the failure and RETURNS from the case body.
#define MAHO_TEST_REQUIRE(Context, Expression)                                                     \
	do                                                                                             \
	{                                                                                              \
		if (!(Expression))                                                                         \
		{                                                                                          \
			(Context).RecordFatalFailure(__FILE__, __LINE__, #Expression, {});                     \
			return;                                                                                \
		}                                                                                          \
	} while (false)

/// @brief Fatal assertion with a detail message.
#define MAHO_TEST_REQUIRE_MSG(Context, Expression, Detail)                                         \
	do                                                                                             \
	{                                                                                              \
		if (!(Expression))                                                                         \
		{                                                                                          \
			(Context).RecordFatalFailure(__FILE__, __LINE__, #Expression, (Detail));               \
			return;                                                                                \
		}                                                                                          \
	} while (false)
