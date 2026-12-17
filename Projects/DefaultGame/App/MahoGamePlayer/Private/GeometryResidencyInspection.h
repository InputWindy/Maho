#pragma once

#include <Runtime/CommandLine.h>

#include <filesystem>

namespace Maho::Inspection
{
[[nodiscard]] int RunGeometryResidencyInspection(int Argc, char** Argv, const FCommandLine& CommandLine,
	const std::filesystem::path& ProgramDirectory);
}
