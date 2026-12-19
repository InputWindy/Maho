/// @file
/// @brief Nanite terrain tile builder: `FTerrainTileSource` -> `FStaticMeshAsset` -> GCLF -> GHIE ->
///        GPAG (all authenticated), plus the RVT splat export bridge and the seam verifier.
///
/// Everything here is header-only (like `GeometryBuilder`) so a consumer reaches it through the
/// header-only `Terrain.Interfaces` target and never imports `Terrain.dll` (R3).
#pragma once

#include <Terrain/TerrainTypes.h>
#include <Terrain/TerrainSurface.h>

#include <GeometryBuilder/GeometryBuilder.h>
#include <GeometryBuilder/GeometryHierarchy.h>
#include <GeometryBuilder/GeometryPages.h>
#include <VirtualResource/VirtualResource.h>
#include <VFS/IVFS.h>
#include <VirtualTexture/RvtTypes.h>
#include <VirtualTexture/RvtMath.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Maho
{

static_assert(KTerrainMaxLayers == KRvtMaxLayers,
	"the terrain splat ceiling and the RVT layer ceiling are the same contract");

namespace TerrainDetail
{

/// @brief An in-memory `IVFSBackend` that serves one terrain MVRS image.
///
/// The offline producers are handed byte images directly, and `FVirtualResourceReader::Open` wants
/// an `FVFSRangeSource`. This immutable backend lets the builder re-open and verify its own image
/// without touching a physical file (and without depending on `VFS.dll`).
class FTerrainMemoryBackend final : public IVFSBackend
{
public:
	explicit FTerrainMemoryBackend(std::vector<std::byte> InBytes) noexcept
		: Bytes(std::move(InBytes))
	{
	}

	[[nodiscard]] EVFSMountType GetBackendType() const noexcept override
	{
		return EVFSMountType::Custom;
	}

	[[nodiscard]] bool IsReadOnly() const noexcept override { return true; }

	[[nodiscard]] bool Exists(std::string_view RelativePath) const override
	{
		return RelativePath == "terrain";
	}

	bool ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const override
	{
		if (RelativePath != "terrain")
		{
			OutBytes.clear();
			return false;
		}
		OutBytes = Bytes;
		return true;
	}

	bool ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes,
		std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		if (RelativePath != "terrain" || Offset > static_cast<std::uint64_t>(Bytes.size()))
			return false;
		const std::size_t At = static_cast<std::size_t>(Offset);
		const std::size_t Count = (std::min)(MaxBytes, Bytes.size() - At);
		if (Count == 0u) return true;
		OutBytes.assign(Bytes.begin() + static_cast<std::ptrdiff_t>(At),
			Bytes.begin() + static_cast<std::ptrdiff_t>(At + Count));
		return true;
	}

	bool WriteFile(std::string_view, std::span<const std::byte>) override { return false; }
	bool DeleteFile(std::string_view) override { return false; }

	[[nodiscard]] bool GetFileSize(std::string_view RelativePath,
		std::uint64_t& OutSize) const override
	{
		if (RelativePath != "terrain") return false;
		OutSize = static_cast<std::uint64_t>(Bytes.size());
		return true;
	}

	void EnumerateFiles(std::string_view, bool, std::vector<std::string>&) const override {}

private:
	std::vector<std::byte> Bytes;
};

inline void SetTerrainError(std::string* OutError, std::string_view Message)
{
	if (OutError != nullptr) *OutError = std::string(Message);
}

/// @brief Opens an in-memory MVRS image with its expected identity.
[[nodiscard]] inline bool OpenTerrainResourceReader(std::span<const std::byte> Bytes,
	const FVirtualResourceId& Identity, FVirtualResourceReader& OutReader)
{
	if (!Identity.IsValid() || Bytes.empty()) return false;
	const std::uint64_t Size = static_cast<std::uint64_t>(Bytes.size());
	std::vector<std::byte> Copy(Bytes.begin(), Bytes.end());
	std::shared_ptr<const IVFSBackend> Backend =
		std::make_shared<FTerrainMemoryBackend>(std::move(Copy));
	FVFSRangeSource Source(Backend, "terrain", Size);
	return OutReader.Open(Source, Identity);
}

/// @brief Bitwise float equality (signed zero and every rounding bit are significant here).
[[nodiscard]] inline bool TerrainFloatBitsEqual(float A, float B) noexcept
{
	std::uint32_t BitsA = 0u;
	std::uint32_t BitsB = 0u;
	std::memcpy(&BitsA, &A, sizeof(BitsA));
	std::memcpy(&BitsB, &B, sizeof(BitsB));
	return BitsA == BitsB;
}

[[nodiscard]] inline std::uint32_t TerrainFloatBits(float Value) noexcept
{
	std::uint32_t Bits = 0u;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	return Bits;
}

/// @brief True when a cut vertex lies on the seam plane and within the shared along-edge range.
[[nodiscard]] inline bool TerrainVertexOnSeam(const GeometryBuilder::FVertex& Vertex, bool bPlaneX,
	float PlaneCoordinate, float AlongMin, float AlongMax, float& OutAlong) noexcept
{
	if (bPlaneX)
	{
		if (Vertex.Position.X != PlaneCoordinate) return false;
		OutAlong = Vertex.Position.Z;
	}
	else
	{
		if (Vertex.Position.Z != PlaneCoordinate) return false;
		OutAlong = Vertex.Position.X;
	}
	return OutAlong >= AlongMin && OutAlong <= AlongMax;
}

[[nodiscard]] inline float TerrainMaxComponentDelta(const FVec3& A, const FVec3& B) noexcept
{
	return (std::max)({ std::abs(A.X - B.X), std::abs(A.Y - B.Y), std::abs(A.Z - B.Z) });
}

/// @brief Reconstructs the hierarchy build options a tile was authenticated with.
[[nodiscard]] inline GeometryBuilder::Hierarchy::FBuildOptions TerrainHierarchyOptionsFromTile(
	const FTerrainNaniteTile& Tile)
{
	GeometryBuilder::Hierarchy::FBuildOptions Options;
	Options.bPreserveArea = Tile.Options.bPreserveArea;
	if (Tile.Options.bLockBorderVertices) Options.ExternalLockedPositions = Tile.LockedBorderPositionIds;
	return Options;
}

} // namespace TerrainDetail

// ── Mesh builder ─────────────────────────────────────────────────────────────────────────────────

