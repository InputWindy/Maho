/// @file
/// @brief Terrain single-source-of-truth value contracts for the Nanite terrain tile builder, the
///        co-sourced heightfield queries and the RVT splat export bridge.
///
/// Design (R0): the `FTerrainTileSource` is the ONE height / weight array. The visual Nanite mesh, the
/// physical heightfield queries and the runtime-virtual-texture splat export all decode the SAME
/// 16-bit samples with the SAME formula, so visual and physical geometry can never drift:
///   - height encode/decode: UE 5.6 `LandscapeDataAccess.h:13-14,26-36` (`(H - 32768) / 128`);
///   - fixed quad diagonal `(0,0)-(1,1)`: UE 5.6 `LandscapeEdit.cpp:4624-4630` and Chaos
///     `HeightField.cpp:937-969`;
///   - border vertex locking (no skirts): UE 5.6 `Cluster.cpp:541-558`, `MeshSimplify.cpp:59-66`;
///   - optional skirt extrusion: UE 5.6 `LandscapeEdit.cpp:4533-4545`.
///
/// Coordinate convention (`Plugins/Foundation/Math/Public/Math/IMath.h`): right-handed, Y-up,
/// horizontal plane `(X, Z)`, height `+Y`. A tile at `(TileCoordX, TileCoordZ)` starts at
/// `WorldOrigin.XZ + (TileCoordX * TileQuads, TileCoordZ * TileQuads) * QuadSizeMeters`. Vertex
/// `(x, z)` of the local grid has its world X/Z computed in binary64 from the GLOBAL integer grid
/// coordinate and then rounded once to float, so the right edge of tile `(tx, tz)` and the left edge
/// of `(tx + 1, tz)` are the exact same bits (zero-crack precondition).
#pragma once

#include <Math/IMath.h>
#include <GeometryBuilder/GeometryPages.h>
#include <VirtualResource/VirtualResourceFormat.h>

#include <cmath>
#include <cstdint>
#include <vector>

namespace Maho
{

/// @brief The material-instance handle packs a 16-bit generation and a 16-bit index.
///
/// Published contract on the other side of the dependency edge: `MaterialSsboCapacity.h:194-203`
/// pins `KMaterialSsboMaxInstances <= 65536` so `(Generation << 16) | (Index & 0xFFFF)` stays exact.
/// A terrain consumer never includes the material plugin's headers; it includes this file.
inline constexpr std::uint32_t KTerrainMaterialIndexBits = 16u;
inline constexpr std::uint32_t KTerrainMaterialIndexMask = 0xFFFFu;

static_assert(KTerrainMaterialIndexBits == 16u,
	"the material handle contract packs the instance index into sixteen bits");

/// @brief Packs `(Generation << 16) | (Index & 0xFFFF)` (MaterialSsboCapacity.h:194-203).
[[nodiscard]] inline constexpr std::uint32_t PackTerrainMaterialHandle(
	std::uint16_t Generation, std::uint16_t Index) noexcept
{
	return (static_cast<std::uint32_t>(Generation) << KTerrainMaterialIndexBits)
		| (static_cast<std::uint32_t>(Index) & KTerrainMaterialIndexMask);
}

/// @brief One unpacked terrain material instance handle.
struct FTerrainMaterialHandle
{
	std::uint16_t Generation = 0;
	std::uint16_t Index = 0;
};

/// @brief Inverse of `PackTerrainMaterialHandle`.
[[nodiscard]] inline constexpr FTerrainMaterialHandle UnpackTerrainMaterialHandle(
	std::uint32_t Handle) noexcept
{
	FTerrainMaterialHandle Result;
	Result.Generation = static_cast<std::uint16_t>(Handle >> KTerrainMaterialIndexBits);
	Result.Index = static_cast<std::uint16_t>(Handle & KTerrainMaterialIndexMask);
	return Result;
}

/// @brief Generation word of a packed terrain material handle.
[[nodiscard]] inline constexpr std::uint16_t TerrainMaterialHandleGeneration(
	std::uint32_t Handle) noexcept
{
	return static_cast<std::uint16_t>(Handle >> KTerrainMaterialIndexBits);
}

/// @brief Instance index word of a packed terrain material handle.
[[nodiscard]] inline constexpr std::uint16_t TerrainMaterialHandleIndex(
	std::uint32_t Handle) noexcept
{
	return static_cast<std::uint16_t>(Handle & KTerrainMaterialIndexMask);
}

/// @brief Maximum number of splat (weightmap) layers a terrain tile may carry (at least 8).
/// Matches the RVT layer ceiling (`KRvtMaxLayers` in `VirtualTexture/RvtTypes.h`).
inline constexpr std::uint32_t KTerrainMaxLayers = 16u;

/// @brief Height encode step of the UE landscape format: one uint16 step is `1 / 128` of the local
/// height unit (UE 5.6 `LandscapeDataAccess.h:13-14`). `HeightScaleMeters` multiplies that unit.
inline constexpr float KTerrainHeightZScale = 1.0f / 128.0f;

/// @brief Minimum height range of the RVT world-height quantiser, matching the `max(range, 1e-3)`
/// guard of `FRvtVolumeDesc::HeightRange()` (`VirtualTexture/RvtTypes.h`).
inline constexpr float KTerrainMinHeightRange = 1.0e-3f;

/// @brief Maximum component difference a shared seam normal may show and still be continuous.
inline constexpr float KTerrainSeamNormalTolerance = 1.0e-4f;

/// @brief The optional one-ring of neighbour heights just OUTSIDE a tile's border.
///
/// Tile vertices cover local integer coordinates `0 .. TileQuads`. The one-ring covers
/// `-1` and `TileQuads + 1` on both axes, which is exactly the second-to-last row/column of the
/// adjacent tile (the shared border itself is the same vertex line). With this ring every border
/// vertex accumulates the SAME set of six incident triangles as its neighbour does, so shared-edge
/// normals and tangents are bitwise identical (not merely close) when both tiles supply their ring.
/// A missing ring degrades the accumulation to the tile's own inside triangles only.
struct FTerrainBorderRing
{
	/// One-ring column/row heights, each of length `TileVerts`. The flags are authoritative: a
	/// mis-sized vector with its flag set makes `FTerrainTileSource::IsValid()` false.
	std::vector<std::uint16_t> NegX;
	std::vector<std::uint16_t> PosX;
	std::vector<std::uint16_t> NegZ;
	std::vector<std::uint16_t> PosZ;
	bool bHasNegX = false;
	bool bHasPosX = false;
	bool bHasNegZ = false;
	bool bHasPosZ = false;

