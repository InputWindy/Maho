/// @file
/// @brief 《FantasyWorld》's art recipe: the geography, the eight-layer surface palette, the eight baked
///        natural PBR materials, the six PCG hero archetypes, the four blue-noise ecology layers, the
///        five-metre road spline, the three time-of-day presets and the four camera key frames.
///
/// This header is PURE DATA plus the two `PCGGeom` description factories. Keeping it separate from
/// `FantasySceneModule.cpp` is what makes the world tunable without touching a single render-graph line:
/// a new camera key frame or a new golden-hour tint is one table row here, and every consumer (the sky,
/// the fog, the water reflection, the post grade, the SDF collision volume) reads the same numbers, so
/// they can never drift apart.
///
/// 100 % procedural: there is no imported model, no imported texture and no hand-authored vertex
/// anywhere in this file -- every asset is a `FPCG*Desc` the `PCGGeom` service grows at run time.
///
/// @note The file is deliberately ASCII-only (the section rules are `// =====`). Source encoding must
///       never be able to change what a build reads: a UTF-8 box-drawing character that a tool re-encodes
///       is a compile warning at best and a corrupted comment at worst, and neither belongs in an
///       acceptance-gated project.
#pragma once

#include <FantasyScene/IFantasyScene.h>

#include <Atmosphere/IAtmosphere.h>
#include <Foliage/IFoliage.h>
#include <GPUDriven/IGPUDriven.h>
#include <GPUParticles/IGPUParticles.h>
#include <PCGGeom/IPCGGeom.h>
#include <PCGScatter/IPCGScatter.h>
#include <PostProcess/IPostProcess.h>
#include <SurfaceCache/ISurfaceCache.h>
#include <Terrain/ITerrain.h>
#include <VirtualTexture/IVirtualTexture.h>
#include <VolumetricCloud/IVolumetricCloud.h>
#include <VoxelSDF/IVoxelSDF.h>
#include <Water/IWater.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <string_view>
#include <vector>

