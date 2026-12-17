#pragma once

#include <Runtime/CommandLine.h>

#include <filesystem>

namespace Maho::Inspection
{
[[nodiscard]] int RunPageStreamingInspection(int Argc, char** Argv, const FCommandLine& CommandLine,
	const std::filesystem::path& ProgramDirectory);
}
