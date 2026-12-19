/// @file
/// @brief Co-sourced terrain heightfield queries and the PhysX `PxHeightField` export contract.
///
/// The sampling uses the EXACT triangle diagonal the visual Nanite mesh uses
/// (`(0,0)-(1,1)`, UE 5.6 `LandscapeEdit.cpp:4624-4630`; Chaos `HeightField.cpp:937-969`), so a
/// physics query and its rendered surface can never diverge:
///   quad `(ix, iz)` corners `V00=(ix,iz)`, `V10=(ix+1,iz)`, `V01=(ix,iz+1)`, `V11=(ix+1,iz+1)`;
///   `fx = clamp(localX - ix, 0, 1)`, `fz = clamp(localZ - iz, 0, 1)`;
///   `fx < fz`  -> triangle `(V00, V01, V11)` with `(w00, w01, w11) = (1 - fz, fz - fx, fx)`;
///   otherwise  -> triangle `(V00, V11, V10)` with `(w00, w11, w10) = (1 - fx, fz, fx - fz)`.
/// Both windings have a `+Y` face normal because Maho is right-handed Y-up.
#pragma once

#include <Terrain/TerrainTypes.h>
#include <Terrain/TerrainSurface.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <span>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Result of one heightfield sample.
struct FTerrainHeightSample
{
	float HeightY = 0.0f;
	/// Geometric normal of the triangle the point fell into (matches the visual mesh face normal).
	FVec3 FaceNormal{ 0.0f, 1.0f, 0.0f };
	/// Barycentric interpolation of the per-vertex accumulated smooth normals (matches the visual
	/// mesh vertex normals, which themselves use the optional one-ring at tile borders).
	FVec3 SmoothNormal{ 0.0f, 1.0f, 0.0f };
	std::uint32_t QuadX = 0u;
	std::uint32_t QuadZ = 0u;
	bool bInsideBounds = false;
	bool bHasCollision = false;
};

/// @brief The physics-side `PxHeightField` contract, derived from the same source as the mesh.
///
/// Maho is Y-up while PhysX heightfields are usually authored Y-up with the height as the second
/// axis; this descriptor keeps the Maho world convention explicit:
///   - `HeightScale = HeightScaleMeters / 128` and `SignedSamples[i] = int32(H[i]) - 32768`, so
///     `Y = BaseHeightMeters + SignedSamples * HeightScale` (UE 5.6 `LandscapeDataAccess.h:13-14`);
///   - `Rows == Columns == TileVerts`, `RowScale == ColumnScale == QuadSizeMeters`;
///   - the diagonal is ALWAYS `(0,0)-(1,1)` (`bDiagonal00To11 == true`).
struct FTerrainPhysXHeightFieldDesc
{
	std::uint32_t Rows = 0u;
	std::uint32_t Columns = 0u;
	float RowScale = 1.0f;
	float ColumnScale = 1.0f;
	float HeightScale = 1.0f;
	float BaseHeightMeters = 0.0f;
	FVec3 WorldOrigin{ 0.0f, 0.0f, 0.0f };
	bool bDiagonal00To11 = true;
	/// Row-major `Rows * Columns`, `int32(H) - 32768`.
	std::vector<std::int16_t> SignedSamples;
	/// Empty means every quad is collidable; otherwise length `(Rows - 1) * (Columns - 1)`.
	std::vector<std::uint8_t> QuadNoCollisionMask;
};

/// @brief Read-only query view over one terrain tile. The source must outlive the view.
class FTerrainHeightfieldView
{
public:
	FTerrainHeightfieldView() noexcept = default;
	explicit FTerrainHeightfieldView(const FTerrainTileSource& InSource);

	[[nodiscard]] bool IsValid() const noexcept { return bValid; }
	[[nodiscard]] const FTerrainTileSource* GetSource() const noexcept { return Source; }

	[[nodiscard]] float MinimumWorldX() const noexcept { return MinWorldX; }
	[[nodiscard]] float MaximumWorldX() const noexcept { return MaxWorldX; }
	[[nodiscard]] float MinimumWorldZ() const noexcept { return MinWorldZ; }
	[[nodiscard]] float MaximumWorldZ() const noexcept { return MaxWorldZ; }

