/// @file
/// @brief Deterministic CPU-only tiled navigation mechanism (`INavigationService`): a UE 5.6 Recast
///        style **multi-span compact heightfield** -> Chamfer distance field -> watershed regions ->
///        simplified contours -> **convex polygon navmesh** (<= 6 vertices per polygon, with per-edge
///        adjacency, cross-tile portals and off-mesh links) -> polygon A* -> **portal funnel
///        (`FindStraightPath`)** -> `AreaCost` filtered queries, plus a reciprocal 2D avoidance solver
///        for moving crowds.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO third-party navigation.** No Recast / Detour header, no such `.lib` and no such DLL in
///     the import table: the whole pipeline (voxelize -> distance field -> regions -> contours ->
///     polygons -> A* -> funnel -> ORCA-style avoidance) is implemented here against plain value
///     structs, as a pure C++20 re-derivation of the published Recast/Detour algorithms.
///   - **Per-column MULTI-SPAN height field, not a 2.5D heightmap.** A column owns an ordered run of
///     `FNavSpan`s (`MinY` floor / `MaxY` clearance ceiling), so a bridge deck above a tunnel floor, a
///     stacked indoor floor and a cliff overhang are independent walkable layers in the same cell.
///     `AgentHeight` rejects a layer whose head room is too small and `MaxStepHeight` decides which
///     layers connect, which is exactly why an agent can never "pop" from the tunnel floor onto the
///     deck above it.
///   - **Deterministic to the byte.** Two bakes of the same triangles and two `FindPath` calls with the
///     same inputs produce byte-identical results: the polygon A* runs on a flat node pool plus a
///     binary **index heap** keyed on `(f, polygon index)` (no `std::map` / `std::set` on the hot path),
///     every filter is a stable snapshot pass, and every container the solver iterates is ordered.
///   - **Tiles are incremental.** `BuildTileFromTriangles` authors one tile; `AddDynamicObstacle` marks
///     only the tiles it overlaps dirty; `RebuildDirtyTiles` / `RebuildDirtyTilesBudgeted` re-run the
///     whole Recast pipeline for exactly those tiles and for nothing else. A caller never rebuilds the
///     world to move a crate, and a frame can spend a bounded number of milliseconds on it.
///   - **No world / no scene / no device.** The service owns a pure grid: no renderer, no entity table,
///     no physics body. The query surface is `FVec3` in and values out, so it runs in a headless CLI
///     process exactly like it does in a game.
///
/// Height convention: `FVec3.Y` is UP (the engine's right-handed world). A tile covers
/// `TileSizeMeters x TileSizeMeters` of XZ and stores, per XZ cell, a compact run of spans ordered by
/// ascending `MinY`.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief Edges of one navigation tile and the agent it was baked for.
///
/// @note `CellsPerTile` is derived = `max(1, round(TileSizeMeters / CellSizeMeters))`, clamped to
///       `[1, 256]` so a pathological configuration cannot allocate an unbounded tile.
struct FNavTileConfig
{
	float TileSizeMeters     = 32.0f;
	float CellSizeMeters     = 0.5f;
	float AgentRadius        = 0.4f;
	float AgentHeight        = 1.8f;
	float MaxStepHeight      = 0.35f;
	float MaxWalkableSlopeDeg = 45.0f;
};

/// @brief One source triangle in world space (the bake input).
struct FNavInputTriangle
{
	FVec3 A{};
	FVec3 B{};
	FVec3 C{};
};

/// @brief The traversal domain of a navmesh surface (the `AreaCost` axis of a query filter).
///
/// A bake tags every triangle with one of these; the region builder never merges two different
/// `AreaType`s into one region, so `AreaCost` is decided per polygon and never averaged away.
enum class ENavAreaType : std::uint8_t
{
	Default = 0, ///< Ordinary ground.
	Road    = 1, ///< Paved / open lane: cheaper than `Default`, so agents prefer it.
	Mud     = 2, ///< Slow ground: expensive, so a query routes around it when the detour is worth it.
	Water   = 3, ///< Shallow water / puddle.
	Hazard  = 4, ///< Damaging surface: very expensive, never traversed unless explicitly weighted down.
	Blocked = 5, ///< Authored "do not traverse": excluded unless `bAllowBlockedArea` is set.
};

/// @brief Number of `ENavAreaType` entries (`FNavQueryFilter::AreaCosts` has exactly this many).
inline constexpr std::size_t KNavAreaTypeCount = 6;