namespace Maho::Fantasy
{

/// @brief Reads one debug / ablation environment switch (`nullptr` when it is not set).
///
/// The only environment read in the whole project: the value is inspected and immediately discarded, so
/// the CRT's "this function may be unsafe" deprecation cannot apply. The suppression is scoped to this
/// one function instead of being disabled project-wide.
#if defined(_MSC_VER)
#	pragma warning(push)
#	pragma warning(disable : 4996) // `getenv` returns a pointer to a read-only environment block
#endif
[[nodiscard]] inline const char* DebugEnv(const char* Name) noexcept
{
	return std::getenv(Name);
}
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

/// @brief True when the switch is set to something other than "0" / empty.
[[nodiscard]] inline bool DebugFlag(const char* Name) noexcept
{
	const char* Value = DebugEnv(Name);
	return Value != nullptr && Value[0] != '\0' && Value[0] != '0';
}

// ==================================================================================================
// 1) The geography (one place, one number, every consumer)
// ==================================================================================================

/// @brief World extent of the valley along X and Z, in metres (centred on the origin).
///
/// ONE KILOMETRE, not 512 m. The previous world was small enough that the CDLOD cut ran out of terrain
/// while the (clamped) collision height and the meadow kept answering -- a camera that flew 250 m from the
/// spawn point reached the edge and the landscape simply stopped, which is the reported "the ground
/// disappears but the grass and the collision are still there". 1024 m x 1024 m keeps every camera movement
/// inside real ground, and the free camera is additionally confined to `+-FreeFlyHalfExtent` (470 m).
inline constexpr float KWorldSizeX = 1024.0f;
inline constexpr float KWorldSizeZ = 1024.0f;

/// @brief Vertical extent the generated height field is rescaled into (metres).
///
/// 220 m, i.e. EXACTLY twice the old 110 m. The height field is a NORMALISED shape, so the only way to
/// enlarge the world without flattening it is to scale the relief with it: 1024 m / 220 m keeps every slope
/// angle, every ridge and every shelf of the original 512 m / 110 m valley, and every hand-composed camera
/// and landmark is then simply its old position times two. (A 1024 m world at 150 m of relief looked like a
/// plain, not like a valley.)
inline constexpr float KHeightScale = 220.0f;

/// @brief Height-field texels per axis: `513 x 513`, i.e. the same 2 m / texel the 257-texel 512 m world had.
inline constexpr std::uint32_t KHeightmapResolution = 513;

/// @brief World `Y` of the emerald lake's mean surface (`18 m` in the old field, so `36 m` here).
inline constexpr float KWaterLevel = 36.0f;

/// @brief Half width of the ancient road the scatter engine excludes (metres).
///
/// A road is a road: the corridor stays 5 m a side in the enlarged valley too. It is the only hand-authored
/// dimension in the recipe that deliberately does NOT scale with the world.
inline constexpr float KRoadHalfWidth = 5.0f;

/// @brief Deterministic seed of the height field / splat map.
inline constexpr std::uint32_t KTerrainSeed = 0x5EED2026u;

/// @brief The floating-island group's three members (world metres).
struct FFloatingIslandSpot
{
	FVec3 Position{};
	float Radius = 15.0f;
	float YawRad = 0.0f;
	float Scale  = 1.0f;
};

/// @brief The three floating sanctuary islands above the lake.
///
/// The height field is a NORMALISED shape, so enlarging the world from 512 m to 1024 m stretches the same
/// valley over twice the distance. Every hand-composed position therefore travels with it as a UNIFORM 2x
/// scale in all three axes (the relief doubled too, see `KHeightScale`), which is what preserves the
/// original composition instead of burying the `vista` camera inside a mountain.
inline constexpr std::array<FFloatingIslandSpot, 3> KFloatingIslands{ {
	// The hero island: big, just above the water, holding the second spire.
	{ FVec3{ 92.0f, 172.0f, 88.0f }, 16.0f, 0.35f, 1.00f },
	// The satellite: smaller, higher and further out, so the group reads as a flock.
	{ FVec3{ -104.0f, 224.0f, 152.0f }, 9.5f, 1.90f, 0.62f },
	// The distant speck: it gives the sky a third depth plane instead of a symmetric pair.
	{ FVec3{ 208.0f, 276.0f, -68.0f }, 6.5f, 3.40f, 0.45f },
} };

// ==================================================================================================
// 2) The eight-layer hand-painted surface palette (Height-Lerp + Triplanar)
// ==================================================================================================

/// @brief The eight fantasy surface layers, in the frozen `ETerrainEcologyLayer` order.
///
/// The palette is the "hand-painted concept art" part of the world: warm emerald grass, damp deep moss,
/// a cool grey-blue stratified cliff, a golden flower slope, soft warm lakeside sand, blue-tinted high
/// snow, ancient cobblestone and dark forest humus. `HeightBias` decides which layer wins a seam (the
/// grass holds its edge right up to the break of a slope) and `SlopeTriplanarStrength` decides how much
/// of the cliff turns into a triplanar projection instead of a stretched planar one.
///
/// The values are LINEAR albedos, deliberately in the 0.07 .. 0.30 range: the CDLOD shader multiplies
/// them by a Lambert term of at most ~1.05, so anything above 0.4 lands on the tone mapper's shoulder
/// and the valley reads as sand.
[[nodiscard]] inline std::array<FTerrainMaterialLayer, KTerrainMaxMaterialLayers>
MakeTerrainPalette() noexcept
{
	std::array<FTerrainMaterialLayer, KTerrainMaxMaterialLayers> Layers{};

	// 0 -- Warm emerald sunlit grass. It wins the height bias, so a grass/rock seam stays green.
	Layers[0].BaseColor   = FVec3{ 0.128f, 0.372f, 0.104f };
	Layers[0].Roughness   = 0.90f;
	Layers[0].HeightBias  = 0.115f;
	Layers[0].TilingScale = 0.34f;
	Layers[0].SlopeTriplanarStrength = 0.32f;

	// 1 -- Damp deep moss: the dark green pockets where the water table reaches the surface.
	Layers[1].BaseColor   = FVec3{ 0.068f, 0.196f, 0.082f };
	Layers[1].Roughness   = 0.96f;
	Layers[1].HeightBias  = 0.026f;
	Layers[1].TilingScale = 0.55f;
	Layers[1].SlopeTriplanarStrength = 0.24f;

	// 2 -- Cool grey-blue stratified cliff rock: the wall of the valley, mostly on the triplanar path.
	Layers[2].BaseColor   = FVec3{ 0.182f, 0.196f, 0.238f };
	Layers[2].Roughness   = 0.70f;
	Layers[2].HeightBias  = 0.030f;
	Layers[2].TilingScale = 0.21f;
	Layers[2].SlopeTriplanarStrength = 0.96f;

	// 3 -- Golden flower meadow: a DARK antique gold, so the flowers read as a warm wash inside the
	//      green instead of bleaching the whole meadow to sand.
	Layers[3].BaseColor   = FVec3{ 0.300f, 0.256f, 0.062f };
	Layers[3].Roughness   = 0.82f;
	Layers[3].HeightBias  = 0.034f;
	Layers[3].TilingScale = 0.62f;
	Layers[3].SlopeTriplanarStrength = 0.20f;

	// 4 -- Soft warm lakeside sand: the beach ring that makes the waterline read as a shore.
	Layers[4].BaseColor   = FVec3{ 0.560f, 0.492f, 0.336f };
	Layers[4].Roughness   = 0.88f;
	Layers[4].HeightBias  = 0.030f;
	Layers[4].TilingScale = 0.42f;
	Layers[4].SlopeTriplanarStrength = 0.28f;

	// 5 -- High-altitude, slightly blue snow: only where the surface can still hold it.
	Layers[5].BaseColor   = FVec3{ 0.560f, 0.600f, 0.680f };
	Layers[5].Roughness   = 0.52f;
	Layers[5].HeightBias  = 0.012f;
	Layers[5].TilingScale = 0.29f;
	Layers[5].SlopeTriplanarStrength = 0.42f;

	// 6 -- Ancient cobblestone: the stone ribbon the waystones line.
	Layers[6].BaseColor   = FVec3{ 0.245f, 0.238f, 0.222f };
	Layers[6].Roughness   = 0.80f;
	Layers[6].HeightBias  = 0.044f;
	Layers[6].TilingScale = 0.75f;
	Layers[6].SlopeTriplanarStrength = 0.55f;

	// 7 -- Deep forest humus: the dark organic floor under the ancient canopy.
	Layers[7].BaseColor   = FVec3{ 0.150f, 0.112f, 0.074f };
	Layers[7].Roughness   = 0.94f;
	Layers[7].HeightBias  = 0.030f;
	Layers[7].TilingScale = 0.48f;
	Layers[7].SlopeTriplanarStrength = 0.45f;

	return Layers;
}

// ==================================================================================================
// 3) The eight baked natural PBR material sets (`PCGMaterial` GPU bakes -> bindless)
// ==================================================================================================

/// @brief One natural material: the baked set, the linear tint and the two scalar overrides.
struct FMaterialRecipe
{
	/// @brief The `PCGMaterial` procedural set name (must exist in the bakery's table).
	std::string_view SetName;

