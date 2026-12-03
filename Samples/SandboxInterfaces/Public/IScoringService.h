/// @file
/// @brief Pure interface header shared between the host (`MahoSandbox`) and the anonymous plugin
///        DLL (`SandboxPlugin.dll`). Neither links the other — `MahoSandbox` discovers `IScoringService`
///        at runtime through `Maho::GetService<IScoringService>()`.
#pragma once

#include <cstdint>

namespace Maho::Sandbox
{

struct IScoringService
{
	virtual ~IScoringService() = default;

	virtual void                  AddScore(std::int32_t Delta) = 0;
	[[nodiscard]] virtual std::int32_t GetTotalScore() const = 0;
	[[nodiscard]] virtual const char*  GetProviderName() const = 0;
};

} // namespace Maho::Sandbox