	/// Outer corner heights at `(-1,-1)`, `(TileQuads + 1,-1)`, `(-1,TileQuads + 1)` and
	/// `(TileQuads + 1,TileQuads + 1)`.
	std::uint16_t CornerNN = 0;
	std::uint16_t CornerPN = 0;
	std::uint16_t CornerNP = 0;
	std::uint16_t CornerPP = 0;
	bool bHasCornerNN = false;
	bool bHasCornerPN = false;
	bool bHasCornerNP = false;
	bool bHasCornerPP = false;
};

/// @brief The single source of truth for one terrain tile.
struct FTerrainTileSource
{
	/// Tile coordinates in the terrain grid. Negative coordinates are legal.
	std::int32_t TileCoordX = 0;
	std::int32_t TileCoordZ = 0;

	/// Number of quads per side; the vertex side is `TileVerts = TileQuads + 1` (must be >= 2).
	std::uint32_t TileQuads = 16u;

	/// World size of one quad along X and Z.
	float QuadSizeMeters = 1.0f;

	/// `HeightScaleMeters` multiplies the UE local height unit; one uint16 step is
	/// `HeightScaleMeters / 128` metres (UE 5.6 `LandscapeDataAccess.h:13-14`).
	float HeightScaleMeters = 1.0f;

	/// World Y of the encoded mid-grey sample 32768.
	float BaseHeightMeters = 0.0f;

	/// World position of the tile's local `(0, 0)` vertex's horizontal origin. `WorldOrigin.Y` is not
	/// used for vertex heights (they come from `BaseHeightMeters`); it is kept for callers that store
	/// a full placement. World X of local grid `x` is
	/// `WorldOrigin.X + (TileCoordX * TileQuads + x) * QuadSizeMeters` evaluated in binary64.
	FVec3 WorldOrigin{ 0.0f, 0.0f, 0.0f };

	/// Row-major `TileVerts * TileVerts` 16-bit samples, indexed `z * TileVerts + x`.
	/// `Y = BaseHeightMeters + (float(H) - 32768.0f) * (HeightScaleMeters / 128.0f)`.
	std::vector<std::uint16_t> Heights;

	/// Optional outside one-ring used for exact cross-tile border normals.
	FTerrainBorderRing BorderRing;

	/// Number of splat layers (`0 .. KTerrainMaxLayers`).
	std::uint32_t LayerCount = 0u;

	/// Layer-major, row-major weights: `layer * (TileVerts * TileVerts) + z * TileVerts + x`, `0..255`.
	std::vector<std::uint8_t> LayerWeights;

	/// Optional per-quad collision mask, length `TileQuads * TileQuads` (or empty). `0` = visible and
	/// collidable, non-zero = no collision. Indexed `z * TileQuads + x`.
	std::vector<std::uint8_t> QuadNoCollisionMask;

	/// Material slot index carried into the GCLF section.
	std::uint32_t MaterialSlotIndex = 0u;

	/// Optional UE skirt fallback (`LandscapeEdit.cpp:4533-4545`). Default false uses the skirt-free
	/// border vertex locking path.
	bool bGenerateSkirt = false;
	float SkirtDepthMeters = 0.5f;

