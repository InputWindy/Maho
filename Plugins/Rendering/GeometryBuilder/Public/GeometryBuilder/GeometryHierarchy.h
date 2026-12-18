/// Offline hierarchy builder. GCLF supplies the authenticated leaves.
#pragma once

#include <GeometryBuilder/GeometryHierarchyBuild.h>

namespace Maho::GeometryBuilder::Hierarchy
{
[[nodiscard]] inline bool Build(const FVirtualResourceReader& Leaves, const FBuildOptions& Options,
	std::vector<std::byte>& Out)
{
	FHierarchy H;
	return Dag::LoadLeaves(Leaves, H) && Dag::Generate(H, Options)
		&& Dag::Encode(H, Leaves.GetDirectory()->Identity, Options, Out);
}

[[nodiscard]] inline bool Build(const FVirtualResourceReader& Leaves, std::vector<std::byte>& Out)
{
	return Build(Leaves, FBuildOptions{}, Out);
}

[[nodiscard]] inline bool Build(const FVirtualResourceReader& Leaves, std::vector<std::byte>& Out,
	const FBuildOptions& Options)
{
	return Build(Leaves, Options, Out);
}
} // namespace Maho::GeometryBuilder::Hierarchy