	/// @brief Inclusive bounds test (positions on the shared border belong to both tiles).
	[[nodiscard]] bool ContainsWorld(float WorldX, float WorldZ) const noexcept
	{
		return bValid && WorldX >= MinWorldX && WorldX <= MaxWorldX && WorldZ >= MinWorldZ
			&& WorldZ <= MaxWorldZ;
	}

	/// @brief Exact height, face normal, smooth normal and quad of a world point.
	///
	/// A point outside the tile is clamped to the nearest border and flagged
	/// `bInsideBounds = false`; `bHasCollision` is false outside and on a masked quad.
	[[nodiscard]] FTerrainHeightSample SampleHeightAndNormal(float WorldX, float WorldZ) const;

	/// @brief Bilinear layer weights with the `max(1e-4, sum)` guard.
	///
	/// Returns the number of weights written (`min(LayerCount, OutWeights.size())`). When every
	/// sampled layer weight is zero the result falls back to layer 0 = 1.0 and all other layers 0.
	/// Entries of `OutWeights` past the written count are set to 0.
	[[nodiscard]] std::uint32_t SampleLayerWeights(float WorldX, float WorldZ,
		std::span<float> OutWeights) const;

	/// @brief Exports the PhysX heightfield contract (identical samples to the visual geometry).
	[[nodiscard]] bool ExportPhysXHeightFieldDesc(FTerrainPhysXHeightFieldDesc& Out) const;

private:
	const FTerrainTileSource* Source = nullptr;
	/// Per-vertex smooth normals, row-major `z * TileVerts + x`.
	std::vector<FVec3> Normals;
	float MinWorldX = 0.0f;
	float MaxWorldX = 0.0f;
	float MinWorldZ = 0.0f;
	float MaxWorldZ = 0.0f;
	bool bValid = false;
};

/// @brief A set of adjacent terrain tiles that answers world-space queries.
///
/// The views borrow the elements of the span passed to the constructor; those `FTerrainTileSource`
/// objects must outlive the field. A point is served by the first tile that contains it; a point
/// outside every tile is served by the nearest tile with `bInsideBounds = false`.
class FTerrainWorldHeightfield
{
public:
	FTerrainWorldHeightfield() noexcept = default;
	explicit FTerrainWorldHeightfield(std::span<const FTerrainTileSource> Tiles);

	[[nodiscard]] bool IsValid() const noexcept { return bValid; }
	[[nodiscard]] std::size_t TileCount() const noexcept { return Views.size(); }
	[[nodiscard]] std::uint32_t LayerCount() const noexcept
	{
		for (const FTerrainHeightfieldView& View : Views)
		{
			if (View.IsValid() && View.GetSource() != nullptr) return View.GetSource()->LayerCount;
		}
		return 0u;
	}

	/// @brief The tile that contains the point, or `nullptr` outside every tile.
	[[nodiscard]] const FTerrainHeightfieldView* FindTile(float WorldX, float WorldZ) const noexcept;

	[[nodiscard]] FTerrainHeightSample SampleHeightAndNormal(float WorldX, float WorldZ) const;
	[[nodiscard]] std::uint32_t SampleLayerWeights(float WorldX, float WorldZ,
		std::span<float> OutWeights) const;

private:
	[[nodiscard]] const FTerrainHeightfieldView* FindNearestTile(float WorldX,
		float WorldZ) const noexcept;

	std::vector<FTerrainHeightfieldView> Views;
	bool bValid = false;
};

// ── FTerrainHeightfieldView ──────────────────────────────────────────────────────────────────────

