/// CPU-only import and derivation entry point. Keep the builder implementations
/// separate from the presentation host and its rendering and simulation headers.
#pragma once

#include <Runtime/CommandLine.h>

#include <filesystem>

namespace Maho::Inspection
{

[[nodiscard]] int RunRenderInputInspection(int Argc, char** Argv, const FCommandLine& CommandLine,
	const std::filesystem::path& ProgramDirectory);

} // namespace Maho::Inspection