	/// @brief Linear RGBA tint multiplied into the instance colour (the "warm / cool" art direction).
	FVec4 Tint{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief The material's dielectric roughness handed to the `GPUDriven` registry.
	float Roughness = 0.85f;

	/// @brief Metalness (always 0 for a natural surface; carried so the record is complete).
	float Metalness = 0.0f;

	/// @brief Human-readable label (diagnostics only).
	std::string_view Label;
};

/// @brief The eight nature / ancient-architecture sets, in the order they are baked.
///
/// The tints are deliberately BELOW 1: `GPUDriven`'s fragment stage writes a gamma-encoded colour into
/// the HDR target, so a 1.0 tint would land near display white before the tone mapper ever runs. These
/// are the linear base colours that come out of that encode at the value the art direction asks for.
inline constexpr std::array<FMaterialRecipe, 8> KMaterials{ {
	{ "lush_grass", FVec4{ 0.46f, 0.54f, 0.40f, 1.0f }, 0.92f, 0.0f, "lush_grass" },
	{ "mossy_rock", FVec4{ 0.44f, 0.52f, 0.40f, 1.0f }, 0.88f, 0.0f, "mossy_rock" },
	{ "cliff_stone", FVec4{ 0.52f, 0.55f, 0.62f, 1.0f }, 0.72f, 0.0f, "cliff_stone" },
	{ "ancient_bark", FVec4{ 0.38f, 0.36f, 0.34f, 1.0f }, 0.90f, 0.0f, "ancient_bark" },
	{ "cobble_stone", FVec4{ 0.50f, 0.48f, 0.45f, 1.0f }, 0.80f, 0.0f, "cobble_stone" },
	{ "roof_shingle", FVec4{ 0.40f, 0.48f, 0.60f, 1.0f }, 0.66f, 0.0f, "roof_shingle" },
	{ "fantasy_sand", FVec4{ 0.58f, 0.52f, 0.42f, 1.0f }, 0.90f, 0.0f, "fantasy_sand" },
	{ "snow_drift", FVec4{ 0.60f, 0.64f, 0.70f, 1.0f }, 0.55f, 0.0f, "snow_drift" },
} };

// ==================================================================================================
// 4) The six PCG hero archetypes (eight baked meshes: six classes, two variants each for the tree and
//    the boulder)
// ==================================================================================================

/// @brief The eight baked hero meshes and which `PCGGeom` generator grows each one.
enum class EHeroKind : std::uint8_t
{
	SanctuarySpire = 0,
	GrandArchway = 1,
	FloatingIsland = 2,
	AncientCanopyTreeA = 3,
	AncientCanopyTreeB = 4,
	MossyBoulderA = 5,
	MossyBoulderB = 6,
	WaystonePillar = 7,
	Count = 8,
};

/// @brief One bake job: the asset base name, the generator, the material it binds and the SDF budget.
struct FHeroAssetRecipe
{
	/// @brief The `.masset` base name (`"/Game/Cooked/Fantasy" + "/" + BaseName`).
	std::string_view BaseName;

	/// @brief Which generator grows it.
	EHeroKind Kind = EHeroKind::SanctuarySpire;

	/// @brief Index into `KMaterials` (the `GPUDriven` material the landmark / scatter instances bind).
	std::uint32_t Material = 0;

