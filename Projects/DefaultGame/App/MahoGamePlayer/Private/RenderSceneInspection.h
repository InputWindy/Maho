#pragma once

#include <Runtime/CommandLine.h>
#include <filesystem>

namespace Maho
{
struct FRenderAssetInputs;
struct FRenderAssetProducts;

namespace Inspection
{
[[nodiscard]] bool PublishScene(const FRenderAssetInputs& Inputs, const FRenderAssetProducts& Products,
	const std::filesystem::path& Cache, const std::filesystem::path& Deployment, std::string& Fields, std::string& Error);

[[nodiscard]] int RunRenderSceneInspection(int Argc, char** Argv, const FCommandLine& CommandLine,
	const std::filesystem::path& ProgramDirectory);
}
} // namespace Maho
