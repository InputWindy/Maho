/// @file
/// @brief Pure interface for the ECOLOGY SCATTER + OFFLINE PCG ASSET BAKERY mechanism
///        (`IPCGScatterService`): a deterministic Bridson blue-noise scatter engine over a caller-supplied
///        height field, and the `FScatterSourceMesh -> NanoMesh Cluster-LOD DAG + MeshSDF -> .masset`
///        production pipeline.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO RHI / ZERO Render / ZERO WorldFX / ZERO GPUDriven / ZERO VirtualTexture.** The header
///     includes `Math`, the two pure value headers (`NanoMesh/INanoMesh.h`, `VoxelSDF/IVoxelSDF.h`) and
///     the `.masset` container header -- nothing else. There is no texture
///     handle, no pipeline, no command list and no Vulkan type anywhere in the ABI, so `PCGScatter.dll`
///     installs in a CLI / cooker / server process and its PE import table stays
///     `MahoCore.dll + CRT + KERNEL32.dll`.
///   - **ZERO terrain coupling.** `FPCGScatterSurfaceView` is a plain height grid: any producer (the
///     `Terrain` plugin's CDLOD height field, a cooked `.raw`, an imported DEM, a test fixture) fills the
///     same value, and the scatter engine never learns where it came from.
///   - **ZERO app assumption.** The header never mentions an entity, a level, a scene or a game mode. It
///     speaks about surfaces, layers and instances; the game decides what an archetype id means.
///   - **Deterministic by construction.** Every random decision comes from a SplitMix64 stream seeded by
///     `FPCGBiomeLayerDesc::Seed`, and the output is emitted in a total order (`LayerId`, then `Z`, then
///     `X`, then `SeedHash`), so the same input always yields a byte-identical instance array -- on any
///     machine, in any process, on any run.
///
/// @note The scatter contract (what "zero interpenetration" really means here):
///       - **Same-layer spacing**: for any two instances of ONE layer, `distance >= MinSpacing` exactly.
///         The sampler is Bridson's Poisson-disk algorithm with a `MinSpacing / sqrt(2)` cell grid, whose
///         rejection test is `dist^2 < r^2`, so an accepted sample is never closer than `r` to another.
///       - **Cross-layer suppression**: a candidate of layer `L` is REJECTED when an already accepted
///         instance of a `bDominant` layer `D` that comes BEFORE `L` in the layer array lies inside
///         `D::ExclusionRadius` -- unless `L` declares an `UnderstoryBoost`, which is the one documented
///         exception (a forest floor is supposed to grow inside the canopy). That is what makes "a big
///         tree suppresses the other trees / a boulder keeps the shrubs out" a hard rule instead of a
///         weight, and the order of the layer array is the priority order.
///       - **Understory boost**: a candidate inside a dominant instance's radius is accepted with the
///         probability `min(Density * (1 + UnderstoryBoost), 1)`, which is how a forest floor raises its
///         shrub / mushroom weight without ever breaking a spacing rule.
///       - **Filters are hard**: `[MinHeight, MaxHeight]`, `[MinSlopeDeg, MaxSlopeDeg]` and
///         `[MinDistanceFromWater, MaxDistanceFromWater]` are exact inclusive ranges on the sampled
///         surface, and every exclusion spline rejects anything inside `HalfWidth` of its polyline.
#pragma once

#include <Asset/AssetContainer.h>
#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <NanoMesh/INanoMesh.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The terrain abstraction (a height grid, never a `Terrain` handle)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A borrowed height field: the ONLY thing the scatter engine knows about the ground.
///
/// The grid is `GridWidth * GridHeight` metres, row-major (`Z * GridWidth + X`), and covers the world
/// rectangle `[WorldOriginX, WorldOriginX + WorldSizeX] x [WorldOriginZ, WorldOriginZ + WorldSizeZ]`.
/// Texel `(x, z)` is the surface height AT ITS CENTRE, i.e. `WorldOriginX + (x + 0.5) * WorldSizeX /
/// GridWidth`, which is the same bilinear convention the `Terrain` shader samples with.
///
/// `WaterLevel` is the world `Y` of the water plane; the "distance from water" filter is
/// `SampleHeight - WaterLevel` (positive above the surface, negative under it), so a reed layer is
/// `[0.05, 1.2]` and a river-bed gravel layer is `[-3, -0.05]` with the same field.
struct FPCGScatterSurfaceView
{
	/// @brief World X of the grid's first texel centre minus half a texel (`origin` of the rectangle).
	float WorldOriginX = 0.0f;

	/// @brief World Z of the grid's rectangle origin.
	float WorldOriginZ = 0.0f;

	/// @brief World extent along X, in metres.
	float WorldSizeX = 0.0f;

	/// @brief World extent along Z, in metres.
	float WorldSizeZ = 0.0f;

	/// @brief Texels along X (`>= 2`).
	std::uint32_t GridWidth = 0;

	/// @brief Texels along Z (`>= 2`).
	std::uint32_t GridHeight = 0;

	/// @brief `GridWidth * GridHeight` heights, row-major (`Z * GridWidth + X`).
	std::span<const float> Heights{};

	/// @brief World `Y` of the water plane (the reference of the water-distance filter).
	float WaterLevel = 0.0f;

	/// @brief `true` when the grid is consistent (positive extents, `>= 2` texels, exact sample count).
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (!(WorldSizeX > 0.0f) || !(WorldSizeZ > 0.0f) || GridWidth < 2u || GridHeight < 2u)
		{
			return false;
		}
		return Heights.size() == static_cast<std::size_t>(GridWidth) * GridHeight;
	}
};

/// @brief A path / river / plaza centreline that NOTHING may grow inside.
///
/// The polyline is a list of world `XZ` points (at least two for a real segment); `HalfWidth` is the
/// exclusion radius around it, in metres. A stone road, a river bed and a village square are all the same
/// value: the scatter engine rejects any candidate whose `XZ` distance to the polyline is `<= HalfWidth`.
struct FPCGExclusionSpline
{
	/// @brief World `XZ` points of the centreline (2+ for a segment; a single point is a disc).
	std::vector<FVec2> Points;