/// @brief Builds the visual terrain mesh for one tile (positions, accumulated normals, orthonormal
///        tangents, continuous tile-independent UV0, optional Aux weight slots and optional skirts).
///
/// @param Options Honors `bEncodeAuxWeights` (the Aux weight slots are populated only when the tile
///        carries layers and this is enabled).
/// @param OutBorderPositions Optional row-major list of the distinct border vertex positions
///        (bottom row, left/right of the middle rows, top row) — the exact input of border locking.
[[nodiscard]] inline bool BuildTerrainTileMesh(const FTerrainTileSource& Source,
	const FTerrainBuildOptions& Options, FStaticMeshAsset& OutMesh,
	std::vector<FVec3>* OutBorderPositions = nullptr, std::string* OutError = nullptr)
{
	if (OutError != nullptr) OutError->clear();
	OutMesh = FStaticMeshAsset{};
	if (OutBorderPositions != nullptr) OutBorderPositions->clear();
	if (!Source.IsValid())
	{
		TerrainDetail::SetTerrainError(OutError, "terrain tile source is invalid");
		return false;
	}

	const std::uint32_t Quads = Source.TileQuads;
	const std::uint32_t Verts = Quads + 1u;
	const std::size_t VertexCount = static_cast<std::size_t>(Verts) * Verts;

	std::vector<FVec3> Normals(VertexCount);
	if (!TerrainDetail::ComputeTerrainTileNormals(Source,
			std::span<FVec3>(Normals.data(), Normals.size())))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain normal accumulation failed");
		return false;
	}

	OutMesh.Positions.resize(VertexCount);
	OutMesh.Normals.resize(VertexCount);
	OutMesh.Tangents.resize(VertexCount);
	OutMesh.UV0.resize(VertexCount);
	for (std::uint32_t Z = 0; Z < Verts; ++Z)
	{
		for (std::uint32_t X = 0; X < Verts; ++X)
		{
			const std::size_t At = static_cast<std::size_t>(Z) * Verts + X;
			OutMesh.Positions[At] = TerrainDetail::TerrainVertexPosition(Source, X, Z,
				Source.Heights[At]);
			OutMesh.Normals[At] = Normals[At];
			OutMesh.Tangents[At] = TerrainDetail::TerrainTangentForNormal(Normals[At]);
			const std::int64_t GX = TerrainDetail::TerrainGlobalGridX(Source,
				static_cast<std::int64_t>(X));
			const std::int64_t GZ = TerrainDetail::TerrainGlobalGridZ(Source,
				static_cast<std::int64_t>(Z));
			OutMesh.UV0[At] = FVec2{ static_cast<float>(GX), static_cast<float>(GZ) };
		}
	}

	OutMesh.Indices.reserve(static_cast<std::size_t>(Quads) * Quads * 6u);
	for (std::uint32_t Z = 0; Z < Quads; ++Z)
	{
		for (std::uint32_t X = 0; X < Quads; ++X)
		{
			const std::uint32_t I00 = Z * Verts + X;
			const std::uint32_t I10 = I00 + 1u;
			const std::uint32_t I01 = I00 + Verts;
			const std::uint32_t I11 = I01 + 1u;
			// Fixed diagonal (0,0)-(1,1): tri 0 (V00, V01, V11), tri 1 (V00, V11, V10).
			OutMesh.Indices.push_back(I00);
			OutMesh.Indices.push_back(I01);
			OutMesh.Indices.push_back(I11);
			OutMesh.Indices.push_back(I00);
			OutMesh.Indices.push_back(I11);
			OutMesh.Indices.push_back(I10);
		}
	}

	if (Options.bEncodeAuxWeights && Source.LayerCount > 0u)
	{
		for (std::size_t SlotIndex = 0; SlotIndex < 2u; ++SlotIndex)
		{
			FStaticMeshAuxSlot& Slot = OutMesh.AuxSlots[SlotIndex];
			Slot.Values.resize(VertexCount);
			Slot.ComponentCount = 4u;
			Slot.InterpolationType = EStaticMeshAuxSlotInterpolationType::Linear;
			Slot.TransformType = EStaticMeshAuxSlotTransformType::None;
		}
		for (std::size_t At = 0; At < VertexCount; ++At)
		{
			std::array<double, 8> Weights{};
			double Sum = 0.0;
			for (std::uint32_t Layer = 0; Layer < Source.LayerCount; ++Layer)
			{
				const double Raw = static_cast<double>(
					Source.LayerWeights[static_cast<std::size_t>(Layer) * VertexCount + At]) / 255.0;
				Sum += Raw;
				if (Layer < 8u) Weights[Layer] = Raw;
			}
			if (!(Sum > 0.0))
			{
				Weights.fill(0.0);
				Weights[0] = 1.0;
			}
			else
			{
				const double Inverse = 1.0 / (std::max)(1.0e-4, Sum);
				for (double& Value : Weights) Value *= Inverse;
			}
			OutMesh.AuxSlots[0].Values[At] = FVec4{ static_cast<float>(Weights[0]),
				static_cast<float>(Weights[1]), static_cast<float>(Weights[2]),
				static_cast<float>(Weights[3]) };
			OutMesh.AuxSlots[1].Values[At] = FVec4{ static_cast<float>(Weights[4]),
				static_cast<float>(Weights[5]), static_cast<float>(Weights[6]),
				static_cast<float>(Weights[7]) };
		}
	}

	if (Source.bGenerateSkirt)
	{
		const auto AppendSkirtVertex = [&OutMesh](std::uint32_t Base, float NewY) -> std::uint32_t
		{
			const std::uint32_t NewIndex = static_cast<std::uint32_t>(OutMesh.Positions.size());
			const FVec3 BasePosition = OutMesh.Positions[Base];
			const FVec3 BaseNormal = OutMesh.Normals[Base];
			const FVec4 BaseTangent = OutMesh.Tangents[Base];
			const FVec2 BaseUv = OutMesh.UV0[Base];
			FVec3 SkirtPosition = BasePosition;
			SkirtPosition.Y = NewY;
			OutMesh.Positions.push_back(SkirtPosition);
			OutMesh.Normals.push_back(BaseNormal);
			OutMesh.Tangents.push_back(BaseTangent);
			OutMesh.UV0.push_back(BaseUv);
			for (FStaticMeshAuxSlot& Slot : OutMesh.AuxSlots)
			{
				if (!Slot.IsPopulated()) continue;
				const FVec4 Value = Slot.Values[Base];
				Slot.Values.push_back(Value);
			}
			return NewIndex;
		};
		const auto SkirtHeight = [&Source](std::uint16_t EdgeHeight, std::uint16_t OuterHeight,
			float Depth) -> float
		{
			const float EdgeY = TerrainDetail::TerrainHeightMeters(Source, EdgeHeight);
			const float OuterY = TerrainDetail::TerrainHeightMeters(Source, OuterHeight);
			return EdgeY - ((std::max)(OuterY - EdgeY, 0.0f) + Depth);
		};

		// Optional skirt fallback (UE 5.6 LandscapeEdit.cpp:4533-4545). Every edge is extruded; when
		// the one-ring is supplied the outer height carries the `max(outer - edge, 0)` uplift guard.
		// -X edge (outward -X): (B0, S0, S1), (B0, S1, B1).
		{
			std::vector<std::uint32_t> Skirt(Verts);
			for (std::uint32_t Z = 0; Z < Verts; ++Z)
			{
				const std::uint32_t Base = Z * Verts;
				const std::uint16_t EdgeH = Source.Heights[Base];
				const std::uint16_t OuterH = (Source.BorderRing.bHasNegX
					&& Z < Source.BorderRing.NegX.size()) ? Source.BorderRing.NegX[Z] : EdgeH;
				Skirt[Z] = AppendSkirtVertex(Base,
					SkirtHeight(EdgeH, OuterH, Source.SkirtDepthMeters));
			}
			for (std::uint32_t Z = 0; Z < Quads; ++Z)
			{
				const std::uint32_t B0 = Z * Verts;
				const std::uint32_t B1 = (Z + 1u) * Verts;
				OutMesh.Indices.push_back(B0);
				OutMesh.Indices.push_back(Skirt[Z]);
				OutMesh.Indices.push_back(Skirt[Z + 1u]);
				OutMesh.Indices.push_back(B0);
				OutMesh.Indices.push_back(Skirt[Z + 1u]);
				OutMesh.Indices.push_back(B1);
			}
		}
		// +X edge (outward +X): (B0, B1, S1), (B0, S1, S0).
		{
			std::vector<std::uint32_t> Skirt(Verts);
			for (std::uint32_t Z = 0; Z < Verts; ++Z)
			{
				const std::uint32_t Base = Z * Verts + Quads;
				const std::uint16_t EdgeH = Source.Heights[Base];
				const std::uint16_t OuterH = (Source.BorderRing.bHasPosX
					&& Z < Source.BorderRing.PosX.size()) ? Source.BorderRing.PosX[Z] : EdgeH;
				Skirt[Z] = AppendSkirtVertex(Base,
					SkirtHeight(EdgeH, OuterH, Source.SkirtDepthMeters));
			}
			for (std::uint32_t Z = 0; Z < Quads; ++Z)
			{
				const std::uint32_t B0 = Z * Verts + Quads;
				const std::uint32_t B1 = (Z + 1u) * Verts + Quads;
				OutMesh.Indices.push_back(B0);
				OutMesh.Indices.push_back(B1);
				OutMesh.Indices.push_back(Skirt[Z + 1u]);
				OutMesh.Indices.push_back(B0);
				OutMesh.Indices.push_back(Skirt[Z + 1u]);
				OutMesh.Indices.push_back(Skirt[Z]);
			}
		}
		// -Z edge (outward -Z): (B0, B1, S1), (B0, S1, S0).
		{
			std::vector<std::uint32_t> Skirt(Verts);
			for (std::uint32_t X = 0; X < Verts; ++X)
			{
				const std::uint32_t Base = X;
				const std::uint16_t EdgeH = Source.Heights[Base];
				const std::uint16_t OuterH = (Source.BorderRing.bHasNegZ
					&& X < Source.BorderRing.NegZ.size()) ? Source.BorderRing.NegZ[X] : EdgeH;
				Skirt[X] = AppendSkirtVertex(Base,
					SkirtHeight(EdgeH, OuterH, Source.SkirtDepthMeters));
			}
			for (std::uint32_t X = 0; X < Quads; ++X)
			{
				const std::uint32_t B0 = X;
				const std::uint32_t B1 = X + 1u;
				OutMesh.Indices.push_back(B0);
				OutMesh.Indices.push_back(B1);
				OutMesh.Indices.push_back(Skirt[X + 1u]);
				OutMesh.Indices.push_back(B0);
				OutMesh.Indices.push_back(Skirt[X + 1u]);
				OutMesh.Indices.push_back(Skirt[X]);
			}
		}
		// +Z edge (outward +Z): (B0, S0, S1), (B0, S1, B1).
		{
			std::vector<std::uint32_t> Skirt(Verts);
			for (std::uint32_t X = 0; X < Verts; ++X)
			{
				const std::uint32_t Base = Quads * Verts + X;
				const std::uint16_t EdgeH = Source.Heights[Base];
				const std::uint16_t OuterH = (Source.BorderRing.bHasPosZ
					&& X < Source.BorderRing.PosZ.size()) ? Source.BorderRing.PosZ[X] : EdgeH;
				Skirt[X] = AppendSkirtVertex(Base,
					SkirtHeight(EdgeH, OuterH, Source.SkirtDepthMeters));
			}
			for (std::uint32_t X = 0; X < Quads; ++X)
			{
				const std::uint32_t B0 = Quads * Verts + X;
				const std::uint32_t B1 = Quads * Verts + X + 1u;
				OutMesh.Indices.push_back(B0);
				OutMesh.Indices.push_back(Skirt[X]);
				OutMesh.Indices.push_back(Skirt[X + 1u]);
				OutMesh.Indices.push_back(B0);
				OutMesh.Indices.push_back(Skirt[X + 1u]);
				OutMesh.Indices.push_back(B1);
			}
		}
	}

	UpdateMeshBounds(OutMesh);
	if (!OutMesh.IsValid())
	{
		TerrainDetail::SetTerrainError(OutError, "terrain mesh streams are not parallel");
		return false;
	}

	if (OutBorderPositions != nullptr)
	{
		OutBorderPositions->reserve(static_cast<std::size_t>(Quads) * 4u);
		for (std::uint32_t Z = 0; Z < Verts; ++Z)
		{
			for (std::uint32_t X = 0; X < Verts; ++X)
			{
				if (X == 0u || Z == 0u || X == Quads || Z == Quads)
					OutBorderPositions->push_back(OutMesh.Positions[static_cast<std::size_t>(Z) * Verts + X]);
			}
		}
	}
	return true;
}

