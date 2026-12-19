/// @file
/// @brief The terrain mechanism service (`Terrain.dll`, service name `Terrain`).
///
/// The service is a thin anonymous façade over the header-only data plane
/// (`Terrain/TerrainTileBuilder.h`, `Terrain/TerrainHeightfield.h`):
///   - `BuildTileNanite` turns one `FTerrainTileSource` into authenticated GCLF + GHIE + GPAG with
///     the border positions externally locked (`GeometryBuilder::Hierarchy::FBuildOptions::
///     ExternalLockedPositions`, UE 5.6 `Cluster.cpp:541-558`, `MeshSimplify.cpp:59-66`);
///   - `CreateWorldHeightfield` builds the co-sourced physics / vegetation query view (same
///     `(0,0)-(1,1)` diagonal, UE 5.6 `LandscapeEdit.cpp:4624-4630`, Chaos `HeightField.cpp:937-969`);
///   - `BuildRvtSplatInput` stitches a tile patch into the RVT splat source and volume description
///     (`FRvtSplatInput` / `FRvtVolumeDesc`, `VirtualTexture/RvtTypes.h`);
///   - `VerifyAdjacentTileSeam` proves the shared border is bitwise crack-free at any hierarchy cut.
///
/// Consumers resolve it with `GetService<ITerrainService>()` / `GetTerrainService()`; they link only
/// the header-only `Terrain.Interfaces` target and never import `Terrain.dll` (R3).
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Terrain/TerrainHeightfield.h>
#include <Terrain/TerrainTileBuilder.h>
#include <Terrain/TerrainTypes.h>

#include <span>
#include <string>

namespace Maho
{

class ITerrainService
{
public:
	virtual ~ITerrainService() = default;

	/// @brief Builds and verifies one Nanite terrain tile (GCLF, GHIE, GPAG).
	[[nodiscard]] virtual bool BuildTileNanite(const FTerrainTileSource& Source,
		const FTerrainBuildOptions& Options, FTerrainNaniteTile& OutTile,
		std::string* OutError = nullptr) = 0;

	/// @brief Builds a world-space heightfield query view over a set of adjacent tiles.
	[[nodiscard]] virtual bool CreateWorldHeightfield(std::span<const FTerrainTileSource> Tiles,
		FTerrainWorldHeightfield& OutField, std::string* OutError = nullptr) = 0;

	/// @brief Stitches a rectangular tile patch into an RVT splat source + same-source volume.
	[[nodiscard]] virtual bool BuildRvtSplatInput(std::span<const FTerrainTileSource> Tiles,
		std::span<const FRvtLayerDesc> Layers, FRvtVolumeDesc& OutVolume, FRvtSplatInput& OutInput,
		std::string* OutError = nullptr) = 0;

	/// @brief Verifies the shared border of two adjacent tiles at the requested hierarchy cuts.
	[[nodiscard]] virtual bool VerifyAdjacentTileSeam(const FTerrainNaniteTile& TileA,
		ETerrainCutType CutA, const FTerrainNaniteTile& TileB, ETerrainCutType CutB,
		FTerrainSeamReport* OutReport = nullptr, std::string* OutError = nullptr) = 0;
};

/// @brief Anonymous cross-DLL lookup of the terrain service (`nullptr` when not installed).
[[nodiscard]] inline ITerrainService* GetTerrainService() noexcept
{
	return GetService<ITerrainService>();
}

/// @brief Short alias for `GetTerrainService()` (matches the other mechanism plugins' naming).
[[nodiscard]] inline ITerrainService* GetTerrain() noexcept
{
	return GetTerrainService();
}

} // namespace Maho