	/// @brief Exclusion radius around the polyline, in metres (`0` disables the spline).
	float HalfWidth = 0.0f;

	/// @brief Diagnostic label (`"VillageRoad"`); never a lookup key.
	std::string DebugName;
};

/// @brief What the surface answers at one world position (the inputs every filter grades).
struct FPCGScatterSurfaceSample
{
	/// @brief Bilinear surface height at the sample, in metres.
	float Height = 0.0f;

	/// @brief Unit surface normal from the central differences.
	FVec3 Normal{ 0.0f, 1.0f, 0.0f };

	/// @brief Slope in degrees (`0` == flat, `90` == a vertical wall).
	float SlopeDegrees = 0.0f;

	/// @brief `Height - WaterLevel` in metres (negative under water).
	float DistanceFromWater = 0.0f;

	/// @brief `true` when the sample is inside the grid rectangle (edge queries still answer a value).
	bool bInsideWorld = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The ecology rules
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Which of the four offline-baked fantasy assets a layer instantiates.
///
/// The ordinals are FROZEN because they are written into `FPCGScatterInstance::ArchetypeId` and travel
/// into a cooked layout file. `AssetArchetypeId` selects the mesh a producer supplies for the bake; the
/// scatter plugin itself only carries the id.
enum class EPCGScatterArchetypeType : std::uint8_t
{
	Tree          = 0, ///< The ancient tree / conifer / cherry.
	Rock          = 1, ///< The boulder, the cliff block, the floating island.
	FantasyArch   = 2, ///< The ruin portal / bridge arch.
	FantasyTower  = 3, ///< The spire / mill / castle lookout.
};

/// @brief One ecology layer: what to place, how densely, where it may go and how it is transformed.
///
/// The filter fields are INCLUSIVE ranges and are compared against `FPCGScatterSurfaceSample`, so a layer
/// that only wants a cliff is `[35, 90]` on slope and a layer that only wants a river bank is
/// `[0.05, 1.5]` on the water distance.
struct FPCGBiomeLayerDesc
{
	/// @brief Stable id written into every instance of this layer (also the output sort key).
	std::uint32_t LayerId = 0;

	/// @brief Which baked archetype this layer instances (see `EPCGScatterArchetypeType`).
	std::uint32_t AssetArchetypeId = 0;

	/// @brief Minimum centre distance between two instances of THIS layer, in metres (`>= 0`).
	float MinSpacing = 4.0f;

	/// @brief Radius inside which an instance of this layer suppresses EVERY other layer (`0` = never).
	float ExclusionRadius = 0.0f;

	/// @brief `true` when this layer suppresses the others (big trees / boulders), `false` when it is
	///        suppressed (shrubs, flowers, mushrooms). Process dominant layers first.
	bool bDominant = false;

	/// @brief Acceptance-probability multiplier for a candidate inside a dominant instance's radius.
	///
	/// `0` == no boost (the layer is suppressed exactly like everything else), `1` == doubled weight,
	/// `3` == quadrupled. The probability is `min(Density * (1 + UnderstoryBoost), 1)`, so it can only
	/// ever raise a candidate's chance -- a spacing rule is never weakened by it.
	float UnderstoryBoost = 0.0f;

	/// @brief Base acceptance probability of a candidate that passes every filter (`1` == accept all).
	float Density = 1.0f;

	/// @brief Inclusive surface-height range, in metres.
	float MinHeight = -1.0e9f;
	float MaxHeight = 1.0e9f;

	/// @brief Inclusive slope range, in degrees.
	float MinSlopeDeg = 0.0f;
	float MaxSlopeDeg = 90.0f;

	/// @brief Inclusive distance-from-water range, in metres (negative == under the water plane).
	float MinDistanceFromWater = -1.0e9f;
	float MaxDistanceFromWater = 1.0e9f;

	/// @brief Uniform scale range (`MinScale == MaxScale` disables the per-instance variation).
	float MinScale = 1.0f;
	float MaxScale = 1.0f;

	/// @brief How far the instance's up axis follows the surface normal.
	///
	/// `0` == perfectly vertical (a tree trunk), `0.8` == mostly following the slope (a boulder bedded
	/// into a hillside), `1` == exactly the surface normal. The blend is a slerp of `+Y` towards `Normal`.
	float AlignToNormalFactor = 0.0f;

	/// @brief How far the instance is pushed INTO the ground along `-Y`, in metres (never a floating prop).
	float SinkIntoGround = 0.0f;

	/// @brief Keeps every instance at least this far from the surface rectangle's border, in metres.
	float EdgeMargin = 0.0f;

	/// @brief Hard cap on the instances of this layer (`0` == no instances at all).
	std::uint32_t MaxInstances = 4096;

	/// @brief Deterministic seed of this layer's random stream (spacing, scale, yaw, probability).
	std::uint32_t Seed = 1;
};

/// @brief The whole scatter job: one surface, N layers and the exclusion paths.
struct FPCGScatterWorldDesc
{
	/// @brief The ground (see `FPCGScatterSurfaceView`).
	FPCGScatterSurfaceView Surface{};

	/// @brief The ecology layers, in PROCESS order (dominant layers first).
	std::vector<FPCGBiomeLayerDesc> Layers;

	/// @brief Roads / rivers / plazas nothing may grow inside.
	std::vector<FPCGExclusionSpline> ExclusionSplines;

	/// @brief Radius of the central difference the slope normal is taken with, in metres (`0.5` default).
	float SlopeSampleRadius = 0.5f;
};

/// @brief One placed instance: transform, identity and the sample it was accepted against.
struct FPCGScatterInstance
{
	/// @brief World position of the instance origin (already `SinkIntoGround`-adjusted).
	FVec3 Position{};