	/// @brief Mesh-SDF voxels per axis (the particle collision volume is sampled from it).
	std::uint32_t SdfResolution = 24;
};

/// @brief The eight hero bakes, in cook order.
inline constexpr std::array<FHeroAssetRecipe, 8> KHeroAssets{ {
	{ "SanctuarySpire", EHeroKind::SanctuarySpire, 5u, 28u },
	{ "GrandArchway", EHeroKind::GrandArchway, 4u, 40u },
	{ "FloatingSanctuaryIsland", EHeroKind::FloatingIsland, 1u, 26u },
	{ "AncientCanopyTreeA", EHeroKind::AncientCanopyTreeA, 0u, 24u },
	{ "AncientCanopyTreeB", EHeroKind::AncientCanopyTreeB, 0u, 24u },
	{ "MossyBoulderA", EHeroKind::MossyBoulderA, 2u, 20u },
	{ "MossyBoulderB", EHeroKind::MossyBoulderB, 1u, 20u },
	{ "WaystonePillar", EHeroKind::WaystonePillar, 4u, 20u },
} };

/// @brief Grows one hero mesh from its recipe (pure `PCGGeom`, no external data at all).
[[nodiscard]] inline FPCGMeshData BuildHeroMesh(const IPCGGeomService& Geom, EHeroKind Kind)
{
	switch (Kind)
	{
	case EHeroKind::SanctuarySpire:
	{
		// The lakeside focus of the whole composition: a tall fantasy spire, three window courses,
		// a corbelled timber storey and a scalloped tiled cone.
		FPCGTowerDesc Desc{};
		Desc.Seed           = 9;
		Desc.BaseRadius     = 2.4f;
		Desc.BodyHeight     = 13.5f;
		Desc.WallThickness  = 0.5f;
		Desc.RadialSegments = 16;
		Desc.WindowRows     = 3;
		Desc.WindowsPerRow  = 3;
		Desc.CorbelOverhang = 0.42f;
		Desc.UpperHeight    = 2.4f;
		Desc.RoofHeight     = 6.5f;
		Desc.RoofTileLobes  = 12;
		Desc.RoofTileDepth  = 0.08f;
		Desc.ButtressCount  = 4;
		Desc.ButtressDepth  = 0.24f;
		Desc.BevelSize      = 0.035f;
		Desc.Weathering     = 1.0f;
		return Geom.MakeFantasyTower(Desc);
	}
	case EHeroKind::GrandArchway:
	{
		// The gothic ruin the road passes through: 11 wedge stones, a proud keystone, weathered blocks.
		FPCGArchDesc Desc{};
		Desc.Seed          = 42;
		Desc.ArchType      = EPCGArchType::PointedGothic;
		Desc.Span          = 4.6f;
		Desc.SpringHeight  = 3.2f;
		Desc.Depth         = 0.85f;
		Desc.RingThickness = 0.62f;
		Desc.VoussoirCount = 11;
		Desc.KeystoneScale = 1.32f;
		Desc.PierWidth     = 0.92f;
		Desc.PlinthHeight  = 0.5f;
		Desc.CapitalHeight = 0.34f;
		Desc.BevelSize     = 0.035f;
		Desc.Weathering    = 1.0f;
		return Geom.MakeFantasyArch(Desc);
	}
	case EHeroKind::FloatingIsland:
	{
		// The signature fantasy landmark: a flat mossy mesa on top, seven inverted spikes below.
		FPCGRockDesc Desc{};
		Desc.Seed            = 91;
		Desc.Radius          = 9.5f;
		Desc.HeightScale     = 1.25f;
		Desc.Subdivisions    = 2;
		Desc.NoiseAmplitude  = 0.24f;
		Desc.NoiseFrequency  = 2.0f;
		Desc.NoiseOctaves    = 4;
		Desc.FacetStrength   = 0.48f;
		Desc.FacetPlanes     = 15;
		Desc.TerraceSteps    = 7;
		Desc.TerraceStrength = 0.55f;
		Desc.bFloatingIsland = true;
		Desc.PlateauHeight   = 0.44f;
		Desc.HangingSpikes   = 7;
		Desc.SpikeDepth      = 1.55f;
		return Geom.MakeRock(Desc);
	}
	case EHeroKind::AncientCanopyTreeA:
	case EHeroKind::AncientCanopyTreeB:
	{
		// Two seeds of one species: a broad ancient canopy with real root flare and drooping outer
		// branches, so a forest of them never reads as a repeated prop.
		const bool  bWarm = (Kind == EHeroKind::AncientCanopyTreeB);
		FPCGTreeDesc Desc{};
		Desc.Seed              = bWarm ? 2027u : 2026u;
		Desc.Height            = bWarm ? 13.5f : 15.5f;
		Desc.TrunkRadius       = bWarm ? 0.42f : 0.48f;
		Desc.RootFlare         = 0.72f;
		Desc.RootLobes         = 5;
		Desc.TrunkRings        = 14;
		Desc.RadialSegments    = 10;
		Desc.BranchLevels      = 3;
		Desc.BranchesPerLevel  = 4;
		Desc.BranchLengthScale = 0.64f;
		Desc.BranchRadiusScale = 0.56f;
		Desc.BranchAngleDeg    = 43.0f;
		Desc.GravityBend       = bWarm ? 0.34f : 0.26f;
		Desc.TwistStrength     = 0.18f;
		Desc.BarkRoughness     = 0.07f;
		Desc.LeafClusters      = 30;
		Desc.LeafClusterRadius = 1.05f;
		Desc.LeafCoverage      = 1.0f;
		Desc.CrownSpread       = 0.58f;
		Desc.bRoundedCrown     = true;
		return Geom.MakeTree(Desc);
	}
	case EHeroKind::MossyBoulderA:
	case EHeroKind::MossyBoulderB:
	{
		// Two seeds of the chiselled mossy boulder (Voronoi facets + sediment terraces).
		const bool  bLarge = (Kind == EHeroKind::MossyBoulderA);
		FPCGRockDesc Desc{};
		Desc.Seed            = bLarge ? 311u : 313u;
		Desc.Radius          = bLarge ? 1.35f : 0.95f;
		Desc.HeightScale     = bLarge ? 0.82f : 0.95f;
		Desc.Subdivisions    = 2;
		Desc.NoiseAmplitude  = 0.26f;
		Desc.NoiseFrequency  = 2.6f;
		Desc.NoiseOctaves    = 4;
		Desc.FacetStrength   = 0.42f;
		Desc.FacetPlanes     = 12;
		Desc.TerraceSteps    = 5;
		Desc.TerraceStrength = 0.48f;
		Desc.bFloatingIsland = false;
		return Geom.MakeRock(Desc);
	}
	case EHeroKind::WaystonePillar:
	{
		// A chamfered standing stone: pivoted on the bottom face, so a layout is `ground height` plus a
		// scale and nothing else.
		return Geom.MakeBeveledBox(0.55f, 2.6f, 0.55f, 0.06f, EPCGPivotType::Bottom);
	}
	case EHeroKind::Count:
		break;
	}
	return FPCGMeshData{};
}

// ==================================================================================================
// 5) The ecology: four blue-noise layers + the five-metre road exclusion spline
// ==================================================================================================

/// @brief The road's centreline (world XZ), from the valley mouth up to the shrine plateau.
///
/// It is a CURVE, not a straight line: the pillars stand along it and the scatter engine keeps a
/// `KRoadHalfWidth` metre corridor clear of everything, so the eye is led to the spire by an empty path.
/// The coordinates are the original 512 m world's spline scaled by 2, so the road still runs along the same
/// terrain feature in the enlarged valley.
[[nodiscard]] inline std::vector<FVec2> MakeRoadPoints()
{
	return std::vector<FVec2>{
		FVec2{ -476.0f, -392.0f },
		FVec2{ -300.0f, -252.0f },
		FVec2{ -148.0f, -116.0f },
		FVec2{ -24.0f, 12.0f },
		FVec2{ 44.0f, 124.0f },
		FVec2{ 80.0f, 236.0f },
	};
}

/// @brief The four ecology layers, in process order (the dominant forest first, the understory last).
[[nodiscard]] inline std::array<FPCGBiomeLayerDesc, 4> MakeEcologyLayers()
{
	std::array<FPCGBiomeLayerDesc, 4> Layers{};

	// 1) The ancient canopy forest: the dominant layer that everything else yields to.
	Layers[0].LayerId              = 1;
	Layers[0].AssetArchetypeId     = static_cast<std::uint32_t>(EPCGScatterArchetypeType::Tree);
	Layers[0].MinSpacing           = 11.0f;
	Layers[0].ExclusionRadius      = 4.5f;
	Layers[0].bDominant            = true;
	Layers[0].MinDistanceFromWater = 4.0f;
	Layers[0].MaxSlopeDeg          = 28.0f;
	Layers[0].MinScale             = 0.82f;
	Layers[0].MaxScale             = 1.28f;
	Layers[0].SinkIntoGround       = 0.30f;
	Layers[0].EdgeMargin           = 14.0f;
	Layers[0].MaxInstances         = 112u;
	Layers[0].Seed                 = 3u;

	// 2) The lake-shore mossy boulders: wet, near the waterline, half sunk into the sand.
	Layers[1].LayerId              = 2;
	Layers[1].AssetArchetypeId     = static_cast<std::uint32_t>(EPCGScatterArchetypeType::Rock);
	Layers[1].MinSpacing           = 7.0f;
	Layers[1].ExclusionRadius      = 1.8f;
	Layers[1].MinDistanceFromWater = 0.4f;
	Layers[1].MaxDistanceFromWater = 13.0f;
	Layers[1].MaxSlopeDeg          = 42.0f;
	Layers[1].AlignToNormalFactor  = 0.55f;
	Layers[1].SinkIntoGround       = 0.38f;
	Layers[1].MinScale             = 0.30f;
	Layers[1].MaxScale             = 0.68f;
	Layers[1].EdgeMargin           = 6.0f;
	Layers[1].MaxInstances         = 120u;
	Layers[1].Seed                 = 5u;

	// 3) The ridge rocks: high, steep and snow-dusted, on the far walls of the valley.
	Layers[2].LayerId              = 3;
	Layers[2].AssetArchetypeId     = static_cast<std::uint32_t>(EPCGScatterArchetypeType::Rock);
	Layers[2].MinSpacing           = 13.0f;
	Layers[2].ExclusionRadius      = 2.2f;
	Layers[2].MinSlopeDeg          = 22.0f;
	// 62 -> 92: the 1024 m world doubles the relief (see `KHeightScale`), so "high on the ridge" moves up
	// with the field. Keeping the old number would have put the ridge rocks on the meadow.
	Layers[2].MinHeight            = 92.0f;
	Layers[2].MinDistanceFromWater = 22.0f;
	Layers[2].AlignToNormalFactor  = 0.65f;
	Layers[2].SinkIntoGround       = 0.45f;
	Layers[2].MinScale             = 0.55f;
	Layers[2].MaxScale             = 1.15f;
	Layers[2].EdgeMargin           = 10.0f;
	Layers[2].MaxInstances         = 120u;
	Layers[2].Seed                 = 7u;

	// 4) The understory: shrubs and pebbles that MAY grow under the canopy (the boost is what makes the
	//    forest floor lusher than the open meadow, instead of evenly sparse).
	Layers[3].LayerId              = 4;
	Layers[3].AssetArchetypeId     = static_cast<std::uint32_t>(EPCGScatterArchetypeType::Rock);
	Layers[3].MinSpacing           = 4.5f;
	Layers[3].UnderstoryBoost      = 1.6f;
	Layers[3].Density              = 0.78f;
	Layers[3].MinDistanceFromWater = 1.2f;
	Layers[3].MaxSlopeDeg          = 36.0f;
	Layers[3].SinkIntoGround       = 0.14f;
	Layers[3].MinScale             = 0.10f;
	Layers[3].MaxScale             = 0.26f;
	Layers[3].EdgeMargin           = 6.0f;
	Layers[3].MaxInstances         = 260u;
	Layers[3].Seed                 = 11u;

	return Layers;
}

/// @brief One waystone's position along the road (`T` in 0..1, which side, scale).
struct FWaystoneSpot
{
	float T     = 0.0f;
	float Side  = 1.0f;
	float Scale = 1.0f;
};

/// @brief Twelve guide stones, hand-placed along the road's parametric length.
inline constexpr std::array<FWaystoneSpot, 12> KWaystones{ {
	{ 0.06f, 1.0f, 1.05f }, { 0.06f, -1.0f, 0.95f },
	{ 0.18f, 1.0f, 0.88f }, { 0.18f, -1.0f, 1.02f },
	{ 0.30f, 1.0f, 1.10f }, { 0.30f, -1.0f, 0.90f },
	{ 0.42f, 1.0f, 0.94f }, { 0.42f, -1.0f, 1.06f },
	{ 0.54f, 1.0f, 1.00f }, { 0.54f, -1.0f, 0.92f },
	{ 0.66f, 1.0f, 1.08f }, { 0.66f, -1.0f, 1.00f },
} };

// ==================================================================================================
// 6) The three time-of-day presets
// ==================================================================================================

/// @brief Everything one time of day changes: the physical sky, the analytic fog, the sky dome the
///        reflection cube is baked from, and the fantasy colour grade.
struct FTimeRecipe
{
	/// @brief Lower-case wire name (`"golden"`).
	std::string_view Name;