/// @brief One source triangle plus the `AreaType` its surface belongs to.
struct FNavAreaTriangle
{
	FNavInputTriangle Triangle{};
	ENavAreaType      AreaType = ENavAreaType::Default;
};

/// @brief One dynamic obstacle box in world space (`ObstacleId` 0 is rejected).
struct FNavObstacleBox
{
	std::uint32_t ObstacleId = 0;
	FVec3         Min{};
	FVec3         Max{};
};

/// @brief One off-mesh link: a hand-authored connection the polygon graph cannot express.
///
/// A jump pad, a ladder, a stair flight baked as a single step, a portal: `Start` and `End` are world
/// positions on two navmesh surfaces, `RadiusMeters` is how far a query may be from an endpoint and
/// still snap onto the link, and `CostMultiplier` scales the traversal cost the A* charges for it
/// (1.0 = "as expensive as walking that distance"). The link joins the polygon graph as a real edge.
struct FNavOffMeshLinkDesc
{
	std::uint32_t LinkId         = 0;
	FVec3         Start{};
	FVec3         End{};
	float         RadiusMeters   = 0.6f;
	bool          bBiDirectional = true;
	float         CostMultiplier = 1.0f;
	ENavAreaType  AreaType       = ENavAreaType::Default;
};

/// @brief The cost model of one query (`FindPathFiltered`): per-`AreaType` weight plus pruning.
///
/// `AreaCosts[i]` is a MULTIPLIER on the length a path spends inside `AreaType` `i`: `Road = 0.75`
/// makes 10 m of road count as 7.5 m, `Mud = 2.5` makes 10 m of mud count as 25 m, so a 12 m road
/// detour beats a 10 m mud shortcut. Pruning is two-sided:
///   - `MaxAreaCost` drops any polygon whose own weight exceeds it (a cheap way to forbid one surface);
///   - `MaxPathCost` is a hard ceiling on the accumulated `g`, so a query can be bounded in cost.
struct FNavQueryFilter
{
	/// @brief Cost multiplier per `ENavAreaType` (indexed by `static_cast<std::size_t>`).
	std::array<float, KNavAreaTypeCount> AreaCosts{ 1.0f, 0.75f, 2.5f, 3.0f, 6.0f, 1.0f };

	/// @brief Whether `ENavAreaType::Blocked` polygons may be entered (default: never).
	bool bAllowBlockedArea = false;

	/// @brief A polygon whose `AreaCosts` weight is above this is never opened (minimum-cost pruning).
	float MaxAreaCost = 1.0e6f;

	/// @brief Hard ceiling on the accumulated path cost; a node above it is pruned.
	float MaxPathCost = 1.0e9f;

	/// @brief Scales the A* heuristic (`1.0` = admissible, `> 1` = greedier, still deterministic).
	float HeuristicScale = 1.0f;

	/// @brief Whether `FNavOffMeshLinkDesc` edges may be traversed by this query.
	bool bUseOffMeshLinks = true;
};

/// @brief The result of one `FindPath` / `FindPathFiltered` call.
struct FNavPathResult
{
	bool               bFound = false;
	std::vector<FVec3> Waypoints;
	float              TotalLength  = 0.0f;
	std::uint32_t      VisitedNodes = 0;
};

/// @brief Aggregate shape statistics of the baked navmesh (the `GetNavMeshStats()` payload).
struct FNavMeshStats
{
	std::size_t TileCount            = 0; ///< Authored tiles.
	std::size_t SpanCount            = 0; ///< Compact height-field spans, all layers.
	std::size_t WalkableSpanCount    = 0; ///< Spans that survived clearance / ledge / erosion filtering.
	std::size_t MultiLayerColumnCount = 0; ///< Columns holding two or more walkable layers.
	std::size_t RegionCount          = 0; ///< Watershed regions.
	std::size_t PolyCount            = 0; ///< Convex polygons (<= 6 vertices each).
	std::size_t LinkCount            = 0; ///< Polygon-to-polygon portal links (including cross-tile).
	std::size_t OffMeshLinkCount     = 0; ///< Authored off-mesh links.
};

/// @brief One avoidance agent: a disc in the XZ plane plus the velocity it would like to reach.
struct FRvoAgentDesc
{
	FVec3 Position{};
	FVec3 Velocity{};
	FVec3 PreferredVelocity{};
	float Radius       = 0.5f;
	float MaxSpeed     = 5.0f;
	float NeighborDist = 5.0f;
	float TimeHorizon  = 2.0f;
};