	/// @brief `Rz * Ry * Rx` Euler rotation in RADIANS (the `FMat4::MakeTRS` convention).
	FVec3 RotationEuler{};

	/// @brief Uniform scale applied on every axis.
	FVec3 Scale{ 1.0f, 1.0f, 1.0f };

	/// @brief `T * R * S`: exactly `FMat4::MakeTRS(Position, RotationEuler, Scale)`.
	FMat4 ModelMatrix{};

	/// @brief The layer that produced this instance.
	std::uint32_t LayerId = 0;

	/// @brief The archetype (see `EPCGScatterArchetypeType`).
	std::uint32_t ArchetypeId = 0;

	/// @brief Deterministic per-instance hash (usable as a per-prop shader seed).
	std::uint32_t SeedHash = 0;

	/// @brief The surface height BEFORE `SinkIntoGround` was applied (metres).
	float GroundHeight = 0.0f;

	/// @brief The surface slope at the accepted position, in degrees.
	float GroundSlopeDeg = 0.0f;
};

/// @brief How many interpenetration / filter violations one scatter run produced.
///
/// The service reports them instead of hiding them: every field must be `0` for a legal layout, and a
/// regression asserts exactly that. `UntestedPairs` is the number of same-layer pairs the audit visited,
/// so "0 violations" can never be the trivial answer of an empty audit.
struct FPCGScatterAudit
{
	/// @brief Same-layer pairs closer than their layer's `MinSpacing`.
	std::uint64_t SpacingViolations = 0;

	/// @brief Pairs where a dominant layer's `ExclusionRadius` was violated by another layer.
	std::uint64_t ExclusionViolations = 0;

	/// @brief Instances whose `XZ` distance to an exclusion spline is `<= HalfWidth`.
	std::uint64_t SplineViolations = 0;

	/// @brief Instances outside their layer's `[MinHeight, MaxHeight]` range.
	std::uint64_t HeightViolations = 0;

	/// @brief Instances outside their layer's `[MinSlopeDeg, MaxSlopeDeg]` range.
	std::uint64_t SlopeViolations = 0;

	/// @brief Instances outside their layer's water-distance range.
	std::uint64_t WaterViolations = 0;

	/// @brief Same-layer pairs the audit actually examined (`n * (n - 1) / 2` per layer, summed).
	std::uint64_t TestedPairs = 0;

	/// @brief The worst same-layer distance the audit measured (metres; `+inf` when nothing was tested).
	float WorstSpacing = 1.0e30f;

	/// @brief `true` when every violation counter is zero AND at least one pair was tested.
	[[nodiscard]] bool IsClean() const noexcept
	{
		return SpacingViolations == 0u && ExclusionViolations == 0u && SplineViolations == 0u
			&& HeightViolations == 0u && SlopeViolations == 0u && WaterViolations == 0u
			&& TestedPairs > 0u;
	}
};

/// @brief The statistics of one scatter run (the numbers a production report prints).
struct FPCGScatterStats
{
	std::uint64_t CandidateAttempts = 0; ///< Bridson candidates the sampler tried.
	std::uint64_t SpacingRejections  = 0; ///< candidates killed by the same-layer Poisson-disk radius.
	std::uint64_t FilterRejections   = 0; ///< candidates killed by a height / slope / water / edge filter.
	std::uint64_t SplineRejections   = 0; ///< candidates killed by an exclusion spline.
	std::uint64_t ExclusionRejections = 0; ///< candidates killed by a dominant layer's radius.
	std::uint64_t UnderstoryBoosts   = 0; ///< candidates whose weight was raised by an understory layer.
	std::uint64_t DensityRejections  = 0; ///< candidates killed by the (boosted) density probability.
	std::uint64_t AcceptedInstances  = 0; ///< instances written to the output.
	std::uint32_t LayersProcessed    = 0; ///< how many layers the run visited.
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The offline PCG asset bakery (`FScatterSourceMesh -> NanoMesh + MeshSDF -> .masset`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The lightweight, dependency-free mesh INPUT of the bake.
///
/// This is a pure value type the plugin owns, so the bakery can consume ANY mesh producer without
/// linking (or even knowing) a geometry plugin: an external Assimp-imported `FStaticMeshAsset` can be
/// copied in field by field, a procedural generator can fill it, and a unit test can spell one out
/// literally. The required core is `Positions` + `Indices` + `Normals` + `UV0`; `Tangents` / `Colors` /
/// the skin streams are optional and must be either empty or exactly parallel to `Positions`.
struct FScatterSourceMesh
{
	/// @brief Object-space vertex positions (one per vertex).
	std::vector<FVec3> Positions;

	/// @brief Unit outward vertex normals, parallel to `Positions`.
	std::vector<FVec3> Normals;

	/// @brief Orthogonal unit tangents: `xyz` = tangent, `w` = handedness (`+1` or `-1`).
	std::vector<FVec4> Tangents;

	/// @brief World-scale UV set 0 (`1` unit == `1` metre of surface), parallel to `Positions`.
	std::vector<FVec2> UV0;

	/// @brief Linear RGBA vertex colours (`1, 1, 1, 1` when present but never authored).
	std::vector<FVec4> Colors;

	/// @brief Packed `4 x uint8` bone indices per vertex (low byte = influence 0).
	std::vector<std::uint32_t> BoneIndices;

	/// @brief Four skin weights per vertex, summing to `1` (only when `BoneIndices` is present).
	std::vector<FVec4> BoneWeights;

	/// @brief 32-bit triangle list (three indices per triangle).
	std::vector<std::uint32_t> Indices;

	/// @brief `true` when the required core is self-consistent and every index addresses a vertex.
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (Positions.empty() || Indices.empty() || (Indices.size() % 3u) != 0u)
		{
			return false;
		}
		if (Normals.size() != Positions.size() || UV0.size() != Positions.size())
		{
			return false;
		}
		if (!Tangents.empty() && Tangents.size() != Positions.size())
		{
			return false;
		}
		if (!Colors.empty() && Colors.size() != Positions.size())
		{
			return false;
		}
		if (!BoneWeights.empty() && BoneWeights.size() != Positions.size())
		{
			return false;
		}
		for (const std::uint32_t Index : Indices)
		{
			if (static_cast<std::size_t>(Index) >= Positions.size())
			{
				return false;
			}
		}
		return true;
	}

	/// @brief `true` when a per-vertex RGBA colour stream is present.
	[[nodiscard]] bool HasColors() const noexcept
	{
		return Colors.size() == Positions.size() && !Colors.empty();
	}

	/// @brief `true` when both skin attribute streams are present.
	[[nodiscard]] bool HasSkinning() const noexcept
	{
		return BoneIndices.size() == Positions.size() && BoneWeights.size() == Positions.size()
			&& !BoneIndices.empty();
	}
};

/// @brief One bake job: a procedural mesh, where to write it and the two cook knobs.
///
/// The source mesh is a plain `FScatterSourceMesh` value, so the caller does:
/// @code
/// FPCGBakeRequest Request;
/// Request.SourceMesh       = MyMeshProducer();      // any positions/normals/uv0/indices producer
/// Request.VirtualOutputDir = "/Game/PCG/Fantasy";
/// Request.AssetBaseName    = "AncientTree";
/// FPCGBakeResult Result;
/// Scatter->BakePcgMeshToDisk(Request, Result);
/// @endcode
/// and the runtime then streams `<Base>.nanomesh.masset` page by page into `GPUDriven`
/// (`RegisterStreamingNanoMesh`) and reloads `<Base>.meshsdf.masset` into `VoxelSDF`.
struct FPCGBakeRequest
{
	/// @brief The procedural mesh (positions / normals / UV0 / indices, plus optional tangents + colours).
	FScatterSourceMesh SourceMesh;

