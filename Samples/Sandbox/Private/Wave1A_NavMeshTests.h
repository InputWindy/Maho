/// @file
/// @brief REAL-MACHINE ACCEPTANCE SUITE for Wave 1A / Task W1A.3: the UE 5.6 Recast upgrade of
///        `INavigationService` (multi-span compact height field -> convex polygon navmesh -> portal
///        funnel) plus `AreaCost` filtering, off-mesh links and budgeted dirty-tile rebuilds.
///
/// Contract of this header (identical in shape to `GameplayS2S4Tests.h`):
///   1. **Install for real.** The plugin is loaded by the anonymous `Maho::FModuleManager` from its own
///      `.dll` -- never linked, never stubbed -- and the suite asserts that `GetNavigationService()`
///      resolves across the DLL boundary while Navigation is the only installed module.
///   2. **Grade the mechanism, not a smoke test.** Every claim the public header makes is driven with
///      geometry the test builds itself (a real two-level overpass, an L-shaped corridor, a Road/Mud
///      fork, a one-way ladder link) and asserted with an explicit tolerance or a byte comparison.
///   3. **Uninstall cleanly.** The suite finishes with `UninstallAll()` and asserts that the service
///      pointer is `nullptr` and that the module manager holds zero modules.
///   4. **No `#pragma warning` and no helper that hides a failure.** `Expect(...)` from the including
///      translation unit is the only reporting primitive.
///
/// What it proves about the W1A.3 data model (the hard gates):
///   - a tunnel floor under a 0.4 m thick deck and the deck surface above it are TWO independent
///     walkable layers of the same column (`FNavSpan`), so neither path can ever cross to the other
///     level without an authored off-mesh link -- and the two components really are disconnected;
///   - `AreaCost` really reroutes: the default filter takes the longer `Road` detour around a `Mud`
///     strip, and lowering the Mud weight flips the answer back to the straight line;
///   - the portal funnel (`FindStraightPath`) collapses an L-shaped corridor into a handful of corner
///     points whose length matches the analytic shortest path, instead of the raw cell chain;
///   - two independent bakes of the same triangles produce byte-identical waypoints (`memcmp == 0`), and
///     so do two `FindPath` calls, and a rebuild that slices the dirty queue across frames.
#pragma once