	// -- The sun ----------------------------------------------------------------------------------
	/// @brief Unit vector TOWARDS the sun (the elevation is the art direction).
	FVec3 SunDirection{ 0.0f, 1.0f, 0.0f };
	/// @brief HDR illuminance arriving at the top of the atmosphere.
	FVec3 SunIlluminance{ 18.0f, 15.5f, 12.5f };
	/// @brief Radiance multiplier of the direct term in the water / grass / cloud shaders.
	float SunIntensity = 4.0f;
	/// @brief Multiplier on the sky / ground ambient the effect shaders receive.
	float SkyAmbientGain = 1.0f;

	// -- The physical sky (`Atmosphere`) ----------------------------------------------------------
	/// @brief Mie scattering / extinction multiplier (a hazy dawn vs a crisp noon).
	float MieScale = 1.0f;
	/// @brief Ozone absorption scale (the teal-zenith / warm-horizon twilight split).
	float OzoneScale = 1.0f;
	/// @brief Diffuse ground albedo the multiple-scattering estimate bounces.
	FVec3 GroundAlbedo{ 0.18f, 0.24f, 0.16f };
	/// @brief Camera altitude above the ground (`km`) the LUTs are baked for.
	float CameraAltitudeKm = 0.2f;

	// -- The analytic height fog / aerial perspective ---------------------------------------------
	//
	// A CLEAN FAR-FIELD AIR PERSPECTIVE, not a sheet of milk. The medium is composited exactly once now (the
	// Froxel volume owns the near/mid field and the analytic integral only runs past its far plane), so the
	// density is what a 3A exterior actually uses -- 3.2e-4 / m at the waterline, i.e. 10 % extinction over
	// 330 m -- and the START DISTANCE (see `MakeHeightFog`) keeps the first 90 m of air perfectly clear, so
	// nothing fogs the lens, the near grass or the hero landmark.
	float FogBaseDensity { 0.00022f };
	float FogHeightFalloff{ 0.030f };
	FVec3 FogInscattering { 0.34f, 0.38f, 0.46f };
	FVec3 FogDirectional  { 1.35f, 0.95f, 0.55f };
	float FogDirectionalExponent = 8.0f;

