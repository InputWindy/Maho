/// Attribute-aware edge contraction within a group.
#pragma once

#include <GeometryBuilder/GeometrySimplifyTypes.h>

namespace Maho::GeometryBuilder::Hierarchy
{
/// LockedPositions includes every position shared with another group.
/// The directed multiset between locked vertices, including attributes, is
/// invariant. Even an interior diagonal between locks could coincide with
/// another group's edge. A reduction may legitimately stop above target.
[[nodiscard]] inline bool Simplify(const GeometryBuilder::FDirectory& Leaves, std::span<const FCluster> Children,
	std::span<const std::uint32_t> LockedPositions, std::uint32_t TargetTriangles, FReduction& Out);
[[nodiscard]] inline bool Simplify(const GeometryBuilder::FDirectory& Leaves, std::span<const FCluster> Children,
	std::span<const std::uint32_t> LockedPositions, std::uint32_t TargetTriangles,
	const FSimplifyOptions& Options, FReduction& Out);

} // namespace Maho::GeometryBuilder::Hierarchy

#include <GeometryBuilder/GeometrySimplifyReduction.h>