/// @brief The pure navigation mechanism: tiled multi-span height field + convex polygon navmesh.
///
/// @warning One instance is owned by one thread (a navigation bake / a pathing frame). The service has no
///          internal lock on purpose: `dt` free public data would still be torn by a concurrent rebuild,
///          and the sandbox and the game host both drive it from a single owner thread.
class INavigationService
{
public:
	virtual ~INavigationService() = default;

	// ---- Configuration --------------------------------------------------------------------------

	/// @brief Applies a new tile configuration and drops every authored tile (a cell size change
	///        invalidates the whole grid, so keeping the old tiles would silently mix two grids).
	/// @return `false` for a non-finite or non-positive value (the previous config is kept).
	virtual bool Configure(const FNavTileConfig& Config) = 0;

	/// @brief Rasterizes one tile from world-space triangles.
	///
	/// The bake is a full Recast-style pipeline, per tile:
	///   1. **conservative multi-span voxelization** -- every triangle is clipped against every cell it
	///      touches and contributes its exact `[minY, maxY]` interval to that column, so a bridge deck
	///      and the ground under it are two disjoint spans instead of "whichever is higher";
	///   2. **clearance filtering** -- a span whose free head room (`next span bottom - this span top`)
	///      is below `AgentHeight` is dropped (a deck underside is not a floor);
	///   3. **ledge filtering** -- a span whose accessible neighbour drops by more than `MaxStepHeight`
	///      is marked non-walkable (Recast's `rcFilterLedgeSpans`), so no region hangs over a void;
	///   4. **dynamic obstacle stamping** -- obstacle boxes block every span whose agent body they cross;
	///   5. **agent-radius erosion** -- layer-aware `AgentRadius` erosion so a path never hugs a wall;
	///   6. **distance field -> regions -> contours -> convex polygons** (see the class comment).
	/// Slope handling is winding-agnostic: a surface is walkable when `|Normal.Y| >=
	/// cos(MaxWalkableSlopeDeg)`, and a slope's own climb is not treated as a step (`MaxStepHeight +
	/// run * tan(slopeLimit)` is the allowance a step may use).
	/// @param TileX Logical tile index on X (world tile origin = `TileX * TileSizeMeters`).
	/// @param TileZ Logical tile index on Z.
	/// @return `false` when every triangle is degenerate / unwalkable (an empty tile is stored, so the
	///         tile still counts as authored and a later rebuild does not resurrect stale surface).
	virtual bool BuildTileFromTriangles(std::int32_t TileX, std::int32_t TileZ,
		std::span<const FNavInputTriangle> Triangles) = 0;

	// ---- Dynamic obstacles ----------------------------------------------------------------------

	/// @brief Adds (or replaces) a dynamic obstacle box and marks every tile it overlaps DIRTY.
	/// @return `false` for `ObstacleId == 0` or a non-finite corner (nothing is stored).
	virtual bool AddDynamicObstacle(const FNavObstacleBox& Box) = 0;

	/// @brief Removes one dynamic obstacle and marks its tiles dirty again.
	/// @return `false` when the id is unknown (nothing is marked).
	virtual bool RemoveDynamicObstacle(std::uint32_t ObstacleId) = 0;

	/// @brief Re-runs the bake for every DIRTY tile only.
	/// @return How many tiles were rebuilt.
	virtual std::size_t RebuildDirtyTiles() = 0;

	// ---- Queries --------------------------------------------------------------------------------

	/// @brief Whether the point stands on a walkable span of an authored tile.
	///
	/// Every layer of the column is considered: the point is walkable when SOME walkable span's floor is
	/// within `MaxStepHeight` of `Point.Y` (so a point floating above a deck, or standing 3 m under it,
	/// is not "on the navmesh").
	virtual bool IsPointWalkable(const FVec3& Point) const = 0;

	/// @brief Deterministic polygon A* across tiles plus portal funnel string pulling.
	///
	/// `Start` / `Goal` are snapped to the nearest walkable layer inside a small bounded radius; the
	/// returned waypoint array starts at the (snapped) `Start`, ends at the (snapped) `Goal`, and holds
	/// only corner points the funnel could not collapse (a straight run is exactly two waypoints).
	/// @return `OutPath.bFound`. When it is `false` the waypoint array is empty and `VisitedNodes` still
	///         reports how much of the graph was explored (useful for diagnosing an unreachable goal).
	virtual bool FindPath(const FVec3& Start, const FVec3& Goal, FNavPathResult& OutPath) const = 0;

