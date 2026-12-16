#pragma once

#include <Runtime/ComputeGraph.h>

namespace Maho
{
[[nodiscard]] FGraphPlan PlanComputeGraph(const ICompute& Host, const FGraphRequest& Request, bool bCpuReady = true);
} // namespace Maho