/// @brief The public 4-argument form (default options; honors the default Aux encoding).
[[nodiscard]] inline bool BuildTerrainTileMesh(const FTerrainTileSource& Source,
	FStaticMeshAsset& OutMesh, std::vector<FVec3>* OutBorderPositions = nullptr,
	std::string* OutError = nullptr)
{
	return BuildTerrainTileMesh(Source, FTerrainBuildOptions{}, OutMesh, OutBorderPositions, OutError);
}

// ── Border position -> PositionId collection ─────────────────────────────────────────────────────

/// @brief Finds every border position's canonical `PositionId` in the decoded GCLF leaf clusters.
///
/// Matching is EXACT bitwise `FVec3` equality (`std::memcmp`): the same position equivalence the
/// hierarchy uses. Fails when a requested border position is not present in any leaf.
[[nodiscard]] inline bool CollectTerrainBorderPositionIds(const FVirtualResourceReader& LeafReader,
	std::span<const FVec3> BorderPositions, std::vector<std::uint32_t>& OutPositionIds,
	std::string* OutError = nullptr)
{
	OutPositionIds.clear();
	if (OutError != nullptr) OutError->clear();
	const FVirtualResourceDirectory* Source = LeafReader.GetDirectory();
	GeometryBuilder::FDirectory Directory;
	if (Source == nullptr || !GeometryBuilder::DecodeDirectory(*Source, Directory))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain leaf directory decode failed");
		return false;
	}
	std::vector<std::uint8_t> Matched(BorderPositions.size(), 0u);
	std::vector<std::uint32_t> Ids;
	std::vector<std::byte> Bytes;
	std::vector<GeometryBuilder::FCluster> Clusters;
	for (const GeometryBuilder::FPage& Page : Directory.Pages)
	{
		if (!LeafReader.ReadPage(Page.PageId, Bytes)
			|| !GeometryBuilder::DecodePage(Directory, Page.PageId, Bytes, Clusters))
		{
			TerrainDetail::SetTerrainError(OutError, "terrain leaf page decode failed");
			return false;
		}
		for (const GeometryBuilder::FCluster& Cluster : Clusters)
		{
			for (const GeometryBuilder::FVertex& Vertex : Cluster.Vertices)
			{
				for (std::size_t Border = 0; Border < BorderPositions.size(); ++Border)
				{
					if (std::memcmp(&Vertex.Position, &BorderPositions[Border],
							sizeof(FVec3)) == 0)
					{
						Ids.push_back(Vertex.PositionId);
						Matched[Border] = 1u;
						break;
					}
				}
			}
		}
	}
	for (std::size_t Border = 0; Border < Matched.size(); ++Border)
	{
		if (Matched[Border] == 0u)
		{
			TerrainDetail::SetTerrainError(OutError,
				"a terrain border position is absent from the leaf clusters");
			return false;
		}
	}
	std::sort(Ids.begin(), Ids.end());
	Ids.erase(std::unique(Ids.begin(), Ids.end()), Ids.end());
	OutPositionIds = std::move(Ids);
	return true;
}

