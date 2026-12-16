#include "TestFramework.h"

#include <cstdio>
#include <utility>

namespace Maho::Test
{

namespace
{

/// @brief The process-wide case list. A function-local static keeps initialisation order safe: a
///        `FCaseRegistrar` in another translation unit may run before this one's dynamic init.
std::vector<FTestCase>& MutableCases()
{
	static std::vector<FTestCase> Cases;
	return Cases;
}

} // namespace

FCaseRegistrar::FCaseRegistrar(const char* Name, FCaseFunction Run)
{
	if (Name == nullptr || Run == nullptr)
	{
		std::fputs("maho tests: a case was registered with a null name or body\n", stderr);
		return;
	}
	MutableCases().push_back(FTestCase{ Name, Run });
}

const std::vector<FTestCase>& GetRegisteredCases()
{
	return MutableCases();
}

const FTestCase* FindCase(std::string_view Name)
{
	for (const FTestCase& Case : MutableCases())
	{
		if (Name == Case.Name)
		{
			return &Case;
		}
	}
	return nullptr;
}

std::size_t GetRegisteredCaseCount()
{
	return MutableCases().size();
}

void FCaseContext::RecordFailure(const char* File, int Line, std::string_view Expression,
	std::string_view Detail)
{
	Failures.push_back(FFailure{
		(File != nullptr) ? std::string(File) : std::string{},
		std::string(Expression),
		std::string(Detail),
		Line });
}

void FCaseContext::RecordFatalFailure(const char* File, int Line, std::string_view Expression,
	std::string_view Detail)
{
	RecordFailure(File, Line, Expression, Detail);
	bAborted = true;
}

void FCaseContext::Report(std::string_view Message)
{
	std::printf("# %.*s\n", static_cast<int>(Message.size()), Message.data());
	std::fflush(stdout);
}

} // namespace Maho::Test
