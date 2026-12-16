#pragma once

#include <Runtime/ICompute.h>

namespace Maho
{

class FEngineRuntime;
[[nodiscard]] std::unique_ptr<ICompute> CreateComputeHost(FEngineRuntime& Runtime, std::size_t Capacity);

} // namespace Maho