	/// @brief Canonical virtual directory (`"/Game/PCG"`), no trailing `/`.
	std::string VirtualOutputDir = "/Game/PCG";

	/// @brief Base name of the two files (`"AncientTree"` -> `AncientTree.nanomesh.masset`, ...).
	std::string AssetBaseName = "PCGAsset";

	/// @brief The Cluster-LOD DAG knobs handed to `INanoMeshService::BuildClusterHierarchy`.
	FNanoMeshBuildOptions NanoOptions{};

	/// @brief Voxels per axis of the baked mesh SDF (clamped to `[8, 256]`).
	std::uint32_t SdfResolution = 24;

	/// @brief AABB expansion of the SDF block, as a fraction of its largest extent.
	float SdfBoundsMargin = 0.25f;

	/// @brief PHYSICAL directory used when no writable VFS mount accepted the file (may be empty).
	///
	/// Empty means "VFS only": a process with no `VFS` (or with a read-only mount table) then fails the
	/// bake instead of silently writing nowhere. A non-empty value is the offline-cooker path.
	std::string PhysicalOutputDir;
};

/// @brief What one bake produced: identities, paths, the DAG shape and the two payload sizes.
struct FPCGBakeResult
{
	/// @brief Deterministic guid of the `.masset` holding the Cluster-LOD DAG.
	FAssetGuid NanoMeshGuid{};

	/// @brief Deterministic guid of the `.masset` holding the 3D mesh SDF.
	FAssetGuid MeshSdfGuid{};

	/// @brief The virtual path the DAG was written to (empty when only the physical path was used).
	std::string NanoMeshVirtualPath;

	/// @brief The virtual path the SDF was written to.
	std::string MeshSdfVirtualPath;

	/// @brief The physical path actually written (empty when the VFS took the file).
	std::string NanoMeshPhysicalPath;
	std::string MeshSdfPhysicalPath;

	std::uint32_t ClusterCount      = 0; ///< clusters of the baked DAG.
	std::uint32_t GroupCount        = 0; ///< simplification groups.
	std::uint32_t LodCount          = 0; ///< LOD levels the DAG really has (>= 1).
	std::uint32_t PageCount         = 0; ///< streaming pages (`Pages[0]` is the Root Page).
	std::uint32_t VertexCount       = 0; ///< vertices of the cooked asset.
	std::uint32_t TriangleCount     = 0; ///< triangles of the cooked index array.
	std::uint64_t NanoMeshBytes     = 0; ///< `.masset` image size, header included.
	std::uint64_t SdfBytes          = 0; ///< `.masset` image size, header included.

	/// @brief `true` when the two files went through `IVirtualFileSystem::WriteFile`.
	bool bWroteThroughVfs = false;