	/// @brief Side length in vertices (`TileQuads + 1`).
	[[nodiscard]] std::uint32_t TileVerts() const noexcept { return TileQuads + 1u; }

	/// @brief Structural validation; does not inspect finite-ness of every height (uint16 is finite).
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (TileQuads < 1u || TileQuads > 0xFFFFFFFEu) return false;
		const std::uint64_t Verts = static_cast<std::uint64_t>(TileQuads) + 1ull;
		if (Verts > 0xFFFFFFFFull) return false;
		if (!std::isfinite(QuadSizeMeters) || !(QuadSizeMeters > 0.0f)) return false;
		if (!std::isfinite(HeightScaleMeters)) return false;
		if (!std::isfinite(BaseHeightMeters)) return false;
		if (!std::isfinite(WorldOrigin.X) || !std::isfinite(WorldOrigin.Y)
			|| !std::isfinite(WorldOrigin.Z)) return false;
		if (!std::isfinite(SkirtDepthMeters)) return false;
		const std::uint64_t Samples = Verts * Verts;
		if (Heights.size() != Samples) return false;
		if (LayerCount > KTerrainMaxLayers) return false;
		if (LayerWeights.size() != Samples * LayerCount) return false;
		const std::uint64_t Quads = static_cast<std::uint64_t>(TileQuads);
		if (!QuadNoCollisionMask.empty() && QuadNoCollisionMask.size() != Quads * Quads)
			return false;
		if (BorderRing.bHasNegX && BorderRing.NegX.size() != Verts) return false;
		if (BorderRing.bHasPosX && BorderRing.PosX.size() != Verts) return false;
		if (BorderRing.bHasNegZ && BorderRing.NegZ.size() != Verts) return false;
		if (BorderRing.bHasPosZ && BorderRing.PosZ.size() != Verts) return false;
		return true;
	}
};

/// @brief Build policy for one terrain tile.
struct FTerrainBuildOptions
{
	/// Forwarded to `GeometryBuilder::Hierarchy::FBuildOptions::bPreserveArea`.
	bool bPreserveArea = false;

	/// Feed every border vertex's `PositionId` into
	/// `GeometryBuilder::Hierarchy::FBuildOptions::ExternalLockedPositions` so the border chain and
	/// its normals / tangents / UVs survive every simplification level bitwise unchanged.
	bool bLockBorderVertices = true;

	/// Encode the first eight normalized layer weights into `FStaticMeshAsset::AuxSlots[0..1]`.
	bool bEncodeAuxWeights = true;
};

/// @brief Authentication-passed Nanite terrain tile products.
struct FTerrainNaniteTile
{
	/// GCLF / GHIE / GPAG MVRS images.
	std::vector<std::byte> GclfBytes;
	std::vector<std::byte> GhieBytes;
	std::vector<std::byte> GpagBytes;

	/// Directory returned by `GeometryBuilder::Pages::Verify`.
	GeometryBuilder::Pages::FDirectory PageDirectory;

	std::uint32_t RootClusterCount = 0u;
	std::uint32_t LeafClusterCount = 0u;

	/// Number of distinct border positions that were locked (0 when border locking is disabled).
	std::uint32_t BorderVertexCount = 0u;
	/// Sorted, unique `PositionId`s of the locked border vertices.
	std::vector<std::uint32_t> LockedBorderPositionIds;

	FVec3 BoundsMin{};
	FVec3 BoundsMax{};
	bool bValid = false;

	/// The options this tile was built with (needed to re-authenticate the hierarchy).
	FTerrainBuildOptions Options{};
	/// MVRS identities of the three products (needed to open the saved images again).
	FVirtualResourceId LeafId{};
	FVirtualResourceId DagId{};
	FVirtualResourceId PageId{};
};

/// @brief Cut of a terrain hierarchy used for seam inspection.
enum class ETerrainCutType : std::uint8_t
{
	/// The finest cut: the leaf clusters (`Hierarchy::FHierarchy::Leaves`).
	Leaf = 0,
	/// The coarsest cut: the root clusters (`Hierarchy::FHierarchy::Roots`).
	Root = 1,
};

/// @brief Evidence produced by `VerifyAdjacentTileSeam`.
struct FTerrainSeamReport
{
	std::uint32_t SharedVertexCount = 0u;
	std::uint32_t SharedEdgeCount = 0u;

	float MaxPositionError = 0.0f;
	float MaxNormalDelta = 0.0f;
	float MaxTangentDelta = 0.0f;
	float MaxUvDelta = 0.0f;

	bool bBoundarySetsMatch = false;
	/// The triangle edge chain along the shared seam is exactly the same on both cuts.
	bool bEdgeSetsMatch = false;
	bool bPositionsBitwiseEqual = false;
	bool bNormalsBitwiseEqual = false;
	bool bTangentsBitwiseEqual = false;
	bool bNormalsContinuous = false;
};

} // namespace Maho
