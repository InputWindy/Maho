/// Offline hierarchy builder. GCLF supplies the authenticated leaves.
#pragma once

#include <GeometryBuilder/GeometryHierarchyBuild.h>

namespace Maho::GeometryBuilder::Hierarchy
{
[[nodiscard]] inline bool Build(const FVirtualResourceReader& Leaves, std::vector<std::byte>& Out)
{
	FHierarchy H;
	return Dag::LoadLeaves(Leaves, H) && Dag::Generate(H)
		&& Dag::Encode(H, Leaves.GetDirectory()->Identity, Out);
}
} // namespace Maho::GeometryBuilder::Hierarchy
