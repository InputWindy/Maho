/// Immutable geometry used by the page encoder. A replacement is atomic across
/// all children and all parents of one group (UE 5.6 ClusterDAG.h:20-34,62-81).
#pragma once

#include <GeometryBuilder/GeometryBuilder.h>
#include <GeometryBuilder/GeometrySimplifyTypes.h>

namespace Maho::GeometryBuilder::Hierarchy
{
inline constexpr std::uint32_t KProducerType = 0x45494847; // GHIE
inline constexpr std::uint32_t KVersion = 1;

/// Explicit tag for the optional external-lock list in the hierarchy identity
/// hasher. Default options never emit it, so their byte stream is unchanged.
inline constexpr std::uint32_t KExternalLockIdentityTag = 0x4558544Cu;

/// Optional hierarchy build policy. The default reproduces the established
/// GHIE bytes and BuildKey exactly.
struct FBuildOptions
{
	bool bPreserveArea = false;
	/// Position IDs whose topology and attributes must survive every reduction
	/// unchanged. Terrain tiles use this to lock the vertices shared with a
	/// neighbouring tile (UE 5.6 Cluster.cpp:541-558, MeshSimplify.cpp:59-66):
	/// the set is treated as an external owner, so every level locks the same
	/// position chain and the root keeps the tile border bit-for-bit.
	std::vector<std::uint32_t> ExternalLockedPositions{};
};

struct FNode
{
	std::uint32_t Level = 0; // Creation pass. A stalled child can skip passes.
	std::uint32_t GeneratingGroup = UINT32_MAX; // Absent for leaves.
	std::uint32_t ConsumingGroup = UINT32_MAX; // Absent for roots.
	FVec3 LodCenter{};
	double LodRadius = 0;
	double Error = 0;
};

struct FReductionGroup
{
	std::vector<std::uint32_t> Children;
	std::vector<std::uint32_t> Parents;
	// Children and Parents are flattened independently in cluster then triangle
	// order. Every child face has one witness and every parent has a survivor.
	std::vector<FWitness> Witnesses;
	FRejectionStats Stats{};
	std::uint32_t TargetTriangles = 0;
	std::uint32_t LockedPositions = 0;
	double LocalError = 0;
};

struct FHierarchy
{
	FDirectory Leaves;
	// Leaves keep GCLF order and source identities. A generated vertex/face is
	// identified by (cluster, local index). Its SourceVertex/SourceTriangle
	// holds that local index only. Follow group witnesses for source coverage.
	// PositionId is canonical across the mesh, including earlier passes.
	std::vector<FCluster> Clusters;
	std::vector<FNode> Nodes;
	std::vector<FReductionGroup> Groups;
	std::vector<std::uint32_t> Roots;
	FRejectionStats StalledStats{};
	std::uint32_t StalledGroups = 0; // Attempts without an accepted reduction.
};

} // namespace Maho::GeometryBuilder::Hierarchy