// ── Nanite tile builder ──────────────────────────────────────────────────────────────────────────

/// @brief Builds and fully authenticates one Nanite terrain tile: GCLF, GHIE (with the optional
///        external border-position lock list) and GPAG.
///
/// The visual mesh is built first; every border vertex `PositionId` is then recovered from the
/// decoded GCLF leaves and fed to `GeometryBuilder::Hierarchy::FBuildOptions::ExternalLockedPositions`
/// (UE 5.6 `Cluster.cpp:541-558`, `MeshSimplify.cpp:59-66`), so the border chain and its attributes
/// survive every DAG level bitwise. All three products are verified with the API's own `Verify`.
[[nodiscard]] inline bool BuildTerrainTileNanite(const FTerrainTileSource& Source,
	const FTerrainBuildOptions& Options, FTerrainNaniteTile& OutTile, std::string* OutError = nullptr)
{
	OutTile = FTerrainNaniteTile{};
	OutTile.Options = Options;
	if (OutError != nullptr) OutError->clear();

	FStaticMeshAsset Mesh;
	std::vector<FVec3> BorderPositions;
	if (!BuildTerrainTileMesh(Source, Options, Mesh, &BorderPositions, OutError)) return false;

	GeometryBuilder::FSourceSection Section{ &Mesh };
	Section.MaterialSlotIndex = Source.MaterialSlotIndex;
	const GeometryBuilder::FSettings Settings{};
	const GeometryBuilder::FInput Input{
		std::span<const GeometryBuilder::FSourceSection>(&Section, 1), Settings };

	FVirtualResourceId LeafId;
	if (!GeometryBuilder::Identity(Input, LeafId))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain leaf identity failed");
		return false;
	}
	if (!GeometryBuilder::Build(Input, OutTile.GclfBytes))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain GCLF build failed");
		return false;
	}
	FVirtualResourceReader LeafReader;
	if (!TerrainDetail::OpenTerrainResourceReader(OutTile.GclfBytes, LeafId, LeafReader)
		|| !GeometryBuilder::Verify(Input, LeafReader))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain GCLF verification failed");
		return false;
	}

	GeometryBuilder::Hierarchy::FBuildOptions HierarchyOptions;
	HierarchyOptions.bPreserveArea = Options.bPreserveArea;
	if (Options.bLockBorderVertices)
	{
		if (!CollectTerrainBorderPositionIds(LeafReader, BorderPositions,
				HierarchyOptions.ExternalLockedPositions, OutError))
		{
			return false;
		}
	}

	FVirtualResourceId DagId;
	if (!GeometryBuilder::Hierarchy::Identity(LeafId, HierarchyOptions, DagId))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain hierarchy identity failed");
		return false;
	}
	if (!GeometryBuilder::Hierarchy::Build(LeafReader, HierarchyOptions, OutTile.GhieBytes))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain GHIE build failed");
		return false;
	}
	FVirtualResourceReader DagReader;
	if (!TerrainDetail::OpenTerrainResourceReader(OutTile.GhieBytes, DagId, DagReader))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain GHIE open failed");
		return false;
	}
	GeometryBuilder::Hierarchy::FHierarchy Hierarchy;
	if (!GeometryBuilder::Hierarchy::Verify(LeafReader, DagReader, HierarchyOptions, Hierarchy))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain GHIE verification failed");
		return false;
	}

	FVirtualResourceId PageId;
	if (!GeometryBuilder::Pages::Identity(DagId, PageId))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain page identity failed");
		return false;
	}
	if (!GeometryBuilder::Pages::Build(Hierarchy, DagId, OutTile.GpagBytes))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain GPAG build failed");
		return false;
	}
	FVirtualResourceReader PageReader;
	if (!TerrainDetail::OpenTerrainResourceReader(OutTile.GpagBytes, PageId, PageReader))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain GPAG open failed");
		return false;
	}
	GeometryBuilder::Pages::FDirectory Directory;
	if (!GeometryBuilder::Pages::Verify(Hierarchy, PageReader, Directory))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain GPAG verification failed");
		return false;
	}

	OutTile.PageDirectory = std::move(Directory);
	OutTile.RootClusterCount = static_cast<std::uint32_t>(Hierarchy.Roots.size());
	OutTile.LeafClusterCount = Hierarchy.Leaves.ClusterCount;
	OutTile.LockedBorderPositionIds = HierarchyOptions.ExternalLockedPositions;
	OutTile.BorderVertexCount = static_cast<std::uint32_t>(OutTile.LockedBorderPositionIds.size());
	OutTile.BoundsMin = Mesh.BoundsMin;
	OutTile.BoundsMax = Mesh.BoundsMax;
	OutTile.LeafId = LeafId;
	OutTile.DagId = DagId;
	OutTile.PageId = PageId;
	OutTile.bValid = true;
	return true;
}

// ── Hierarchy re-open and seam verification ──────────────────────────────────────────────────────

