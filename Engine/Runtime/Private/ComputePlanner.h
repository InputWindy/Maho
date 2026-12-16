#pragma once

#include <Runtime/ComputeGraph.h>

namespace Maho
{
[[nodiscard]] FGraphPlan PlanComputeGraph(const ICompute& Host, const FGraphRequest& Request, bool bCpuReady = true);
// The submitted request is private. On return its logical port lists may have moved into the plan.
[[nodiscard]] FGraphPlan PlanSubmission(const ICompute& Host, FGraphRequest& Request, bool bCpuReady);
} // namespace Maho