	/// @brief `true` when BOTH assets were encoded and written (the only success value).
	bool bSucceeded = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3b) The declarative PCG node graph (W3.3 / M36): a flat topological-order DAG, zero bytecode VM
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// What this is, and what it deliberately is NOT:
//   - **A DECLARATION, not a program.** A graph is `{Nodes, Edges, Splines}`: plain values a designer, a
//     tool or an Agent writes down. There is no instruction stream, no jump table, no operand stack and
//     no register file anywhere in the ABI -- `ExecuteGraph` walks a node ARRAY in topological order and
//     dispatches on `EPCGNodeType` with an ordinary `switch`. "Zero bytecode VM" is therefore a structural
//     property of this header, not a promise.
//   - **Zero third-party dependency.** The whole engine is `Math` value types, `std::vector` and the
//     standard library. It compiles and runs in a cooker / CLI / server process with no device, no asset
//     hub and no `.lib` beyond `MahoCore.dll` + CRT.
//   - **Deterministic by construction, not by luck.** Every random decision is a split-mix hash of
//     `(node seed, point seed hash)`, every node emits its points in a total order
//     (`X`, then `Z`, then `SeedHash`), and the final result is sorted the same way -- so the same graph
//     over the same surface produces a byte-identical point array, which is exactly what a regression's
//     `memcmp` gate asserts.
//   - **Bounded.** `KPCGGraphMaxNodes` / `KPCGGraphMaxEdges` / `KPCGGraphMaxPointsPerNode` /
//     `KPCGGraphMaxWorkItems` are hard ceilings: a hostile or accidental graph is REFUSED with a typed
//     error, never allowed to run for minutes.
//
// The node vocabulary is the plan's ten, and each one is a data transformation on one point set (two for
// the set operators):
//
//   SurfaceSampler   -> points on a jittered lattice over the surface rectangle
//   SplineSampler    -> points along the exclusion splines (roads / rivers / plazas)
//   DensityFilter    -> keeps a deterministic `Density` fraction
//   SlopeHeightFilter-> keeps points inside the inclusive height / slope / water ranges
//   BoundsModifier   -> keeps points inside an AABB
//   Difference       -> base (port 0) MINUS mask (port 1), by `MergeRadius` in the XZ plane
//   Union            -> base (port 0) PLUS mask (port 1), deduplicated by `MergeRadius`
//   TransformJitter  -> per-point offset / yaw / scale jitter, re-seated on the surface
//   PointPrune       -> minimum-spacing pruning + a hard point cap
//   StaticMeshSpawner-> the terminal node: archetype + sink + normal alignment + the final total order

/// @brief The ten node operations a graph may declare (the ordinals are FROZEN: they travel in `.masset`
///        side-car layouts a tool round-trips).
enum class EPCGNodeType : std::uint8_t
{
	SurfaceSampler    = 0, ///< Samples a jittered lattice across the surface rectangle.
	SplineSampler     = 1, ///< Samples points along the exclusion splines (arc-length stepping).
	DensityFilter     = 2, ///< Deterministic `Density` keep / drop.
	SlopeHeightFilter = 3, ///< Inclusive height / slope / water-distance range filter.
	BoundsModifier    = 4, ///< Inclusive AABB filter.
	Difference        = 5, ///< Base minus mask (set difference by XZ proximity).
	Union             = 6, ///< Base plus mask (set union, deduplicated by XZ proximity).
	TransformJitter   = 7, ///< Per-point position / yaw / scale jitter.
	PointPrune        = 8, ///< Minimum-spacing pruning + point cap.
	StaticMeshSpawner = 9, ///< The terminal node: archetype assignment + the output total order.
};

/// @brief Human-readable name of a node operation (diagnostics / test labels).
[[nodiscard]] constexpr const char* ToString(EPCGNodeType NodeType) noexcept
{
	switch (NodeType)
	{
	case EPCGNodeType::SurfaceSampler:    return "SurfaceSampler";
	case EPCGNodeType::SplineSampler:     return "SplineSampler";
	case EPCGNodeType::DensityFilter:     return "DensityFilter";
	case EPCGNodeType::SlopeHeightFilter: return "SlopeHeightFilter";
	case EPCGNodeType::BoundsModifier:    return "BoundsModifier";
	case EPCGNodeType::Difference:        return "Difference";
	case EPCGNodeType::Union:             return "Union";
	case EPCGNodeType::TransformJitter:   return "TransformJitter";
	case EPCGNodeType::PointPrune:        return "PointPrune";
	case EPCGNodeType::StaticMeshSpawner: return "StaticMeshSpawner";
	}
	return "Unknown";
}

/// @brief How many input ports a node has: `Base` always, `Mask` only for the two set operators.
enum class EPCGGraphPortType : std::uint8_t
{
	Base = 0, ///< The point set the node transforms.
	Mask = 1, ///< The second operand of `Difference` / `Union`.
};

/// @brief Why a graph was refused (a typed answer instead of a silent empty result).
enum class EPCGGraphErrorType : std::uint8_t
{
	None = 0,
	EmptyGraph,          ///< No nodes at all.
	TooManyNodes,        ///< `Nodes.size() > KPCGGraphMaxNodes`.
	TooManyEdges,        ///< `Edges.size() > KPCGGraphMaxEdges`.
	InvalidNodeType,     ///< `NodeType` outside the ten declared operations.
	InvalidEdge,         ///< An out-of-range node index, a self edge or a duplicate `(To, Port)`.
	CyclicGraph,         ///< The topological sort found a cycle (`ErrorNodeId` names a node in it).
	MissingInput,        ///< A consumer node whose `Base` (or `Mask`) port is unconnected.
	InvalidOutputNode,   ///< `OutputNode` names no node of the graph.
	InvalidSurface,      ///< `FPCGScatterSurfaceView::IsValid()` is false.
	PointLimitExceeded,  ///< A node wanted more than `KPCGGraphMaxPointsPerNode` points.
	WorkLimitExceeded,   ///< The run hit `KPCGGraphMaxWorkItems` (a deterministic, reported stop).
};

/// @brief Human-readable name of a graph error (diagnostics / test labels).
[[nodiscard]] constexpr const char* ToString(EPCGGraphErrorType ErrorType) noexcept
{
	switch (ErrorType)
	{
	case EPCGGraphErrorType::None:                return "None";
	case EPCGGraphErrorType::EmptyGraph:          return "EmptyGraph";
	case EPCGGraphErrorType::TooManyNodes:        return "TooManyNodes";
	case EPCGGraphErrorType::TooManyEdges:        return "TooManyEdges";
	case EPCGGraphErrorType::InvalidNodeType:     return "InvalidNodeType";
	case EPCGGraphErrorType::InvalidEdge:         return "InvalidEdge";
	case EPCGGraphErrorType::CyclicGraph:         return "CyclicGraph";
	case EPCGGraphErrorType::MissingInput:        return "MissingInput";
	case EPCGGraphErrorType::InvalidOutputNode:   return "InvalidOutputNode";
	case EPCGGraphErrorType::InvalidSurface:      return "InvalidSurface";
	case EPCGGraphErrorType::PointLimitExceeded:  return "PointLimitExceeded";
	case EPCGGraphErrorType::WorkLimitExceeded:   return "WorkLimitExceeded";
	}
	return "Unknown";
}

/// @brief The "no node" sentinel (`OutputNode` default; also the `-1` of a node index).
inline constexpr std::uint32_t KPCGGraphNoNode = 0xFFFFFFFFu;

/// @brief Hard ceilings that keep a hostile graph from running for minutes.
inline constexpr std::uint32_t KPCGGraphMaxNodes = 64u;
inline constexpr std::uint32_t KPCGGraphMaxEdges = 256u;
inline constexpr std::uint32_t KPCGGraphMaxSplines = 64u;
inline constexpr std::uint32_t KPCGGraphMaxPointsPerNode = 1u << 18; // 262144 points = 12 MiB
inline constexpr std::uint64_t KPCGGraphMaxWorkItems = 8000000ull;

/// @brief One graph node: an operation plus every knob that operation reads.
///
/// One struct for all ten operations (rather than a variant / a `void*` blob) is what keeps the ABI a
/// plain value a tool can serialise field by field, and what lets `ExecuteGraph` dispatch with a `switch`
/// without any dynamic type at all. A field an operation does not read is simply inert; the doc comment of
/// each field says which operations read it.
struct FPCGGraphNodeDesc
{
	/// @brief Which operation this node runs (see `EPCGNodeType`).
	EPCGNodeType NodeType = EPCGNodeType::SurfaceSampler;