/// @brief Re-opens and re-authenticates the GCLF + GHIE of one tile (using the stored options).
[[nodiscard]] inline bool DecodeTerrainTileHierarchy(const FTerrainNaniteTile& Tile,
	GeometryBuilder::Hierarchy::FHierarchy& OutHierarchy, std::string* OutError = nullptr)
{
	if (OutError != nullptr) OutError->clear();
	if (!Tile.bValid)
	{
		TerrainDetail::SetTerrainError(OutError, "terrain tile is not valid");
		return false;
	}
	FVirtualResourceReader LeafReader;
	if (!TerrainDetail::OpenTerrainResourceReader(Tile.GclfBytes, Tile.LeafId, LeafReader))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain GCLF open failed");
		return false;
	}
	FVirtualResourceReader DagReader;
	if (!TerrainDetail::OpenTerrainResourceReader(Tile.GhieBytes, Tile.DagId, DagReader))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain GHIE open failed");
		return false;
	}
	const GeometryBuilder::Hierarchy::FBuildOptions Options =
		TerrainDetail::TerrainHierarchyOptionsFromTile(Tile);
	GeometryBuilder::Hierarchy::FHierarchy Hierarchy;
	if (!GeometryBuilder::Hierarchy::Verify(LeafReader, DagReader, Options, Hierarchy))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain hierarchy verification failed");
		return false;
	}
	OutHierarchy = std::move(Hierarchy);
	return true;
}

/// @brief The cluster ids of one cut: leaves for `Leaf`, `Roots` for `Root`.
[[nodiscard]] inline bool TerrainCutClusterIds(const GeometryBuilder::Hierarchy::FHierarchy& Hierarchy,
	ETerrainCutType Cut, std::vector<std::uint32_t>& OutClusterIds)
{
	OutClusterIds.clear();
	if (Cut == ETerrainCutType::Leaf)
	{
		OutClusterIds.resize(Hierarchy.Leaves.ClusterCount);
		std::iota(OutClusterIds.begin(), OutClusterIds.end(), 0u);
	}
	else
	{
		OutClusterIds = Hierarchy.Roots;
	}
	for (const std::uint32_t Id : OutClusterIds)
	{
		if (Id >= Hierarchy.Clusters.size()) return false;
	}
	return !OutClusterIds.empty();
}

/// @brief Extracts the unique cut vertices that lie on one axis-aligned seam of the mesh.
///
/// @param bPlaneX `true`: seam plane `X == PlaneCoordinate`, range along Z; `false`: seam plane
///        `Z == PlaneCoordinate`, range along X. Positions are compared with exact float equality.
/// @param AllowedPositionIds Optional `PositionId` filter (empty = every position). Pass a tile's
///        `LockedBorderPositionIds` to ignore optional skirt vertices that share the border plane.
[[nodiscard]] inline bool CollectTerrainCutBoundaryVertices(
	const GeometryBuilder::Hierarchy::FHierarchy& Hierarchy,
	std::span<const std::uint32_t> ClusterIds, bool bPlaneX, float PlaneCoordinate, float AlongMin,
	float AlongMax, std::vector<GeometryBuilder::FVertex>& OutVertices,
	std::span<const std::uint32_t> AllowedPositionIds = {})
{
	OutVertices.clear();
	std::unordered_set<std::uint32_t> Allowed;
	if (!AllowedPositionIds.empty())
		Allowed.insert(AllowedPositionIds.begin(), AllowedPositionIds.end());
	std::unordered_set<std::uint32_t> Seen;
	Seen.reserve(ClusterIds.size() * 8u);
	for (const std::uint32_t ClusterId : ClusterIds)
	{
		if (ClusterId >= Hierarchy.Clusters.size()) return false;
		const GeometryBuilder::FCluster& Cluster = Hierarchy.Clusters[ClusterId];
		for (const GeometryBuilder::FVertex& Vertex : Cluster.Vertices)
		{
			if (!Allowed.empty() && !Allowed.contains(Vertex.PositionId)) continue;
			float Along = 0.0f;
			if (!TerrainDetail::TerrainVertexOnSeam(Vertex, bPlaneX, PlaneCoordinate, AlongMin,
					AlongMax, Along))
				continue;
			if (Seen.insert(Vertex.PositionId).second) OutVertices.push_back(Vertex);
		}
	}
	return true;
}

/// @brief Collects the triangle edges of one cut whose BOTH endpoints lie on the shared seam.
///
/// Each edge is keyed by the two endpoint along-edge float bit patterns (order-independent), so the
/// A and B key sets are directly comparable without cross-tile `PositionId` agreement.
[[nodiscard]] inline bool CollectTerrainCutBoundaryEdgeKeys(
	const GeometryBuilder::Hierarchy::FHierarchy& Hierarchy,
	std::span<const std::uint32_t> ClusterIds, bool bPlaneX, float PlaneCoordinate, float AlongMin,
	float AlongMax, std::span<const std::uint32_t> AllowedPositionIds,
	std::set<std::pair<std::uint32_t, std::uint32_t>>& OutEdges)
{
	OutEdges.clear();
	std::unordered_set<std::uint32_t> Allowed;
	if (!AllowedPositionIds.empty())
		Allowed.insert(AllowedPositionIds.begin(), AllowedPositionIds.end());
	for (const std::uint32_t ClusterId : ClusterIds)
	{
		if (ClusterId >= Hierarchy.Clusters.size()) return false;
		const GeometryBuilder::FCluster& Cluster = Hierarchy.Clusters[ClusterId];
		for (const GeometryBuilder::FTriangle& Triangle : Cluster.Triangles)
		{
			for (std::uint32_t Corner = 0; Corner < 3u; ++Corner)
			{
				const GeometryBuilder::FVertex& A = Cluster.Vertices[Triangle.Indices[Corner]];
				const GeometryBuilder::FVertex& B =
					Cluster.Vertices[Triangle.Indices[(Corner + 1u) % 3u]];
				if (!Allowed.empty() && (!Allowed.contains(A.PositionId)
						|| !Allowed.contains(B.PositionId)))
					continue;
				float AlongA = 0.0f;
				float AlongB = 0.0f;
				if (!TerrainDetail::TerrainVertexOnSeam(A, bPlaneX, PlaneCoordinate, AlongMin,
						AlongMax, AlongA))
					continue;
				if (!TerrainDetail::TerrainVertexOnSeam(B, bPlaneX, PlaneCoordinate, AlongMin,
						AlongMax, AlongB))
					continue;
				const std::uint32_t KeyA = TerrainDetail::TerrainFloatBits(AlongA);
				const std::uint32_t KeyB = TerrainDetail::TerrainFloatBits(AlongB);
				OutEdges.emplace((std::min)(KeyA, KeyB), (std::max)(KeyA, KeyB));
			}
		}
	}
	return true;
}

