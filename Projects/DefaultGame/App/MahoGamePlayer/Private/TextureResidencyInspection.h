#pragma once

#include <Runtime/CommandLine.h>

#include <filesystem>

namespace Maho::Inspection
{
[[nodiscard]] int RunTextureResidencyInspection(int Argc, char** Argv, const FCommandLine& CommandLine,
	const std::filesystem::path& ProgramDirectory);
}