	/// @brief Deterministic seed of this node's random stream (jitter, density, transform).
	std::uint32_t Seed = 1;

	// ── Sampling (SurfaceSampler / SplineSampler) ─────────────────────────────────────────────

	/// @brief Lattice / arc-length step, in metres (`>= 0.05` after clamping).
	float Spacing = 4.0f;

	/// @brief Inset from the surface rectangle's border, in metres (`SurfaceSampler` only).
	float EdgeMargin = 0.0f;

	/// @brief Hard cap on the points this node emits (`0` == the graph ceiling, `KPCGGraphMaxPointsPerNode`).
	///
	/// A FILTER should normally leave this at `0`: a cap is a truncation, and a filter that silently cut a
	/// larger input in half would be the worst possible surprise. The samplers and the terminal spawner
	/// are where an explicit cap belongs.
	std::uint32_t MaxPoints = 0u;

	// ── Density (DensityFilter) ───────────────────────────────────────────────────────────────

	/// @brief Keep probability in `[0, 1]` (`1` accepts everything, `0` rejects everything).
	float Density = 1.0f;

	// ── Surface filters (SlopeHeightFilter) ───────────────────────────────────────────────────

	/// @brief Inclusive surface-height range, in metres.
	float MinHeight = -1.0e9f;
	float MaxHeight = 1.0e9f;

	/// @brief Inclusive surface-slope range, in degrees.
	float MinSlopeDeg = 0.0f;
	float MaxSlopeDeg = 180.0f;

	/// @brief Inclusive `Height - WaterLevel` range, in metres.
	float MinDistanceFromWater = -1.0e9f;
	float MaxDistanceFromWater = 1.0e9f;

	// ── Bounds (BoundsModifier) ───────────────────────────────────────────────────────────────

	/// @brief Inclusive world AABB (`BoundsModifier`; also the optional domain of a spawner).
	FVec3 BoundsMin{ -1.0e9f, -1.0e9f, -1.0e9f };
	FVec3 BoundsMax{ 1.0e9f, 1.0e9f, 1.0e9f };

	// ── Transform jitter (TransformJitter) ────────────────────────────────────────────────────

	/// @brief Per-axis offset range, in metres.
	FVec3 JitterMin{ 0.0f, 0.0f, 0.0f };
	FVec3 JitterMax{ 0.0f, 0.0f, 0.0f };

	/// @brief Symmetric yaw jitter range, in DEGREES (`[-Value, +Value]`).
	float YawJitterDegrees = 0.0f;

	/// @brief Multiplicative scale range (the point's existing scale is multiplied by it).
	float ScaleMin = 1.0f;
	float ScaleMax = 1.0f;

	// ── Set operators + pruning ───────────────────────────────────────────────────────────────

	/// @brief XZ proximity that decides "the same point" (`Difference` removal / `Union` dedupe).
	float MergeRadius = 0.5f;

	/// @brief Minimum centre distance `PointPrune` enforces, in metres (`0` == inherit `MergeRadius`).
	float MinSpacing = 0.0f;

	// ── Spline sampling (SplineSampler) ───────────────────────────────────────────────────────

	/// @brief Which spline of `FPCGGraphDesc::Splines` to sample (`bAllSplines` overrides it).
	std::uint32_t SplineIndex = 0;

	/// @brief `true` == sample every spline of the graph; `false` == only `SplineIndex`.
	bool bAllSplines = true;

	// ── Spawner (StaticMeshSpawner) ───────────────────────────────────────────────────────────

	/// @brief The archetype id every emitted point carries (see `EPCGScatterArchetypeType`).
	std::uint32_t ArchetypeId = 0;

	/// @brief Metres the point is pushed INTO the ground along `-Y` (never a floating prop).
	float SinkIntoGround = 0.0f;

	/// @brief `0` == keep the sampled normal, `1` == snap the normal to `+Y` (a boulder vs a lily pad).
	float NormalAlign = 0.0f;
};

/// @brief One directed edge: `FromNode`'s output feeds `ToNode`'s `ToPort` input.
struct FPCGGraphEdgeDesc
{
	/// @brief Producer node index.
	std::uint32_t FromNode = 0;

	/// @brief Consumer node index.
	std::uint32_t ToNode = 0;

