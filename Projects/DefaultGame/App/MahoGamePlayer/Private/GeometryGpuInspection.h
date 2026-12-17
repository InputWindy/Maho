#pragma once

#include <Runtime/CommandLine.h>

#include <filesystem>

namespace Maho::Inspection
{
[[nodiscard]] int RunGeometryGpuInspection(int Argc, char** Argv, const FCommandLine& CommandLine,
	const std::filesystem::path& ProgramDirectory);
}