	// -- The sky dome the reflection cube + the L2 SH are baked from (`SurfaceCache`) --------------
	FVec3 SkyZenith { 0.16f, 0.30f, 0.62f };
	FVec3 SkyHorizon{ 1.10f, 0.72f, 0.42f };
	FVec3 SkyGround { 0.22f, 0.20f, 0.16f };
	FVec3 SunDiskColor{ 1.00f, 0.72f, 0.38f };
	float SunDiskIntensity = 14.0f;
	float SunDiskSharpness = 32.0f;

	// -- The fantasy grade (`PostProcess`) --------------------------------------------------------
	float Saturation = 1.32f;
	float Contrast   = 1.20f;
	FVec3 Lift{ 0.010f, 0.004f, -0.004f };
	FVec3 Gain{ 1.06f, 1.01f, 0.94f };
	float WhiteBalanceKelvin = 5900.0f;
	float ExposureCompensation = 1.0f;
};

/// @brief Unit direction from three components (a function, so a table row can hold a normalised value).
[[nodiscard]] inline FVec3 MakeDirection(float X, float Y, float Z) noexcept
{
	const FVec3 Raw{ X, Y, Z };
	return Raw.Normalized();
}

/// @brief The three presets, in the `golden -> noon -> twilight` order the `T` key cycles.
///
/// A function-local static (not a namespace-scope `constexpr`) on purpose: `FVec3::Normalized` is a
/// run-time routine, so the table is built once on first use and never re-derived per frame.
[[nodiscard]] inline const std::array<FTimeRecipe, KFantasyTimePresetCount>& GetTimeRecipes()
{
	static const std::array<FTimeRecipe, KFantasyTimePresetCount> Recipes{ {
	// ==== Golden: the fantasy dawn, a 16-degree sun, a CLEAR pale horizon and an ozone-blue zenith ======
	// Deliberately free of the "muddy yellow" trap: the white balance is pulled back to 6300 K, the lift is
	// zero and the fog is thin, so the morning reads as a clean transparent sunrise instead of a sepia wash.
	{
		"golden",
		MakeDirection(-0.352f, 0.276f, 0.895f), // ~16 deg elevation, 65 deg off the vista axis
		FVec3{ 96.0f, 88.0f, 74.0f },
		4.4f, 1.05f,
		0.40f, 1.00f, FVec3{ 0.16f, 0.24f, 0.15f }, 0.24f,
		0.00018f, 0.030f, FVec3{ 0.300f, 0.360f, 0.460f }, FVec3{ 1.10f, 0.92f, 0.72f }, 9.0f,
		FVec3{ 0.090f, 0.185f, 0.400f }, FVec3{ 0.620f, 0.560f, 0.460f }, FVec3{ 0.120f, 0.112f, 0.096f },
		FVec3{ 1.00f, 0.88f, 0.70f }, 14.0f, 60.0f,
		1.10f, 1.04f, FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.03f, 1.01f, 0.99f }, 6300.0f, 1.00f,
	},
	// ==== Noon (THE DEFAULT): a 52-degree sun, a clean white beam, a neutral 6500 K grade ==============
	// The opening look of the world: 56 lux of un-tinted sunlight ({56, 55.5, 54} is white to within 4 %),
	// a strict D65 white balance and a neutral gain, so the frame reads as a clear high-noon day with a deep
	// blue sky, a crisp emerald meadow and only a light blue aerial perspective (3.2e-4 / m, 90 m of clear
	// air in front of the lens -- the "透明白膜" was the DOUBLE composite plus the 1.2e-3 density, not the sun).
	{
		"noon",
		MakeDirection(-0.370f, 0.788f, 0.492f), // ~52 deg elevation: modelling light, no dusk warmth
		FVec3{ 56.0f, 55.5f, 54.0f },
		5.4f, 1.10f,
		0.42f, 1.00f, FVec3{ 0.20f, 0.26f, 0.16f }, 0.24f,
		0.00022f, 0.030f, FVec3{ 0.520f, 0.640f, 0.800f }, FVec3{ 1.02f, 1.01f, 0.99f }, 20.0f,
		FVec3{ 0.070f, 0.215f, 0.560f }, FVec3{ 0.560f, 0.690f, 0.830f }, FVec3{ 0.150f, 0.160f, 0.150f },
		FVec3{ 1.00f, 0.99f, 0.96f }, 10.0f, 140.0f,
		1.10f, 1.06f, FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.0f, 1.0f, 1.0f }, 6500.0f, 1.00f,
	},
	// ==== Twilight: a 5-degree sun, a pink-violet horizon and a cyan zenith ========================
	{
		"twilight",
		MakeDirection(-0.455f, 0.092f, 0.886f),
		FVec3{ 24.0f, 14.5f, 10.5f },
		3.2f, 0.86f,
		0.90f, 1.20f, FVec3{ 0.14f, 0.18f, 0.20f }, 0.22f,
		0.00110f, 0.036f, FVec3{ 0.26f, 0.22f, 0.40f }, FVec3{ 1.32f, 0.56f, 0.66f }, 5.0f,
		FVec3{ 0.072f, 0.118f, 0.300f }, FVec3{ 0.480f, 0.250f, 0.330f }, FVec3{ 0.090f, 0.080f, 0.110f },
		FVec3{ 1.00f, 0.44f, 0.34f }, 16.0f, 22.0f,
		1.20f, 1.08f, FVec3{ 0.004f, 0.000f, 0.016f }, FVec3{ 1.09f, 0.95f, 1.03f }, 7300.0f, 1.15f,
	},
	} };
	return Recipes;
}