/// @brief Verifies the shared border of two adjacent tiles at the requested cuts.
///
/// The seam is discovered from the tiles' bounds: exactly one axis must touch bitwise
/// (`A.BoundsMax == B.BoundsMin` or the reverse) with a positive overlap on the other axis.
/// For every distinct shared-edge vertex the two cuts must produce the same along-edge coordinate
/// set, bitwise-identical positions and continuous normals (`< KTerrainSeamNormalTolerance`).
/// Because the border positions are externally locked in the hierarchy, this holds for the leaf cut,
/// the root cut and any mixed pair of cuts.
[[nodiscard]] inline bool VerifyAdjacentTileSeam(const FTerrainNaniteTile& TileA,
	ETerrainCutType CutA, const FTerrainNaniteTile& TileB, ETerrainCutType CutB,
	FTerrainSeamReport* OutReport = nullptr, std::string* OutError = nullptr)
{
	if (OutError != nullptr) OutError->clear();
	if (OutReport != nullptr) *OutReport = FTerrainSeamReport{};
	if (!TileA.bValid || !TileB.bValid)
	{
		TerrainDetail::SetTerrainError(OutError, "terrain seam: a tile is not valid");
		return false;
	}

	GeometryBuilder::Hierarchy::FHierarchy HierarchyA;
	GeometryBuilder::Hierarchy::FHierarchy HierarchyB;
	if (!DecodeTerrainTileHierarchy(TileA, HierarchyA, OutError)) return false;
	if (!DecodeTerrainTileHierarchy(TileB, HierarchyB, OutError)) return false;

	const bool bALeftOfB = TerrainDetail::TerrainFloatBitsEqual(TileA.BoundsMax.X, TileB.BoundsMin.X);
	const bool bARightOfB = TerrainDetail::TerrainFloatBitsEqual(TileA.BoundsMin.X, TileB.BoundsMax.X);
	const bool bABackOfB = TerrainDetail::TerrainFloatBitsEqual(TileA.BoundsMax.Z, TileB.BoundsMin.Z);
	const bool bAFrontOfB = TerrainDetail::TerrainFloatBitsEqual(TileA.BoundsMin.Z, TileB.BoundsMax.Z);
	const int Touching = (bALeftOfB ? 1 : 0) + (bARightOfB ? 1 : 0) + (bABackOfB ? 1 : 0)
		+ (bAFrontOfB ? 1 : 0);
	if (Touching != 1)
	{
		TerrainDetail::SetTerrainError(OutError,
			"terrain seam: tiles do not share exactly one edge");
		return false;
	}

	bool bPlaneX = false;
	float PlaneCoordinate = 0.0f;
	float AlongMin = 0.0f;
	float AlongMax = 0.0f;
	if (bALeftOfB || bARightOfB)
	{
		bPlaneX = true;
		PlaneCoordinate = bALeftOfB ? TileA.BoundsMax.X : TileA.BoundsMin.X;
		AlongMin = (std::max)(TileA.BoundsMin.Z, TileB.BoundsMin.Z);
		AlongMax = (std::min)(TileA.BoundsMax.Z, TileB.BoundsMax.Z);
	}
	else
	{
		bPlaneX = false;
		PlaneCoordinate = bABackOfB ? TileA.BoundsMax.Z : TileA.BoundsMin.Z;
		AlongMin = (std::max)(TileA.BoundsMin.X, TileB.BoundsMin.X);
		AlongMax = (std::min)(TileA.BoundsMax.X, TileB.BoundsMax.X);
	}
	if (!(AlongMax > AlongMin))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain seam: tiles share only a corner");
		return false;
	}

	std::vector<std::uint32_t> CutIdsA;
	std::vector<std::uint32_t> CutIdsB;
	if (!TerrainCutClusterIds(HierarchyA, CutA, CutIdsA)
		|| !TerrainCutClusterIds(HierarchyB, CutB, CutIdsB))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain seam: cut is empty or out of range");
		return false;
	}

	std::vector<GeometryBuilder::FVertex> BoundaryA;
	std::vector<GeometryBuilder::FVertex> BoundaryB;
	const std::span<const std::uint32_t> AllowedA = TileA.Options.bLockBorderVertices
		? std::span<const std::uint32_t>(TileA.LockedBorderPositionIds.data(),
			TileA.LockedBorderPositionIds.size())
		: std::span<const std::uint32_t>{};
	const std::span<const std::uint32_t> AllowedB = TileB.Options.bLockBorderVertices
		? std::span<const std::uint32_t>(TileB.LockedBorderPositionIds.data(),
			TileB.LockedBorderPositionIds.size())
		: std::span<const std::uint32_t>{};
	if (!CollectTerrainCutBoundaryVertices(HierarchyA, CutIdsA, bPlaneX, PlaneCoordinate, AlongMin,
			AlongMax, BoundaryA, AllowedA)
		|| !CollectTerrainCutBoundaryVertices(HierarchyB, CutIdsB, bPlaneX, PlaneCoordinate,
			AlongMin, AlongMax, BoundaryB, AllowedB))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain seam: boundary extraction failed");
		return false;
	}
	if (BoundaryA.empty() || BoundaryB.empty())
	{
		TerrainDetail::SetTerrainError(OutError, "terrain seam: no boundary vertices on the cut");
		return false;
	}

	const auto Along = [bPlaneX](const GeometryBuilder::FVertex& Vertex) noexcept
	{
		return bPlaneX ? Vertex.Position.Z : Vertex.Position.X;
	};
	const auto SortByAlong = [&Along](std::vector<GeometryBuilder::FVertex>& Vertices)
	{
		std::sort(Vertices.begin(), Vertices.end(),
			[&Along](const GeometryBuilder::FVertex& L, const GeometryBuilder::FVertex& R)
			{
				const float LAlong = Along(L);
				const float RAlong = Along(R);
				if (LAlong != RAlong) return LAlong < RAlong;
				return L.PositionId < R.PositionId;
			});
	};
	SortByAlong(BoundaryA);
	SortByAlong(BoundaryB);
	for (std::size_t At = 1; At < BoundaryA.size(); ++At)
	{
		if (Along(BoundaryA[At]) == Along(BoundaryA[At - 1u]))
		{
			TerrainDetail::SetTerrainError(OutError, "terrain seam: duplicate boundary coordinate in A");
			return false;
		}
	}
	for (std::size_t At = 1; At < BoundaryB.size(); ++At)
	{
		if (Along(BoundaryB[At]) == Along(BoundaryB[At - 1u]))
		{
			TerrainDetail::SetTerrainError(OutError, "terrain seam: duplicate boundary coordinate in B");
			return false;
		}
	}
	if (BoundaryA.size() != BoundaryB.size())
	{
		TerrainDetail::SetTerrainError(OutError, "terrain seam: boundary sets have different sizes");
		return false;
	}
	for (std::size_t At = 0; At < BoundaryA.size(); ++At)
	{
		if (Along(BoundaryA[At]) != Along(BoundaryB[At]))
		{
			TerrainDetail::SetTerrainError(OutError, "terrain seam: boundary coordinate sets differ");
			return false;
		}
	}

	FTerrainSeamReport Report;
	Report.bBoundarySetsMatch = true;
	Report.SharedVertexCount = static_cast<std::uint32_t>(BoundaryA.size());
	std::set<std::pair<std::uint32_t, std::uint32_t>> EdgesA;
	std::set<std::pair<std::uint32_t, std::uint32_t>> EdgesB;
	if (!CollectTerrainCutBoundaryEdgeKeys(HierarchyA, CutIdsA, bPlaneX, PlaneCoordinate, AlongMin,
			AlongMax, AllowedA, EdgesA)
		|| !CollectTerrainCutBoundaryEdgeKeys(HierarchyB, CutIdsB, bPlaneX, PlaneCoordinate,
			AlongMin, AlongMax, AllowedB, EdgesB))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain seam: boundary edge extraction failed");
		return false;
	}
	Report.bEdgeSetsMatch = EdgesA == EdgesB;
	Report.SharedEdgeCount = static_cast<std::uint32_t>(EdgesA.size());
	bool bPositionsBitwise = true;
	bool bNormalsBitwise = true;
	bool bTangentsBitwise = true;
	for (std::size_t At = 0; At < BoundaryA.size(); ++At)
	{
		const GeometryBuilder::FVertex& L = BoundaryA[At];
		const GeometryBuilder::FVertex& R = BoundaryB[At];
		if (std::memcmp(&L.Position, &R.Position, sizeof(FVec3)) != 0) bPositionsBitwise = false;
		if (std::memcmp(&L.Normal, &R.Normal, sizeof(FVec3)) != 0) bNormalsBitwise = false;
		if (std::memcmp(&L.Tangent, &R.Tangent, sizeof(FVec4)) != 0) bTangentsBitwise = false;
		Report.MaxPositionError = (std::max)(Report.MaxPositionError,
			TerrainDetail::TerrainMaxComponentDelta(L.Position, R.Position));
		Report.MaxNormalDelta = (std::max)(Report.MaxNormalDelta,
			TerrainDetail::TerrainMaxComponentDelta(L.Normal, R.Normal));
		Report.MaxTangentDelta = (std::max)(Report.MaxTangentDelta,
			TerrainDetail::TerrainMaxComponentDelta(FVec3{ L.Tangent.X, L.Tangent.Y, L.Tangent.Z },
				FVec3{ R.Tangent.X, R.Tangent.Y, R.Tangent.Z }));
		Report.MaxUvDelta = (std::max)(Report.MaxUvDelta,
			(std::max)(std::abs(L.Uv0.X - R.Uv0.X), std::abs(L.Uv0.Y - R.Uv0.Y)));
	}
	Report.bPositionsBitwiseEqual = bPositionsBitwise;
	Report.bNormalsBitwiseEqual = bNormalsBitwise;
	Report.bTangentsBitwiseEqual = bTangentsBitwise;
	Report.bNormalsContinuous = Report.MaxNormalDelta < KTerrainSeamNormalTolerance;
	if (OutReport != nullptr) *OutReport = Report;

	if (!bPositionsBitwise)
	{
		TerrainDetail::SetTerrainError(OutError, "terrain seam: shared positions are not bitwise equal");
		return false;
	}
	if (!Report.bNormalsContinuous)
	{
		TerrainDetail::SetTerrainError(OutError, "terrain seam: shared normals are not continuous");
		return false;
	}
	if (!Report.bEdgeSetsMatch)
	{
		TerrainDetail::SetTerrainError(OutError, "terrain seam: shared boundary edges differ");
		return false;
	}
	return true;
}

