/// Group-local, attribute-aware reduction of authenticated clusters. See
/// docs/ue_distill/GeometryHierarchy.md for the UE 5.6 references and cut invariants.
#pragma once

#include <GeometryBuilder/GeometryTypes.h>

namespace Maho::GeometryBuilder::Hierarchy
{

/// Count rejection events during candidate evaluation, including reevaluations.
/// Collapses counts actual contractions, each eliminating one or two faces.
/// Fold includes winding/normal inversions and excessive corner displacement.
struct FRejectionStats
{
	std::uint64_t Collapses{}, Locked{}, Topology{}, Material{}, Attribute{}, Fold{}, Numerical{};
};

/// Each input face maps by its three corners onto a single surviving output
/// face of the same section. Surviving faces themselves map by identity.
/// A Deleted witness records a face removed by the target-reaching fallback
/// (UE 5.6 MeshSimplify.cpp:1032-1056): Corners are the single anchor corner
/// of the surviving face named by Triangle and the anchor distance bounds
/// LocalError. Deletion never touches a locked position.
struct FWitness
{
	std::uint32_t Triangle{};
	std::array<std::uint32_t, 3> Corners{};
	bool Deleted{};
};

struct FReduction
{
	// Unpartitioned. PositionId retains a surviving endpoint's label. The
	// consumer assigns fresh identities and rebuilds bounds and incidence.
	FCluster Mesh;
	std::vector<FWitness> Witnesses;
	FRejectionStats Stats;
};

} // namespace Maho::GeometryBuilder::Hierarchy