// ==================================================================================================
// 7) The four camera key frames
// ==================================================================================================

/// @brief One composed key frame (world metres; the module clamps `Position.Y` above the terrain).
struct FCameraRecipe
{
	FVec3 Position{};
	FVec3 Target{};
	float FovYDegrees = 58.0f;
};

/// @brief The four key frames, indexed by `EFantasyCameraPreset`.
///
/// `vista` is the cover shot: the spire and the archway framed against the lake and the island group,
/// with the sun low and in frame so the water carries its glitter path. `lake` drops to the grass at the
/// waterline, `arch` frames the road through the gothic opening, and `sky` lifts the camera above the
/// island group so the cloud deck becomes the horizon.
inline constexpr std::array<FCameraRecipe, KFantasyCameraPresetCount> KCameras{ {
	// vista: the establishing shot from the north shore: the lake in the middle ground, the shrine and
	// the gothic archway on the far bank, the island group above them.
	{ FVec3{ -240.0f, 124.0f, -300.0f }, FVec3{ 60.0f, 48.0f, 144.0f }, 60.0f },
	// lake: eye height above the northern shore, looking along the water at the spire.
	{ FVec3{ -192.0f, 48.0f, -332.0f }, FVec3{ 68.0f, 44.0f, 120.0f }, 64.0f },
	// arch: through the gothic opening, up the road to the shrine plateau.
	{ FVec3{ -60.0f, 44.0f, -36.0f }, FVec3{ 68.0f, 52.0f, 160.0f }, 66.0f },
	// sky: high above the valley mouth, the island group and the cloud deck in one frame.
	{ FVec3{ -280.0f, 480.0f, -400.0f }, FVec3{ 52.0f, 40.0f, 120.0f }, 62.0f },
} };

// ==================================================================================================
// 8) The derived surfaces: sun direction, sky dome, fog, atmosphere and post parameters
// ==================================================================================================

/// @brief The `Atmosphere` parameter block of one time preset (the physical half of the sky).
[[nodiscard]] inline FAtmosphereParams MakeAtmosphereParams(const FTimeRecipe& Recipe)
{
	FAtmosphereParams Params{};
	Params.CameraAltitudeKm    = Recipe.CameraAltitudeKm;
	Params.SunDirection        = Recipe.SunDirection;
	Params.SunIlluminance      = Recipe.SunIlluminance;
	Params.GroundAlbedo        = Recipe.GroundAlbedo;
	Params.MieScattering       = 3.996e-3f * Recipe.MieScale;
	Params.MieExtinction       = 4.40e-3f * Recipe.MieScale;
	Params.OzoneAbsorption     = FVec3{ 0.650e-3f, 1.881e-3f, 0.085e-3f } * Recipe.OzoneScale;
	Params.MieAnisotropyG      = 0.80f;
	Params.SunAngularRadiusRad = 0.00935f;
	return Params;
}

/// @brief The `Atmosphere` height-fog block of one time preset.
///
/// `StartDistance = 90 m` is the second half of the "no white film in front of the lens" fix: the medium
/// starts 90 m from the eye, so the near grass, the water in the foreground and the hero landmark are
/// rendered through perfectly clear air, and only the far valley gets the pale-blue perspective that
/// makes it read as depth. `MaxOpacity = 0.55` caps what the far field may ever hide.
[[nodiscard]] inline FHeightFogParams MakeHeightFog(const FTimeRecipe& Recipe, float WaterLevel)
{
	FHeightFogParams Fog{};
	Fog.BaseDensity                     = Recipe.FogBaseDensity;
	Fog.HeightFalloff                   = Recipe.FogHeightFalloff;
	Fog.ReferenceHeight                 = WaterLevel;
	Fog.StartDistance                   = 90.0f;
	Fog.MaxOpacity                      = 0.55f;
	Fog.InscatteringColor               = Recipe.FogInscattering;
	Fog.DirectionalInscatteringColor    = Recipe.FogDirectional;
	Fog.DirectionalInscatteringExponent = Recipe.FogDirectionalExponent;
	Fog.SunDirection                    = Recipe.SunDirection;
	return Fog;
}

/// @brief The analytic sky dome the `SurfaceCache` reflection cube + L2 SH are baked from.
[[nodiscard]] inline FSkyDomeParams MakeSkyDome(const FTimeRecipe& Recipe, float SunDiskGain)
{
	FSkyDomeParams Dome{};
	Dome.ZenithColor      = Recipe.SkyZenith;
	Dome.HorizonColor     = Recipe.SkyHorizon;
	Dome.GroundColor      = Recipe.SkyGround;
	Dome.SunDirection     = Recipe.SunDirection;
	Dome.SunDiskColor     = Recipe.SunDiskColor;
	Dome.SunDiskIntensity = Recipe.SunDiskIntensity * SunDiskGain;
	Dome.SunDiskSharpness = Recipe.SunDiskSharpness;
	return Dome;
}