/// @brief Convenience overload: compares the finest (leaf) cuts of both tiles.
[[nodiscard]] inline bool VerifyAdjacentTileSeam(const FTerrainNaniteTile& TileA,
	const FTerrainNaniteTile& TileB, FTerrainSeamReport* OutReport = nullptr,
	std::string* OutError = nullptr)
{
	return VerifyAdjacentTileSeam(TileA, ETerrainCutType::Leaf, TileB, ETerrainCutType::Leaf, OutReport,
		OutError);
}

// ── RVT splat export bridge ──────────────────────────────────────────────────────────────────────

/// @brief Stitches a rectangular set of adjacent tiles into one `FRvtSplatInput` + `FRvtVolumeDesc`.
///
/// The RVT heightmap is the SAME terrain source re-quantised into the volume's tight world-Y range
/// through `PackWorldHeight16` (UE `RuntimeVirtualTextureRender.cpp:2429-2431`), so
/// `UnpackWorldHeight16` reproduces the terrain height within `HeightRange / 65535`. `MinY` / `MaxY`
/// are derived from the actual decoded tile heights (never a constant); `MinY` / `MaxY` are widened
/// to the `FRvtVolumeDesc::HeightRange()` minimum (`KTerrainMinHeightRange`) for a flat patch so the
/// volume stays valid. `QuadSize` is the tile quad size, and the combined grid spans
/// `tileCountX * TileQuads + 1` samples per side (shared borders are one vertex line).
[[nodiscard]] inline bool BuildRvtSplatInputFromTiles(std::span<const FTerrainTileSource> Tiles,
	std::span<const FRvtLayerDesc> Layers, FRvtVolumeDesc& OutVolume, FRvtSplatInput& OutInput,
	std::string* OutError = nullptr)
{
	if (OutError != nullptr) OutError->clear();
	OutVolume = FRvtVolumeDesc{};
	OutInput = FRvtSplatInput{};
	if (Tiles.empty())
	{
		TerrainDetail::SetTerrainError(OutError, "terrain RVT: no tiles");
		return false;
	}
	const FTerrainTileSource& First = Tiles.front();
	if (!First.IsValid())
	{
		TerrainDetail::SetTerrainError(OutError, "terrain RVT: a tile is invalid");
		return false;
	}
	const std::uint32_t Quads = First.TileQuads;
	const std::uint32_t LayerCount = First.LayerCount;
	std::int32_t MinTx = First.TileCoordX;
	std::int32_t MaxTx = First.TileCoordX;
	std::int32_t MinTz = First.TileCoordZ;
	std::int32_t MaxTz = First.TileCoordZ;
	for (const FTerrainTileSource& Tile : Tiles)
	{
		if (!Tile.IsValid())
		{
			TerrainDetail::SetTerrainError(OutError, "terrain RVT: a tile is invalid");
			return false;
		}
		if (Tile.TileQuads != Quads || Tile.QuadSizeMeters != First.QuadSizeMeters
			|| Tile.HeightScaleMeters != First.HeightScaleMeters
			|| Tile.BaseHeightMeters != First.BaseHeightMeters
			|| Tile.WorldOrigin.X != First.WorldOrigin.X || Tile.WorldOrigin.Y != First.WorldOrigin.Y
			|| Tile.WorldOrigin.Z != First.WorldOrigin.Z || Tile.LayerCount != LayerCount)
		{
			TerrainDetail::SetTerrainError(OutError,
				"terrain RVT: tiles disagree on size, placement, height scale or layer count");
			return false;
		}
		MinTx = (std::min)(MinTx, Tile.TileCoordX);
		MaxTx = (std::max)(MaxTx, Tile.TileCoordX);
		MinTz = (std::min)(MinTz, Tile.TileCoordZ);
		MaxTz = (std::max)(MaxTz, Tile.TileCoordZ);
	}

	const std::int64_t CountX = static_cast<std::int64_t>(MaxTx) - MinTx + 1;
	const std::int64_t CountZ = static_cast<std::int64_t>(MaxTz) - MinTz + 1;
	if (CountX * CountZ != static_cast<std::int64_t>(Tiles.size()))
	{
		TerrainDetail::SetTerrainError(OutError, "terrain RVT: tiles do not form a complete rectangle");
		return false;
	}
	using FCoordinate = std::pair<std::int32_t, std::int32_t>;
	std::map<FCoordinate, const FTerrainTileSource*> ByCoordinate;
	for (const FTerrainTileSource& Tile : Tiles)
	{
		if (!ByCoordinate.emplace(FCoordinate{ Tile.TileCoordX, Tile.TileCoordZ }, &Tile).second)
		{
			TerrainDetail::SetTerrainError(OutError, "terrain RVT: duplicate tile coordinate");
			return false;
		}
	}

	const std::int64_t Width = CountX * static_cast<std::int64_t>(Quads) + 1;
	const std::int64_t Height = CountZ * static_cast<std::int64_t>(Quads) + 1;
	if (Width > 0xFFFFFFFFll || Height > 0xFFFFFFFFll)
	{
		TerrainDetail::SetTerrainError(OutError, "terrain RVT: combined heightmap is too large");
		return false;
	}
	const std::int64_t GlobalMinX = static_cast<std::int64_t>(MinTx) * static_cast<std::int64_t>(Quads);
	const std::int64_t GlobalMinZ = static_cast<std::int64_t>(MinTz) * static_cast<std::int64_t>(Quads);
	const std::int64_t GlobalMaxX = static_cast<std::int64_t>(MaxTx) * static_cast<std::int64_t>(Quads)
		+ static_cast<std::int64_t>(Quads);
	const std::int64_t GlobalMaxZ = static_cast<std::int64_t>(MaxTz) * static_cast<std::int64_t>(Quads)
		+ static_cast<std::int64_t>(Quads);
	const double MinWorldX = TerrainDetail::TerrainWorldXDouble(First, GlobalMinX);
	const double MaxWorldX = TerrainDetail::TerrainWorldXDouble(First, GlobalMaxX);
	const double MinWorldZ = TerrainDetail::TerrainWorldZDouble(First, GlobalMinZ);
	const double MaxWorldZ = TerrainDetail::TerrainWorldZDouble(First, GlobalMaxZ);

	float MinHeight = (std::numeric_limits<float>::max)();
	float MaxHeight = -(std::numeric_limits<float>::max)();
	for (const FTerrainTileSource& Tile : Tiles)
	{
		for (const std::uint16_t Encoded : Tile.Heights)
		{
			const float WorldY = TerrainDetail::TerrainHeightMeters(Tile, Encoded);
			if (!std::isfinite(WorldY))
			{
				TerrainDetail::SetTerrainError(OutError, "terrain RVT: non-finite decoded height");
				return false;
			}
			MinHeight = (std::min)(MinHeight, WorldY);
			MaxHeight = (std::max)(MaxHeight, WorldY);
		}
	}
	const float RawRange = MaxHeight - MinHeight;
	const float SafeRange = (std::max)(RawRange, KTerrainMinHeightRange);
	MaxHeight = MinHeight + SafeRange;

	FRvtVolumeDesc Volume;
	Volume.Origin = FVec3{ static_cast<float>(MinWorldX), MinHeight,
		static_cast<float>(MinWorldZ) };
	Volume.AxisX = FVec3{ 1.0f, 0.0f, 0.0f };
	Volume.AxisZ = FVec3{ 0.0f, 0.0f, 1.0f };
	Volume.SizeXZ = FVec2{ static_cast<float>(MaxWorldX - MinWorldX),
		static_cast<float>(MaxWorldZ - MinWorldZ) };
	Volume.MinY = MinHeight;
	Volume.MaxY = MaxHeight;
	Volume.bSnapHalfTexel = false;
	if (!Volume.IsValid())
	{
		TerrainDetail::SetTerrainError(OutError, "terrain RVT: volume description is invalid");
		return false;
	}

	FRvtSplatInput Input;
	Input.HeightmapWidth = static_cast<std::uint32_t>(Width);
	Input.HeightmapHeight = static_cast<std::uint32_t>(Height);
	Input.LayerCount = LayerCount;
	Input.QuadSize = First.QuadSizeMeters;
	const std::size_t WidthU = static_cast<std::size_t>(Width);
	const std::size_t HeightU = static_cast<std::size_t>(Height);
	const std::size_t SampleCount = WidthU * HeightU;
	Input.Heightmap.resize(SampleCount);
	Input.Weightmaps.assign(static_cast<std::size_t>(LayerCount) * SampleCount, 0u);
	const std::size_t TileSampleCount = static_cast<std::size_t>(Quads + 1u) * (Quads + 1u);
	const std::int64_t Verts = static_cast<std::int64_t>(Quads) + 1;
	for (std::int64_t Z = 0; Z < Height; ++Z)
	{
		const std::int64_t TZIndex = (std::min)(Z / static_cast<std::int64_t>(Quads), CountZ - 1);
		const std::int64_t LocalZ = Z - TZIndex * static_cast<std::int64_t>(Quads);
		for (std::int64_t X = 0; X < Width; ++X)
		{
			const std::int64_t TXIndex = (std::min)(X / static_cast<std::int64_t>(Quads), CountX - 1);
			const std::int64_t LocalX = X - TXIndex * static_cast<std::int64_t>(Quads);
			const auto It = ByCoordinate.find(FCoordinate{
				static_cast<std::int32_t>(static_cast<std::int64_t>(MinTx) + TXIndex),
				static_cast<std::int32_t>(static_cast<std::int64_t>(MinTz) + TZIndex) });
			if (It == ByCoordinate.end())
			{
				TerrainDetail::SetTerrainError(OutError, "terrain RVT: tile lookup failed");
				return false;
			}
			const FTerrainTileSource& Tile = *It->second;
			const std::size_t TileIndex = static_cast<std::size_t>(LocalZ)
				* static_cast<std::size_t>(Verts) + static_cast<std::size_t>(LocalX);
			const std::size_t OutIndex = static_cast<std::size_t>(Z) * WidthU
				+ static_cast<std::size_t>(X);
			Input.Heightmap[OutIndex] = PackWorldHeight16(Volume,
				TerrainDetail::TerrainHeightMeters(Tile, Tile.Heights[TileIndex]));
			for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
			{
				Input.Weightmaps[static_cast<std::size_t>(Layer) * SampleCount + OutIndex] =
					Tile.LayerWeights[static_cast<std::size_t>(Layer) * TileSampleCount + TileIndex];
			}
		}
	}

	const std::size_t LayerCopies = (std::min)(Layers.size(), static_cast<std::size_t>(KRvtMaxLayers));
	for (std::size_t At = 0; At < LayerCopies; ++At) Input.Layers[At] = Layers[At];

	OutVolume = Volume;
	OutInput = std::move(Input);
	return true;
}

} // namespace Maho