inline FTerrainHeightfieldView::FTerrainHeightfieldView(const FTerrainTileSource& InSource)
{
	if (!InSource.IsValid()) return;
	const std::size_t Count = static_cast<std::size_t>(InSource.TileQuads + 1u)
		* static_cast<std::size_t>(InSource.TileQuads + 1u);
	std::vector<FVec3> NormalsBuffer(Count);
	if (!TerrainDetail::ComputeTerrainTileNormals(InSource,
			std::span<FVec3>(NormalsBuffer.data(), NormalsBuffer.size())))
	{
		return;
	}
	Normals = std::move(NormalsBuffer);
	Source = &InSource;

	const std::int64_t MinGX = TerrainDetail::TerrainGlobalGridX(InSource, 0);
	const std::int64_t MaxGX = TerrainDetail::TerrainGlobalGridX(InSource,
		static_cast<std::int64_t>(InSource.TileQuads));
	const std::int64_t MinGZ = TerrainDetail::TerrainGlobalGridZ(InSource, 0);
	const std::int64_t MaxGZ = TerrainDetail::TerrainGlobalGridZ(InSource,
		static_cast<std::int64_t>(InSource.TileQuads));
	MinWorldX = static_cast<float>(TerrainDetail::TerrainWorldXDouble(InSource, MinGX));
	MaxWorldX = static_cast<float>(TerrainDetail::TerrainWorldXDouble(InSource, MaxGX));
	MinWorldZ = static_cast<float>(TerrainDetail::TerrainWorldZDouble(InSource, MinGZ));
	MaxWorldZ = static_cast<float>(TerrainDetail::TerrainWorldZDouble(InSource, MaxGZ));
	bValid = true;
}

inline FTerrainHeightSample FTerrainHeightfieldView::SampleHeightAndNormal(float WorldX,
	float WorldZ) const
{
	FTerrainHeightSample Sample;
	if (!bValid || Source == nullptr) return Sample;
	const FTerrainTileSource& Tile = *Source;
	const std::uint32_t Quads = Tile.TileQuads;
	const std::uint32_t Verts = Quads + 1u;

	Sample.bInsideBounds = WorldX >= MinWorldX && WorldX <= MaxWorldX && WorldZ >= MinWorldZ
		&& WorldZ <= MaxWorldZ;

	const float Size = Tile.QuadSizeMeters;
	// `MinWorldX` / `MinWorldZ` are the tile-local `(0, 0)` grid vertex in world space (they already
	// include the tile coordinate * quad-size offset), so subtracting them yields local quad units.
	const float LocalX = (WorldX - MinWorldX) / Size;
	const float LocalZ = (WorldZ - MinWorldZ) / Size;
	const float ClampedX = std::clamp(LocalX, 0.0f, static_cast<float>(Quads));
	const float ClampedZ = std::clamp(LocalZ, 0.0f, static_cast<float>(Quads));

	std::uint32_t IX = static_cast<std::uint32_t>(std::floor(ClampedX));
	if (IX >= Quads) IX = Quads - 1u;
	std::uint32_t IZ = static_cast<std::uint32_t>(std::floor(ClampedZ));
	if (IZ >= Quads) IZ = Quads - 1u;
	const float FX = std::clamp(ClampedX - static_cast<float>(IX), 0.0f, 1.0f);
	const float FZ = std::clamp(ClampedZ - static_cast<float>(IZ), 0.0f, 1.0f);

	const std::size_t V = static_cast<std::size_t>(Verts);
	const std::size_t I00 = static_cast<std::size_t>(IZ) * V + IX;
	const std::size_t I10 = I00 + 1u;
	const std::size_t I01 = I00 + V;
	const std::size_t I11 = I01 + 1u;

	const std::uint16_t H00 = Tile.Heights[I00];
	const std::uint16_t H10 = Tile.Heights[I10];
	const std::uint16_t H01 = Tile.Heights[I01];
	const std::uint16_t H11 = Tile.Heights[I11];
	const float Y00 = TerrainDetail::TerrainHeightMeters(Tile, H00);
	const float Y10 = TerrainDetail::TerrainHeightMeters(Tile, H10);
	const float Y01 = TerrainDetail::TerrainHeightMeters(Tile, H01);
	const float Y11 = TerrainDetail::TerrainHeightMeters(Tile, H11);

	float W00 = 0.0f;
	float WA = 0.0f;
	float WB = 0.0f;
	float Height = 0.0f;
	FVec3 FaceNormal;
	const FVec3 P00 = TerrainDetail::TerrainVertexPosition(Tile, IX, IZ, H00);
	const FVec3 P10 = TerrainDetail::TerrainVertexPosition(Tile, IX + 1u, IZ, H10);
	const FVec3 P01 = TerrainDetail::TerrainVertexPosition(Tile, IX, IZ + 1u, H01);
	const FVec3 P11 = TerrainDetail::TerrainVertexPosition(Tile, IX + 1u, IZ + 1u, H11);

	const FVec3& N00 = Normals[I00];
	const FVec3& N10 = Normals[I10];
	const FVec3& N01 = Normals[I01];
	const FVec3& N11 = Normals[I11];
	double SmoothX = 0.0;
	double SmoothY = 0.0;
	double SmoothZ = 0.0;

	if (FX < FZ)
	{
		// Triangle (V00, V01, V11): w00 = 1 - fz, w01 = fz - fx, w11 = fx.
		W00 = 1.0f - FZ;
		WA = FZ - FX;
		WB = FX;
		Height = W00 * Y00 + WA * Y01 + WB * Y11;
		FaceNormal = TerrainDetail::TerrainTriangleFaceNormal(P00, P01, P11);
		SmoothX = W00 * static_cast<double>(N00.X) + WA * static_cast<double>(N01.X)
			+ WB * static_cast<double>(N11.X);
		SmoothY = W00 * static_cast<double>(N00.Y) + WA * static_cast<double>(N01.Y)
			+ WB * static_cast<double>(N11.Y);
		SmoothZ = W00 * static_cast<double>(N00.Z) + WA * static_cast<double>(N01.Z)
			+ WB * static_cast<double>(N11.Z);
	}
	else
	{
		// Triangle (V00, V11, V10): w00 = 1 - fx, w11 = fz, w10 = fx - fz.
		W00 = 1.0f - FX;
		WA = FZ;
		WB = FX - FZ;
		Height = W00 * Y00 + WA * Y11 + WB * Y10;
		FaceNormal = TerrainDetail::TerrainTriangleFaceNormal(P00, P11, P10);
		SmoothX = W00 * static_cast<double>(N00.X) + WA * static_cast<double>(N11.X)
			+ WB * static_cast<double>(N10.X);
		SmoothY = W00 * static_cast<double>(N00.Y) + WA * static_cast<double>(N11.Y)
			+ WB * static_cast<double>(N10.Y);
		SmoothZ = W00 * static_cast<double>(N00.Z) + WA * static_cast<double>(N11.Z)
			+ WB * static_cast<double>(N10.Z);
	}

	Sample.HeightY = static_cast<float>(Height);
	Sample.FaceNormal = FaceNormal;
	const double SmoothLengthSq = SmoothX * SmoothX + SmoothY * SmoothY + SmoothZ * SmoothZ;
	if (SmoothLengthSq > 0.0)
	{
		const double Inverse = 1.0 / std::sqrt(SmoothLengthSq);
		Sample.SmoothNormal = FVec3{ static_cast<float>(SmoothX * Inverse),
			static_cast<float>(SmoothY * Inverse), static_cast<float>(SmoothZ * Inverse) };
	}
	else
	{
		Sample.SmoothNormal = FaceNormal;
	}
	Sample.QuadX = IX;
	Sample.QuadZ = IZ;
	Sample.bHasCollision = Sample.bInsideBounds
		&& (Tile.QuadNoCollisionMask.empty()
			|| Tile.QuadNoCollisionMask[static_cast<std::size_t>(IZ) * Quads + IX] == 0u);
	return Sample;
}