/// @brief The post-process parameter block of one time preset (bloom / auto exposure / AgX / grade).
[[nodiscard]] inline FPostProcessParams MakePostParams(const FTimeRecipe& Recipe, ERHIFeatureLevel Level)
{
	FPostProcessParams Params{};

	// Bloom: the 5-level Jimenez pyramid. The petals and the sun disc are the HDR sources, so the
	// threshold sits just above display white and the weight stays subtle.
	// A HIGH threshold (1.6) and a TINY weight (0.04): bloom is the OTHER half of the white film. A 1.1
	// threshold with a 0.075 weight smears every lit meadow pixel into its neighbour, which lifts the blacks
	// and kills the contrast the tone mapper just produced. Only genuinely over-white pixels (the sun disc,
	// a specular glint on the lake) are allowed to bloom now.
	Params.bEnableBloom   = true;
	Params.BloomThreshold = 1.6f;
	Params.BloomKnee      = 0.55f;
	Params.BloomIntensity = 0.04f;
	Params.BloomRadius    = 1.0f;

	// Auto exposure: a 64-bin log histogram, a 10 % low cut and a 95 % high cut, with asymmetric
	// adaptation so walking into the forest recovers faster than walking out of it.
	//
	// `KeyValue = 0.18` is the 18 % mid-grey the tone curve is designed around. The previous 0.105 exposed
	// the WHOLE frame for the shadows, which is a second, independent source of the "washed out" look: the
	// meter opened up ~0.8 EV and the sky went grey to keep the shadows visible.
	Params.bAutoExposure        = true;
	Params.KeyValue             = 0.18f;
	Params.LowPercent           = 0.10f;
	Params.HighPercent          = 0.95f;
	Params.MinLogLuminance      = -12.0f;
	Params.MaxLogLuminance      = 16.0f;
	Params.AdaptSpeedUp         = 2.4f;
	Params.AdaptSpeedDown       = 1.5f;
	Params.ExposureCompensation = Recipe.ExposureCompensation;

	// AgX: the fantasy default (a filmic shoulder that keeps the gold highlights from clipping to white).
	Params.ToneMapper = EToneMapperType::AgX;
	Params.WhitePoint = 4.0f;

	// The fantasy grade: cool shadows / warm highlights through lift + gain, plus white balance.
	Params.Contrast           = Recipe.Contrast;
	Params.Saturation         = Recipe.Saturation;
	Params.WhiteBalanceKelvin = Recipe.WhiteBalanceKelvin;
	Params.WhiteBalanceTint   = (Level == ERHIFeatureLevel::Mobile) ? 0.0f : 0.02f;
	Params.Lift               = Recipe.Lift;
	Params.Gamma              = FVec3{ 1.0f, 1.0f, 1.0f };
	Params.Gain               = Recipe.Gain;
	// A 4 % vignette is the cinematic hint of a lens, not a grey ring drawn over the frame (16 % was the
	// latter, and it is the third contributor to "there is a film over the picture").
	Params.VignetteIntensity  = 0.04f;
	Params.VignetteStart      = 0.68f;

	// Finishing: IGN dither (anti-banding on the sky gradient) + FXAA 3.11 quality.
	Params.DitherStrength       = 1.0f;
	Params.bEnableFxaa          = true;
	Params.FxaaSubpixel         = 0.75f;
	Params.FxaaEdgeThreshold    = 0.166f;
	Params.FxaaEdgeThresholdMin = 0.0833f;

	// The art-direction ablation switches (`MAHO_FX_NEUTRAL_GRADE=1`, `MAHO_FX_EV=<float>`,
	// `MAHO_FX_TONEMAP=aces|reinhard`): a capture that looks washed must be bisectable between "the world
	// is over-lit" and "the grade did it".
	const char* NeutralGrade = DebugEnv("MAHO_FX_NEUTRAL_GRADE");
	if (NeutralGrade != nullptr && NeutralGrade[0] != '\0' && NeutralGrade[0] != '0')
	{
		Params.Saturation         = 1.0f;
		Params.Contrast           = 1.0f;
		Params.WhiteBalanceKelvin = 6500.0f;
		Params.WhiteBalanceTint   = 0.0f;
		Params.Lift               = FVec3{ 0.0f, 0.0f, 0.0f };
		Params.Gain               = FVec3{ 1.0f, 1.0f, 1.0f };
		Params.VignetteIntensity  = 0.0f;
		Params.bEnableBloom       = false;
	}
	if (const char* Ev = DebugEnv("MAHO_FX_EV"); Ev != nullptr && Ev[0] != '\0')
	{
		Params.bAutoExposure = false;
		Params.ManualEV100   = std::strtof(Ev, nullptr);
	}
	if (const char* Tonemap = DebugEnv("MAHO_FX_TONEMAP"); Tonemap != nullptr && Tonemap[0] != '\0')
	{
		const std::string_view Name(Tonemap);
		if (Name == "aces")
		{
			Params.ToneMapper = EToneMapperType::ACESFitted;
		}
		else if (Name == "reinhard")
		{
			Params.ToneMapper = EToneMapperType::ReinhardExtended;
		}
	}
	return Params;
}

/// @brief The cloud layer one tier can afford (a 64^3 / 32^3 native noise deck, marched per pixel).
struct FCloudBudget
{
	float LayerBottomY = 1500.0f;
	float LayerTopY    = 2700.0f;
	std::uint32_t StepCount = 48u;
	std::uint32_t LightSteps = 6u;
	float MaxMarchDistance  = 20000.0f;
	bool  bTemporal         = true;
	/// @brief Weather-map coverage bias: negative thins the deck out (a fantasy dawn, not an overcast).
	float CoverageBias = -0.55f;
	/// @brief Extinction per metre at full density (a thin, luminous deck).
	float DensityScale = 0.008f;
	/// @brief Radiance multiplier applied before the composite.
	float Exposure     = 1.30f;
};

[[nodiscard]] inline FCloudBudget MakeCloudBudget(ERHIFeatureLevel Level)
{
	FCloudBudget Budget{};
	switch (Level)
	{
	case ERHIFeatureLevel::Mobile:
		Budget.StepCount        = 24u;
		Budget.LightSteps       = 3u;
		Budget.bTemporal        = false;
		Budget.MaxMarchDistance = 12000.0f;
		break;
	case ERHIFeatureLevel::Desktop:
		Budget.StepCount  = 40u;
		Budget.LightSteps = 4u;
		break;
	case ERHIFeatureLevel::HighEnd:
	default:
		break;
	}
	return Budget;
}

/// @brief The grass budget one tier can afford.
[[nodiscard]] inline std::uint32_t MakeFoliageBladeBudget(ERHIFeatureLevel Level)
{
	switch (Level)
	{
	case ERHIFeatureLevel::Mobile:
		return 32768u;
	case ERHIFeatureLevel::Desktop:
		return 98304u;
	case ERHIFeatureLevel::HighEnd:
	default:
		return 196608u;
	}
}

} // namespace Maho::Fantasy
