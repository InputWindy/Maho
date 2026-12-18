/// Group-local, attribute-aware reduction of authenticated clusters. See
/// docs/ue_distill/GeometryHierarchy.md for the UE 5.6 references and cut invariants.
#pragma once

#include <GeometryBuilder/GeometryTypes.h>

namespace Maho::GeometryBuilder::Hierarchy
{

/// Optional deterministic post-processing (UE 5.6 MeshSimplify.cpp:1187-1320).
/// Disabled by default so the established contraction result is unchanged.
struct FSimplifyOptions
{
	bool bPreserveArea = false;
};

/// Build-time diagnostics for the optional area-preservation pass. These
/// fields are memory-only and never enter the GHIE wire format.
struct FPreserveAreaStats
{
	std::uint32_t AppliedSection = UINT32_MAX;
	double AreaDelta = 0;
	double RemainingArea = 0;
	double Perimeter = 0;
	double DilateDistance = 0;
	std::uint32_t MovedNodes = 0;
	bool bApplied = false;
	bool bRejected = false;
};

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
	FPreserveAreaStats PreserveArea;
};

} // namespace Maho::GeometryBuilder::Hierarchy