inline std::uint32_t FTerrainHeightfieldView::SampleLayerWeights(float WorldX, float WorldZ,
	std::span<float> OutWeights) const
{
	if (!bValid || Source == nullptr || OutWeights.empty()) return 0u;
	const FTerrainTileSource& Tile = *Source;
	if (Tile.LayerCount == 0u) return 0u;
	const std::uint32_t Quads = Tile.TileQuads;
	const std::uint32_t Verts = Quads + 1u;
	const std::size_t SampleCount = static_cast<std::size_t>(Verts) * Verts;

	const float Size = Tile.QuadSizeMeters;
	const float LocalX = (WorldX - MinWorldX) / Size;
	const float LocalZ = (WorldZ - MinWorldZ) / Size;
	const float ClampedX = std::clamp(LocalX, 0.0f, static_cast<float>(Quads));
	const float ClampedZ = std::clamp(LocalZ, 0.0f, static_cast<float>(Quads));
	std::uint32_t IX = static_cast<std::uint32_t>(std::floor(ClampedX));
	if (IX >= Quads) IX = Quads - 1u;
	std::uint32_t IZ = static_cast<std::uint32_t>(std::floor(ClampedZ));
	if (IZ >= Quads) IZ = Quads - 1u;
	const float TX = std::clamp(ClampedX - static_cast<float>(IX), 0.0f, 1.0f);
	const float TZ = std::clamp(ClampedZ - static_cast<float>(IZ), 0.0f, 1.0f);

	const std::size_t V = static_cast<std::size_t>(Verts);
	const std::size_t I00 = static_cast<std::size_t>(IZ) * V + IX;
	const std::size_t I10 = I00 + 1u;
	const std::size_t I01 = I00 + V;
	const std::size_t I11 = I01 + 1u;
	const double W00 = static_cast<double>((1.0f - TX) * (1.0f - TZ));
	const double W10 = static_cast<double>(TX * (1.0f - TZ));
	const double W01 = static_cast<double>((1.0f - TX) * TZ);
	const double W11 = static_cast<double>(TX * TZ);

	const auto LayerValue = [&](std::uint32_t Layer) -> double
	{
		const std::size_t Base = static_cast<std::size_t>(Layer) * SampleCount;
		return (W00 * static_cast<double>(Tile.LayerWeights[Base + I00])
				+ W10 * static_cast<double>(Tile.LayerWeights[Base + I10])
				+ W01 * static_cast<double>(Tile.LayerWeights[Base + I01])
				+ W11 * static_cast<double>(Tile.LayerWeights[Base + I11]))
			/ 255.0;
	};

	double Sum = 0.0;
	for (std::uint32_t Layer = 0; Layer < Tile.LayerCount; ++Layer) Sum += LayerValue(Layer);

	const std::size_t Written = (std::min)(static_cast<std::size_t>(Tile.LayerCount),
		OutWeights.size());
	if (!(Sum > 0.0))
	{
		for (std::size_t At = 0; At < OutWeights.size(); ++At)
			OutWeights[At] = 0.0f;
		OutWeights[0] = 1.0f;
		return static_cast<std::uint32_t>(Written);
	}
	const double Inverse = 1.0 / (std::max)(1.0e-4, Sum);
	for (std::size_t At = 0; At < Written; ++At)
		OutWeights[At] = static_cast<float>(LayerValue(static_cast<std::uint32_t>(At)) * Inverse);
	for (std::size_t At = Written; At < OutWeights.size(); ++At) OutWeights[At] = 0.0f;
	return static_cast<std::uint32_t>(Written);
}

