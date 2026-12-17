#pragma once

#include <GeometryGpu/IGeometryResidency.h>

namespace Maho::GeometryGpu
{
std::unique_ptr<IGeometryResidency> MakeGeometryResidency();
}