	/// @brief Which input port of `ToNode` the producer feeds.
	EPCGGraphPortType ToPort = EPCGGraphPortType::Base;
};

/// @brief One point of the graph's working set.
///
/// The layout is frozen and PADDING-FREE (48 B: two `FVec3`, three scalars and three ids), because the
/// determinism gate is a `memcmp` of the result array: a single uninitialised padding byte would make two
/// identical runs compare unequal. Removing a field, reordering two, or adding one would all break that
/// gate, which is exactly why the size is asserted next to the record.
struct FPCGPoint
{
	/// @brief World position of the point (the surface height is applied by the samplers).
	FVec3 Position{};

	/// @brief Unit surface normal at the point.
	FVec3 Normal{ 0.0f, 1.0f, 0.0f };

	/// @brief Yaw applied to the instance, in radians.
	float YawRadians = 0.0f;

	/// @brief Uniform scale of the instance.
	float Scale = 1.0f;

	/// @brief Per-point acceptance weight in `[0, 1]` (carried through, not re-applied).
	float Density = 1.0f;

	/// @brief Deterministic per-point hash (the per-prop shader seed and the jitter stream key).
	std::uint32_t SeedHash = 0;

	/// @brief The node that last wrote this point.
	std::uint32_t SourceNodeId = 0;

	/// @brief The archetype id the terminal spawner assigned.
	std::uint32_t ArchetypeId = 0;
};

/// @brief One whole graph: the nodes, the edges and the splines the samplers may reference.
struct FPCGGraphDesc
{
	/// @brief The nodes, in DECLARATION order (the topological sort decides the evaluation order).
	std::vector<FPCGGraphNodeDesc> Nodes;

	/// @brief The edges (at most one per `(ToNode, ToPort)` pair).
	std::vector<FPCGGraphEdgeDesc> Edges;

	/// @brief The roads / rivers / plazas a `SplineSampler` may walk.
	std::vector<FPCGExclusionSpline> Splines;

	/// @brief Which node's output is the answer (`KPCGGraphNoNode` == the last declared node).
	std::uint32_t OutputNode = KPCGGraphNoNode;
};

/// @brief What one `ExecuteGraph` run produced (points + the audit trail a regression grades).
struct FPCGGraphExecResult
{
	/// @brief The final point set, in the documented total order (`X`, `Z`, `SeedHash`).
	std::vector<FPCGPoint> Points;

	/// @brief The evaluation order the engine actually used (node indices, topological).
	std::vector<std::uint32_t> TopologicalOrder;

	/// @brief Why the run was refused (`None` when it succeeded).
	EPCGGraphErrorType ErrorType = EPCGGraphErrorType::None;

	/// @brief The node the error belongs to (`KPCGGraphNoNode` when it is graph-wide).
	std::uint32_t ErrorNodeId = KPCGGraphNoNode;

	/// @brief How many nodes were evaluated.
	std::uint32_t NodesEvaluated = 0;

	/// @brief Points the samplers emitted (before any filter).
	std::uint64_t PointsSampled = 0;

	/// @brief Points a filter / bounds / difference removed.
	std::uint64_t PointsRejected = 0;

	/// @brief Points a `Union` merged away as duplicates.
	std::uint64_t PointsMerged = 0;

	/// @brief The work counter the engine accumulated (candidate evaluations + point visits).
	std::uint64_t WorkItems = 0;

	/// @brief `false` for a refused graph (`ErrorType` says why).
	bool bSucceeded = false;
};

static_assert(std::is_trivially_copyable_v<FPCGPoint> && std::is_trivially_copyable_v<FPCGGraphNodeDesc>
		&& std::is_trivially_copyable_v<FPCGGraphEdgeDesc>,
	"a graph is plain values all the way down: a tool, a Cook or a test fixture may memcpy one around");
static_assert(sizeof(FPCGPoint) == 48u && offsetof(FPCGPoint, ArchetypeId) == 44u,
	"a point is a padding-free 48 B record: the determinism gate is a memcmp of the result array, so an "
	"indeterminate padding byte would break it");
static_assert(static_cast<std::uint8_t>(EPCGNodeType::SurfaceSampler) == 0u
		&& static_cast<std::uint8_t>(EPCGNodeType::SplineSampler) == 1u
		&& static_cast<std::uint8_t>(EPCGNodeType::DensityFilter) == 2u
		&& static_cast<std::uint8_t>(EPCGNodeType::SlopeHeightFilter) == 3u
		&& static_cast<std::uint8_t>(EPCGNodeType::BoundsModifier) == 4u
		&& static_cast<std::uint8_t>(EPCGNodeType::Difference) == 5u
		&& static_cast<std::uint8_t>(EPCGNodeType::Union) == 6u
		&& static_cast<std::uint8_t>(EPCGNodeType::TransformJitter) == 7u
		&& static_cast<std::uint8_t>(EPCGNodeType::PointPrune) == 8u
		&& static_cast<std::uint8_t>(EPCGNodeType::StaticMeshSpawner) == 9u,
	"the node ordinals are frozen: they are the numbers a serialised graph carries");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The ecology-scatter + offline-bake mechanism (implemented by `PCGScatter.dll`).
///
/// Every method is `const` because the service owns no mutable state at all -- it is a pure function
/// table behind a DLL boundary, so any number of threads may scatter / bake concurrently as long as
/// each call owns its own request and output.
class IPCGScatterService
{
public:
	virtual ~IPCGScatterService() = default;

	/// @brief Samples the surface at one world position (the CPU reference every filter uses).
	///
	/// Returns `false` (with `OutSample` cleared) for an invalid surface view; a position OUTSIDE the
	/// rectangle is clamped to the nearest edge texel and still answers, with `bInsideWorld == false`.
	virtual bool SampleSurface(const FPCGScatterSurfaceView& Surface, float WorldX, float WorldZ,
		FPCGScatterSurfaceSample& OutSample) const = 0;