inline bool FTerrainHeightfieldView::ExportPhysXHeightFieldDesc(
	FTerrainPhysXHeightFieldDesc& Out) const
{
	Out = FTerrainPhysXHeightFieldDesc{};
	if (!bValid || Source == nullptr) return false;
	const FTerrainTileSource& Tile = *Source;
	const std::uint32_t Verts = Tile.TileQuads + 1u;
	const std::size_t Count = static_cast<std::size_t>(Verts) * Verts;
	FTerrainPhysXHeightFieldDesc Desc;
	Desc.Rows = Verts;
	Desc.Columns = Verts;
	Desc.RowScale = Tile.QuadSizeMeters;
	Desc.ColumnScale = Tile.QuadSizeMeters;
	Desc.HeightScale = Tile.HeightScaleMeters * KTerrainHeightZScale;
	Desc.BaseHeightMeters = Tile.BaseHeightMeters;
	Desc.WorldOrigin = Tile.WorldOrigin;
	Desc.bDiagonal00To11 = true;
	Desc.SignedSamples.resize(Count);
	for (std::size_t At = 0; At < Count; ++At)
	{
		Desc.SignedSamples[At] = static_cast<std::int16_t>(
			static_cast<std::int32_t>(Tile.Heights[At]) - 32768);
	}
	Desc.QuadNoCollisionMask = Tile.QuadNoCollisionMask;
	Out = std::move(Desc);
	return true;
}

// ── FTerrainWorldHeightfield ─────────────────────────────────────────────────────────────────────

inline FTerrainWorldHeightfield::FTerrainWorldHeightfield(std::span<const FTerrainTileSource> Tiles)
{
	Views.reserve(Tiles.size());
	bool bAllValid = !Tiles.empty();
	for (const FTerrainTileSource& Tile : Tiles)
	{
		Views.emplace_back(Tile);
		bAllValid = bAllValid && Views.back().IsValid();
	}
	bValid = bAllValid;
}

