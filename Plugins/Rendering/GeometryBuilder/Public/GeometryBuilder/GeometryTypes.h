/// Offline leaf clusters. Source references are mesh-local, never instance or device addresses.
#pragma once

#include <StandardAssets/StandardAssets.h>
#include <VirtualResource/VirtualResource.h>

namespace Maho::GeometryBuilder
{

inline constexpr std::uint32_t KProducerType = 0x464c4347; // GCLF
inline constexpr std::uint32_t KVersion = 1;

// Upper limits match UE 5.6 Shaders/Shared/NaniteDefinitions.h:23-33.
struct FSettings
{
	std::uint32_t MaxTriangles = 128;
	std::uint32_t MaxVertices = 256;
	std::uint32_t MaxMaterials = 64;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return MaxTriangles && MaxTriangles <= 128 && MaxVertices >= 3 && MaxVertices <= 256
			&& MaxMaterials && MaxMaterials <= 64;
	}
};

/// Sections share a mesh space. SourceFlags bits 0..5 denote authored normals, tangents,
/// UV0, indices, explicit slot and reversed winding from a mirrored transform.
struct FSourceSection
{
	const FStaticMeshAsset* Geometry = nullptr;
	std::uint32_t NodeIndex = 0;
	std::uint32_t PrimitiveIndex = 0;
	std::uint32_t MaterialSlotIndex = 0;
	std::uint32_t SourceFlags = 0;
};

struct FInput
{
	std::span<const FSourceSection> Sections;
	FSettings Settings{};
};

struct FAuxLayout
{
	std::uint32_t ComponentCount = 0;
	EStaticMeshAuxSlotInterpolationType InterpolationType{};
	EStaticMeshAuxSlotTransformType TransformType{};
};

struct FSection
{
	std::uint32_t NodeIndex = 0;
	std::uint32_t PrimitiveIndex = 0;
	std::uint32_t MaterialSlotIndex = 0;
	std::uint32_t SourceFlags = 0;
	std::uint32_t VertexCount = 0;
	std::uint32_t TriangleCount = 0;
	std::uint32_t StreamMask = 0; // 1 normal, 2 tangent, 4 UV0. Includes generated streams.
	std::array<FAuxLayout, KStaticMeshMaxAuxSlots> AuxSlots{};
};

struct FPage
{
	std::uint64_t PageId = 0;
	std::uint32_t FirstCluster = 0;
	std::uint32_t ClusterCount = 0;
	std::uint32_t TriangleCount = 0;
	std::uint32_t VertexCount = 0; // Sum of local vertex counts, including boundary copies.
	std::uint64_t LogicalBytes = 0;
	FContentHash256 LogicalHash{};
};

struct FDirectory
{
	FSettings Settings{};
	std::uint32_t TriangleCount = 0;
	std::uint32_t VertexCount = 0; // Source attribute vertices, including unused ones.
	std::uint32_t PositionCount = 0; // Distinct finite source positions.
	std::uint32_t ClusterCount = 0;
	std::vector<FSection> Sections;
	std::vector<FPage> Pages;
};

struct FVertex
{
	std::uint32_t SectionIndex = 0;
	std::uint32_t SourceVertex = 0;
	std::uint32_t PositionId = 0; // Exact position equivalence across the whole mesh.
	FVec3 Position{};
	FVec3 Normal{};
	FVec4 Tangent{};
	FVec2 Uv0{};
	std::array<FVec4, KStaticMeshMaxAuxSlots> Aux{};
};

/// For edge i -> (i+1)%3, every reversed pair of PositionIds in nondegenerate
/// triangles is a neighbor. Same-direction overlaps never count as neighbors.
struct FEdge
{
	std::uint32_t Incidence = 0; // Both directions, including this edge.
	std::uint32_t OppositeCount = 0;
	std::uint32_t ExternalCount = 0; // Opposites in other clusters.
};

struct FTriangle
{
	std::uint32_t SectionIndex = 0;
	std::uint32_t SourceTriangle = 0; // Section-local, original cyclic order.
	std::array<std::uint32_t, 3> Indices{};
	bool bDegenerate = false;
	std::array<FEdge, 3> Edges{};
};

struct FBounds
{
	FVec3 Min{};
	FVec3 Max{};
	FVec3 Center{};
	double Radius = 0;
	double MaxEdgeLength = 0;
	double SurfaceArea = 0;
};

struct FCluster
{
	std::vector<FVertex> Vertices;
	std::vector<FTriangle> Triangles;
	FBounds Bounds{};
};

} // namespace Maho::GeometryBuilder