	/// @brief Solves reciprocal 2D avoidance for a crowd in one deterministic pass.
	///
	/// For every agent the solver scores a FIXED candidate fan (the preferred velocity, a ring of
	/// rotated velocities at full and half speed, and a full stop) against the time-to-collision of every
	/// neighbour inside `NeighborDist`, using the reciprocal (half-relative) velocity so two agents never
	/// both dodge the same way at the same magnitude. The best candidate wins, ties go to the earliest
	/// candidate, and the result is clamped to `MaxSpeed`.
	/// @param OutNewVelocities Resized to `Agents.size()`; one velocity per input agent, in input order.
	virtual void ComputeAvoidanceVelocities(std::span<const FRvoAgentDesc> Agents,
		std::vector<FVec3>& OutNewVelocities) const = 0;

	// ---- Introspection / lifetime ---------------------------------------------------------------

	[[nodiscard]] virtual std::size_t GetTileCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetDirtyTileCount() const noexcept = 0;

	/// @brief Drops every tile, dynamic obstacle and dirty flag (the configuration is kept).
	virtual void Clear() = 0;

	// ---- UE 5.6 Recast upgrade: area tags, off-mesh links, filtered queries, budgeted rebuild ------

	/// @brief Bakes one tile from AREA-TAGGED triangles (the multi-layer / multi-domain authoring path).
	///
	/// Identical to `BuildTileFromTriangles` except that every triangle carries its `ENavAreaType`, which
	/// is what makes `Road` / `Mud` / `Water` / `Hazard` / `Blocked` costs meaningful: the region builder
	/// never grows a region across an area boundary, so every polygon has exactly one area type.
	virtual bool BuildTileFromAreaTriangles(std::int32_t TileX, std::int32_t TileZ,
		std::span<const FNavAreaTriangle> Triangles) = 0;

	/// @brief Adds (or replaces) one off-mesh link and rebuilds the polygon link graph.
	/// @return `false` for `LinkId == 0`, a non-finite endpoint, equal endpoints or a negative radius.
	virtual bool AddOffMeshLink(const FNavOffMeshLinkDesc& Link) = 0;

	/// @brief Removes one off-mesh link and rebuilds the polygon link graph.
	/// @return `false` when the id is unknown.
	virtual bool RemoveOffMeshLink(std::uint32_t LinkId) = 0;

	/// @brief `FindPath` with an explicit cost model (`AreaCost` weights + min-cost pruning).
	///
	/// The search runs on the same deterministic flat node pool as `FindPath`; the only differences are
	/// the per-polygon weight and the two pruning thresholds. A path that is unreachable under the filter
	/// (every route crosses a pruned area) reports `bFound == false` with an empty waypoint array.
	virtual bool FindPathFiltered(const FVec3& Start, const FVec3& Goal,
		const FNavQueryFilter& Filter, FNavPathResult& OutPath) const = 0;

	/// @brief Rebuilds dirty tiles in deterministic order until `BudgetMs` milliseconds are spent.
	///
	/// The first dirty tile of a non-empty set is always rebuilt (a zero budget still makes progress, so
	/// a caller can never starve the queue), then the remaining tiles are processed while the elapsed time
	/// stays under `BudgetMs`. Tiles that were not reached stay dirty for the next frame.
	/// @return How many tiles were rebuilt by this call.
	virtual std::size_t RebuildDirtyTilesBudgeted(float BudgetMs) = 0;

	/// @brief Aggregate polygon / span / layer / link statistics of the current bake.
	[[nodiscard]] virtual FNavMeshStats GetNavMeshStats() const = 0;
};

/// @brief Anonymous cross-DLL lookup of the navigation service (`nullptr` when `Navigation` is absent).
[[nodiscard]] inline INavigationService* GetNavigationService() noexcept
{
	return GetService<INavigationService>();
}

static_assert(std::is_trivially_copyable_v<FNavTileConfig>
		&& std::is_trivially_copyable_v<FNavInputTriangle>
		&& std::is_trivially_copyable_v<FNavObstacleBox> && std::is_trivially_copyable_v<FRvoAgentDesc>,
	"Every navigation value that crosses the DLL boundary must stay trivially copyable");

static_assert(std::is_trivially_copyable_v<FNavAreaTriangle>
		&& std::is_trivially_copyable_v<FNavQueryFilter>
		&& std::is_trivially_copyable_v<FNavOffMeshLinkDesc>
		&& std::is_trivially_copyable_v<FNavMeshStats>,
	"Every navigation value must stay trivially copyable");

} // namespace Maho