inline const FTerrainHeightfieldView* FTerrainWorldHeightfield::FindTile(float WorldX,
	float WorldZ) const noexcept
{
	for (const FTerrainHeightfieldView& View : Views)
	{
		if (View.ContainsWorld(WorldX, WorldZ)) return &View;
	}
	return nullptr;
}

inline const FTerrainHeightfieldView* FTerrainWorldHeightfield::FindNearestTile(float WorldX,
	float WorldZ) const noexcept
{
	const FTerrainHeightfieldView* Best = nullptr;
	double BestDistance = std::numeric_limits<double>::infinity();
	for (const FTerrainHeightfieldView& View : Views)
	{
		if (!View.IsValid()) continue;
		const double DX = static_cast<double>(WorldX) < static_cast<double>(View.MinimumWorldX())
			? static_cast<double>(View.MinimumWorldX()) - static_cast<double>(WorldX)
			: (static_cast<double>(WorldX) > static_cast<double>(View.MaximumWorldX())
				? static_cast<double>(WorldX) - static_cast<double>(View.MaximumWorldX()) : 0.0);
		const double DZ = static_cast<double>(WorldZ) < static_cast<double>(View.MinimumWorldZ())
			? static_cast<double>(View.MinimumWorldZ()) - static_cast<double>(WorldZ)
			: (static_cast<double>(WorldZ) > static_cast<double>(View.MaximumWorldZ())
				? static_cast<double>(WorldZ) - static_cast<double>(View.MaximumWorldZ()) : 0.0);
		const double Distance = DX * DX + DZ * DZ;
		if (Distance < BestDistance)
		{
			BestDistance = Distance;
			Best = &View;
		}
	}
	return Best;
}

inline FTerrainHeightSample FTerrainWorldHeightfield::SampleHeightAndNormal(float WorldX,
	float WorldZ) const
{
	if (const FTerrainHeightfieldView* View = FindTile(WorldX, WorldZ))
		return View->SampleHeightAndNormal(WorldX, WorldZ);
	if (const FTerrainHeightfieldView* Nearest = FindNearestTile(WorldX, WorldZ))
		return Nearest->SampleHeightAndNormal(WorldX, WorldZ);
	return FTerrainHeightSample{};
}

inline std::uint32_t FTerrainWorldHeightfield::SampleLayerWeights(float WorldX, float WorldZ,
	std::span<float> OutWeights) const
{
	if (const FTerrainHeightfieldView* View = FindTile(WorldX, WorldZ))
		return View->SampleLayerWeights(WorldX, WorldZ, OutWeights);
	if (const FTerrainHeightfieldView* Nearest = FindNearestTile(WorldX, WorldZ))
		return Nearest->SampleLayerWeights(WorldX, WorldZ, OutWeights);
	return 0u;
}

// ── Neighbour one-ring population ────────────────────────────────────────────────────────────────

