#pragma once

#include <Runtime/CommandLine.h>
#include <filesystem>

namespace Maho::Inspection
{
[[nodiscard]] int RunVertexFactoryInspection(int Argc, char** Argv, const FCommandLine& Line,
	const std::filesystem::path& ProgramDirectory);
}