#include <Core/Module/Module.h>
#include <Math/IMath.h>
#include <Navigation/INavigation.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace MahoSandboxNavWave1A
{

namespace Detail
{

/// @brief The tile grid every scenario below bakes into (32 m tiles of 0.5 m cells: 64 x 64 cells).
inline constexpr float        NavW1ATileSize = 32.0f;
inline constexpr float        NavW1ACellSize = 0.5f;
inline constexpr std::int32_t NavW1ATilesX   = 2;
inline constexpr std::int32_t NavW1ATilesZ   = 2;

[[nodiscard]] inline Maho::FNavAreaTriangle NavW1ATri(const Maho::FVec3& A, const Maho::FVec3& B,
	const Maho::FVec3& C, Maho::ENavAreaType AreaType = Maho::ENavAreaType::Default)
{
	Maho::FNavAreaTriangle Tagged;
	Tagged.Triangle.A = A;
	Tagged.Triangle.B = B;
	Tagged.Triangle.C = C;
	Tagged.AreaType   = AreaType;
	return Tagged;
}

/// @brief Appends an axis-aligned XZ quad at height `Y` (two triangles, one winding).
inline void NavW1AAppendQuad(std::vector<Maho::FNavAreaTriangle>& Out, float MinX, float MaxX,
	float MinZ, float MaxZ, float Y, Maho::ENavAreaType AreaType = Maho::ENavAreaType::Default)
{
	const Maho::FVec3 A{ MinX, Y, MinZ };
	const Maho::FVec3 B{ MaxX, Y, MinZ };
	const Maho::FVec3 C{ MaxX, Y, MaxZ };
	const Maho::FVec3 D{ MinX, Y, MaxZ };
	Out.push_back(NavW1ATri(A, B, C, AreaType));
	Out.push_back(NavW1ATri(A, C, D, AreaType));
}

/// @brief Appends one VERTICAL quad (a wall / the side of a slab) spanning `[BottomY, TopY]`.
inline void NavW1AAppendWall(std::vector<Maho::FNavAreaTriangle>& Out, const Maho::FVec3& A,
	const Maho::FVec3& B, float BottomY, float TopY)
{
	const Maho::FVec3 ALow{ A.X, BottomY, A.Z };
	const Maho::FVec3 BLow{ B.X, BottomY, B.Z };
	const Maho::FVec3 AHigh{ A.X, TopY, A.Z };
	const Maho::FVec3 BHigh{ B.X, TopY, B.Z };
	Out.push_back(NavW1ATri(ALow, BLow, BHigh));
	Out.push_back(NavW1ATri(ALow, BHigh, AHigh));
}

/// @brief Two levels: a ground floor at `y == 0` everywhere plus a 0.4 m thick deck on top of it.
///
/// The deck spans `x,z in [8, 24]` with its underside at `3.1` and its surface at `3.5` (the plan's
/// "upper level y = 3.5"). That gives the tunnel floor 3.1 m of head room (well above the 1.8 m
/// `AgentHeight`) and puts the deck underside 0.4 m below its own surface: below `AgentHeight`, so it is
/// not a floor, and above `MaxStepHeight`, so the 3.5 surface cannot answer for it either.
inline void NavW1ABuildOverpassWorld(std::vector<Maho::FNavAreaTriangle>& Out)
{
	NavW1AAppendQuad(Out, -2.0f, 66.0f, -2.0f, 66.0f, 0.0f);
	NavW1AAppendQuad(Out, 8.0f, 24.0f, 8.0f, 24.0f, 3.1f);
	NavW1AAppendQuad(Out, 8.0f, 24.0f, 8.0f, 24.0f, 3.5f);

	NavW1AAppendWall(Out, Maho::FVec3{ 8.0f, 0.0f, 8.0f }, Maho::FVec3{ 8.0f, 0.0f, 24.0f }, 3.1f,
		3.5f);
	NavW1AAppendWall(Out, Maho::FVec3{ 24.0f, 0.0f, 8.0f }, Maho::FVec3{ 24.0f, 0.0f, 24.0f }, 3.1f,
		3.5f);
	NavW1AAppendWall(Out, Maho::FVec3{ 8.0f, 0.0f, 8.0f }, Maho::FVec3{ 24.0f, 0.0f, 8.0f }, 3.1f,
		3.5f);
	NavW1AAppendWall(Out, Maho::FVec3{ 8.0f, 0.0f, 24.0f }, Maho::FVec3{ 24.0f, 0.0f, 24.0f }, 3.1f,
		3.5f);
}

/// @brief The Road/Mud fork.
///
/// The main east-west corridor (`z in [8, 24]`) is ordinary Default ground, but a Mud strip fills its whole
/// cross-section from `x == 10` to `x == 50`, so there is NO way around it inside the corridor. The only
/// alternative is the paved Road bridge (`z in [26, 32]`) that joins the two connector blocks north of the
/// corridor: a longer route, but cheap enough that a cost-aware query must prefer it.
inline void NavW1ABuildForkWorld(std::vector<Maho::FNavAreaTriangle>& Out)
{
	NavW1AAppendQuad(Out, 0.0f, 60.0f, 8.0f, 24.0f, 0.0f, Maho::ENavAreaType::Default);
	NavW1AAppendQuad(Out, 0.0f, 10.0f, 24.0f, 32.0f, 0.0f, Maho::ENavAreaType::Default);
	NavW1AAppendQuad(Out, 50.0f, 60.0f, 24.0f, 32.0f, 0.0f, Maho::ENavAreaType::Default);
	NavW1AAppendQuad(Out, 10.0f, 50.0f, 8.0f, 24.0f, 0.01f, Maho::ENavAreaType::Mud);
	NavW1AAppendQuad(Out, 10.0f, 50.0f, 26.0f, 32.0f, 0.01f, Maho::ENavAreaType::Road);
}

/// @brief The L-shaped corridor: a wide east-west leg plus a north leg, joined at `(12 .. 20, 0 .. 8)`.
inline void NavW1ABuildCorridorWorld(std::vector<Maho::FNavAreaTriangle>& Out)
{
	NavW1AAppendQuad(Out, 0.0f, 20.0f, 0.0f, 8.0f, 0.0f);
	NavW1AAppendQuad(Out, 12.0f, 20.0f, 0.0f, 30.0f, 0.0f);
}

/// @brief Bakes the same triangle list into every tile of the grid (the rasterizer clips per tile).
inline void NavW1ABakeAllTiles(Maho::INavigationService& Nav,
	std::span<const Maho::FNavAreaTriangle> Triangles)
{
	for (std::int32_t TileZ = 0; TileZ < NavW1ATilesZ; ++TileZ)
	{
		for (std::int32_t TileX = 0; TileX < NavW1ATilesX; ++TileX)
		{
			(void)Nav.BuildTileFromAreaTriangles(TileX, TileZ, Triangles);
		}
	}
}

/// @brief Applies the standard agent / grid configuration the suite grades against.
[[nodiscard]] inline bool NavW1AConfigure(Maho::INavigationService& Nav)
{
	Maho::FNavTileConfig Config;
	Config.TileSizeMeters      = NavW1ATileSize;
	Config.CellSizeMeters      = NavW1ACellSize;
	Config.AgentRadius         = 0.4f;
	Config.AgentHeight         = 1.8f;
	Config.MaxStepHeight       = 0.35f;
	Config.MaxWalkableSlopeDeg = 45.0f;
	return Nav.Configure(Config);
}

[[nodiscard]] inline bool NavW1ANear(float Left, float Right, float Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool NavW1ASameBytes(const void* Left, const void* Right,
	std::size_t Bytes) noexcept
{
	return Bytes == 0u || std::memcmp(Left, Right, Bytes) == 0;
}

/// @brief Byte comparison of two path results (count first, then the raw `FVec3` bytes).
[[nodiscard]] inline bool NavW1ASamePath(const Maho::FNavPathResult& Left,
	const Maho::FNavPathResult& Right) noexcept
{
	if (Left.bFound != Right.bFound || Left.Waypoints.size() != Right.Waypoints.size()
		|| Left.TotalLength != Right.TotalLength || Left.VisitedNodes != Right.VisitedNodes)
	{
		return false;
	}
	return NavW1ASameBytes(Left.Waypoints.data(), Right.Waypoints.data(),
		Left.Waypoints.size() * sizeof(Maho::FVec3));
}

/// @brief The smallest / largest `Y` of a path's waypoints (used to prove a path never changes level).
[[nodiscard]] inline bool NavW1APathHeights(const Maho::FNavPathResult& Path, float& OutMin,
	float& OutMax) noexcept
{
	if (Path.Waypoints.empty())
	{
		OutMin = 0.0f;
		OutMax = 0.0f;
		return false;
	}
	OutMin = std::numeric_limits<float>::infinity();
	OutMax = -std::numeric_limits<float>::infinity();
	for (const Maho::FVec3& Point : Path.Waypoints)
	{
		OutMin = std::min(OutMin, Point.Y);
		OutMax = std::max(OutMax, Point.Y);
	}
	return true;
}

/// @brief The largest |Z| of a path (used to prove the Road detour really left the Mud corridor).
[[nodiscard]] inline float NavW1AMaxAbsZ(const Maho::FNavPathResult& Path) noexcept
{
	float Result = 0.0f;
	for (const Maho::FVec3& Point : Path.Waypoints)
	{
		Result = std::max(Result, std::fabs(Point.Z));
	}
	return Result;
}

} // namespace Detail

/// @brief Runs the whole W1A.3 navigation acceptance suite (installs / grades / uninstalls the plugin).
inline void RunWave1ANavMeshTests()
{
	using namespace Detail;

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 1> Batch{ "Navigation" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Navigation"),
		"Wave1A.Nav: Navigation.dll installed anonymously (zero .lib import)");
	Maho::INavigationService* Nav = Maho::GetNavigationService();
	Expect(Nav != nullptr && Modules.InstalledCount() == 1u,
		"Wave1A.Nav: the multi-span service resolved with Navigation as the ONLY installed module");
	if (Nav == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Expect(NavW1AConfigure(*Nav), "Wave1A.Nav: the 32 m / 0.5 m multi-span configuration applied");

	// ===========================================================================
	// 1) TWO-LEVEL OVERPASS: tunnel floor and deck surface are independent layers
	// ===========================================================================
	std::vector<Maho::FNavAreaTriangle> Overpass;
	NavW1ABuildOverpassWorld(Overpass);
	NavW1ABakeAllTiles(*Nav, Overpass);

	Expect(Nav->GetTileCount() == 4u && Nav->GetDirtyTileCount() == 0u,
		"Wave1A.Nav: the overpass baked into all four 64 x 64-cell tiles");

	const Maho::FNavMeshStats OverpassStats = Nav->GetNavMeshStats();
	Expect(OverpassStats.SpanCount > 0u && OverpassStats.WalkableSpanCount > 0u
			&& OverpassStats.WalkableSpanCount <= OverpassStats.SpanCount,
		"Wave1A.Nav: the compact height field reports spans and the subset that stayed walkable");
	Expect(OverpassStats.MultiLayerColumnCount >= 400u,
		"Wave1A.Nav: HARD: hundreds of columns hold TWO walkable layers (tunnel floor + deck surface), "
		"which a single-height 2.5D grid could never represent");
	Expect(OverpassStats.PolyCount > 0u && OverpassStats.LinkCount > 0u,
		"Wave1A.Nav: the convex polygon mesh and its portal links were built");
	Expect(OverpassStats.OffMeshLinkCount == 0u, "Wave1A.Nav: no off-mesh link is authored yet");

	Expect(Nav->IsPointWalkable(Maho::FVec3{ 16.0f, 0.0f, 16.0f }),
		"Wave1A.Nav: the tunnel floor under the deck is walkable");
	Expect(Nav->IsPointWalkable(Maho::FVec3{ 16.0f, 3.5f, 16.0f }),
		"Wave1A.Nav: the deck SURFACE directly above the tunnel floor is walkable too");
	Expect(!Nav->IsPointWalkable(Maho::FVec3{ 16.0f, 3.1f, 16.0f }),
		"Wave1A.Nav: HARD: the deck underside is NOT a floor (0.4 m of head room is below AgentHeight)");
	Expect(!Nav->IsPointWalkable(Maho::FVec3{ 16.0f, 2.0f, 16.0f }),
		"Wave1A.Nav: HARD: the air between the tunnel floor and the deck is not walkable");
	Expect(!Nav->IsPointWalkable(Maho::FVec3{ 16.0f, 7.0f, 16.0f }),
		"Wave1A.Nav: a point floating above the deck is not walkable");

	Maho::FNavPathResult TunnelPath;
	Expect(Nav->FindPath(Maho::FVec3{ 4.0f, 0.0f, 4.0f }, Maho::FVec3{ 28.0f, 0.0f, 28.0f },
			   TunnelPath)
			&& TunnelPath.bFound,
		"Wave1A.Nav: a tunnel-floor path straight under the deck exists");
	float TunnelMin = 0.0f;
	float TunnelMax = 0.0f;
	Expect(NavW1APathHeights(TunnelPath, TunnelMin, TunnelMax) && NavW1ANear(TunnelMin, 0.0f, 1.0e-3f)
			&& NavW1ANear(TunnelMax, 0.0f, 1.0e-3f),
		"Wave1A.Nav: HARD: every waypoint of the tunnel path stays on the y == 0 floor (it never climbs "
		"onto the deck above it)");

	Maho::FNavPathResult DeckPath;
	Expect(Nav->FindPath(Maho::FVec3{ 10.0f, 3.5f, 10.0f }, Maho::FVec3{ 22.0f, 3.5f, 22.0f },
			   DeckPath)
			&& DeckPath.bFound,
		"Wave1A.Nav: a deck-surface path exists");
	float DeckMin = 0.0f;
	float DeckMax = 0.0f;
	Expect(NavW1APathHeights(DeckPath, DeckMin, DeckMax) && NavW1ANear(DeckMin, 3.5f, 1.0e-3f)
			&& NavW1ANear(DeckMax, 3.5f, 1.0e-3f),
		"Wave1A.Nav: HARD: every waypoint of the deck path stays on the y == 3.5 surface (it never drops "
		"into the tunnel)");

	Maho::FNavPathResult CrossLevel;
	Expect(!Nav->FindPath(Maho::FVec3{ 30.0f, 0.0f, 16.0f }, Maho::FVec3{ 12.0f, 3.5f, 12.0f },
			   CrossLevel)
			&& CrossLevel.Waypoints.empty(),
		"Wave1A.Nav: HARD: with NO off-mesh link the tunnel floor and the deck are two disconnected "
		"components (a level change is impossible, not merely expensive)");

	// ===========================================================================
	// 2) OFF-MESH LINK: an authored jump joins the two layers, directionally
	// ===========================================================================
	Maho::FNavOffMeshLinkDesc Ladder;
	Ladder.LinkId         = 11u;
	Ladder.Start          = Maho::FVec3{ 28.0f, 0.0f, 16.0f };
	Ladder.End            = Maho::FVec3{ 20.0f, 3.5f, 16.0f };
	Ladder.RadiusMeters   = 0.6f;
	Ladder.bBiDirectional = false;
	Ladder.CostMultiplier = 1.5f;
	Ladder.AreaType       = Maho::ENavAreaType::Hazard;
	Expect(Nav->AddOffMeshLink(Ladder), "Wave1A.Nav: the one-way ladder off-mesh link was added");
	Expect(Nav->GetNavMeshStats().OffMeshLinkCount == 1u,
		"Wave1A.Nav: GetNavMeshStats() reports the authored off-mesh link");

	Maho::FNavPathResult LadderPath;
	Expect(Nav->FindPath(Maho::FVec3{ 30.0f, 0.0f, 16.0f }, Maho::FVec3{ 12.0f, 3.5f, 12.0f },
			   LadderPath)
			&& LadderPath.bFound,
		"Wave1A.Nav: HARD: the off-mesh link connects the tunnel floor to the deck in the A* graph");
	float LadderMin = 0.0f;
	float LadderMax = 0.0f;
	Expect(NavW1APathHeights(LadderPath, LadderMin, LadderMax) && LadderMin <= 0.1f
			&& LadderMax >= 3.4f,
		"Wave1A.Nav: HARD: the linked path really climbs both levels (it has a y == 0 and a y == 3.5 "
		"waypoint) instead of teleporting inside one polygon");
	Expect(!Nav->FindPath(Maho::FVec3{ 12.0f, 3.5f, 12.0f }, Maho::FVec3{ 30.0f, 0.0f, 16.0f },
			   CrossLevel),
		"Wave1A.Nav: HARD: the one-way link is NOT traversable backwards");

	Ladder.bBiDirectional = true;
	Expect(Nav->AddOffMeshLink(Ladder),
		"Wave1A.Nav: re-adding the same LinkId replaced the link as bidirectional");
	Maho::FNavPathResult DownPath;
	Expect(Nav->FindPath(Maho::FVec3{ 12.0f, 3.5f, 12.0f }, Maho::FVec3{ 30.0f, 0.0f, 16.0f },
			   DownPath)
			&& DownPath.bFound,
		"Wave1A.Nav: HARD: the bidirectional link now routes deck -> tunnel floor as well");
	Expect(!Nav->AddOffMeshLink(Maho::FNavOffMeshLinkDesc{}),
		"Wave1A.Nav: a link with id 0 is refused");
	Maho::FNavOffMeshLinkDesc Degenerate = Ladder;
	Degenerate.LinkId                   = 12u;
	Degenerate.End                      = Degenerate.Start;
	Expect(!Nav->AddOffMeshLink(Degenerate),
		"Wave1A.Nav: a link whose endpoints coincide is refused");
	Expect(!Nav->RemoveOffMeshLink(0u), "Wave1A.Nav: removing link id 0 is refused");

	// ===========================================================================
	// 3) DETERMINISM: same triangles baked twice -> byte-identical paths
	// ===========================================================================
	Maho::FNavPathResult BaselinePath;
	Expect(Nav->FindPath(Maho::FVec3{ 2.0f, 0.0f, 2.0f }, Maho::FVec3{ 60.0f, 0.0f, 60.0f },
			   BaselinePath)
			&& BaselinePath.bFound && BaselinePath.Waypoints.size() == 2u,
		"Wave1A.Nav: the baseline cross-tile floor path was found and the funnel collapsed it to two "
		"waypoints");
	Maho::FNavPathResult RepeatPath;
	Expect(Nav->FindPath(Maho::FVec3{ 2.0f, 0.0f, 2.0f }, Maho::FVec3{ 60.0f, 0.0f, 60.0f },
			   RepeatPath)
			&& NavW1ASamePath(BaselinePath, RepeatPath),
		"Wave1A.Nav: HARD: two identical FindPath calls are BYTE-IDENTICAL (waypoints, length, visited)");

	const Maho::FNavMeshStats BaselineStats = Nav->GetNavMeshStats();
	Nav->Clear();
	Expect(Nav->GetTileCount() == 0u && Nav->GetDirtyTileCount() == 0u,
		"Wave1A.Nav: Clear() released every tile, polygon and portal");
	Expect(NavW1AConfigure(*Nav), "Wave1A.Nav: the configuration survived Clear()");
	NavW1ABakeAllTiles(*Nav, Overpass);

	const Maho::FNavMeshStats SecondStats = Nav->GetNavMeshStats();
	Expect(SecondStats.TileCount == BaselineStats.TileCount
			&& SecondStats.SpanCount == BaselineStats.SpanCount
			&& SecondStats.WalkableSpanCount == BaselineStats.WalkableSpanCount
			&& SecondStats.MultiLayerColumnCount == BaselineStats.MultiLayerColumnCount
			&& SecondStats.RegionCount == BaselineStats.RegionCount
			&& SecondStats.PolyCount == BaselineStats.PolyCount
			&& SecondStats.LinkCount == BaselineStats.LinkCount
			&& SecondStats.OffMeshLinkCount == BaselineStats.OffMeshLinkCount,
		"Wave1A.Nav: HARD: an independent second bake produced the same span / region / polygon / link "
		"counts");

	Maho::FNavPathResult SecondBakePath;
	Expect(Nav->FindPath(Maho::FVec3{ 2.0f, 0.0f, 2.0f }, Maho::FVec3{ 60.0f, 0.0f, 60.0f },
			   SecondBakePath)
			&& NavW1ASamePath(BaselinePath, SecondBakePath),
		"Wave1A.Nav: HARD: the path after a full re-bake is BYTE-IDENTICAL to the first bake's path");

	// ===========================================================================
	// 4) DYNAMIC OBSTACLE + BUDGETED (frame-sliced) REBUILD
	// ===========================================================================
	Maho::FNavObstacleBox Wall;
	Wall.ObstacleId = 101u;
	Wall.Min        = Maho::FVec3{ 2.0f, -1.0f, 28.0f };
	Wall.Max        = Maho::FVec3{ 40.0f, 4.0f, 30.0f };
	Expect(Nav->AddDynamicObstacle(Wall), "Wave1A.Nav: the dynamic wall box was added");
	Expect(!Nav->AddDynamicObstacle(Maho::FNavObstacleBox{}),
		"Wave1A.Nav: an obstacle with id 0 is refused");

	const std::size_t DirtyTiles = Nav->GetDirtyTileCount();
	Expect(DirtyTiles == 2u,
		"Wave1A.Nav: HARD: the box dirtied only the two tiles it overlaps (never the whole grid)");

	std::size_t Partitioned = 0u;
	std::size_t Calls       = 0u;
	while (Nav->GetDirtyTileCount() > 0u && Calls < 8u)
	{
		const std::size_t Slice = Nav->RebuildDirtyTilesBudgeted(0.0f);
		Expect(Slice == 1u,
			"Wave1A.Nav: HARD: a zero time budget still rebuilds exactly ONE tile per call (progress is "
			"never starved)");
		Partitioned += Slice;
		++Calls;
	}
	Expect(Nav->GetDirtyTileCount() == 0u && Partitioned == DirtyTiles,
		"Wave1A.Nav: HARD: the sliced rebuild covered exactly the dirty set, one tile per frame");

	Expect(!Nav->IsPointWalkable(Maho::FVec3{ 16.0f, 0.0f, 29.0f }),
		"Wave1A.Nav: the obstacle really blocked the cells under it");
	Expect(Nav->IsPointWalkable(Maho::FVec3{ 10.0f, 0.0f, 20.0f }),
		"Wave1A.Nav: cells outside the obstacle stayed walkable");

	Maho::FNavPathResult BlockedPath;
	Expect(!Nav->FindPath(Maho::FVec3{ 2.0f, 0.0f, 2.0f }, Maho::FVec3{ 60.0f, 0.0f, 60.0f },
			   BlockedPath)
			|| BlockedPath.TotalLength > BaselinePath.TotalLength + 2.0f,
		"Wave1A.Nav: HARD: the wall makes the straight diagonal impossible (unreachable, or a real "
		"detour around its end)");

	Expect(Nav->RemoveDynamicObstacle(101u) && !Nav->RemoveDynamicObstacle(101u),
		"Wave1A.Nav: the wall was removed and a second removal answers false");
	const std::size_t Redirtied = Nav->GetDirtyTileCount();
	Expect(Redirtied == DirtyTiles && Nav->RebuildDirtyTiles() == Redirtied,
		"Wave1A.Nav: removing the wall re-dirtied the same tiles and one call rebuilt them all");

	Maho::FNavPathResult RestoredPath;
	Expect(Nav->FindPath(Maho::FVec3{ 2.0f, 0.0f, 2.0f }, Maho::FVec3{ 60.0f, 0.0f, 60.0f },
			   RestoredPath)
			&& NavW1ASamePath(BaselinePath, RestoredPath),
		"Wave1A.Nav: HARD: after removing the obstacle the path is bit-for-bit the baseline again");

	// ===========================================================================
	// 5) L-SHAPED CORRIDOR: the funnel collapses the cell chain into a few corners
	// ===========================================================================
	Nav->Clear();
	std::vector<Maho::FNavAreaTriangle> Corridor;
	NavW1ABuildCorridorWorld(Corridor);
	NavW1ABakeAllTiles(*Nav, Corridor);

	Maho::FNavPathResult CornerPath;
	Expect(Nav->FindPath(Maho::FVec3{ 3.0f, 0.0f, 4.0f }, Maho::FVec3{ 16.0f, 0.0f, 26.0f },
			   CornerPath)
			&& CornerPath.bFound,
		"Wave1A.Nav: a path through the L-shaped corridor exists");
	const float AnalyticCorner = std::sqrt(9.0f * 9.0f + 4.0f * 4.0f)
		+ std::sqrt(4.0f * 4.0f + 18.0f * 18.0f);
	Expect(CornerPath.Waypoints.size() <= 5u,
		"Wave1A.Nav: HARD: the funnel collapsed the corridor into at most five corner points (a raw cell "
		"chain would be dozens)");
	Expect(CornerPath.TotalLength >= AnalyticCorner - 1.0f
			&& CornerPath.TotalLength <= AnalyticCorner + 6.0f,
		"Wave1A.Nav: HARD: the pulled path length matches the analytic shortest path around the corner");
	bool bTouchesCorner = false;
	for (const Maho::FVec3& Point : CornerPath.Waypoints)
	{
		if (Point.X > 10.5f && Point.X < 14.5f && Point.Z > 5.5f && Point.Z < 9.5f)
		{
			bTouchesCorner = true;
			break;
		}
	}
	Expect(bTouchesCorner,
		"Wave1A.Nav: HARD: the pulled path really rounds the inner corner of the L (that is what makes "
		"the length minimal)");
	{
		float CorridorMin = 0.0f;
		float CorridorMax = 0.0f;
		Expect(NavW1APathHeights(CornerPath, CorridorMin, CorridorMax)
				&& NavW1ANear(CorridorMin, 0.0f, 1.0e-3f) && NavW1ANear(CorridorMax, 0.0f, 1.0e-3f),
			"Wave1A.Nav: every corridor waypoint stays on the flat floor");
	}

	// ===========================================================================
	// 6) AREA COST: Road vs Mud rerouting, and the filter can flip the decision back
	// ===========================================================================
	Nav->Clear();
	std::vector<Maho::FNavAreaTriangle> Fork;
	NavW1ABuildForkWorld(Fork);
	NavW1ABakeAllTiles(*Nav, Fork);

	const Maho::FNavMeshStats ForkStats = Nav->GetNavMeshStats();
	Expect(ForkStats.PolyCount >= 3u,
		"Wave1A.Nav: HARD: the area-homogeneous region growth split the fork into separate Default / "
		"Mud / Road polygons");

	Maho::FNavQueryFilter DefaultFilter;
	Maho::FNavPathResult  MudAvoiding;
	Expect(Nav->FindPathFiltered(Maho::FVec3{ 2.0f, 0.0f, 16.0f },
			   Maho::FVec3{ 58.0f, 0.0f, 16.0f }, DefaultFilter, MudAvoiding)
			&& MudAvoiding.bFound,
		"Wave1A.Nav: the filtered fork query found a path");
	Expect(NavW1AMaxAbsZ(MudAvoiding) > 24.0f,
		"Wave1A.Nav: HARD: the default Road/Mud weights send the path north around the Mud strip (it "
		"reaches the Road band at |z| > 24)");
	Expect(MudAvoiding.TotalLength > 56.0f,
		"Wave1A.Nav: HARD: avoiding the Mud costs real distance (the detour is longer than the 56 m "
		"straight line), which is exactly what AreaCost buys");

	Maho::FNavQueryFilter MudLover;
	MudLover.AreaCosts[static_cast<std::size_t>(Maho::ENavAreaType::Mud)] = 0.25f;
	Maho::FNavPathResult ThroughMud;
	Expect(Nav->FindPathFiltered(Maho::FVec3{ 2.0f, 0.0f, 16.0f },
			   Maho::FVec3{ 58.0f, 0.0f, 16.0f }, MudLover, ThroughMud)
			&& ThroughMud.bFound,
		"Wave1A.Nav: the Mud-friendly filter still finds a path");
	Expect(NavW1AMaxAbsZ(ThroughMud) < 24.0f
			&& ThroughMud.TotalLength < MudAvoiding.TotalLength,
		"Wave1A.Nav: HARD: cheapening Mud FLIPS the answer back to the straight line through it (the same "
		"geometry, only the filter changed)");

	Maho::FNavQueryFilter ForbidEverything = DefaultFilter;
	ForbidEverything.MaxAreaCost          = 0.5f;
	Maho::FNavPathResult PrunedPath;
	Expect(!Nav->FindPathFiltered(Maho::FVec3{ 2.0f, 0.0f, 16.0f },
			   Maho::FVec3{ 58.0f, 0.0f, 16.0f }, ForbidEverything, PrunedPath),
		"Wave1A.Nav: HARD: minimum-cost pruning reports an unreachable goal when every area is forbidden");

	Maho::FNavQueryFilter NoOffMesh = DefaultFilter;
	NoOffMesh.bUseOffMeshLinks     = false;
	Maho::FNavPathResult NoLinkPath;
	Expect(Nav->FindPathFiltered(Maho::FVec3{ 2.0f, 0.0f, 16.0f },
			   Maho::FVec3{ 58.0f, 0.0f, 16.0f }, NoOffMesh, NoLinkPath),
		"Wave1A.Nav: a filter that disables off-mesh links still answers normally");

	// ===========================================================================
	// 7) LEGACY API COMPATIBILITY (the pre-W1A.3 contract must still hold bit for bit)
	// ===========================================================================
	Nav->Clear();
	std::array<Maho::FNavInputTriangle, 2> LegacyFloor{};
	LegacyFloor[0].A = Maho::FVec3{ -2.0f, 0.0f, -2.0f };
	LegacyFloor[0].B = Maho::FVec3{ 66.0f, 0.0f, -2.0f };
	LegacyFloor[0].C = Maho::FVec3{ 66.0f, 0.0f, 66.0f };
	LegacyFloor[1].A = Maho::FVec3{ -2.0f, 0.0f, -2.0f };
	LegacyFloor[1].B = Maho::FVec3{ 66.0f, 0.0f, 66.0f };
	LegacyFloor[1].C = Maho::FVec3{ -2.0f, 0.0f, 66.0f };
	Expect(Nav->BuildTileFromTriangles(0, 0, LegacyFloor)
			&& Nav->BuildTileFromTriangles(1, 0, LegacyFloor)
			&& Nav->BuildTileFromTriangles(0, 1, LegacyFloor)
			&& Nav->BuildTileFromTriangles(1, 1, LegacyFloor),
		"Wave1A.Nav: the legacy BuildTileFromTriangles overload still bakes a plain height field");

	Maho::FNavPathResult LegacyPath;
	Expect(Nav->FindPath(Maho::FVec3{ 2.0f, 0.0f, 2.0f }, Maho::FVec3{ 60.0f, 0.0f, 60.0f },
			   LegacyPath)
			&& LegacyPath.bFound && LegacyPath.Waypoints.size() == 2u,
		"Wave1A.Nav: HARD: the legacy straight-line query still collapses to exactly two waypoints");
	const float LegacyDirect = std::sqrt(58.0f * 58.0f + 58.0f * 58.0f);
	Expect(LegacyPath.TotalLength >= LegacyDirect - 2.0f
			&& LegacyPath.TotalLength <= LegacyDirect + 4.0f,
		"Wave1A.Nav: the legacy path length still matches the direct distance");
	Expect(Nav->IsPointWalkable(Maho::FVec3{ 5.0f, 0.2f, 31.0f })
			&& !Nav->IsPointWalkable(Maho::FVec3{ 5.0f, 2.0f, 5.0f }),
		"Wave1A.Nav: the legacy IsPointWalkable step band is unchanged");

	// An empty tile is authored but reports no walkable surface (a rebuild cannot resurrect stale floor).
	Expect(!Nav->BuildTileFromAreaTriangles(9, 9, std::span<const Maho::FNavAreaTriangle>{})
			&& Nav->GetTileCount() == 5u,
		"Wave1A.Nav: an empty tile is stored but reports no walkable surface");
	Expect(!Nav->IsPointWalkable(Maho::FVec3{ 292.0f, 0.0f, 292.0f }),
		"Wave1A.Nav: the empty tile answers not-walkable everywhere");

	Nav->Clear();
	Expect(Nav->GetTileCount() == 0u && Nav->GetDirtyTileCount() == 0u
			&& Nav->GetNavMeshStats().PolyCount == 0u && Nav->GetNavMeshStats().SpanCount == 0u,
		"Wave1A.Nav: Clear() emptied the tiles, the polygons and the stats");

	Modules.UninstallAll();
	Expect(Maho::GetNavigationService() == nullptr && Modules.InstalledCount() == 0u,
		"Wave1A.Nav: the module uninstalled cleanly (no dangling service pointer)");
}

} // namespace MahoSandboxNavWave1A