	/// @brief Runs the whole scatter job and replaces `OutInstances` with the accepted layout.
	///
	/// The output is a total order (`LayerId`, `Z`, `X`, `SeedHash`), so two runs of the same
	/// description are byte-identical. `OutStats` (optional) receives the run's counters.
	/// @return `false` (with `OutInstances` cleared) for an invalid surface or an empty layer list.
	virtual bool ScatterWorld(const FPCGScatterWorldDesc& Desc,
		std::vector<FPCGScatterInstance>& OutInstances, FPCGScatterStats* OutStats = nullptr) const = 0;

	/// @brief Audits a layout against the rules it was generated from (the "0 violations" proof).
	///
	/// The audit is a brute-force oracle independent of the sampler: it re-samples the surface at every
	/// instance, re-measures every same-layer pair, every dominant-layer pair and every spline distance,
	/// and reports what it found. It is O(n^2) on purpose -- a regression wants the naive truth.
	virtual void AuditScatter(const FPCGScatterWorldDesc& Desc,
		std::span<const FPCGScatterInstance> Instances, FPCGScatterAudit& OutAudit) const = 0;

	/// @brief Bakes ONE procedural mesh into a paged NanoMesh `.masset` AND a MeshSDF `.masset`.
	///
	/// The steps are the plan's "zero external DCC" workflow:
	///   1. `FScatterSourceMesh` (positions / normals / UV0 / indices, plus the optional `Tangents` and
	///      `Colors` streams) becomes an `FNanoMeshBuildInput` whose `ExtraAttributes` carry
	///      `ENanoAttributeType::Tangent` (4 floats, `TangentVec4`) and `ENanoAttributeType::Color`
	///      (4 floats, `Linear`);
	///   2. `GetNanoMesh()->BuildClusterHierarchy(...)` builds the paged Cluster-LOD DAG;
	///   3. `GetVoxelSDF()->BakeMeshSdf(...)` bakes the exact 3D distance block of the same triangles;
	///   4. `TAssetCodec<FNanoMeshAsset>::Encode` / `TAssetCodec<FMeshSdfAsset>::Encode` produce the two
	///      standard `.masset` images, written through `GetVFS()->WriteFile` (or the physical fallback),
	///      with a deterministic `FAssetGuid` derived from the virtual path.
	/// @return `Request.bSucceeded`-style success in `OutResult`; the return value is `OutResult.bSucceeded`.
	virtual bool BakePcgMeshToDisk(const FPCGBakeRequest& Request, FPCGBakeResult& OutResult) const = 0;

	// ── The declarative PCG node graph (W3.3 / M36; APPENDED -- no existing vtable slot moved) ──

	/// @brief Runs ONE declarative graph over ONE surface and hands back the resulting point set.
	///
	/// The engine is a topological sort plus a `switch` over `EPCGNodeType` -- there is no bytecode, no
	/// VM and no third-party dependency anywhere on this path, which is why it links into a cooker / CLI
	/// process whose PE import table is still `MahoCore.dll + CRT + KERNEL32.dll`.
	///
	/// The contract:
	///   1. **Refusal is typed, never silent.** A cyclic graph, a dangling edge, an unknown node type, a
	///      missing input port or an invalid surface yields `false` with `OutResult.ErrorType` set,
	///      `OutResult.Points` EMPTY and `OutResult.TopologicalOrder` holding whatever the sort proved
	///      before it failed. A caller can therefore distinguish "the rules produced nothing" from
	///      "the graph was wrong".
	///   2. **Evaluation order is the topological order**, and ties are broken by the smallest node index,
	///      so the order is a total function of the declaration (a regression can pin it).
	///   3. **The result is deterministic to the byte.** Every random decision is a split-mix hash of
	///      `(node seed, point seed hash)` and the final array is sorted by `(X, Z, SeedHash)`, so two
	///      runs of the same graph over the same surface are `memcmp`-identical -- the gate the Wave 3
	///      acceptance suite asserts.
	///   4. **Bounded.** `KPCGGraphMaxNodes` / `KPCGGraphMaxEdges` / `KPCGGraphMaxPointsPerNode` /
	///      `KPCGGraphMaxWorkItems` are enforced, and hitting one is reported (`PointLimitExceeded` /
	///      `WorkLimitExceeded`), never hidden.
	///
	/// @param Graph   The declaration (nodes + edges + splines + the output node).
	/// @param Surface The ground every sampler / filter queries (the same view `ScatterWorld` takes).
	/// @param OutResult Replaced with the points and the audit trail.
	/// @return `OutResult.bSucceeded`.
	virtual bool ExecuteGraph(const FPCGGraphDesc& Graph, const FPCGScatterSurfaceView& Surface,
		FPCGGraphExecResult& OutResult) const = 0;
};

/// @brief Anonymous cross-DLL lookup of the scatter / bakery service (`nullptr` when absent).
[[nodiscard]] inline IPCGScatterService* GetPCGScatter() noexcept
{
	return GetService<IPCGScatterService>();
}

static_assert(std::is_trivially_copyable_v<FPCGScatterSurfaceView>
		&& std::is_trivially_copyable_v<FPCGScatterSurfaceSample>
		&& std::is_trivially_copyable_v<FPCGScatterInstance>
		&& std::is_trivially_copyable_v<FPCGBiomeLayerDesc>
		&& std::is_trivially_copyable_v<FPCGScatterAudit>
		&& std::is_trivially_copyable_v<FPCGScatterStats>,
	"Every record that crosses the scatter DLL boundary must stay trivially copyable: a caller may memcpy "
	"one into its own job queue");
static_assert(std::is_trivially_copyable_v<EPCGScatterArchetypeType>,
	"EPCGScatterArchetypeType is packed into a script number as its ordinal, so it must stay a uint8 enum");
static_assert(!std::is_polymorphic_v<FPCGScatterInstance>,
	"FPCGScatterInstance is a plain SoA-of-one value: no virtual function may ever appear in this ABI");

} // namespace Maho