/// @brief Fills every tile's optional one-ring from the tiles that are coordinate neighbours.
///
/// The caller passes a complete set of adjacent tiles (for example a 2x2 patch). For each tile the
/// four straight rings and the four corner samples are taken from the neighbour's interior row /
/// column one sample inside the shared border (the shared border line itself is the SAME grid line,
/// not the one-ring). The tile's previous ring state is replaced.
///
/// @return false when two tiles claim the same coordinate, a tile is invalid, or a coordinate
///         neighbour exists with mismatched `TileQuads` / `QuadSizeMeters` / `HeightScaleMeters` /
///         `BaseHeightMeters` / `WorldOrigin`. A mismatched ring is left unset so the affected
///         vertices degrade to the tile's own inside triangles.
[[nodiscard]] inline bool PopulateNeighborBorderRings(std::span<FTerrainTileSource> Tiles)
{
	using FCoord = std::pair<std::int64_t, std::int64_t>;
	std::map<FCoord, std::size_t> ByCoordinate;
	for (std::size_t At = 0; At < Tiles.size(); ++At)
	{
		if (!Tiles[At].IsValid()) return false;
		const FCoord Key{ static_cast<std::int64_t>(Tiles[At].TileCoordX),
			static_cast<std::int64_t>(Tiles[At].TileCoordZ) };
		if (!ByCoordinate.emplace(Key, At).second) return false;
	}

	const auto Compatible = [](const FTerrainTileSource& A, const FTerrainTileSource& B) noexcept
	{
		return A.TileQuads == B.TileQuads && A.QuadSizeMeters == B.QuadSizeMeters
			&& A.HeightScaleMeters == B.HeightScaleMeters
			&& A.BaseHeightMeters == B.BaseHeightMeters && A.WorldOrigin.X == B.WorldOrigin.X
			&& A.WorldOrigin.Y == B.WorldOrigin.Y && A.WorldOrigin.Z == B.WorldOrigin.Z;
	};

	bool bComplete = true;
	for (FTerrainTileSource& Tile : Tiles)
	{
		const std::uint32_t Verts = Tile.TileQuads + 1u;
		const std::uint32_t Inside = Verts - 2u;
		Tile.BorderRing = FTerrainBorderRing{};
		Tile.BorderRing.NegX.resize(Verts);
		Tile.BorderRing.PosX.resize(Verts);
		Tile.BorderRing.NegZ.resize(Verts);
		Tile.BorderRing.PosZ.resize(Verts);

		const auto FindNeighbour = [&](std::int64_t DeltaX, std::int64_t DeltaZ)
			-> const FTerrainTileSource*
		{
			const FCoord Key{ static_cast<std::int64_t>(Tile.TileCoordX) + DeltaX,
				static_cast<std::int64_t>(Tile.TileCoordZ) + DeltaZ };
			const auto It = ByCoordinate.find(Key);
			if (It == ByCoordinate.end()) return nullptr;
			const FTerrainTileSource& Neighbour = Tiles[It->second];
			if (!Compatible(Tile, Neighbour))
			{
				bComplete = false;
				return nullptr;
			}
			return &Neighbour;
		};

		if (const FTerrainTileSource* Neighbour = FindNeighbour(-1, 0))
		{
			for (std::uint32_t Z = 0; Z < Verts; ++Z)
			{
				Tile.BorderRing.NegX[Z] = Neighbour->Heights[static_cast<std::size_t>(Z) * Verts
					+ Inside];
			}
			Tile.BorderRing.bHasNegX = true;
		}
		if (const FTerrainTileSource* Neighbour = FindNeighbour(1, 0))
		{
			for (std::uint32_t Z = 0; Z < Verts; ++Z)
			{
				Tile.BorderRing.PosX[Z] = Neighbour->Heights[static_cast<std::size_t>(Z) * Verts + 1u];
			}
			Tile.BorderRing.bHasPosX = true;
		}
		if (const FTerrainTileSource* Neighbour = FindNeighbour(0, -1))
		{
			for (std::uint32_t X = 0; X < Verts; ++X)
			{
				Tile.BorderRing.NegZ[X] = Neighbour->Heights[static_cast<std::size_t>(Inside) * Verts
					+ X];
			}
			Tile.BorderRing.bHasNegZ = true;
		}
		if (const FTerrainTileSource* Neighbour = FindNeighbour(0, 1))
		{
			for (std::uint32_t X = 0; X < Verts; ++X)
			{
				Tile.BorderRing.PosZ[X] = Neighbour->Heights[static_cast<std::size_t>(1u) * Verts + X];
			}
			Tile.BorderRing.bHasPosZ = true;
		}
		if (const FTerrainTileSource* Neighbour = FindNeighbour(-1, -1))
		{
			Tile.BorderRing.CornerNN = Neighbour->Heights[static_cast<std::size_t>(Inside) * Verts
				+ Inside];
			Tile.BorderRing.bHasCornerNN = true;
		}
		if (const FTerrainTileSource* Neighbour = FindNeighbour(1, -1))
		{
			Tile.BorderRing.CornerPN = Neighbour->Heights[static_cast<std::size_t>(Inside) * Verts + 1u];
			Tile.BorderRing.bHasCornerPN = true;
		}
		if (const FTerrainTileSource* Neighbour = FindNeighbour(-1, 1))
		{
			Tile.BorderRing.CornerNP = Neighbour->Heights[static_cast<std::size_t>(1u) * Verts
				+ Inside];
			Tile.BorderRing.bHasCornerNP = true;
		}
		if (const FTerrainTileSource* Neighbour = FindNeighbour(1, 1))
		{
			Tile.BorderRing.CornerPP = Neighbour->Heights[static_cast<std::size_t>(1u) * Verts + 1u];
			Tile.BorderRing.bHasCornerPP = true;
		}
	}
	return bComplete;
}

} // namespace Maho
