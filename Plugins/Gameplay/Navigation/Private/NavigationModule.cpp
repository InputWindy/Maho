/// @file
/// @brief Anonymous `Navigation.dll`: the deterministic CPU tiled navmesh mechanism behind
///        `INavigationService`, built as a UE 5.6 Recast/Detour style pipeline.
///
/// Structure (why it is shaped this way):
///   - **Tile = one compact multi-span height field + its bake input.** A `FNavTile` keeps the
///     area-tagged triangles it was baked from, so `RebuildDirtyTiles` can re-run the whole pipeline for
///     one tile without the caller re-submitting geometry. That is the whole incremental story: no
///     scene graph, no octree.
///   - **Conservative multi-span voxelization, not a 2.5D heightmap.** Every triangle is clipped against
///     every XZ cell it touches (Sutherland-Hodgman), which yields the exact `[minY, maxY]` interval the
///     triangle occupies inside that cell. Intervals are merged into disjoint solid spans per column, so
///     a bridge deck over a tunnel floor produces TWO spans instead of "the highest surface wins". The
///     free head room of a span (`next solid bottom - this span top`) is what `AgentHeight` filters on:
///     a 0.25 m deck underside is never a floor, while the tunnel floor under the same column keeps its
///     3.5 m of head room and stays walkable.
///   - **Recast's filtering order.** clearance (`rcBuildCompactHeightfield`) -> ledge filter
///     (`rcFilterLedgeSpans`: a layer whose accessible neighbour drops by more than `MaxStepHeight` is a
///     ledge) -> dynamic obstacle stamping -> layer-aware `AgentRadius` erosion
///     (`rcErodeWalkableArea`) -> final 4-direction connections (`top - bot >= AgentHeight &&
///     |dy| <= step allowance`).
///   - **The polygon pipeline is the real thing, per tile:** 2-pass Chamfer distance field
///     (`rcBuildDistanceField`) -> area-homogeneous watershed regions seeded by distance maxima
///     (`rcBuildRegions`) -> boundary walk + Douglas-Peucker simplification (`rcBuildContours`) ->
///     ear-clipped triangulation merged greedily into CONVEX polygons of at most 6 vertices
///     (`rcBuildPolyMesh`), with exact per-edge adjacency, cross-tile portals and off-mesh links.
///   - **Polygon A* on a flat node pool + index heap.** No `std::map` / `std::set` on the hot path: the
///     node pool is one `std::vector<FNavSearchNode>` indexed by global polygon index and the open set is
///     a binary heap of node indices ordered by `(f, index)`, so a cost tie can never resolve by pointer
///     or hash order. The path is then straightened by the portal funnel
///     (`dtNavMeshQuery::findStraightPath`), which is why a straight run is exactly two waypoints.
///   - **Avoidance is sampling ORCA.** A fixed candidate fan (preferred, 32 rotations at two speeds, stop)
///     is scored against the reciprocal time-to-collision of every neighbour and the cheapest wins, which
///     is deterministic, allocation-free per agent and needs no linear-programming solver.
///
/// No runtime dependency: the service is plain CPU geometry, so it installs FIRST in any batch and works
/// in a process that never installed Log (the log macros are null-service safe).
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <Navigation/INavigation.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace
{

using Maho::ENavAreaType;
using Maho::FNavAreaTriangle;
using Maho::FNavInputTriangle;
using Maho::FNavMeshStats;
using Maho::FNavObstacleBox;
using Maho::FNavOffMeshLinkDesc;
using Maho::FNavPathResult;
using Maho::FNavQueryFilter;
using Maho::FNavTileConfig;
using Maho::FRvoAgentDesc;
using Maho::FVec3;
using Maho::KNavAreaTypeCount;

// ---- limits ---------------------------------------------------------------------------------------

/// @brief Upper bound on cells per tile edge (`TileSizeMeters / CellSizeMeters` is clamped to it).
inline constexpr std::int32_t KNavMaxCellsPerTile = 256;

/// @brief Upper bound on polygon expansions in one A*, so an unreachable goal terminates bounded.
inline constexpr std::int32_t KNavMaxVisitedNodes = 65536;

/// @brief Upper bound on walkable layers kept per column (a bridge over a tunnel is two).
inline constexpr std::int32_t KNavMaxSpanLayers = 8;

/// @brief Maximum vertices of one convex navmesh polygon (Recast's `rcBuildPolyMesh` default is 6).
inline constexpr std::int32_t KNavMaxPolyVerts = 6;

/// @brief Angular resolution of the avoidance candidate fan (times two speeds, plus two extras).
inline constexpr int KNavAvoidanceAngleSamples = 32;

/// @brief Weight of the "stay close to the velocity you already have" term (damps left/right chatter).
inline constexpr float KNavSmoothingWeight = 1.0f;

/// @brief Weight of one predicted collision, in units of `MaxSpeed^2` (NOT of "cost").
///
/// The avoidance cost is a sum of two SQUARED SPEEDS -- `|candidate - preferred|^2` plus
/// `KNavSmoothingWeight * |candidate - current|^2` -- so a collision term added as a bare number changed its
/// meaning with the agent's speed: it outweighed the worst deviation at `MaxSpeed = 2 m/s` and disappeared
/// into the noise at `20 m/s` (the fan spans speeds, not costs). The term is therefore multiplied by the
/// agent's own `MaxSpeed^2`, the same quadratic scale the deviation is measured in, and the factor below is
/// dimensionless.
///
/// The factor is DERIVED, not tuned. Every candidate the fan produces is at most `MaxSpeed` long, so the
/// largest deviation any legal candidate can pay is a full reversal, `|2 * MaxSpeed|^2 = 4 * MaxSpeed^2`; the
/// largest chatter term is that same `4 * MaxSpeed^2` times `KNavSmoothingWeight`. Their sum is the largest
/// cost a collision-free candidate can ever accrue, so a maximum-severity, imminent collision
/// (`Severity = 1`, `TimeToClosest = 0`) must cost exactly that much to TIE the worst legal detour and beat
/// everything milder -- otherwise an agent prefers a straight line into a neighbour over a mild detour.
/// Anything larger would let a near-miss (small `Severity`) dominate the ranking, which is the opposite bug.
inline constexpr float KNavCollisionCostFactor = 4.0f * (1.0f + KNavSmoothingWeight);

/// @brief Below this a length / squared length is treated as "degenerate".
inline constexpr float KNavTiny = 1.0e-8f;

/// @brief Slack added to the `MaxStepHeight` comparisons (float noise at a shared cell edge).
inline constexpr float KNavStepSlack = 1.0e-4f;

/// @brief Barycentric "on the triangle" slack (a cell centre exactly on an edge still counts).
inline constexpr float KNavEdgeSlack = 1.0e-5f;

/// @brief How far (metres) `FindPath` may look for a walkable layer around a blocked endpoint.
inline constexpr float KNavSnapRadiusMeters = 2.0f;

/// @brief Head room assigned to a span with no solid above it (keeps the span struct finite).
inline constexpr float KNavOpenSkyHeight = 1.0e5f;

/// @brief Douglas-Peucker tolerance of the contour simplification, in cell units (`rcBuildContours`).
inline constexpr float KNavContourMaxError = 1.3f;

/// @brief Tolerance of the funnel's left/right crossing tests (a collinear apex must NOT be a crossing).
inline constexpr float KNavFunnelEpsilon = 1.0e-5f;

/// @brief Neighbour direction offsets: 0 = -X, 1 = +X, 2 = -Z, 3 = +Z (Recast's `rcGetDirOffset*`).
inline constexpr std::int32_t KNavDirOffsetX[4] = { -1, 1, 0, 0 };
inline constexpr std::int32_t KNavDirOffsetZ[4] = { 0, 0, -1, 1 };

// ---- value types ----------------------------------------------------------------------------------

/// @brief The effective (validated) grid parameters derived from `FNavTileConfig`.
struct FNavGrid
{
	float        TileSize      = 32.0f;
	float        CellSize      = 0.5f;
	float        AgentRadius   = 0.4f;
	float        AgentHeight   = 1.8f;
	float        MaxStepHeight = 0.35f;
	float        SlopeCos      = 0.70710678f;
	/// Rise over one metre of run for `MaxWalkableSlopeDeg`: a slope's own climb is not a step.
	float        SlopeTan      = 1.0f;
	std::int32_t CellsPerTile  = 64;

	/// @brief The largest height change between two neighbours `HorizontalRun` metres apart that is
	///        still a STEP (`MaxStepHeight`) and not a wall (`+ run * tan(slopeLimit)`).
	[[nodiscard]] float StepAllowance(float HorizontalRun) const noexcept
	{
		return MaxStepHeight + HorizontalRun * SlopeTan;
	}
};

/// @brief A lattice coordinate pair (ordered, so it can key a `std::map` / `std::set`).
using FCellKey = std::pair<std::int32_t, std::int32_t>;

/// @brief One walkable layer of one XZ column (Recast's `rcCompactSpan`, with exact heights).
///
/// `MinY` is the floor the agent stands on and `MaxY` is the ceiling of that layer's free space
/// (`KNavOpenSkyHeight` above the floor when nothing is overhead). `Connections[dir]` is the neighbour
/// span index inside the same tile, or `-1`.
struct FNavSpan
{
	float        MinY            = 0.0f;
	float        MaxY            = 0.0f;
	ENavAreaType AreaType        = ENavAreaType::Default;
	std::int32_t RegionId        = 0;
	std::int32_t Connections[4]  = { -1, -1, -1, -1 };
	std::int32_t PolyIndex       = -1;
	std::uint8_t bWalkable       = 0;
};

/// @brief One convex navmesh polygon (at most `KNavMaxPolyVerts` vertices, CCW seen from +Y).
struct FNavPoly
{
	FVec3        Verts[KNavMaxPolyVerts]{};
	std::int32_t VertCount = 0;
	ENavAreaType AreaType  = ENavAreaType::Default;
	float        MinY      = 0.0f;
	float        MaxY      = 0.0f;
	float        CenterX   = 0.0f;
	float        CenterZ   = 0.0f;
	/// @brief Head of this polygon's portal chain, as an index into the OWNING tile's `FNavTile::Links`
	///        array (`-1` == no portal).
	///
	/// A CHAIN, not a fixed array. The previous shape was `Links[16]` plus a silent `return` on overflow,
	/// which DROPPED real portals: how many neighbours a polygon has is a property of the geometry (a Mud
	/// strip with three bridges over it, cut by two tile seams, has more than sixteen), so a cap turned some
	/// paths unreachable with no signal anywhere. Detour has no per-polygon cap either: `dtPoly::firstLink`
	/// is an index into a per-tile `links` array that is sized from the tile's own link count
	/// (`DetourNavMesh.h:205-208`, `DetourNavMesh.cpp:1919,1938`), and the portal records themselves are
	/// chained through `dtLink::next` (`DetourNavMesh.h:252-259`).
	std::int32_t FirstLink = -1;
};

/// @brief One portal from a polygon to a neighbour (the shared segment, clipped to the overlap).
struct FNavLink
{
	std::int32_t PolyBLocal  = -1; ///< Local polygon index inside the same tile (`-1` when cross-tile).
	std::int32_t PolyBGlobal = -1;
	FVec3        PortalA{};
	FVec3        PortalB{};
	std::uint8_t bCrossTile  = 0;
	/// @brief The NEXT portal of the same polygon (`-1` ends the chain) -- Detour's `dtLink::next`.
	std::int32_t Next        = -1;
};

/// @brief One watershed region of a tile (area-homogeneous by construction).
struct FNavRegionInfo
{
	ENavAreaType AreaType  = ENavAreaType::Default;
	std::int32_t SpanCount = 0;
};

/// @brief One authored tile: its bake input plus the produced compact height field and polygon mesh.
struct FNavTile
{
	std::vector<FNavAreaTriangle> SourceTriangles;
	std::vector<std::int32_t>     CellSpanStart; ///< per cell: first span index, size Cells*Cells+1
	std::vector<FNavSpan>         Spans;         ///< compact multi-span height field
	std::vector<FNavRegionInfo>   Regions;       ///< watershed regions (index 0 is unused / empty)
	std::vector<FNavPoly>         Polys;         ///< convex polygon mesh
	std::vector<FNavLink>         Links;         ///< portals emitted by this tile's polygons
	std::int32_t                  FirstGlobalPoly = 0;
};

/// @brief A global polygon reference (global index -> tile + local index).
struct FNavPolyRef
{
	std::int32_t TileX     = 0;
	std::int32_t TileZ     = 0;
	std::int32_t LocalPoly = 0;
};

/// @brief Flattened query view of one polygon (built once per relink, read by const queries).
struct FNavQueryPoly
{
	float        CenterX   = 0.0f;
	float        CenterZ   = 0.0f;
	float        MinY      = 0.0f;
	float        MaxY      = 0.0f;
	ENavAreaType AreaType  = ENavAreaType::Default;
	std::int32_t LinkBegin = 0;
	std::int32_t LinkCount = 0;
};

/// @brief Flattened query view of one portal.
struct FNavQueryLink
{
	std::int32_t PolyB = -1;
	FVec3        PortalA{};
	FVec3        PortalB{};
	float        Cost  = 0.0f;
};

/// @brief The whole polygon graph flattened for the A* (rebuilt by `RelinkAll`).
struct FNavQueryMesh
{
	std::vector<FNavQueryPoly> Polys;
	std::vector<FNavQueryLink> Links;
};

/// @brief One directional off-mesh link resolved against the current mesh.
struct FNavResolvedLink
{
	std::int32_t PolyA = -1;
	std::int32_t PolyB = -1;
	FVec3        Start{};
	FVec3        End{};
	float        Cost  = 0.0f;
};

/// @brief Per-polygon A* node of the flat pool.
struct FNavSearchNode
{
	float        F          = 0.0f;
	float        G          = 0.0f;
	float        EntryX     = 0.0f;
	float        EntryZ     = 0.0f;
	std::int32_t Parent     = -1;
	std::int32_t ViaOffMesh = -1;
	std::uint8_t bClosed    = 0;
};

/// @brief One 2D point in the XZ plane (bake scratch).
struct FVec2XZ
{
	float X = 0.0f;
	float Z = 0.0f;
};

/// @brief One voxelized surface interval of a column (before spans are compacted).
struct FNavSurface
{
	float        Y0          = 0.0f; ///< bottom of the solid interval
	float        Y1          = 0.0f; ///< top of the solid interval (the surface an agent could stand on)
	ENavAreaType AreaType    = ENavAreaType::Default;
	std::uint8_t bSlopeLegal = 0;    ///< whether the surface at `Y1` satisfies the walkable slope limit
};

/// @brief One simplified contour vertex (integer cell-corner coordinates plus its resolved height).
struct FNavContourVertex
{
	std::int32_t X = 0;
	std::int32_t Z = 0;
	float        Y = 0.0f;
};

/// @brief One ordered portal fed into the funnel.
struct FNavPortal
{
	FVec3 Left{};
	FVec3 Right{};
};

/// @brief The verdict on one avoidance candidate: what it costs and how much room it leaves.
///
/// `MinClearance` is the smallest predicted `distance - combinedRadius` over every neighbour inside the
/// planning horizon (`+infinity` when nothing is in the way). A candidate with `MinClearance >= 0` is
/// FEASIBLE, and feasibility outranks cost -- that is the half-plane guarantee an ORCA solve encodes, kept
/// here as an exact test over a fixed candidate fan.
struct FAvoidanceEvaluation
{
	float Cost         = 0.0f;
	float MinClearance = std::numeric_limits<float>::infinity();
};

// ---- math helpers ---------------------------------------------------------------------------------

[[nodiscard]] bool IsFinite3(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

[[nodiscard]] std::int32_t ClampInt(std::int32_t Value, std::int32_t Low, std::int32_t High) noexcept
{
	return Value < Low ? Low : (Value > High ? High : Value);
}

[[nodiscard]] float ClampFloat(float Value, float Low, float High) noexcept
{
	return Value < Low ? Low : (Value > High ? High : Value);
}

/// @brief Floor division that rounds towards negative infinity (C++ `/` truncates towards zero).
[[nodiscard]] std::int32_t FloorDiv(std::int32_t Value, std::int32_t Divisor) noexcept
{
	std::int32_t Quotient = Value / Divisor;
	if ((Value % Divisor != 0) && ((Value < 0) != (Divisor < 0)))
	{
		--Quotient;
	}
	return Quotient;
}

/// @brief 2D cross product in the XZ plane (`Ax*Bz - Az*Bx`).
[[nodiscard]] float Cross2XZ(float Ax, float Az, float Bx, float Bz) noexcept
{
	return Ax * Bz - Az * Bx;
}

/// @brief Detour's `dtTriArea2D`: positive when `C` is left of `A -> B` in the XZ plane.
[[nodiscard]] float TriArea2XZ(const FVec3& A, const FVec3& B, const FVec3& C) noexcept
{
	return (B.X - A.X) * (C.Z - A.Z) - (C.X - A.X) * (B.Z - A.Z);
}

[[nodiscard]] bool NearlyEqual3(const FVec3& Left, const FVec3& Right,
	float Epsilon = 1.0e-4f) noexcept
{
	return std::fabs(Left.X - Right.X) <= Epsilon && std::fabs(Left.Y - Right.Y) <= Epsilon
		&& std::fabs(Left.Z - Right.Z) <= Epsilon;
}

[[nodiscard]] float DistanceXZ(float Ax, float Az, float Bx, float Bz) noexcept
{
	const float DeltaX = Bx - Ax;
	const float DeltaZ = Bz - Az;
	return std::sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);
}

/// @brief Signed area (twice) of an XZ polygon; positive for a CCW loop.
[[nodiscard]] float PolygonArea2XZ(std::span<const FVec2XZ> Points) noexcept
{
	float             Area  = 0.0f;
	const std::size_t Count = Points.size();
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FVec2XZ& Current = Points[Index];
		const FVec2XZ& Next    = Points[(Index + 1) % Count];
		Area += Current.X * Next.Z - Next.X * Current.Z;
	}
	return Area;
}

[[nodiscard]] float AreaCostOf(const FNavQueryFilter& Filter, ENavAreaType AreaType) noexcept
{
	const std::size_t Index = static_cast<std::size_t>(AreaType);
	return Index < KNavAreaTypeCount ? Filter.AreaCosts[Index] : 1.0f;
}

[[nodiscard]] constexpr bool IsBlockedArea(ENavAreaType AreaType) noexcept
{
	return AreaType == ENavAreaType::Blocked;
}

[[nodiscard]] std::size_t CellIndexOf(std::int32_t CellX, std::int32_t CellZ,
	std::int32_t CellsPerTile) noexcept
{
	return static_cast<std::size_t>(CellZ) * static_cast<std::size_t>(CellsPerTile)
		+ static_cast<std::size_t>(CellX);
}

/// @brief Sutherland-Hodgman clip of an XZ polygon against an axis-aligned box.
/// @return The number of points written to `Out` (0 when the polygon is entirely outside).
[[nodiscard]] std::int32_t ClipPolygonToBox(std::span<const FVec2XZ> In, float MinX, float MinZ,
	float MaxX, float MaxZ, std::array<FVec2XZ, 16>& Out) noexcept
{
	if (In.empty() || In.size() >= 15)
	{
		return 0;
	}

	std::array<FVec2XZ, 16> Buffer{};
	std::int32_t            Count = static_cast<std::int32_t>(In.size());
	for (std::int32_t Index = 0; Index < Count; ++Index)
	{
		Buffer[static_cast<std::size_t>(Index)] = In[static_cast<std::size_t>(Index)];
	}

	for (std::int32_t Plane = 0; Plane < 4 && Count > 0; ++Plane)
	{
		std::array<FVec2XZ, 16> Next{};
		std::int32_t            NextCount = 0;

		for (std::int32_t Index = 0; Index < Count; ++Index)
		{
			const FVec2XZ P = Buffer[static_cast<std::size_t>(Index)];
			const FVec2XZ Q = Buffer[static_cast<std::size_t>((Index + 1) % Count)];

			float PDist = 0.0f;
			float QDist = 0.0f;
			switch (Plane)
			{
			case 0:
				PDist = P.X - MinX;
				QDist = Q.X - MinX;
				break;
			case 1:
				PDist = MaxX - P.X;
				QDist = MaxX - Q.X;
				break;
			case 2:
				PDist = P.Z - MinZ;
				QDist = Q.Z - MinZ;
				break;
			default:
				PDist = MaxZ - P.Z;
				QDist = MaxZ - Q.Z;
				break;
			}

			const bool bPInside = PDist >= 0.0f;
			const bool bQInside = QDist >= 0.0f;

			if (bPInside && NextCount < 16)
			{
				Next[static_cast<std::size_t>(NextCount)] = P;
				++NextCount;
			}

			if (bPInside != bQInside && NextCount < 16)
			{
				const float Denom = PDist - QDist;
				if (std::fabs(Denom) > 1.0e-12f)
				{
					const float Ratio = PDist / Denom;
					Next[static_cast<std::size_t>(NextCount)] =
						FVec2XZ{ P.X + (Q.X - P.X) * Ratio, P.Z + (Q.Z - P.Z) * Ratio };
					++NextCount;
				}
			}
		}

		Count  = NextCount;
		Buffer = Next;
	}

	for (std::int32_t Index = 0; Index < Count; ++Index)
	{
		Out[static_cast<std::size_t>(Index)] = Buffer[static_cast<std::size_t>(Index)];
	}
	return Count;
}

/// @brief Interpolates the triangle plane's height at an XZ point (`A.Y` for a vertical triangle).
[[nodiscard]] float PlaneYAt(const FNavInputTriangle& Triangle, const FVec3& Normal, float X,
	float Z) noexcept
{
	if (std::fabs(Normal.Y) <= 1.0e-6f)
	{
		return Triangle.A.Y;
	}
	return Triangle.A.Y - (Normal.X * (X - Triangle.A.X) + Normal.Z * (Z - Triangle.A.Z)) / Normal.Y;
}

// ---- bake stage 1: conservative multi-span voxelization --------------------------------------------

/// @brief Rasterizes every triangle into the exact `[minY, maxY]` interval it occupies inside each cell.
///
/// The cell overlap is decided by clipping the triangle's XZ projection against the cell square, which is
/// what makes a head-on wall (a vertical triangle, whose XZ projection is a line) block every cell it
/// crosses, while a triangle that merely touches a cell border contributes nothing.
void RasterizeTileSurfaces(const FNavGrid& InGrid, const FCellKey& Key,
	std::span<const FNavAreaTriangle> Triangles, std::vector<std::vector<FNavSurface>>& OutColumns)
{
	const std::int32_t Cells = InGrid.CellsPerTile;
	OutColumns.clear();
	OutColumns.resize(static_cast<std::size_t>(Cells) * static_cast<std::size_t>(Cells));

	const float OriginX = static_cast<float>(Key.first) * InGrid.TileSize;
	const float OriginZ = static_cast<float>(Key.second) * InGrid.TileSize;

	for (const FNavAreaTriangle& Tagged : Triangles)
	{
		const FNavInputTriangle& Triangle = Tagged.Triangle;
		if (!IsFinite3(Triangle.A) || !IsFinite3(Triangle.B) || !IsFinite3(Triangle.C))
		{
			continue;
		}

		const FVec3  EdgeAB   = Triangle.B - Triangle.A;
		const FVec3  EdgeAC   = Triangle.C - Triangle.A;
		const FVec3  Normal   = EdgeAB.Cross(EdgeAC);
		const float  LengthSq = Normal.LengthSq();
		if (!(LengthSq > KNavTiny))
		{
			continue; // degenerate triangle
		}
		const float NormalY     = Normal.Y / std::sqrt(LengthSq);
		const bool  bSlopeLegal = std::fabs(NormalY) >= InGrid.SlopeCos;
		const bool  bVertical   = std::fabs(NormalY) <= 1.0e-4f;

		const float MinX = std::min(std::min(Triangle.A.X, Triangle.B.X), Triangle.C.X);
		const float MaxX = std::max(std::max(Triangle.A.X, Triangle.B.X), Triangle.C.X);
		const float MinZ = std::min(std::min(Triangle.A.Z, Triangle.B.Z), Triangle.C.Z);
		const float MaxZ = std::max(std::max(Triangle.A.Z, Triangle.B.Z), Triangle.C.Z);

		const std::int32_t RawMinX = static_cast<std::int32_t>(
			std::floor((MinX - OriginX) / InGrid.CellSize));
		const std::int32_t RawMaxX = static_cast<std::int32_t>(
			std::floor((MaxX - OriginX) / InGrid.CellSize));
		const std::int32_t RawMinZ = static_cast<std::int32_t>(
			std::floor((MinZ - OriginZ) / InGrid.CellSize));
		const std::int32_t RawMaxZ = static_cast<std::int32_t>(
			std::floor((MaxZ - OriginZ) / InGrid.CellSize));

		if (RawMaxX < 0 || RawMinX >= Cells || RawMaxZ < 0 || RawMinZ >= Cells)
		{
			continue;
		}

		const std::int32_t MinCellX = ClampInt(RawMinX, 0, Cells - 1);
		const std::int32_t MaxCellX = ClampInt(RawMaxX, 0, Cells - 1);
		const std::int32_t MinCellZ = ClampInt(RawMinZ, 0, Cells - 1);
		const std::int32_t MaxCellZ = ClampInt(RawMaxZ, 0, Cells - 1);

		const std::array<FVec2XZ, 3> Projection{ { { Triangle.A.X, Triangle.A.Z },
			{ Triangle.B.X, Triangle.B.Z }, { Triangle.C.X, Triangle.C.Z } } };

		const float TriMinY = std::min(std::min(Triangle.A.Y, Triangle.B.Y), Triangle.C.Y);
		const float TriMaxY = std::max(std::max(Triangle.A.Y, Triangle.B.Y), Triangle.C.Y);

		std::array<FVec2XZ, 16> Clipped{};

		for (std::int32_t CellZ = MinCellZ; CellZ <= MaxCellZ; ++CellZ)
		{
			for (std::int32_t CellX = MinCellX; CellX <= MaxCellX; ++CellX)
			{
				const float CellMinX = OriginX + static_cast<float>(CellX) * InGrid.CellSize;
				const float CellMinZ = OriginZ + static_cast<float>(CellZ) * InGrid.CellSize;

				const std::int32_t Count = ClipPolygonToBox(Projection, CellMinX - KNavEdgeSlack,
					CellMinZ - KNavEdgeSlack, CellMinX + InGrid.CellSize + KNavEdgeSlack,
					CellMinZ + InGrid.CellSize + KNavEdgeSlack, Clipped);
				if (Count < 2)
				{
					continue;
				}

				float Y0 = 0.0f;
				float Y1 = 0.0f;

				if (bVertical)
				{
					// A vertical triangle's projection is a line: its whole vertical extent is solid.
					Y0 = TriMinY;
					Y1 = TriMaxY;
				}
				else
				{
					const std::span<const FVec2XZ> ClippedSpan(Clipped.data(),
						static_cast<std::size_t>(Count));
					if (std::fabs(PolygonArea2XZ(ClippedSpan)) <= KNavTiny)
					{
						continue; // the triangle only touches this cell's border
					}

					Y0 = std::numeric_limits<float>::infinity();
					Y1 = -std::numeric_limits<float>::infinity();
					for (std::int32_t Index = 0; Index < Count; ++Index)
					{
						const FVec2XZ& Point = Clipped[static_cast<std::size_t>(Index)];
						const float    Y     = PlaneYAt(Triangle, Normal, Point.X, Point.Z);
						Y0                   = std::min(Y0, Y);
						Y1                   = std::max(Y1, Y);
					}
				}

				if (!(Y1 > Y0))
				{
					const float Mid = 0.5f * (Y0 + Y1);
					Y0              = Mid;
					Y1              = Mid;
				}

				FNavSurface Surface;
				Surface.Y0          = Y0;
				Surface.Y1          = Y1;
				Surface.AreaType    = Tagged.AreaType;
				Surface.bSlopeLegal = bSlopeLegal ? 1 : 0;
				OutColumns[CellIndexOf(CellX, CellZ, Cells)].push_back(Surface);
			}
		}
	}
}

// ---- bake stage 2: compact multi-span height field --------------------------------------------------

/// @brief Merges a column's surface intervals into disjoint solid spans and keeps the walkable layers
///        whose head room satisfies `AgentHeight` (Recast's `rcBuildCompactHeightfield`).
void BuildTileSpans(const FNavGrid& InGrid, std::vector<std::vector<FNavSurface>>& Columns,
	std::vector<FNavSpan>& OutSpans, std::vector<std::int32_t>& OutCellSpanStart)
{
	const std::int32_t Cells             = InGrid.CellsPerTile;
	const std::size_t  Count             = static_cast<std::size_t>(Cells) * static_cast<std::size_t>(Cells);
	const float        RequiredClearance = InGrid.AgentHeight - KNavStepSlack;

	OutSpans.clear();
	OutCellSpanStart.assign(Count + 1, 0);

	std::vector<FNavSurface> Sorted;
	std::vector<FNavSurface> Solid;

	for (std::size_t Cell = 0; Cell < Count; ++Cell)
	{
		OutCellSpanStart[Cell] = static_cast<std::int32_t>(OutSpans.size());

		std::vector<FNavSurface>& Surfaces = Columns[Cell];
		if (Surfaces.empty())
		{
			continue;
		}

		Sorted = Surfaces;
		std::sort(Sorted.begin(), Sorted.end(),
			[](const FNavSurface& Left, const FNavSurface& Right) noexcept
			{
				if (Left.Y0 != Right.Y0)
				{
					return Left.Y0 < Right.Y0;
				}
				if (Left.Y1 != Right.Y1)
				{
					return Left.Y1 < Right.Y1;
				}
				if (Left.AreaType != Right.AreaType)
				{
					return static_cast<std::uint8_t>(Left.AreaType)
						< static_cast<std::uint8_t>(Right.AreaType);
				}
				return Left.bSlopeLegal < Right.bSlopeLegal;
			});

		Solid.clear();
		for (const FNavSurface& Surface : Sorted)
		{
			if (!Solid.empty() && Surface.Y0 <= Solid.back().Y1 + KNavEdgeSlack)
			{
				FNavSurface& Current = Solid.back();
				if (Surface.Y1 >= Current.Y1)
				{
					// The new interval reaches at least as high: it now owns the top surface.
					Current.Y1          = Surface.Y1;
					Current.AreaType    = Surface.AreaType;
					Current.bSlopeLegal = Surface.bSlopeLegal;
				}
				continue;
			}
			Solid.push_back(Surface);
		}

		const std::int32_t SpanStart = static_cast<std::int32_t>(OutSpans.size());
		for (std::size_t Index = 0; Index < Solid.size(); ++Index)
		{
			const FNavSurface& SolidSpan = Solid[Index];
			if (SolidSpan.bSlopeLegal == 0)
			{
				continue; // the top of this solid is a wall / overhang cut, not a floor
			}

			const float FloorY   = SolidSpan.Y1;
			const float CeilingY = (Index + 1 < Solid.size()) ? Solid[Index + 1].Y0
															  : FloorY + KNavOpenSkyHeight;
			if (CeilingY - FloorY < RequiredClearance)
			{
				continue; // too low for the agent: a deck underside, a crawl space
			}
			if (static_cast<std::int32_t>(OutSpans.size()) - SpanStart >= KNavMaxSpanLayers)
			{
				continue; // pathological stacking: keep the lowest layers, deterministically
			}

			FNavSpan Compact;
			Compact.MinY      = FloorY;
			Compact.MaxY      = CeilingY;
			Compact.AreaType  = SolidSpan.AreaType;
			Compact.bWalkable = 1;
			OutSpans.push_back(Compact);
		}
	}

	OutCellSpanStart[Count] = static_cast<std::int32_t>(OutSpans.size());
}

/// @brief Rebuilds the 4-direction span connections (`top - bot >= AgentHeight && |dy| <= allowance`).
void BuildSpanConnections(const FNavGrid& InGrid, FNavTile& Tile)
{
	const std::int32_t Cells     = InGrid.CellsPerTile;
	const float        Allowance = InGrid.StepAllowance(InGrid.CellSize) + KNavStepSlack;

	for (std::int32_t CellZ = 0; CellZ < Cells; ++CellZ)
	{
		for (std::int32_t CellX = 0; CellX < Cells; ++CellX)
		{
			const std::size_t  Cell  = CellIndexOf(CellX, CellZ, Cells);
			const std::int32_t Begin = Tile.CellSpanStart[Cell];
			const std::int32_t End   = Tile.CellSpanStart[Cell + 1];

			for (std::int32_t Index = Begin; Index < End; ++Index)
			{
				FNavSpan& Span = Tile.Spans[static_cast<std::size_t>(Index)];
				for (std::int32_t Dir = 0; Dir < 4; ++Dir)
				{
					Span.Connections[Dir] = -1;
				}
				if (Span.bWalkable == 0)
				{
					continue;
				}

				for (std::int32_t Dir = 0; Dir < 4; ++Dir)
				{
					const std::int32_t NeighbourX = CellX + KNavDirOffsetX[Dir];
					const std::int32_t NeighbourZ = CellZ + KNavDirOffsetZ[Dir];
					if (NeighbourX < 0 || NeighbourZ < 0 || NeighbourX >= Cells || NeighbourZ >= Cells)
					{
						continue;
					}

					const std::size_t  NeighbourCell  = CellIndexOf(NeighbourX, NeighbourZ, Cells);
					const std::int32_t NeighbourBegin = Tile.CellSpanStart[NeighbourCell];
					const std::int32_t NeighbourEnd   = Tile.CellSpanStart[NeighbourCell + 1];

					for (std::int32_t Other = NeighbourBegin; Other < NeighbourEnd; ++Other)
					{
						const FNavSpan& Neighbour = Tile.Spans[static_cast<std::size_t>(Other)];
						if (Neighbour.bWalkable == 0)
						{
							continue;
						}
						const float Top = std::min(Span.MaxY, Neighbour.MaxY);
						const float Bot = std::max(Span.MinY, Neighbour.MinY);
						if (Top - Bot < InGrid.AgentHeight - KNavStepSlack)
						{
							continue;
						}
						if (std::fabs(Neighbour.MinY - Span.MinY) > Allowance)
						{
							continue;
						}
						Span.Connections[Dir] = Other;
						break;
					}
				}
			}
		}
	}
}

/// @brief Recast's `rcFilterLedgeSpans`: a layer whose reachable neighbour drops by more than
///        `MaxStepHeight` is a ledge, so no region is allowed to hang over a void.
void FilterLedgeSpans(const FNavGrid& InGrid, FNavTile& Tile)
{
	const std::int32_t Cells   = InGrid.CellsPerTile;
	const float        MaxDrop = InGrid.MaxStepHeight + KNavStepSlack;

	const std::size_t Count = Tile.Spans.size();
	std::vector<std::uint8_t> Snapshot(Count, 0);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		Snapshot[Index] = Tile.Spans[Index].bWalkable;
	}

	std::vector<std::uint8_t> Blocked(Count, 0);

	for (std::int32_t CellZ = 0; CellZ < Cells; ++CellZ)
	{
		for (std::int32_t CellX = 0; CellX < Cells; ++CellX)
		{
			const std::size_t Cell = CellIndexOf(CellX, CellZ, Cells);
			for (std::int32_t Index = Tile.CellSpanStart[Cell]; Index < Tile.CellSpanStart[Cell + 1];
				 ++Index)
			{
				const std::size_t Self = static_cast<std::size_t>(Index);
				if (Snapshot[Self] == 0)
				{
					continue;
				}
				const FNavSpan& Span = Tile.Spans[Self];

				bool bLedge = false;
				for (std::int32_t Dir = 0; Dir < 4 && !bLedge; ++Dir)
				{
					const std::int32_t NeighbourX = CellX + KNavDirOffsetX[Dir];
					const std::int32_t NeighbourZ = CellZ + KNavDirOffsetZ[Dir];
					if (NeighbourX < 0 || NeighbourZ < 0 || NeighbourX >= Cells || NeighbourZ >= Cells)
					{
						// Out-of-tile cells belong to the neighbouring tile's own bake; treating them as
						// walls here would carve a false seam along every tile border.
						continue;
					}

					const std::size_t NeighbourCell = CellIndexOf(NeighbourX, NeighbourZ, Cells);
					float             LowestFloor   = std::numeric_limits<float>::infinity();
					for (std::int32_t Other = Tile.CellSpanStart[NeighbourCell];
						 Other < Tile.CellSpanStart[NeighbourCell + 1]; ++Other)
					{
						if (Snapshot[static_cast<std::size_t>(Other)] == 0)
						{
							continue;
						}
						const FNavSpan& Neighbour = Tile.Spans[static_cast<std::size_t>(Other)];
						const float     Top       = std::min(Span.MaxY, Neighbour.MaxY);
						const float     Bot       = std::max(Span.MinY, Neighbour.MinY);
						if (Top - Bot < InGrid.AgentHeight - KNavStepSlack)
						{
							continue; // the two layers share no free space: not an accessible neighbour
						}
						LowestFloor = std::min(LowestFloor, Neighbour.MinY);
					}

					if (LowestFloor < std::numeric_limits<float>::infinity()
						&& Span.MinY - LowestFloor > MaxDrop)
					{
						bLedge = true;
					}
				}

				if (bLedge)
				{
					Blocked[Self] = 1;
				}
			}
		}
	}

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		if (Blocked[Index] != 0)
		{
			Tile.Spans[Index].bWalkable = 0;
		}
	}
}

/// @brief Stamps the dynamic obstacle boxes: a box blocks every span whose agent body it crosses.
void StampObstacles(const FNavGrid& InGrid, const FCellKey& Key, FNavTile& Tile,
	const std::map<std::uint32_t, FNavObstacleBox>& Obstacles)
{
	const std::int32_t Cells   = InGrid.CellsPerTile;
	const float        OriginX = static_cast<float>(Key.first) * InGrid.TileSize;
	const float        OriginZ = static_cast<float>(Key.second) * InGrid.TileSize;
	const float        Pad     = InGrid.AgentRadius;

	for (const auto& Pair : Obstacles)
	{
		const FNavObstacleBox& Box = Pair.second;

		const std::int32_t RawMinX = static_cast<std::int32_t>(
			std::floor((Box.Min.X - Pad - OriginX) / InGrid.CellSize));
		const std::int32_t RawMaxX = static_cast<std::int32_t>(
			std::floor((Box.Max.X + Pad - OriginX) / InGrid.CellSize));
		const std::int32_t RawMinZ = static_cast<std::int32_t>(
			std::floor((Box.Min.Z - Pad - OriginZ) / InGrid.CellSize));
		const std::int32_t RawMaxZ = static_cast<std::int32_t>(
			std::floor((Box.Max.Z + Pad - OriginZ) / InGrid.CellSize));

		if (RawMaxX < 0 || RawMinX >= Cells || RawMaxZ < 0 || RawMinZ >= Cells)
		{
			continue;
		}

		const std::int32_t MinCellX = ClampInt(RawMinX, 0, Cells - 1);
		const std::int32_t MaxCellX = ClampInt(RawMaxX, 0, Cells - 1);
		const std::int32_t MinCellZ = ClampInt(RawMinZ, 0, Cells - 1);
		const std::int32_t MaxCellZ = ClampInt(RawMaxZ, 0, Cells - 1);

		for (std::int32_t CellZ = MinCellZ; CellZ <= MaxCellZ; ++CellZ)
		{
			for (std::int32_t CellX = MinCellX; CellX <= MaxCellX; ++CellX)
			{
				const std::size_t Cell = CellIndexOf(CellX, CellZ, Cells);
				for (std::int32_t Index = Tile.CellSpanStart[Cell]; Index < Tile.CellSpanStart[Cell + 1];
					 ++Index)
				{
					FNavSpan& Span = Tile.Spans[static_cast<std::size_t>(Index)];
					if (Span.bWalkable == 0)
					{
						continue;
					}
					if (Box.Max.Y < Span.MinY - InGrid.MaxStepHeight)
					{
						continue; // the box lies entirely under this layer
					}
					if (Box.Min.Y > Span.MinY + InGrid.AgentHeight)
					{
						continue; // the box floats entirely above the agent's head
					}
					Span.bWalkable = 0;
				}
			}
		}
	}
}

/// @brief Layer-aware `AgentRadius` erosion (Recast's `rcErodeWalkableArea`).
///
/// A span is blocked when any cell inside the radius has no walkable span sharing its free-space band:
/// that keeps a path clear of a wall the body cannot squeeze past, and it is layer aware, so the deck
/// above a tunnel never erodes the tunnel floor.
void ErodeWalkableArea(const FNavGrid& InGrid, FNavTile& Tile)
{
	const std::int32_t Cells       = InGrid.CellsPerTile;
	const std::int32_t RadiusCells = static_cast<std::int32_t>(
		std::ceil(InGrid.AgentRadius / InGrid.CellSize));
	if (RadiusCells <= 0)
	{
		return;
	}

	const std::size_t Count = Tile.Spans.size();
	std::vector<std::uint8_t> Snapshot(Count, 0);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		Snapshot[Index] = Tile.Spans[Index].bWalkable;
	}

	std::vector<std::uint8_t> Blocked(Count, 0);
	const std::int32_t        RadiusSq = RadiusCells * RadiusCells;

	for (std::int32_t CellZ = 0; CellZ < Cells; ++CellZ)
	{
		for (std::int32_t CellX = 0; CellX < Cells; ++CellX)
		{
			const std::size_t Cell = CellIndexOf(CellX, CellZ, Cells);
			for (std::int32_t Index = Tile.CellSpanStart[Cell]; Index < Tile.CellSpanStart[Cell + 1];
				 ++Index)
			{
				const std::size_t Self = static_cast<std::size_t>(Index);
				if (Snapshot[Self] == 0)
				{
					continue;
				}
				const FNavSpan& Span = Tile.Spans[Self];

				bool bBlocked = false;
				for (std::int32_t DeltaZ = -RadiusCells; DeltaZ <= RadiusCells && !bBlocked; ++DeltaZ)
				{
					for (std::int32_t DeltaX = -RadiusCells; DeltaX <= RadiusCells; ++DeltaX)
					{
						if (DeltaX * DeltaX + DeltaZ * DeltaZ > RadiusSq)
						{
							continue;
						}

						const std::int32_t NeighbourX = CellX + DeltaX;
						const std::int32_t NeighbourZ = CellZ + DeltaZ;
						if (NeighbourX < 0 || NeighbourZ < 0 || NeighbourX >= Cells
							|| NeighbourZ >= Cells)
						{
							continue; // see FilterLedgeSpans: tile borders are never walls
						}

						const std::size_t NeighbourCell = CellIndexOf(NeighbourX, NeighbourZ, Cells);
						bool              bFound        = false;
						for (std::int32_t Other = Tile.CellSpanStart[NeighbourCell];
							 Other < Tile.CellSpanStart[NeighbourCell + 1]; ++Other)
						{
							if (Snapshot[static_cast<std::size_t>(Other)] == 0)
							{
								continue;
							}
							const FNavSpan& Neighbour = Tile.Spans[static_cast<std::size_t>(Other)];
							const float     Top       = std::min(Span.MaxY, Neighbour.MaxY);
							const float     Bot       = std::max(Span.MinY, Neighbour.MinY);
							if (Top - Bot >= InGrid.AgentHeight - KNavStepSlack)
							{
								bFound = true;
								break;
							}
						}

						if (!bFound)
						{
							bBlocked = true;
							break;
						}
					}
				}

				if (bBlocked)
				{
					Blocked[Self] = 1;
				}
			}
		}
	}

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		if (Blocked[Index] != 0)
		{
			Tile.Spans[Index].bWalkable = 0;
		}
	}
}

// ---- bake stage 3: Chamfer distance field ----------------------------------------------------------

/// @brief 2-pass Chamfer distance field over the walkable spans (Recast's `rcBuildDistanceField`).
///
/// Boundary spans (a span with anything but four same-area connections) start at 0 and the two sweeps
/// propagate 2-per-cell / 3-per-diagonal, which is the metric the watershed gradient is seeded from.
void BuildDistanceField(const FNavGrid& InGrid, const FNavTile& Tile,
	std::vector<std::uint16_t>& OutDist)
{
	const std::int32_t       Cells     = InGrid.CellsPerTile;
	const std::size_t        Count     = Tile.Spans.size();
	constexpr std::uint16_t  KUnreached = 0xffff;

	OutDist.assign(Count, KUnreached);

	for (std::int32_t CellZ = 0; CellZ < Cells; ++CellZ)
	{
		for (std::int32_t CellX = 0; CellX < Cells; ++CellX)
		{
			const std::size_t Cell = CellIndexOf(CellX, CellZ, Cells);
			for (std::int32_t Index = Tile.CellSpanStart[Cell]; Index < Tile.CellSpanStart[Cell + 1];
				 ++Index)
			{
				const std::size_t Self = static_cast<std::size_t>(Index);
				if (Tile.Spans[Self].bWalkable == 0)
				{
					OutDist[Self] = 0;
					continue;
				}

				std::int32_t Connected = 0;
				for (std::int32_t Dir = 0; Dir < 4; ++Dir)
				{
					const std::int32_t Other = Tile.Spans[Self].Connections[Dir];
					if (Other < 0)
					{
						continue;
					}
					if (Tile.Spans[static_cast<std::size_t>(Other)].AreaType
						== Tile.Spans[Self].AreaType)
					{
						++Connected;
					}
				}
				if (Connected != 4)
				{
					OutDist[Self] = 0;
				}
			}
		}
	}

	// Finds the walkable span of one cell that shares this span's free-space band (the diagonal step).
	const auto MatchSpan = [&Tile, &InGrid, Cells](std::int32_t CellX, std::int32_t CellZ,
								  const FNavSpan& Reference) -> std::int32_t
	{
		if (CellX < 0 || CellZ < 0 || CellX >= Cells || CellZ >= Cells)
		{
			return -1;
		}
		const std::size_t Cell      = CellIndexOf(CellX, CellZ, Cells);
		std::int32_t      Best      = -1;
		float             BestDelta = std::numeric_limits<float>::infinity();
		for (std::int32_t Other = Tile.CellSpanStart[Cell]; Other < Tile.CellSpanStart[Cell + 1];
			 ++Other)
		{
			const FNavSpan& Candidate = Tile.Spans[static_cast<std::size_t>(Other)];
			if (Candidate.bWalkable == 0)
			{
				continue;
			}
			const float Top = std::min(Reference.MaxY, Candidate.MaxY);
			const float Bot = std::max(Reference.MinY, Candidate.MinY);
			if (Top - Bot < InGrid.AgentHeight - KNavStepSlack)
			{
				continue;
			}
			const float Delta = std::fabs(Candidate.MinY - Reference.MinY);
			if (Delta < BestDelta)
			{
				BestDelta = Delta;
				Best      = Other;
			}
		}
		return Best;
	};

	const auto Relax = [&OutDist](std::size_t Self, std::int32_t Other, std::uint16_t Weight)
	{
		if (Other < 0)
		{
			return;
		}
		const std::uint16_t Candidate =
			static_cast<std::uint16_t>(OutDist[static_cast<std::size_t>(Other)] + Weight);
		if (Candidate < OutDist[Self])
		{
			OutDist[Self] = Candidate;
		}
	};

	// Pass 1: predecessors (-1,-1), (0,-1), (1,-1), (-1,0).
	for (std::int32_t CellZ = 0; CellZ < Cells; ++CellZ)
	{
		for (std::int32_t CellX = 0; CellX < Cells; ++CellX)
		{
			const std::size_t Cell = CellIndexOf(CellX, CellZ, Cells);
			for (std::int32_t Index = Tile.CellSpanStart[Cell]; Index < Tile.CellSpanStart[Cell + 1];
				 ++Index)
			{
				const std::size_t Self = static_cast<std::size_t>(Index);
				if (Tile.Spans[Self].bWalkable == 0)
				{
					continue;
				}
				const FNavSpan& Span = Tile.Spans[Self];
				Relax(Self, MatchSpan(CellX - 1, CellZ, Span), 2);
				Relax(Self, MatchSpan(CellX, CellZ - 1, Span), 2);
				Relax(Self, MatchSpan(CellX - 1, CellZ - 1, Span), 3);
				Relax(Self, MatchSpan(CellX + 1, CellZ - 1, Span), 3);
			}
		}
	}

	// Pass 2: successors (1,1), (0,1), (-1,1), (1,0).
	for (std::int32_t CellZ = Cells - 1; CellZ >= 0; --CellZ)
	{
		for (std::int32_t CellX = Cells - 1; CellX >= 0; --CellX)
		{
			const std::size_t Cell = CellIndexOf(CellX, CellZ, Cells);
			for (std::int32_t Index = Tile.CellSpanStart[Cell]; Index < Tile.CellSpanStart[Cell + 1];
				 ++Index)
			{
				const std::size_t Self = static_cast<std::size_t>(Index);
				if (Tile.Spans[Self].bWalkable == 0)
				{
					continue;
				}
				const FNavSpan& Span = Tile.Spans[Self];
				Relax(Self, MatchSpan(CellX + 1, CellZ, Span), 2);
				Relax(Self, MatchSpan(CellX, CellZ + 1, Span), 2);
				Relax(Self, MatchSpan(CellX + 1, CellZ + 1, Span), 3);
				Relax(Self, MatchSpan(CellX - 1, CellZ + 1, Span), 3);
			}
		}
	}

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		if (OutDist[Index] == KUnreached)
		{
			OutDist[Index] = 0;
		}
	}
}

// ---- bake stage 4: watershed regions ---------------------------------------------------------------

/// @brief Watershed region growth (Recast's `rcBuildRegions`) with an area-homogeneity constraint.
///
/// Spans are visited from the highest distance value down; each unassigned span seeds a region which then
/// grows through a priority queue ordered by descending distance, so the region boundaries settle on the
/// low-distance ridges. Two different `ENavAreaType`s NEVER share a region, which is what keeps
/// `AreaCost` per-polygon instead of an average over a mixed region.
void BuildRegions(FNavTile& Tile, const std::vector<std::uint16_t>& Dist,
	std::vector<FNavRegionInfo>& OutRegions)
{
	OutRegions.clear();
	OutRegions.push_back(FNavRegionInfo{}); // region 0 == "unassigned"

	for (FNavSpan& Span : Tile.Spans)
	{
		Span.RegionId = 0;
	}

	std::vector<std::int32_t> Order;
	Order.reserve(Tile.Spans.size());
	for (std::size_t Index = 0; Index < Tile.Spans.size(); ++Index)
	{
		if (Tile.Spans[Index].bWalkable != 0)
		{
			Order.push_back(static_cast<std::int32_t>(Index));
		}
	}
	std::sort(Order.begin(), Order.end(),
		[&Dist](std::int32_t Left, std::int32_t Right) noexcept
		{
			const std::uint16_t LeftDist  = Dist[static_cast<std::size_t>(Left)];
			const std::uint16_t RightDist = Dist[static_cast<std::size_t>(Right)];
			if (LeftDist != RightDist)
			{
				return LeftDist > RightDist;
			}
			return Left < Right;
		});

	// Max-heap of (distance, span) where the higher distance wins and ties break on the lower index.
	const auto Higher = [](const std::pair<std::uint16_t, std::int32_t>& Left,
						   const std::pair<std::uint16_t, std::int32_t>& Right) noexcept
	{
		if (Left.first != Right.first)
		{
			return Left.first < Right.first;
		}
		return Left.second > Right.second;
	};

	std::vector<std::pair<std::uint16_t, std::int32_t>> Frontier;
	std::int32_t                                        NextRegion = 1;

	for (const std::int32_t Seed : Order)
	{
		if (Tile.Spans[static_cast<std::size_t>(Seed)].RegionId != 0)
		{
			continue;
		}

		const ENavAreaType Area   = Tile.Spans[static_cast<std::size_t>(Seed)].AreaType;
		const std::int32_t Region = NextRegion;
		++NextRegion;
		OutRegions.push_back(FNavRegionInfo{ Area, 0 });

		Frontier.clear();
		Frontier.emplace_back(Dist[static_cast<std::size_t>(Seed)], Seed);
		std::push_heap(Frontier.begin(), Frontier.end(), Higher);

		while (!Frontier.empty())
		{
			std::pop_heap(Frontier.begin(), Frontier.end(), Higher);
			const std::int32_t Index = Frontier.back().second;
			Frontier.pop_back();

			const std::size_t Self = static_cast<std::size_t>(Index);
			if (Tile.Spans[Self].bWalkable == 0 || Tile.Spans[Self].RegionId != 0)
			{
				continue;
			}
			Tile.Spans[Self].RegionId = Region;
			OutRegions[static_cast<std::size_t>(Region)].SpanCount += 1;

			for (std::int32_t Dir = 0; Dir < 4; ++Dir)
			{
				const std::int32_t Other = Tile.Spans[Self].Connections[Dir];
				if (Other < 0)
				{
					continue;
				}
				const FNavSpan& Neighbour = Tile.Spans[static_cast<std::size_t>(Other)];
				if (Neighbour.bWalkable == 0 || Neighbour.RegionId != 0)
				{
					continue;
				}
				if (Neighbour.AreaType != Area)
				{
					continue; // area-homogeneous growth: a Road region never absorbs a Mud span
				}
				Frontier.emplace_back(Dist[static_cast<std::size_t>(Other)], Other);
				std::push_heap(Frontier.begin(), Frontier.end(), Higher);
			}
		}
	}
}

// ---- bake stage 5: contours ------------------------------------------------------------------------

/// @brief Whether the span has a solid edge in `Dir` (Recast's `isSolidEdge`): no connection, or the
///        neighbour belongs to another region.
[[nodiscard]] bool IsSolidEdge(const FNavTile& Tile, std::int32_t Index, std::int32_t Dir) noexcept
{
	const FNavSpan&   Span  = Tile.Spans[static_cast<std::size_t>(Index)];
	const std::int32_t Other = Span.Connections[Dir];
	if (Other < 0)
	{
		return true;
	}
	return Tile.Spans[static_cast<std::size_t>(Other)].RegionId != Span.RegionId;
}

/// @brief One directed boundary edge of a region, oriented so the region is on its LEFT (CCW in XZ).
///
/// The four cell sides map onto the corner lattice like this (cell `(x, z)` spans the lattice corners
/// `(x, z)` .. `(x + 1, z + 1)`):
///   - `dir 2` (-Z, south) -> `(x, z)     -> (x + 1, z)`     (+X)
///   - `dir 1` (+X, east)  -> `(x + 1, z) -> (x + 1, z + 1)` (+Z)
///   - `dir 3` (+Z, north) -> `(x + 1, z + 1) -> (x, z + 1)` (-X)
///   - `dir 0` (-X, west)  -> `(x, z + 1) -> (x, z)`         (-Z)
///
/// Walking any loop therefore keeps the region on the left, so the loop's signed area is positive for an
/// outer boundary and negative for a hole (a pillar the region wraps around).
struct FNavContourEdge
{
	std::int32_t FromX = 0;
	std::int32_t FromZ = 0;
	std::int32_t ToX   = 0;
	std::int32_t ToZ   = 0;
	float        Y     = 0.0f;
	std::uint8_t bUsed = 0;
};

/// @brief Appends the directed boundary edge of one cell side (see `FNavContourEdge` for the mapping).
void AppendContourEdge(std::vector<FNavContourEdge>& Edges, std::int32_t CellX, std::int32_t CellZ,
	std::int32_t Dir, float Y)
{
	FNavContourEdge Edge;
	Edge.Y = Y;
	switch (Dir)
	{
	case 0:
		Edge.FromX = CellX;
		Edge.FromZ = CellZ + 1;
		Edge.ToX   = CellX;
		Edge.ToZ   = CellZ;
		break;
	case 1:
		Edge.FromX = CellX + 1;
		Edge.FromZ = CellZ;
		Edge.ToX   = CellX + 1;
		Edge.ToZ   = CellZ + 1;
		break;
	case 2:
		Edge.FromX = CellX;
		Edge.FromZ = CellZ;
		Edge.ToX   = CellX + 1;
		Edge.ToZ   = CellZ;
		break;
	default:
		Edge.FromX = CellX + 1;
		Edge.FromZ = CellZ + 1;
		Edge.ToX   = CellX;
		Edge.ToZ   = CellZ + 1;
		break;
	}
	Edges.push_back(Edge);
}

/// @brief Chains one region's directed boundary edges into closed loops.
///
/// Each lattice corner owns the list of edges leaving it, so a loop is traced by following an unused
/// outgoing edge until the walk reaches a corner with none left. Every corner has as many outgoing as
/// incoming edges, so the walk always closes, and every edge is consumed exactly once: the extraction is
/// a partition of the region boundary, never a heuristic walk that can bounce between two cells.
void TraceRegionLoops(const std::int32_t Cells, std::vector<FNavContourEdge>& Edges,
	std::vector<std::vector<std::int32_t>>& Outgoing, std::vector<FNavContourVertex>& Scratch,
	std::vector<std::vector<FNavContourVertex>>& OutLoops)
{
	OutLoops.clear();
	const std::int32_t Side = Cells + 1;

	Outgoing.assign(static_cast<std::size_t>(Side) * static_cast<std::size_t>(Side),
		std::vector<std::int32_t>());
	for (std::size_t Index = 0; Index < Edges.size(); ++Index)
	{
		const FNavContourEdge& Edge = Edges[Index];
		const std::size_t      Key  = static_cast<std::size_t>(Edge.FromZ)
			* static_cast<std::size_t>(Side) + static_cast<std::size_t>(Edge.FromX);
		Outgoing[Key].push_back(static_cast<std::int32_t>(Index));
	}

	for (std::size_t Start = 0; Start < Outgoing.size(); ++Start)
	{
		for (const std::int32_t First : Outgoing[Start])
		{
			if (Edges[static_cast<std::size_t>(First)].bUsed != 0)
			{
				continue;
			}

			Scratch.clear();
			std::int32_t Cursor = First;
			std::int32_t Guard  = 0;
			while (Cursor >= 0 && Guard < 100000)
			{
				++Guard;
				FNavContourEdge& Edge = Edges[static_cast<std::size_t>(Cursor)];
				Edge.bUsed            = 1;

				FNavContourVertex Vertex;
				Vertex.X = Edge.FromX;
				Vertex.Z = Edge.FromZ;
				Vertex.Y = Edge.Y;
				Scratch.push_back(Vertex);

				const std::size_t Key = static_cast<std::size_t>(Edge.ToZ)
					* static_cast<std::size_t>(Side) + static_cast<std::size_t>(Edge.ToX);
				std::int32_t Next = -1;
				for (const std::int32_t Candidate : Outgoing[Key])
				{
					if (Edges[static_cast<std::size_t>(Candidate)].bUsed == 0)
					{
						Next = Candidate;
						break;
					}
				}
				Cursor = Next;
			}

			if (Scratch.size() >= 3)
			{
				OutLoops.push_back(Scratch);
			}
		}
	}
}

/// @brief Removes consecutive duplicate and collinear vertices of a closed loop (in place).
void RemoveLoopDegenerates(const std::vector<FVec3>& Verts, std::vector<std::int32_t>& Loop)
{
	bool bChanged = true;
	while (bChanged && Loop.size() > 3)
	{
		bChanged                = false;
		const std::int32_t Count = static_cast<std::int32_t>(Loop.size());
		for (std::int32_t Index = 0; Index < Count; ++Index)
		{
			const std::size_t Previous = static_cast<std::size_t>((Index + Count - 1) % Count);
			const std::size_t Next     = static_cast<std::size_t>((Index + 1) % Count);
			const std::size_t Current  = static_cast<std::size_t>(Index);

			const FVec3& PrevPoint =
				Verts[static_cast<std::size_t>(Loop[Previous])];
			const FVec3& CurrentPoint =
				Verts[static_cast<std::size_t>(Loop[Current])];
			const FVec3& NextPoint =
				Verts[static_cast<std::size_t>(Loop[Next])];

			const FVec3 ToCurrent = CurrentPoint - PrevPoint;
			const FVec3 ToNext    = NextPoint - CurrentPoint;
			if (ToCurrent.LengthSq() <= KNavTiny)
			{
				Loop.erase(Loop.begin() + Index);
				bChanged = true;
				break;
			}
			const float Cross = Cross2XZ(ToCurrent.X, ToCurrent.Z, ToNext.X, ToNext.Z);
			const float Dot   = ToCurrent.Dot(ToNext);
			if (std::fabs(Cross) <= KNavTiny && Dot > 0.0f)
			{
				Loop.erase(Loop.begin() + Index);
				bChanged = true;
				break;
			}
		}
	}
}

/// @brief Douglas-Peucker simplification of one closed contour loop (Recast's `simplifyContour`).
///
/// The loop is split at the vertex farthest from the first one so the algorithm always operates on two
/// open polylines and never needs a circular reference point.
void SimplifyContour(const std::vector<FNavContourVertex>& Loop, std::vector<FNavContourVertex>& Out)
{
	Out.clear();
	const std::int32_t Count = static_cast<std::int32_t>(Loop.size());
	if (Count < 4)
	{
		Out = Loop;
		return;
	}

	std::int32_t FarIndex  = 0;
	float        FarDistSq = -1.0f;
	for (std::int32_t Index = 1; Index < Count; ++Index)
	{
		const float DeltaX = static_cast<float>(Loop[static_cast<std::size_t>(Index)].X - Loop[0].X);
		const float DeltaZ = static_cast<float>(Loop[static_cast<std::size_t>(Index)].Z - Loop[0].Z);
		const float DistSq = DeltaX * DeltaX + DeltaZ * DeltaZ;
		if (DistSq > FarDistSq)
		{
			FarDistSq = DistSq;
			FarIndex  = Index;
		}
	}
	if (FarIndex == 0)
	{
		Out = Loop;
		return;
	}

	// Distance of one loop vertex from the segment (From -> To), measured in cell units.
	const auto DistanceToSegment = [&Loop, Count](std::int32_t VertexIndex, std::int32_t From,
									  std::int32_t To) noexcept
	{
		const FNavContourVertex& P =
			Loop[static_cast<std::size_t>(VertexIndex < Count ? VertexIndex : 0)];
		const FNavContourVertex& A = Loop[static_cast<std::size_t>(From)];
		const FNavContourVertex& B =
			Loop[static_cast<std::size_t>(To < Count ? To : 0)];

		const float Ax    = static_cast<float>(A.X);
		const float Az    = static_cast<float>(A.Z);
		const float Dx    = static_cast<float>(B.X) - Ax;
		const float Dz    = static_cast<float>(B.Z) - Az;
		const float LenSq = Dx * Dx + Dz * Dz;
		const float Px    = static_cast<float>(P.X) - Ax;
		const float Pz    = static_cast<float>(P.Z) - Az;

		if (!(LenSq > KNavTiny))
		{
			return std::sqrt(Px * Px + Pz * Pz);
		}

		float Ratio = (Px * Dx + Pz * Dz) / LenSq;
		Ratio       = ClampFloat(Ratio, 0.0f, 1.0f);
		const float ClosestX = Px - Dx * Ratio;
		const float ClosestZ = Pz - Dz * Ratio;
		return std::sqrt(ClosestX * ClosestX + ClosestZ * ClosestZ);
	};

	std::vector<std::uint8_t> Keep(static_cast<std::size_t>(Count), 0);
	Keep.front() = 1;
	// The split vertex is a corner of the result by construction: it is the point the loop was cut at, so
	// it must be marked kept or the simplification would replace the two sides it separates with one chord
	// (which would silently cut a whole corner off the region).
	Keep[static_cast<std::size_t>(FarIndex)] = 1;

	std::vector<std::pair<std::int32_t, std::int32_t>> Stack;
	Stack.emplace_back(0, FarIndex);
	Stack.emplace_back(FarIndex, Count); // Count is a sentinel for "the closing vertex is Loop[0]"

	while (!Stack.empty())
	{
		const std::pair<std::int32_t, std::int32_t> Range = Stack.back();
		Stack.pop_back();
		if (Range.second <= Range.first + 1)
		{
			continue;
		}

		float        WorstDist  = -1.0f;
		std::int32_t WorstIndex = -1;
		for (std::int32_t Index = Range.first + 1; Index < Range.second; ++Index)
		{
			const float Dist = DistanceToSegment(Index, Range.first, Range.second);
			if (Dist > WorstDist)
			{
				WorstDist  = Dist;
				WorstIndex = Index;
			}
		}
		if (WorstIndex >= 0 && WorstDist > KNavContourMaxError)
		{
			Keep[static_cast<std::size_t>(WorstIndex)] = 1;
			Stack.emplace_back(Range.first, WorstIndex);
			Stack.emplace_back(WorstIndex, Range.second);
		}
	}

	for (std::int32_t Index = 0; Index < Count; ++Index)
	{
		if (Keep[static_cast<std::size_t>(Index)] != 0)
		{
			Out.push_back(Loop[static_cast<std::size_t>(Index)]);
		}
	}
	if (Out.size() < 3)
	{
		Out = Loop;
	}
}

/// @brief Removes consecutive duplicates from a simplified contour loop.
void RemoveLoopDuplicates(std::vector<FNavContourVertex>& Loop)
{
	if (Loop.size() < 2)
	{
		return;
	}
	std::vector<FNavContourVertex> Unique;
	Unique.reserve(Loop.size());
	for (const FNavContourVertex& Vertex : Loop)
	{
		if (!Unique.empty() && Unique.back().X == Vertex.X && Unique.back().Z == Vertex.Z)
		{
			continue;
		}
		Unique.push_back(Vertex);
	}
	if (Unique.size() > 1 && Unique.front().X == Unique.back().X && Unique.front().Z == Unique.back().Z)
	{
		Unique.pop_back();
	}
	Loop = std::move(Unique);
}

// ---- bake stage 6: convex polygon mesh -------------------------------------------------------------

/// @brief Whether `Point` lies STRICTLY inside the CCW triangle `A, B, C` (2D XZ).
///
/// The test is deliberately strict: a vertex that merely coincides with, or lies on an edge of, the
/// candidate ear must not veto it. That is what lets ear clipping survive a keyhole bridge, whose two
/// ends are exactly coincident with the outer loop's bridge vertex.
[[nodiscard]] bool PointInTriangleXZ(const FVec3& Point, const FVec3& A, const FVec3& B,
	const FVec3& C) noexcept
{
	const float Slack = 1.0e-6f;
	return TriArea2XZ(A, B, Point) > Slack && TriArea2XZ(B, C, Point) > Slack
		&& TriArea2XZ(C, A, Point) > Slack;
}

/// @brief Ear-clipping triangulation of one CCW, simple polygon.
[[nodiscard]] bool TriangulateLoop(const std::vector<FVec3>& Verts, std::vector<std::int32_t>& Loop,
	std::vector<std::array<std::int32_t, 3>>& OutTriangles)
{
	OutTriangles.clear();
	if (Loop.size() < 3)
	{
		return false;
	}

	std::int32_t Guard = 0;
	while (Loop.size() > 3 && Guard < 4096)
	{
		++Guard;
		const std::int32_t Count = static_cast<std::int32_t>(Loop.size());
		bool               bEar  = false;

		for (std::int32_t Index = 0; Index < Count; ++Index)
		{
			const std::int32_t Previous = (Index + Count - 1) % Count;
			const std::int32_t Next     = (Index + 1) % Count;
			const std::int32_t I0       = Loop[static_cast<std::size_t>(Previous)];
			const std::int32_t I1       = Loop[static_cast<std::size_t>(Index)];
			const std::int32_t I2       = Loop[static_cast<std::size_t>(Next)];
			const FVec3&       A        = Verts[static_cast<std::size_t>(I0)];
			const FVec3&       B        = Verts[static_cast<std::size_t>(I1)];
			const FVec3&       C        = Verts[static_cast<std::size_t>(I2)];

			if (TriArea2XZ(A, B, C) <= KNavEdgeSlack)
			{
				continue; // reflex or collinear: not an ear
			}

			bool bContains = false;
			for (std::int32_t Other = 0; Other < Count; ++Other)
			{
				if (Other == Previous || Other == Index || Other == Next)
				{
					continue;
				}
				const FVec3& Point =
					Verts[static_cast<std::size_t>(Loop[static_cast<std::size_t>(Other)])];
				if (PointInTriangleXZ(Point, A, B, C))
				{
					bContains = true;
					break;
				}
			}
			if (bContains)
			{
				continue;
			}

			OutTriangles.push_back({ I0, I1, I2 });
			Loop.erase(Loop.begin() + Index);
			bEar = true;
			break;
		}

		if (!bEar)
		{
			return false;
		}
	}

	if (Loop.size() == 3)
	{
		OutTriangles.push_back({ Loop[0], Loop[1], Loop[2] });
	}
	return !OutTriangles.empty();
}

/// @brief Whether a closed index loop over `Verts` is convex (collinear vertices allowed).
[[nodiscard]] bool IsConvexLoop(const std::vector<FVec3>& Verts, const std::vector<std::int32_t>& Loop)
{
	const std::int32_t Count = static_cast<std::int32_t>(Loop.size());
	if (Count < 3)
	{
		return false;
	}
	for (std::int32_t Index = 0; Index < Count; ++Index)
	{
		const std::size_t I0 = static_cast<std::size_t>(Loop[static_cast<std::size_t>(Index)]);
		const std::size_t I1 =
			static_cast<std::size_t>(Loop[static_cast<std::size_t>((Index + 1) % Count)]);
		const std::size_t I2 =
			static_cast<std::size_t>(Loop[static_cast<std::size_t>((Index + 2) % Count)]);
		if (TriArea2XZ(Verts[I0], Verts[I1], Verts[I2]) < -KNavEdgeSlack)
		{
			return false;
		}
	}
	return true;
}

/// @brief Merges two polygons that share one full edge when the union is convex and small enough.
[[nodiscard]] bool TryMergeParts(const std::vector<FVec3>& Verts,
	const std::vector<std::int32_t>& Left, const std::vector<std::int32_t>& Right,
	std::vector<std::int32_t>& OutMerged)
{
	const std::int32_t LeftCount  = static_cast<std::int32_t>(Left.size());
	const std::int32_t RightCount = static_cast<std::int32_t>(Right.size());

	for (std::int32_t LeftEdge = 0; LeftEdge < LeftCount; ++LeftEdge)
	{
		const std::int32_t LeftA = Left[static_cast<std::size_t>(LeftEdge)];
		const std::int32_t LeftB = Left[static_cast<std::size_t>((LeftEdge + 1) % LeftCount)];
		for (std::int32_t RightEdge = 0; RightEdge < RightCount; ++RightEdge)
		{
			if (Right[static_cast<std::size_t>(RightEdge)] != LeftB
				|| Right[static_cast<std::size_t>((RightEdge + 1) % RightCount)] != LeftA)
			{
				continue;
			}

			std::vector<std::int32_t> Merged;
			Merged.reserve(static_cast<std::size_t>(LeftCount + RightCount));
			for (std::int32_t Index = 0; Index <= LeftEdge; ++Index)
			{
				Merged.push_back(Left[static_cast<std::size_t>(Index)]);
			}
			for (std::int32_t Index = 2; Index < RightCount; ++Index)
			{
				Merged.push_back(Right[static_cast<std::size_t>((RightEdge + Index) % RightCount)]);
			}
			for (std::int32_t Index = LeftEdge + 1; Index < LeftCount; ++Index)
			{
				Merged.push_back(Left[static_cast<std::size_t>(Index)]);
			}

			RemoveLoopDegenerates(Verts, Merged);
			if (static_cast<std::int32_t>(Merged.size()) > KNavMaxPolyVerts
				|| static_cast<std::int32_t>(Merged.size()) < 3)
			{
				return false;
			}
			if (!IsConvexLoop(Verts, Merged))
			{
				return false;
			}
			OutMerged = std::move(Merged);
			return true;
		}
	}
	return false;
}

/// @brief Emits the convex polygons covering one contour loop (triangulate then merge greedily).
void BuildPolysFromLoop(const FNavGrid& InGrid, const FCellKey& Key, ENavAreaType AreaType,
	const std::vector<FNavContourVertex>& Loop, std::vector<FNavPoly>& OutPolys)
{
	if (Loop.size() < 3)
	{
		return;
	}

	const float OriginX  = static_cast<float>(Key.first) * InGrid.TileSize;
	const float OriginZ  = static_cast<float>(Key.second) * InGrid.TileSize;
	const float CellSize = InGrid.CellSize;

	std::vector<FVec3> Verts;
	Verts.reserve(Loop.size());
	for (const FNavContourVertex& Vertex : Loop)
	{
		Verts.push_back(FVec3{ OriginX + static_cast<float>(Vertex.X) * CellSize, Vertex.Y,
			OriginZ + static_cast<float>(Vertex.Z) * CellSize });
	}

	std::vector<FNavPoly> Emitted;
	const auto EmitLoop = [&Emitted, &Verts, AreaType](const std::vector<std::int32_t>& LoopIndices)
	{
		if (LoopIndices.size() < 3
			|| static_cast<std::int32_t>(LoopIndices.size()) > KNavMaxPolyVerts)
		{
			return;
		}
		FNavPoly Poly;
		Poly.VertCount = static_cast<std::int32_t>(LoopIndices.size());
		Poly.AreaType  = AreaType;
		Poly.MinY      = std::numeric_limits<float>::infinity();
		Poly.MaxY      = -std::numeric_limits<float>::infinity();
		float SumX     = 0.0f;
		float SumZ     = 0.0f;
		for (std::int32_t Index = 0; Index < Poly.VertCount; ++Index)
		{
			const FVec3& Vertex =
				Verts[static_cast<std::size_t>(LoopIndices[static_cast<std::size_t>(Index)])];
			Poly.Verts[Index] = Vertex;
			Poly.MinY         = std::min(Poly.MinY, Vertex.Y);
			Poly.MaxY         = std::max(Poly.MaxY, Vertex.Y);
			SumX += Vertex.X;
			SumZ += Vertex.Z;
		}
		Poly.CenterX = SumX / static_cast<float>(Poly.VertCount);
		Poly.CenterZ = SumZ / static_cast<float>(Poly.VertCount);
		Emitted.push_back(Poly);
	};

	std::vector<std::int32_t> Identity;
	Identity.reserve(Verts.size());
	for (std::size_t Index = 0; Index < Verts.size(); ++Index)
	{
		Identity.push_back(static_cast<std::int32_t>(Index));
	}

	if (static_cast<std::int32_t>(Identity.size()) <= KNavMaxPolyVerts
		&& IsConvexLoop(Verts, Identity))
	{
		EmitLoop(Identity);
		OutPolys.insert(OutPolys.end(), Emitted.begin(), Emitted.end());
		return;
	}

	std::vector<std::array<std::int32_t, 3>> Triangles;
	std::vector<std::int32_t>               Working = Identity;
	if (!TriangulateLoop(Verts, Working, Triangles))
	{
		return; // degenerate contour: leave the area uncovered rather than emitting a broken polygon
	}

	std::vector<std::vector<std::int32_t>> Parts;
	Parts.reserve(Triangles.size());
	for (const std::array<std::int32_t, 3>& Triangle : Triangles)
	{
		std::vector<std::int32_t> Part{ Triangle[0], Triangle[1], Triangle[2] };
		RemoveLoopDegenerates(Verts, Part);
		if (Part.size() >= 3)
		{
			Parts.push_back(std::move(Part));
		}
	}

	bool         bMerged = true;
	std::int32_t Guard   = 0;
	while (bMerged && Guard < 4096)
	{
		++Guard;
		bMerged = false;
		for (std::size_t Left = 0; Left < Parts.size() && !bMerged; ++Left)
		{
			if (Parts[Left].empty())
			{
				continue;
			}
			for (std::size_t Right = Left + 1; Right < Parts.size(); ++Right)
			{
				if (Parts[Right].empty())
				{
					continue;
				}
				std::vector<std::int32_t> MergedPart;
				if (TryMergeParts(Verts, Parts[Left], Parts[Right], MergedPart))
				{
					Parts[Left] = std::move(MergedPart);
					Parts[Right].clear();
					bMerged = true;
					break;
				}
			}
		}
	}

	for (const std::vector<std::int32_t>& Part : Parts)
	{
		EmitLoop(Part);
	}

	OutPolys.insert(OutPolys.end(), Emitted.begin(), Emitted.end());
}

/// @brief Whether an XZ point lies inside a polygon (ray cast, winding agnostic).
[[nodiscard]] bool PointInPolygonXZ(const std::vector<FVec2XZ>& Polygon, float X, float Z) noexcept
{
	const std::size_t Count = Polygon.size();
	if (Count < 3)
	{
		return false;
	}
	bool bInside = false;
	for (std::size_t Index = 0, Previous = Count - 1; Index < Count; Previous = Index++)
	{
		const FVec2XZ& A = Polygon[Index];
		const FVec2XZ& B = Polygon[Previous];
		if (((A.Z > Z) != (B.Z > Z)) && (X < (B.X - A.X) * (Z - A.Z) / (B.Z - A.Z) + A.X))
		{
			bInside = !bInside;
		}
	}
	return bInside;
}

/// @brief Splices a hole loop into its parent outer loop with a zero-width keyhole bridge.
///
/// Recast merges a hole contour into its parent with `mergeContours`; the same trick applies here: connect
/// the closest vertex pair with a bridge, walk all the way around the hole, return along the bridge and
/// continue the outer loop. The result is ONE closed loop whose ear-clipped triangles cover the region and
/// leave the hole empty, which is what makes a pillar or a raised patch a real hole instead of a polygon
/// that silently paves over it.
[[nodiscard]] bool MergeHoleIntoOuter(const std::vector<FNavContourVertex>& Outer,
	const std::vector<FNavContourVertex>& Hole, std::vector<FNavContourVertex>& OutMerged)
{
	if (Outer.size() < 3 || Hole.size() < 3)
	{
		return false;
	}

	std::size_t BestOuter = 0;
	std::size_t BestHole  = 0;
	float       BestDistSq = std::numeric_limits<float>::infinity();
	for (std::size_t I = 0; I < Outer.size(); ++I)
	{
		for (std::size_t J = 0; J < Hole.size(); ++J)
		{
			const float DeltaX = static_cast<float>(Outer[I].X - Hole[J].X);
			const float DeltaZ = static_cast<float>(Outer[I].Z - Hole[J].Z);
			const float DistSq = DeltaX * DeltaX + DeltaZ * DeltaZ;
			if (DistSq < BestDistSq)
			{
				BestDistSq = DistSq;
				BestOuter  = I;
				BestHole   = J;
			}
		}
	}
	if (!(BestDistSq < std::numeric_limits<float>::infinity()))
	{
		return false;
	}

	OutMerged.clear();
	OutMerged.reserve(Outer.size() + Hole.size() + 2);
	for (std::size_t Index = 0; Index <= BestOuter; ++Index)
	{
		OutMerged.push_back(Outer[Index]);
	}
	for (std::size_t Index = 0; Index < Hole.size(); ++Index)
	{
		OutMerged.push_back(Hole[(BestHole + Index) % Hole.size()]);
	}
	OutMerged.push_back(Outer[BestOuter]); // the bridge back to the outer loop
	for (std::size_t Index = BestOuter + 1; Index < Outer.size(); ++Index)
	{
		OutMerged.push_back(Outer[Index]);
	}
	return true;
}

/// @brief Builds the tile's convex polygon mesh: contour flags -> walk -> simplify -> triangulate/merge.
void BuildPolyMesh(const FNavGrid& InGrid, const FCellKey& Key, FNavTile& Tile,
	const std::vector<FNavRegionInfo>& Regions)
{
	const std::int32_t Cells   = InGrid.CellsPerTile;
	const float        OriginX = static_cast<float>(Key.first) * InGrid.TileSize;
	const float        OriginZ = static_cast<float>(Key.second) * InGrid.TileSize;

	Tile.Polys.clear();
	for (FNavSpan& Span : Tile.Spans)
	{
		Span.PolyIndex = -1;
	}

/// @brief Region ids present in this tile, ascending: that is the deterministic polygon ordering.
	std::vector<std::int32_t> RegionIds;
	RegionIds.reserve(Regions.size());
	for (std::size_t Region = 1; Region < Regions.size(); ++Region)
	{
		if (Regions[Region].SpanCount > 0)
		{
			RegionIds.push_back(static_cast<std::int32_t>(Region));
		}
	}

	std::vector<FNavContourEdge>                Edges;
	std::vector<std::vector<std::int32_t>>      Outgoing;
	std::vector<FNavContourVertex>              Scratch;
	std::vector<std::vector<FNavContourVertex>> Loops;
	std::vector<FVec2XZ>                        LoopXZ;

	for (const std::int32_t Region : RegionIds)
	{
		Edges.clear();
		for (std::int32_t CellZ = 0; CellZ < Cells; ++CellZ)
		{
			for (std::int32_t CellX = 0; CellX < Cells; ++CellX)
			{
				const std::size_t Cell = CellIndexOf(CellX, CellZ, Cells);
				for (std::int32_t Index = Tile.CellSpanStart[Cell];
					 Index < Tile.CellSpanStart[Cell + 1]; ++Index)
				{
					const FNavSpan& Span = Tile.Spans[static_cast<std::size_t>(Index)];
					if (Span.bWalkable == 0 || Span.RegionId != Region)
					{
						continue;
					}
					for (std::int32_t Dir = 0; Dir < 4; ++Dir)
					{
						if (IsSolidEdge(Tile, Index, Dir))
						{
							AppendContourEdge(Edges, CellX, CellZ, Dir, Span.MinY);
						}
					}
				}
			}
		}
		if (Edges.empty())
		{
			continue;
		}

		TraceRegionLoops(Cells, Edges, Outgoing, Scratch, Loops);

		const ENavAreaType AreaType = Regions[static_cast<std::size_t>(Region)].AreaType;

		// Simplify every loop first, then attach each hole to the outer loop that contains it. The tracer
		// keeps the region on the LEFT of every edge, so a positive area is an outer boundary and a negative
		// one is a hole (a pillar, a raised patch of another area) that must NOT be paved over.
		std::vector<std::vector<FNavContourVertex>> Outers;
		std::vector<std::vector<FNavContourVertex>> Holes;
		std::vector<std::vector<FVec2XZ>>           OuterShapes;

		for (const std::vector<FNavContourVertex>& RawLoop : Loops)
		{
			LoopXZ.clear();
			LoopXZ.reserve(RawLoop.size());
			for (const FNavContourVertex& Vertex : RawLoop)
			{
				LoopXZ.push_back(FVec2XZ{ static_cast<float>(Vertex.X),
					static_cast<float>(Vertex.Z) });
			}
			const bool bOuter = PolygonArea2XZ(LoopXZ) > 0.0f;

			std::vector<FNavContourVertex> Simplified;
			SimplifyContour(RawLoop, Simplified);
			RemoveLoopDuplicates(Simplified);
			if (Simplified.size() < 3)
			{
				continue;
			}

			if (bOuter)
			{
				std::vector<FVec2XZ> Shape;
				Shape.reserve(Simplified.size());
				for (const FNavContourVertex& Vertex : Simplified)
				{
					Shape.push_back(FVec2XZ{ static_cast<float>(Vertex.X),
						static_cast<float>(Vertex.Z) });
				}
				Outers.push_back(Simplified);
				OuterShapes.push_back(std::move(Shape));
			}
			else
			{
				Holes.push_back(Simplified);
			}
		}

		for (const std::vector<FNavContourVertex>& Hole : Holes)
		{
			const float ProbeX = static_cast<float>(Hole[0].X);
			const float ProbeZ = static_cast<float>(Hole[0].Z);
			for (std::size_t Index = 0; Index < Outers.size(); ++Index)
			{
				if (!PointInPolygonXZ(OuterShapes[Index], ProbeX, ProbeZ))
				{
					continue;
				}
				std::vector<FNavContourVertex> Merged;
				if (MergeHoleIntoOuter(Outers[Index], Hole, Merged))
				{
					Outers[Index] = std::move(Merged);
				}
				break;
			}
		}

		for (const std::vector<FNavContourVertex>& Outer : Outers)
		{
			BuildPolysFromLoop(InGrid, Key, AreaType, Outer, Tile.Polys);
		}
	}

	// Assign every walkable span to the polygon that covers its cell centre at its height.
	for (std::int32_t CellZ = 0; CellZ < Cells; ++CellZ)
	{
		for (std::int32_t CellX = 0; CellX < Cells; ++CellX)
		{
			const std::size_t Cell    = CellIndexOf(CellX, CellZ, Cells);
			const float       CenterX = OriginX + (static_cast<float>(CellX) + 0.5f) * InGrid.CellSize;
			const float       CenterZ = OriginZ + (static_cast<float>(CellZ) + 0.5f) * InGrid.CellSize;

			for (std::int32_t Index = Tile.CellSpanStart[Cell]; Index < Tile.CellSpanStart[Cell + 1];
				 ++Index)
			{
				FNavSpan& Span = Tile.Spans[static_cast<std::size_t>(Index)];
				if (Span.bWalkable == 0)
				{
					continue;
				}
				for (std::size_t PolyIndex = 0; PolyIndex < Tile.Polys.size(); ++PolyIndex)
				{
					const FNavPoly& Poly = Tile.Polys[PolyIndex];
					if (Span.MinY < Poly.MinY - InGrid.MaxStepHeight - KNavStepSlack
						|| Span.MinY > Poly.MaxY + InGrid.MaxStepHeight + KNavStepSlack)
					{
						continue;
					}
					bool bInside = true;
					for (std::int32_t Vertex = 0; Vertex < Poly.VertCount; ++Vertex)
					{
						const FVec3& A = Poly.Verts[Vertex];
						const FVec3& B = Poly.Verts[(Vertex + 1) % Poly.VertCount];
						if (Cross2XZ(B.X - A.X, B.Z - A.Z, CenterX - A.X, CenterZ - A.Z)
							< -KNavEdgeSlack)
						{
							bInside = false;
							break;
						}
					}
					if (bInside)
					{
						Span.PolyIndex = static_cast<std::int32_t>(PolyIndex);
						break;
					}
				}
			}
		}
	}
}

/// @brief The funnel / string pull (Detour's `dtNavMeshQuery::findStraightPath`).
///
/// The implementation works in the **tangent of the lateral angle** of every portal endpoint as seen from
/// the current apex, with the "towards the goal" direction as the reference. That is the classical funnel
/// (the visible cone is `[max of the low edges, min of the high edges]`), but it never depends on a
/// left/right sign convention, and the goal itself is folded in as the last degenerate portal -- which is
/// what makes the final approach respect the funnel instead of cutting through a wall. When a portal
/// narrows the cone to the empty set, the path rounds the bound that closed it FIRST along the corridor,
/// which is the standard "turn at the nearest blocker" rule.
void BuildStraightPath(const FVec3& Start, const FVec3& End, std::span<const FNavPortal> Portals,
	std::vector<FVec3>& OutPoints)
{
	std::vector<FVec3> Local;
	Local.push_back(Start);

	// The goal is folded in as one more degenerate portal, so the last leg is constrained too.
	const std::size_t TotalPortals = Portals.size() + 1;

	FVec3       Apex  = Start;
	std::size_t Index = 0;
	std::size_t Guard = 0;

	while (Index < TotalPortals && ++Guard < 65536)
	{
		float       DirX      = End.X - Apex.X;
		float       DirZ      = End.Z - Apex.Z;
		const float DirLength = std::sqrt(DirX * DirX + DirZ * DirZ);
		if (!(DirLength > KNavTiny))
		{
			break; // the apex already reached the goal
		}
		DirX /= DirLength;
		DirZ /= DirLength;

		// Signed tangent of the lateral angle of `Point` seen from the apex (false when it is behind).
		const auto AngleOf = [&Apex, DirX, DirZ](const FVec3& Point, float& OutAngle) noexcept -> bool
		{
			const float RelX  = Point.X - Apex.X;
			const float RelZ  = Point.Z - Apex.Z;
			const float Along = RelX * DirX + RelZ * DirZ;
			if (!(Along > 1.0e-4f))
			{
				return false;
			}
			OutAngle = (DirX * RelZ - DirZ * RelX) / Along;
			return true;
		};

		float       Upper      = std::numeric_limits<float>::infinity();
		float       Lower      = -std::numeric_limits<float>::infinity();
		FVec3       UpperPoint = Apex;
		FVec3       LowerPoint = Apex;
		std::size_t UpperIndex = Index;
		std::size_t LowerIndex = Index;
		std::size_t NextIndex  = Index;
		bool        bTurned    = false;

		for (std::size_t PortalIndex = Index; PortalIndex < TotalPortals && !bTurned; ++PortalIndex)
		{
			const FVec3 PortalLeft =
				(PortalIndex < Portals.size()) ? Portals[PortalIndex].Left : End;
			const FVec3 PortalRight =
				(PortalIndex < Portals.size()) ? Portals[PortalIndex].Right : End;

			float      AngleA = 0.0f;
			float      AngleB = 0.0f;
			const bool bHasA  = AngleOf(PortalLeft, AngleA);
			const bool bHasB  = AngleOf(PortalRight, AngleB);
			if (!bHasA && !bHasB)
			{
				continue; // the whole portal is behind the apex: no constraint
			}
			if (!bHasA)
			{
				AngleA = AngleB;
			}
			if (!bHasB)
			{
				AngleB = AngleA;
			}

			const bool  bLeftHigher = AngleA >= AngleB;
			const float High        = bLeftHigher ? AngleA : AngleB;
			const float Low         = bLeftHigher ? AngleB : AngleA;
			const FVec3 HighPoint   = bLeftHigher ? PortalLeft : PortalRight;
			const FVec3 LowPoint    = bLeftHigher ? PortalRight : PortalLeft;

			if (High < Upper)
			{
				Upper      = High;
				UpperPoint = HighPoint;
				UpperIndex = PortalIndex;
			}
			if (Low > Lower)
			{
				Lower      = Low;
				LowerPoint = LowPoint;
				LowerIndex = PortalIndex;
			}

			if (Lower > Upper + KNavFunnelEpsilon)
			{
				// The cone is empty: round the bound that was reached first along the corridor.
				if (UpperIndex <= LowerIndex)
				{
					Local.push_back(UpperPoint);
					Apex  = UpperPoint;
					Index = UpperIndex + 1;
				}
				else
				{
					Local.push_back(LowerPoint);
					Apex  = LowerPoint;
					Index = LowerIndex + 1;
				}
				bTurned = true;
				continue;
			}

			NextIndex = PortalIndex + 1;
		}

		if (!bTurned)
		{
			Index = NextIndex;
		}
	}

	Local.push_back(End);

	for (const FVec3& Point : Local)
	{
		if (!OutPoints.empty() && NearlyEqual3(OutPoints.back(), Point))
		{
			continue;
		}
		OutPoints.push_back(Point);
	}
}

/// @brief Appends one waypoint unless it duplicates the previous one.
void PushWaypoint(std::vector<FVec3>& Points, const FVec3& Point)
{
	if (!Points.empty() && NearlyEqual3(Points.back(), Point))
	{
		return;
	}
	Points.push_back(Point);
}

} // namespace

namespace
{

/// @brief The anonymous `Navigation` module: `IModule` + `INavigationService`.
class FNavigationModule final
	: public Maho::IModule
	, public Maho::INavigationService
{
public:
	// ---- IModule -------------------------------------------------------------------------------

	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ---- INavigationService --------------------------------------------------------------------

	bool        Configure(const FNavTileConfig& Config) override;
	bool        BuildTileFromTriangles(std::int32_t TileX, std::int32_t TileZ,
		std::span<const FNavInputTriangle> Triangles) override;
	bool        AddDynamicObstacle(const FNavObstacleBox& Box) override;
	bool        RemoveDynamicObstacle(std::uint32_t ObstacleId) override;
	std::size_t RebuildDirtyTiles() override;
	bool        IsPointWalkable(const FVec3& Point) const override;
	bool        FindPath(const FVec3& Start, const FVec3& Goal, FNavPathResult& OutPath) const override;
	void        ComputeAvoidanceVelocities(std::span<const FRvoAgentDesc> Agents,
		std::vector<FVec3>& OutNewVelocities) const override;
	[[nodiscard]] std::size_t GetTileCount() const noexcept override;
	[[nodiscard]] std::size_t GetDirtyTileCount() const noexcept override;
	void                      Clear() override;

	// ---- UE 5.6 Recast upgrade -----------------------------------------------------------------

	bool BuildTileFromAreaTriangles(std::int32_t TileX, std::int32_t TileZ,
		std::span<const FNavAreaTriangle> Triangles) override;
	bool AddOffMeshLink(const FNavOffMeshLinkDesc& Link) override;
	bool RemoveOffMeshLink(std::uint32_t LinkId) override;
	bool FindPathFiltered(const FVec3& Start, const FVec3& Goal, const FNavQueryFilter& Filter,
		FNavPathResult& OutPath) const override;
	std::size_t              RebuildDirtyTilesBudgeted(float BudgetMs) override;
	[[nodiscard]] FNavMeshStats GetNavMeshStats() const override;

private:
	// ---- configuration -------------------------------------------------------------------------

	[[nodiscard]] bool ApplyConfig(const FNavTileConfig& Config);

	// ---- tile access ---------------------------------------------------------------------------

	[[nodiscard]] FNavTile*       FindTile(const FCellKey& Key);
	[[nodiscard]] const FNavTile* FindTile(const FCellKey& Key) const;

	// ---- baking --------------------------------------------------------------------------------

	void BakeTile(FNavTile& Tile, const FCellKey& Key);
	void MarkTilesDirtyForBox(const FNavObstacleBox& Box);
	void RebuildTile(const FCellKey& Key);

	// ---- polygon graph -------------------------------------------------------------------------

	void RelinkAll();
	void BuildQueryMesh();

	// ---- queries -------------------------------------------------------------------------------

	/// @brief Resolves one world point to (snapped point, global polygon) on the walkable mesh.
	[[nodiscard]] bool SnapToNavMesh(const FVec3& Point, float SearchRadius, FVec3& OutPoint,
		std::int32_t& OutPoly) const;
	[[nodiscard]] bool SnapInsideColumn(std::int32_t TileX, std::int32_t TileZ, std::int32_t CellX,
		std::int32_t CellZ, const FVec3& Point, bool bExactPoint, FVec3& OutPoint,
		std::int32_t& OutPoly) const;

	void ResolveOffMeshLinks(const FNavQueryFilter& Filter,
		std::vector<FNavResolvedLink>& OutLinks) const;

	// ---- pathing -------------------------------------------------------------------------------

	[[nodiscard]] bool RunSearch(const FVec3& StartPoint, std::int32_t StartPoly,
		const FVec3& GoalPoint, std::int32_t GoalPoly, const FNavQueryFilter& Filter,
		const std::vector<FNavResolvedLink>& Links, FNavPathResult& OutPath) const;

	/// @brief Emits the left/right portal between two adjacent polygons (ordered by travel direction).
	[[nodiscard]] bool MakePortal(std::int32_t FromPoly, std::int32_t ToPoly, FNavPortal& OutPortal) const;

	// ---- avoidance -----------------------------------------------------------------------------

	[[nodiscard]] static FAvoidanceEvaluation EvaluateAvoidanceCandidate(const FRvoAgentDesc& Self,
		std::span<const FRvoAgentDesc> Agents, std::size_t SelfIndex, const FVec3& Candidate);

	// ---- state ---------------------------------------------------------------------------------

	FNavTileConfig                                 Config;
	FNavGrid                                       Grid;
	std::map<FCellKey, FNavTile>                   Tiles;
	std::set<FCellKey>                             DirtyTiles;
	std::map<std::uint32_t, Maho::FNavObstacleBox> Obstacles;
	std::map<std::uint32_t, FNavOffMeshLinkDesc>   OffMeshLinks;

	std::vector<FNavPolyRef> PolyRefs;
	FNavQueryMesh            QueryMesh;

	/// @brief Flat A* node pool / open set (mutable because queries are const but reuse them).
	mutable std::vector<FNavSearchNode> SearchNodes;
	mutable std::vector<std::int32_t>   OpenHeap;
	mutable std::vector<std::int32_t>   OffMeshBegin;
	mutable std::vector<std::int32_t>   OffMeshItems;
	mutable std::vector<std::int32_t>   SearchChain;
};

// ---- IModule ---------------------------------------------------------------------------------------

bool FNavigationModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetNavigationService() != nullptr)
	{
		MAHO_LOG_ERROR("Navigation",
			"an INavigationService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::INavigationService>(this))
	{
		MAHO_LOG_ERROR("Navigation", "the INavigationService slot was rejected by the service registry");
		return false;
	}

	(void)ApplyConfig(FNavTileConfig{});
	MAHO_LOG_INFO("Navigation",
		"tiled multi-span Recast navmesh installed (voxelize + regions + contours + polygons + funnel)");
	return true;
}

void FNavigationModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::INavigationService>(this);
	Clear();
	MAHO_LOG_INFO("Navigation", "tiled navmesh shut down (every tile, obstacle and link released)");
}

// ---- configuration ---------------------------------------------------------------------------------

bool FNavigationModule::ApplyConfig(const FNavTileConfig& NewConfig)
{
	if (!std::isfinite(NewConfig.TileSizeMeters) || !(NewConfig.TileSizeMeters > 0.0f)
		|| !std::isfinite(NewConfig.CellSizeMeters) || !(NewConfig.CellSizeMeters > 0.0f)
		|| !std::isfinite(NewConfig.AgentRadius) || NewConfig.AgentRadius < 0.0f
		|| !std::isfinite(NewConfig.AgentHeight) || NewConfig.AgentHeight < 0.0f
		|| !std::isfinite(NewConfig.MaxStepHeight) || NewConfig.MaxStepHeight < 0.0f
		|| !std::isfinite(NewConfig.MaxWalkableSlopeDeg) || !(NewConfig.MaxWalkableSlopeDeg > 0.0f)
		|| !(NewConfig.MaxWalkableSlopeDeg < 90.0f))
	{
		return false;
	}

	Config = NewConfig;

	Grid.TileSize      = NewConfig.TileSizeMeters;
	Grid.CellSize      = NewConfig.CellSizeMeters;
	Grid.AgentRadius   = NewConfig.AgentRadius;
	Grid.AgentHeight   = NewConfig.AgentHeight;
	Grid.MaxStepHeight = NewConfig.MaxStepHeight;
	Grid.SlopeCos      = std::cos(NewConfig.MaxWalkableSlopeDeg * Maho::KDegToRad);
	Grid.SlopeTan      = std::tan(NewConfig.MaxWalkableSlopeDeg * Maho::KDegToRad);

	const float        RawCells = NewConfig.TileSizeMeters / NewConfig.CellSizeMeters;
	const std::int32_t Cells    = ClampInt(static_cast<std::int32_t>(std::lround(RawCells)), 1,
		   KNavMaxCellsPerTile);
	Grid.CellsPerTile           = Cells;

	// A new cell size / tile size invalidates every baked span and polygon, so the grid is dropped.
	Tiles.clear();
	DirtyTiles.clear();
	PolyRefs.clear();
	QueryMesh.Polys.clear();
	QueryMesh.Links.clear();
	return true;
}

bool FNavigationModule::Configure(const FNavTileConfig& NewConfig)
{
	return ApplyConfig(NewConfig);
}

// ---- tile access -----------------------------------------------------------------------------------

FNavTile* FNavigationModule::FindTile(const FCellKey& Key)
{
	const auto It = Tiles.find(Key);
	return It == Tiles.end() ? nullptr : &It->second;
}

const FNavTile* FNavigationModule::FindTile(const FCellKey& Key) const
{
	const auto It = Tiles.find(Key);
	return It == Tiles.end() ? nullptr : &It->second;
}

// ---- baking ----------------------------------------------------------------------------------------

void FNavigationModule::BakeTile(FNavTile& Tile, const FCellKey& Key)
{
	std::vector<std::vector<FNavSurface>> Columns;
	RasterizeTileSurfaces(Grid, Key, Tile.SourceTriangles, Columns);

	BuildTileSpans(Grid, Columns, Tile.Spans, Tile.CellSpanStart);
	BuildSpanConnections(Grid, Tile);

	FilterLedgeSpans(Grid, Tile);
	StampObstacles(Grid, Key, Tile, Obstacles);
	ErodeWalkableArea(Grid, Tile);

	// The filters only remove walkable layers, so the connection graph is rebuilt once at the end.
	BuildSpanConnections(Grid, Tile);

	std::vector<std::uint16_t> Distances;
	BuildDistanceField(Grid, Tile, Distances);
	BuildRegions(Tile, Distances, Tile.Regions);
	BuildPolyMesh(Grid, Key, Tile, Tile.Regions);
}

void FNavigationModule::RebuildTile(const FCellKey& Key)
{
	FNavTile* Tile = FindTile(Key);
	if (Tile == nullptr)
	{
		return;
	}
	BakeTile(*Tile, Key);
}

bool FNavigationModule::BuildTileFromAreaTriangles(std::int32_t TileX, std::int32_t TileZ,
	std::span<const FNavAreaTriangle> Triangles)
{
	FNavTile Tile;
	Tile.SourceTriangles.assign(Triangles.begin(), Triangles.end());

	const FCellKey Key{ TileX, TileZ };
	BakeTile(Tile, Key);

	bool bAnyWalkable = false;
	for (const FNavSpan& Span : Tile.Spans)
	{
		if (Span.bWalkable != 0)
		{
			bAnyWalkable = true;
			break;
		}
	}

	Tiles[Key] = std::move(Tile);
	DirtyTiles.erase(Key);
	RelinkAll();
	return bAnyWalkable;
}

bool FNavigationModule::BuildTileFromTriangles(std::int32_t TileX, std::int32_t TileZ,
	std::span<const FNavInputTriangle> Triangles)
{
	std::vector<FNavAreaTriangle> Tagged;
	Tagged.reserve(Triangles.size());
	for (const FNavInputTriangle& Triangle : Triangles)
	{
		FNavAreaTriangle Entry;
		Entry.Triangle = Triangle;
		Entry.AreaType = ENavAreaType::Default;
		Tagged.push_back(Entry);
	}
	return BuildTileFromAreaTriangles(TileX, TileZ, Tagged);
}

void FNavigationModule::MarkTilesDirtyForBox(const FNavObstacleBox& Box)
{
	const float Pad = Grid.AgentRadius;

	const std::int32_t MinTileX = static_cast<std::int32_t>(
		std::floor((Box.Min.X - Pad) / Grid.TileSize));
	const std::int32_t MaxTileX = static_cast<std::int32_t>(
		std::floor((Box.Max.X + Pad) / Grid.TileSize));
	const std::int32_t MinTileZ = static_cast<std::int32_t>(
		std::floor((Box.Min.Z - Pad) / Grid.TileSize));
	const std::int32_t MaxTileZ = static_cast<std::int32_t>(
		std::floor((Box.Max.Z + Pad) / Grid.TileSize));

	for (std::int32_t TileZ = MinTileZ; TileZ <= MaxTileZ; ++TileZ)
	{
		for (std::int32_t TileX = MinTileX; TileX <= MaxTileX; ++TileX)
		{
			const FCellKey Key{ TileX, TileZ };
			if (Tiles.find(Key) != Tiles.end())
			{
				DirtyTiles.insert(Key);
			}
		}
	}
}

bool FNavigationModule::AddDynamicObstacle(const FNavObstacleBox& Box)
{
	if (Box.ObstacleId == 0 || !IsFinite3(Box.Min) || !IsFinite3(Box.Max))
	{
		return false;
	}

	FNavObstacleBox Normalized = Box;
	Normalized.Min = FVec3{ std::min(Box.Min.X, Box.Max.X), std::min(Box.Min.Y, Box.Max.Y),
		std::min(Box.Min.Z, Box.Max.Z) };
	Normalized.Max = FVec3{ std::max(Box.Min.X, Box.Max.X), std::max(Box.Min.Y, Box.Max.Y),
		std::max(Box.Min.Z, Box.Max.Z) };

	const auto Existing = Obstacles.find(Box.ObstacleId);
	if (Existing != Obstacles.end())
	{
		MarkTilesDirtyForBox(Existing->second);
	}
	Obstacles[Box.ObstacleId] = Normalized;
	MarkTilesDirtyForBox(Normalized);
	return true;
}

bool FNavigationModule::RemoveDynamicObstacle(std::uint32_t ObstacleId)
{
	if (ObstacleId == 0)
	{
		return false;
	}

	const auto It = Obstacles.find(ObstacleId);
	if (It == Obstacles.end())
	{
		return false;
	}

	MarkTilesDirtyForBox(It->second);
	Obstacles.erase(It);
	return true;
}

std::size_t FNavigationModule::RebuildDirtyTiles()
{
	std::size_t Rebuilt = 0;

	for (const FCellKey& Key : DirtyTiles)
	{
		FNavTile* Tile = FindTile(Key);
		if (Tile == nullptr)
		{
			continue;
		}
		BakeTile(*Tile, Key);
		++Rebuilt;
	}

	DirtyTiles.clear();
	if (Rebuilt > 0)
	{
		RelinkAll();
	}
	return Rebuilt;
}

std::size_t FNavigationModule::RebuildDirtyTilesBudgeted(float BudgetMs)
{
	const auto        Start  = std::chrono::steady_clock::now();
	const std::chrono::duration<double, std::milli> Budget(static_cast<double>(BudgetMs));
	std::size_t       Rebuilt = 0;

	// Deterministic order: `DirtyTiles` is an ordered set, so a sliced rebuild always resumes at the
	// same tile for the same input.
	auto It = DirtyTiles.begin();
	while (It != DirtyTiles.end())
	{
		const FCellKey Key = *It;
		It                 = DirtyTiles.erase(It);

		FNavTile* Tile = FindTile(Key);
		if (Tile == nullptr)
		{
			continue;
		}
		BakeTile(*Tile, Key);
		++Rebuilt;

		// A non-positive budget still rebuilds exactly one tile: a caller can never starve the queue.
		if (!(BudgetMs > 0.0f))
		{
			break;
		}
		if ((std::chrono::steady_clock::now() - Start) >= Budget)
		{
			break;
		}
	}

	if (Rebuilt > 0)
	{
		RelinkAll();
	}
	return Rebuilt;
}

bool FNavigationModule::AddOffMeshLink(const FNavOffMeshLinkDesc& Link)
{
	if (Link.LinkId == 0 || !IsFinite3(Link.Start) || !IsFinite3(Link.End))
	{
		return false;
	}
	if (!(Link.RadiusMeters >= 0.0f) || !std::isfinite(Link.RadiusMeters)
		|| !std::isfinite(Link.CostMultiplier) || Link.CostMultiplier < 0.0f)
	{
		return false;
	}
	if ((Link.End - Link.Start).LengthSq() <= KNavTiny)
	{
		return false;
	}

	OffMeshLinks[Link.LinkId] = Link;
	RelinkAll();
	return true;
}

bool FNavigationModule::RemoveOffMeshLink(std::uint32_t LinkId)
{
	if (LinkId == 0)
	{
		return false;
	}
	const auto It = OffMeshLinks.find(LinkId);
	if (It == OffMeshLinks.end())
	{
		return false;
	}
	OffMeshLinks.erase(It);
	RelinkAll();
	return true;
}

// ---- polygon graph ---------------------------------------------------------------------------------

/// @brief Prepends one directed portal to a polygon's chain (no cap: the chain grows with the geometry).
///
/// There is deliberately no "the polygon is full" branch: a portal exists or it does not, and the previous
/// `Links[16]` ceiling made the answer depend on how many neighbours happened to be linked BEFORE this one.
void AddPolyLink(FNavTile& Tile, std::int32_t LocalPoly, std::int32_t NeighbourLocal,
	std::int32_t NeighbourGlobal, const FVec3& PortalA, const FVec3& PortalB, bool bCrossTile)
{
	if (LocalPoly < 0 || static_cast<std::size_t>(LocalPoly) >= Tile.Polys.size())
	{
		return;
	}
	FNavPoly& Poly = Tile.Polys[static_cast<std::size_t>(LocalPoly)];

	FNavLink Link;
	Link.PolyBLocal  = NeighbourLocal;
	Link.PolyBGlobal = NeighbourGlobal;
	Link.PortalA     = PortalA;
	Link.PortalB     = PortalB;
	Link.bCrossTile  = bCrossTile ? 1 : 0;
	Link.Next        = Poly.FirstLink;

	Poly.FirstLink = static_cast<std::int32_t>(Tile.Links.size());
	Tile.Links.push_back(Link);
}

/// @brief One accumulated portal between two polygons: the farthest pair of shared cell corners.
///
/// The portal geometry is derived from the SPAN GRAPH (the exact 4-connected cell/span adjacency) and not
/// from the simplified polygon outlines. That is deliberate: Douglas-Peucker may move two neighbouring
/// regions' shared boundary by up to a cell, so matching the outlines would silently drop real portals
/// (a Mud strip or a Road bridge split by a tile boundary is exactly where that happens).
struct FNavPortalSeed
{
	FVec3 First{};
	FVec3 Farthest{};
	float Spread = -1.0f;
};

/// @brief Adds one shared cell edge to the `(PolyA, PolyB)` accumulator.
void AddPortalSeed(std::map<std::pair<std::int32_t, std::int32_t>, FNavPortalSeed>& Seeds,
	std::int32_t PolyA, std::int32_t PolyB, const FVec3& CornerA, const FVec3& CornerB)
{
	if (PolyA < 0 || PolyB < 0 || PolyA == PolyB)
	{
		return;
	}

	const std::pair<std::int32_t, std::int32_t> Key{ std::min(PolyA, PolyB),
		std::max(PolyA, PolyB) };
	const auto                                  It = Seeds.find(Key);
	if (It == Seeds.end())
	{
		FNavPortalSeed Seed;
		Seed.First    = CornerA;
		Seed.Farthest = CornerB;
		Seed.Spread   = (CornerB - CornerA).Length();
		Seeds.emplace(Key, Seed);
		return;
	}

	FNavPortalSeed& Seed = It->second;
	const float     ToA  = (CornerA - Seed.First).Length();
	const float     ToB  = (CornerB - Seed.First).Length();
	if (ToA > Seed.Spread)
	{
		Seed.Spread   = ToA;
		Seed.Farthest = CornerA;
	}
	if (ToB > Seed.Spread)
	{
		Seed.Spread   = ToB;
		Seed.Farthest = CornerB;
	}
}

/// @brief The two world-space corners of the shared side `Dir` of cell `(CellX, CellZ)`.
void PortalCorners(const FNavGrid& InGrid, const FCellKey& Key, std::int32_t CellX,
	std::int32_t CellZ, std::int32_t Dir, float Y, FVec3& OutA, FVec3& OutB)
{
	const float OriginX = static_cast<float>(Key.first) * InGrid.TileSize;
	const float OriginZ = static_cast<float>(Key.second) * InGrid.TileSize;
	float       Ax      = 0.0f;
	float       Az      = 0.0f;
	float       Bx      = 0.0f;
	float       Bz      = 0.0f;
	switch (Dir)
	{
	case 0: // -X side
		Ax = static_cast<float>(CellX);
		Az = static_cast<float>(CellZ);
		Bx = Ax;
		Bz = Az + 1.0f;
		break;
	case 1: // +X side
		Ax = static_cast<float>(CellX + 1);
		Az = static_cast<float>(CellZ);
		Bx = Ax;
		Bz = Az + 1.0f;
		break;
	case 2: // -Z side
		Ax = static_cast<float>(CellX);
		Az = static_cast<float>(CellZ);
		Bx = Ax + 1.0f;
		Bz = Az;
		break;
	default: // +Z side
		Ax = static_cast<float>(CellX);
		Az = static_cast<float>(CellZ + 1);
		Bx = Ax + 1.0f;
		Bz = Az;
		break;
	}
	OutA = FVec3{ OriginX + Ax * InGrid.CellSize, Y, OriginZ + Az * InGrid.CellSize };
	OutB = FVec3{ OriginX + Bx * InGrid.CellSize, Y, OriginZ + Bz * InGrid.CellSize };
}

/// @brief Collects every portal inside one tile from its span connections.
void CollectIntraTileSeeds(const FNavGrid& InGrid, const FCellKey& Key, const FNavTile& Tile,
	std::map<std::pair<std::int32_t, std::int32_t>, FNavPortalSeed>& Seeds)
{
	const std::int32_t Cells = InGrid.CellsPerTile;
	for (std::int32_t CellZ = 0; CellZ < Cells; ++CellZ)
	{
		for (std::int32_t CellX = 0; CellX < Cells; ++CellX)
		{
			const std::size_t Cell = CellIndexOf(CellX, CellZ, Cells);
			for (std::int32_t Index = Tile.CellSpanStart[Cell]; Index < Tile.CellSpanStart[Cell + 1];
				 ++Index)
			{
				const FNavSpan& Span = Tile.Spans[static_cast<std::size_t>(Index)];
				if (Span.bWalkable == 0 || Span.PolyIndex < 0)
				{
					continue;
				}
				for (std::int32_t Dir = 0; Dir < 4; ++Dir)
				{
					const std::int32_t Other = Span.Connections[Dir];
					if (Other < 0)
					{
						continue;
					}
					const FNavSpan& Neighbour = Tile.Spans[static_cast<std::size_t>(Other)];
					if (Neighbour.bWalkable == 0 || Neighbour.PolyIndex < 0)
					{
						continue;
					}
					FVec3 CornerA;
					FVec3 CornerB;
					PortalCorners(InGrid, Key, CellX, CellZ, Dir, Span.MinY, CornerA, CornerB);
					AddPortalSeed(Seeds, Tile.FirstGlobalPoly + Span.PolyIndex,
						Tile.FirstGlobalPoly + Neighbour.PolyIndex, CornerA, CornerB);
				}
			}
		}
	}
}

/// @brief Collects the cross-tile portals from the `+X` / `+Z` sides of one tile.
void CollectCrossTileSeeds(const FNavGrid& InGrid, const std::map<FCellKey, FNavTile>& Tiles,
	const FCellKey& Key, const FNavTile& Tile,
	std::map<std::pair<std::int32_t, std::int32_t>, FNavPortalSeed>& Seeds)
{
	const std::int32_t Cells     = InGrid.CellsPerTile;
	const float        Allowance = InGrid.StepAllowance(InGrid.CellSize) + KNavStepSlack;

	for (std::int32_t Side = 0; Side < 2; ++Side)
	{
		const std::int32_t NeighbourX = Key.first + (Side == 0 ? 1 : 0);
		const std::int32_t NeighbourZ = Key.second + (Side == 0 ? 0 : 1);
		const auto         It         = Tiles.find(FCellKey{ NeighbourX, NeighbourZ });
		if (It == Tiles.end())
		{
			continue;
		}
		const FNavTile& Neighbour = It->second;

		for (std::int32_t Line = 0; Line < Cells; ++Line)
		{
			const std::int32_t CellX     = (Side == 0) ? Cells - 1 : Line;
			const std::int32_t CellZ     = (Side == 0) ? Line : Cells - 1;
			const std::int32_t OtherX    = (Side == 0) ? 0 : Line;
			const std::int32_t OtherZ    = (Side == 0) ? Line : 0;
			const std::size_t  Cell      = CellIndexOf(CellX, CellZ, Cells);
			const std::size_t  OtherCell = CellIndexOf(OtherX, OtherZ, Cells);

			for (std::int32_t Index = Tile.CellSpanStart[Cell]; Index < Tile.CellSpanStart[Cell + 1];
				 ++Index)
			{
				const FNavSpan& Span = Tile.Spans[static_cast<std::size_t>(Index)];
				if (Span.bWalkable == 0 || Span.PolyIndex < 0)
				{
					continue;
				}
				for (std::int32_t Other = Neighbour.CellSpanStart[OtherCell];
					 Other < Neighbour.CellSpanStart[OtherCell + 1]; ++Other)
				{
					const FNavSpan& Across = Neighbour.Spans[static_cast<std::size_t>(Other)];
					if (Across.bWalkable == 0 || Across.PolyIndex < 0)
					{
						continue;
					}
					const float Top = std::min(Span.MaxY, Across.MaxY);
					const float Bot = std::max(Span.MinY, Across.MinY);
					if (Top - Bot < InGrid.AgentHeight - KNavStepSlack)
					{
						continue;
					}
					if (std::fabs(Across.MinY - Span.MinY) > Allowance)
					{
						continue;
					}

					FVec3 CornerA;
					FVec3 CornerB;
					PortalCorners(InGrid, Key, CellX, CellZ, Side == 0 ? 1 : 3, Span.MinY, CornerA,
						CornerB);
					AddPortalSeed(Seeds, Tile.FirstGlobalPoly + Span.PolyIndex,
						Neighbour.FirstGlobalPoly + Across.PolyIndex, CornerA, CornerB);
					break; // one matching layer per span is enough
				}
			}
		}
	}
}


void FNavigationModule::BuildQueryMesh()
{
	QueryMesh.Polys.clear();
	QueryMesh.Links.clear();
	QueryMesh.Polys.reserve(PolyRefs.size());

	for (const auto& Pair : Tiles)
	{
		const FNavTile& Tile = Pair.second;
		for (std::size_t Index = 0; Index < Tile.Polys.size(); ++Index)
		{
			const FNavPoly&  Poly  = Tile.Polys[Index];
			FNavQueryPoly    Query;
			Query.CenterX   = Poly.CenterX;
			Query.CenterZ   = Poly.CenterZ;
			Query.MinY      = Poly.MinY;
			Query.MaxY      = Poly.MaxY;
			Query.AreaType  = Poly.AreaType;
			Query.LinkBegin = static_cast<std::int32_t>(QueryMesh.Links.size());
			// Walk the polygon's portal CHAIN; the query mesh stays a flat `[LinkBegin, LinkBegin+LinkCount)`
			// run, so every consumer keeps its contiguous iteration.
			std::int32_t QueryLinkCount = 0;
			for (std::int32_t LinkIndex = Poly.FirstLink; LinkIndex >= 0;
				 LinkIndex = Tile.Links[static_cast<std::size_t>(LinkIndex)].Next)
			{
				const FNavLink& Link = Tile.Links[static_cast<std::size_t>(LinkIndex)];
				FNavQueryLink   Entry;
				Entry.PolyB   = Link.PolyBGlobal;
				Entry.PortalA = Link.PortalA;
				Entry.PortalB = Link.PortalB;
				Entry.Cost    = 0.0f;
				QueryMesh.Links.push_back(Entry);
				++QueryLinkCount;
			}
			Query.LinkCount = QueryLinkCount;
			QueryMesh.Polys.push_back(Query);
		}
	}
}

void FNavigationModule::RelinkAll()
{
	PolyRefs.clear();

	std::int32_t Total = 0;
	for (auto& Pair : Tiles)
	{
		FNavTile& Tile       = Pair.second;
		Tile.FirstGlobalPoly = Total;
		Tile.Links.clear();
		for (FNavPoly& Poly : Tile.Polys)
		{
			// The chain lives entirely in `Tile.Links`, so clearing that array and resetting every head is
			// the complete reset -- there is no per-polygon index array left to scrub.
			Poly.FirstLink = -1;
		}
		for (std::size_t Index = 0; Index < Tile.Polys.size(); ++Index)
		{
			PolyRefs.push_back(FNavPolyRef{ Pair.first.first, Pair.first.second,
				static_cast<std::int32_t>(Index) });
		}
		Total += static_cast<std::int32_t>(Tile.Polys.size());
	}

	// The portal graph comes from the exact span adjacency, grouped per unordered polygon pair so that a
	// long shared boundary (a 40 m Mud edge is 80 cell sides) becomes ONE portal instead of 80 links.
	std::map<std::pair<std::int32_t, std::int32_t>, FNavPortalSeed> Seeds;
	for (const auto& Pair : Tiles)
	{
		CollectIntraTileSeeds(Grid, Pair.first, Pair.second, Seeds);
	}
	for (const auto& Pair : Tiles)
	{
		CollectCrossTileSeeds(Grid, Tiles, Pair.first, Pair.second, Seeds);
	}

	for (const auto& SeedPair : Seeds)
	{
		const FNavPortalSeed& Seed = SeedPair.second;
		if (!(Seed.Spread > KNavTiny))
		{
			continue;
		}

		const FNavPolyRef& RefA = PolyRefs[static_cast<std::size_t>(SeedPair.first.first)];
		const FNavPolyRef& RefB = PolyRefs[static_cast<std::size_t>(SeedPair.first.second)];
		const auto TileA = Tiles.find(FCellKey{ RefA.TileX, RefA.TileZ });
		const auto TileB = Tiles.find(FCellKey{ RefB.TileX, RefB.TileZ });
		if (TileA == Tiles.end() || TileB == Tiles.end())
		{
			continue;
		}
		FNavTile&  ShapeA     = TileA->second;
		FNavTile&  ShapeB     = TileB->second;
		const bool bCrossTile = RefA.TileX != RefB.TileX || RefA.TileZ != RefB.TileZ;

		AddPolyLink(ShapeA, RefA.LocalPoly, bCrossTile ? -1 : RefB.LocalPoly, SeedPair.first.second,
			Seed.First, Seed.Farthest, bCrossTile);
		AddPolyLink(ShapeB, RefB.LocalPoly, bCrossTile ? -1 : RefA.LocalPoly, SeedPair.first.first,
			Seed.First, Seed.Farthest, bCrossTile);
	}

	BuildQueryMesh();
}

// ---- queries ---------------------------------------------------------------------------------------

bool FNavigationModule::SnapInsideColumn(std::int32_t TileX, std::int32_t TileZ, std::int32_t CellX,
	std::int32_t CellZ, const FVec3& Point, bool bExactPoint, FVec3& OutPoint,
	std::int32_t& OutPoly) const
{
	const FNavTile* Tile = FindTile(FCellKey{ TileX, TileZ });
	if (Tile == nullptr)
	{
		return false;
	}
	if (CellX < 0 || CellZ < 0 || CellX >= Grid.CellsPerTile || CellZ >= Grid.CellsPerTile)
	{
		return false;
	}

	const std::size_t Cell = CellIndexOf(CellX, CellZ, Grid.CellsPerTile);

	std::int32_t Best         = -1;
	float        BestVertical = std::numeric_limits<float>::infinity();
	for (std::int32_t Index = Tile->CellSpanStart[Cell]; Index < Tile->CellSpanStart[Cell + 1];
		 ++Index)
	{
		const FNavSpan& Span = Tile->Spans[static_cast<std::size_t>(Index)];
		if (Span.bWalkable == 0 || Span.PolyIndex < 0)
		{
			continue;
		}
		const float Vertical = std::fabs(Span.MinY - Point.Y);
		if (bExactPoint && Vertical > Grid.MaxStepHeight + KNavStepSlack)
		{
			continue;
		}
		if (Vertical < BestVertical)
		{
			BestVertical = Vertical;
			Best         = Index;
		}
	}
	if (Best < 0)
	{
		return false;
	}

	const FNavSpan& Span    = Tile->Spans[static_cast<std::size_t>(Best)];
	const float     OriginX = static_cast<float>(TileX) * Grid.TileSize;
	const float     OriginZ = static_cast<float>(TileZ) * Grid.TileSize;

	if (bExactPoint)
	{
		OutPoint = FVec3{ Point.X, Span.MinY, Point.Z };
	}
	else
	{
		OutPoint = FVec3{ OriginX + (static_cast<float>(CellX) + 0.5f) * Grid.CellSize, Span.MinY,
			OriginZ + (static_cast<float>(CellZ) + 0.5f) * Grid.CellSize };
	}
	OutPoly = Tile->FirstGlobalPoly + Span.PolyIndex;
	return true;
}

bool FNavigationModule::SnapToNavMesh(const FVec3& Point, float SearchRadius, FVec3& OutPoint,
	std::int32_t& OutPoly) const
{
	OutPoly = -1;
	if (!IsFinite3(Point) || Grid.CellsPerTile <= 0)
	{
		return false;
	}

	const std::int32_t Cells   = Grid.CellsPerTile;
	const std::int32_t TileX   = static_cast<std::int32_t>(std::floor(Point.X / Grid.TileSize));
	const std::int32_t TileZ   = static_cast<std::int32_t>(std::floor(Point.Z / Grid.TileSize));
	const float        OriginX = static_cast<float>(TileX) * Grid.TileSize;
	const float        OriginZ = static_cast<float>(TileZ) * Grid.TileSize;
	const std::int32_t LocalX  = ClampInt(static_cast<std::int32_t>(
		std::floor((Point.X - OriginX) / Grid.CellSize)), 0, Cells - 1);
	const std::int32_t LocalZ  = ClampInt(static_cast<std::int32_t>(
		std::floor((Point.Z - OriginZ) / Grid.CellSize)), 0, Cells - 1);

	// 1) The point stands on a walkable layer of its own column: keep the exact position.
	if (SnapInsideColumn(TileX, TileZ, LocalX, LocalZ, Point, true, OutPoint, OutPoly))
	{
		return true;
	}

	// 2) Otherwise search outward, ring by ring, and take the closest walkable layer centre.
	const std::int32_t RadiusCells = std::max(
		1, static_cast<std::int32_t>(std::ceil(SearchRadius / Grid.CellSize)));
	const std::int32_t GlobalCellX = TileX * Cells + LocalX;
	const std::int32_t GlobalCellZ = TileZ * Cells + LocalZ;

	const auto Abs = [](std::int32_t Value) noexcept
	{
		return Value < 0 ? -Value : Value;
	};

	for (std::int32_t Ring = 1; Ring <= RadiusCells; ++Ring)
	{
		bool         bFound       = false;
		float        BestDistance = std::numeric_limits<float>::infinity();
		FVec3        BestPoint{};
		std::int32_t BestPoly     = -1;

		for (std::int32_t DeltaZ = -Ring; DeltaZ <= Ring; ++DeltaZ)
		{
			for (std::int32_t DeltaX = -Ring; DeltaX <= Ring; ++DeltaX)
			{
				if (std::max(Abs(DeltaX), Abs(DeltaZ)) != Ring)
				{
					continue;
				}

				const std::int32_t CandidateX = GlobalCellX + DeltaX;
				const std::int32_t CandidateZ = GlobalCellZ + DeltaZ;
				const std::int32_t OwnerX     = FloorDiv(CandidateX, Cells);
				const std::int32_t OwnerZ     = FloorDiv(CandidateZ, Cells);
				const std::int32_t CellX      = CandidateX - OwnerX * Cells;
				const std::int32_t CellZ      = CandidateZ - OwnerZ * Cells;

				FVec3        CandidatePoint{};
				std::int32_t CandidatePoly = -1;
				if (!SnapInsideColumn(OwnerX, OwnerZ, CellX, CellZ, Point, false, CandidatePoint,
						CandidatePoly))
				{
					continue;
				}

				const float Distance =
					DistanceXZ(CandidatePoint.X, CandidatePoint.Z, Point.X, Point.Z)
					+ std::fabs(CandidatePoint.Y - Point.Y);
				if (Distance < BestDistance)
				{
					BestDistance = Distance;
					BestPoint    = CandidatePoint;
					BestPoly     = CandidatePoly;
					bFound       = true;
				}
			}
		}

		if (bFound)
		{
			OutPoint = BestPoint;
			OutPoly  = BestPoly;
			return true;
		}
	}

	return false;
}

void FNavigationModule::ResolveOffMeshLinks(const FNavQueryFilter& Filter,
	std::vector<FNavResolvedLink>& OutLinks) const
{
	OutLinks.clear();
	if (!Filter.bUseOffMeshLinks)
	{
		return;
	}

	for (const auto& Pair : OffMeshLinks)
	{
		const FNavOffMeshLinkDesc& Link = Pair.second;
		const float Radius = std::max(Link.RadiusMeters, 0.05f);

		FVec3        StartPoint{};
		FVec3        EndPoint{};
		std::int32_t StartPoly = -1;
		std::int32_t EndPoly   = -1;
		if (!SnapToNavMesh(Link.Start, Radius, StartPoint, StartPoly))
		{
			continue; // dangling link: one endpoint is not on the baked mesh yet
		}
		if (!SnapToNavMesh(Link.End, Radius, EndPoint, EndPoly))
		{
			continue;
		}
		if (StartPoly < 0 || EndPoly < 0 || StartPoly == EndPoly)
		{
			continue;
		}

		const float Cost = (Link.End - Link.Start).Length() * std::max(0.0f, Link.CostMultiplier);

		FNavResolvedLink Forward;
		Forward.PolyA = StartPoly;
		Forward.PolyB = EndPoly;
		Forward.Start = StartPoint;
		Forward.End   = EndPoint;
		Forward.Cost  = Cost;
		OutLinks.push_back(Forward);

		if (Link.bBiDirectional)
		{
			FNavResolvedLink Backward;
			Backward.PolyA = EndPoly;
			Backward.PolyB = StartPoly;
			Backward.Start = EndPoint;
			Backward.End   = StartPoint;
			Backward.Cost  = Cost;
			OutLinks.push_back(Backward);
		}
	}
}

bool FNavigationModule::MakePortal(std::int32_t FromPoly, std::int32_t ToPoly,
	FNavPortal& OutPortal) const
{
	const std::int32_t PolyCount = static_cast<std::int32_t>(QueryMesh.Polys.size());
	if (FromPoly < 0 || ToPoly < 0 || FromPoly >= PolyCount || ToPoly >= PolyCount)
	{
		return false;
	}

	const FNavQueryPoly& From = QueryMesh.Polys[static_cast<std::size_t>(FromPoly)];
	const FNavQueryPoly& To   = QueryMesh.Polys[static_cast<std::size_t>(ToPoly)];
	const float          DirX = To.CenterX - From.CenterX;
	const float          DirZ = To.CenterZ - From.CenterZ;

	for (std::int32_t Index = 0; Index < From.LinkCount; ++Index)
	{
		const FNavQueryLink& Link = QueryMesh.Links[static_cast<std::size_t>(From.LinkBegin + Index)];
		if (Link.PolyB != ToPoly)
		{
			continue;
		}
		const float LeftnessA = Cross2XZ(DirX, DirZ, Link.PortalA.X - From.CenterX,
			Link.PortalA.Z - From.CenterZ);
		const float LeftnessB = Cross2XZ(DirX, DirZ, Link.PortalB.X - From.CenterX,
			Link.PortalB.Z - From.CenterZ);
		if (LeftnessA >= LeftnessB)
		{
			OutPortal.Left  = Link.PortalA;
			OutPortal.Right = Link.PortalB;
		}
		else
		{
			OutPortal.Left  = Link.PortalB;
			OutPortal.Right = Link.PortalA;
		}
		return true;
	}
	return false;
}

bool FNavigationModule::IsPointWalkable(const FVec3& Point) const
{
	if (!IsFinite3(Point))
	{
		return false;
	}

	const std::int32_t TileX   = static_cast<std::int32_t>(std::floor(Point.X / Grid.TileSize));
	const std::int32_t TileZ   = static_cast<std::int32_t>(std::floor(Point.Z / Grid.TileSize));
	const FNavTile*    Tile    = FindTile(FCellKey{ TileX, TileZ });
	if (Tile == nullptr)
	{
		return false;
	}

	const float        OriginX = static_cast<float>(TileX) * Grid.TileSize;
	const float        OriginZ = static_cast<float>(TileZ) * Grid.TileSize;
	const std::int32_t CellX   = ClampInt(static_cast<std::int32_t>(
		std::floor((Point.X - OriginX) / Grid.CellSize)), 0, Grid.CellsPerTile - 1);
	const std::int32_t CellZ   = ClampInt(static_cast<std::int32_t>(
		std::floor((Point.Z - OriginZ) / Grid.CellSize)), 0, Grid.CellsPerTile - 1);

	const std::size_t Cell = CellIndexOf(CellX, CellZ, Grid.CellsPerTile);
	for (std::int32_t Index = Tile->CellSpanStart[Cell]; Index < Tile->CellSpanStart[Cell + 1];
		 ++Index)
	{
		const FNavSpan& Span = Tile->Spans[static_cast<std::size_t>(Index)];
		if (Span.bWalkable == 0)
		{
			continue;
		}
		if (std::fabs(Point.Y - Span.MinY) <= Grid.MaxStepHeight + KNavStepSlack)
		{
			return true;
		}
	}
	return false;
}

FNavMeshStats FNavigationModule::GetNavMeshStats() const
{
	FNavMeshStats Stats;
	Stats.TileCount         = Tiles.size();
	Stats.OffMeshLinkCount  = OffMeshLinks.size();

	const std::int32_t Cells = Grid.CellsPerTile;
	for (const auto& Pair : Tiles)
	{
		const FNavTile& Tile = Pair.second;
		Stats.SpanCount += Tile.Spans.size();
		Stats.RegionCount += Tile.Regions.empty() ? 0 : Tile.Regions.size() - 1;
		Stats.PolyCount += Tile.Polys.size();
		Stats.LinkCount += Tile.Links.size();

		for (const FNavSpan& Span : Tile.Spans)
		{
			if (Span.bWalkable != 0)
			{
				Stats.WalkableSpanCount += 1;
			}
		}

		if (Cells > 0 && Tile.CellSpanStart.size() > 1)
		{
			for (std::int32_t CellZ = 0; CellZ < Cells; ++CellZ)
			{
				for (std::int32_t CellX = 0; CellX < Cells; ++CellX)
				{
					const std::size_t Cell = CellIndexOf(CellX, CellZ, Cells);
					std::int32_t      WalkableLayers = 0;
					for (std::int32_t Index = Tile.CellSpanStart[Cell];
						 Index < Tile.CellSpanStart[Cell + 1]; ++Index)
					{
						if (Tile.Spans[static_cast<std::size_t>(Index)].bWalkable != 0)
						{
							++WalkableLayers;
							if (WalkableLayers >= 2)
							{
								break;
							}
						}
					}
					if (WalkableLayers >= 2)
					{
						Stats.MultiLayerColumnCount += 1;
					}
				}
			}
		}
	}
	return Stats;
}

// ---- pathing ---------------------------------------------------------------------------------------

bool FNavigationModule::RunSearch(const FVec3& StartPoint, std::int32_t StartPoly,
	const FVec3& GoalPoint, std::int32_t GoalPoly, const FNavQueryFilter& Filter,
	const std::vector<FNavResolvedLink>& Links, FNavPathResult& OutPath) const
{
	const std::int32_t PolyCount = static_cast<std::int32_t>(QueryMesh.Polys.size());
	if (PolyCount <= 0 || StartPoly < 0 || GoalPoly < 0 || StartPoly >= PolyCount
		|| GoalPoly >= PolyCount)
	{
		return false;
	}

	// An admissible heuristic: every traversed metre costs at least `MinCost`.
	float MinCost = std::numeric_limits<float>::infinity();
	for (std::size_t Area = 0; Area < KNavAreaTypeCount; ++Area)
	{
		if (IsBlockedArea(static_cast<ENavAreaType>(Area)) && !Filter.bAllowBlockedArea)
		{
			continue;
		}
		const float Cost = Filter.AreaCosts[Area];
		if (!(Cost >= 0.0f) || Cost > Filter.MaxAreaCost)
		{
			continue;
		}
		MinCost = std::min(MinCost, Cost);
	}
	if (!(MinCost < std::numeric_limits<float>::infinity()))
	{
		return false; // the filter forbids every surface
	}

	// ---- the flat node pool ----------------------------------------------------------------
	SearchNodes.assign(static_cast<std::size_t>(PolyCount), FNavSearchNode{});
	for (FNavSearchNode& Node : SearchNodes)
	{
		Node.G = std::numeric_limits<float>::infinity();
		Node.F = std::numeric_limits<float>::infinity();
	}

	const float Scale     = std::max(0.0f, Filter.HeuristicScale);
	const auto  Heuristic = [this, Scale, MinCost, &GoalPoint](std::int32_t Poly) -> float
	{
		const FNavQueryPoly& Node = QueryMesh.Polys[static_cast<std::size_t>(Poly)];
		return MinCost * Scale * DistanceXZ(Node.CenterX, Node.CenterZ, GoalPoint.X, GoalPoint.Z);
	};

	// ---- off-mesh links bucketed per source polygon (a flat CSR; no per-node allocation) ----
	OffMeshBegin.assign(static_cast<std::size_t>(PolyCount) + 1, 0);
	for (const FNavResolvedLink& Link : Links)
	{
		if (Link.PolyA >= 0 && Link.PolyA < PolyCount)
		{
			++OffMeshBegin[static_cast<std::size_t>(Link.PolyA) + 1];
		}
	}
	for (std::int32_t Index = 0; Index < PolyCount; ++Index)
	{
		OffMeshBegin[static_cast<std::size_t>(Index) + 1] +=
			OffMeshBegin[static_cast<std::size_t>(Index)];
	}
	OffMeshItems.assign(
		static_cast<std::size_t>(OffMeshBegin[static_cast<std::size_t>(PolyCount)]), 0);
	{
		std::vector<std::int32_t> Cursor(OffMeshBegin.begin(), OffMeshBegin.end() - 1);
		for (std::size_t Index = 0; Index < Links.size(); ++Index)
		{
			const std::int32_t From = Links[Index].PolyA;
			if (From < 0 || From >= PolyCount)
			{
				continue;
			}
			const std::size_t Bucket = static_cast<std::size_t>(From);
			OffMeshItems[static_cast<std::size_t>(Cursor[Bucket])] = static_cast<std::int32_t>(Index);
			++Cursor[Bucket];
		}
	}

	FNavSearchNode& StartNode = SearchNodes[static_cast<std::size_t>(StartPoly)];
	StartNode.G               = 0.0f;
	StartNode.F               = Heuristic(StartPoly);
	StartNode.EntryX          = StartPoint.X;
	StartNode.EntryZ          = StartPoint.Z;

	// A min-heap of node indices ordered by `(f, index)`: the order is total, so no cost tie can ever
	// resolve by allocation order (the flat-array replacement for a `std::map` open set).
	const auto LowerPriority = [this](std::int32_t Left, std::int32_t Right) noexcept
	{
		const FNavSearchNode& Lhs = SearchNodes[static_cast<std::size_t>(Left)];
		const FNavSearchNode& Rhs = SearchNodes[static_cast<std::size_t>(Right)];
		if (Lhs.F != Rhs.F)
		{
			return Lhs.F > Rhs.F;
		}
		return Left > Right;
	};

	OpenHeap.clear();
	OpenHeap.push_back(StartPoly);
	std::push_heap(OpenHeap.begin(), OpenHeap.end(), LowerPriority);

	bool bReached = false;
	while (!OpenHeap.empty())
	{
		std::pop_heap(OpenHeap.begin(), OpenHeap.end(), LowerPriority);
		const std::int32_t Current = OpenHeap.back();
		OpenHeap.pop_back();

		FNavSearchNode& CurrentNode = SearchNodes[static_cast<std::size_t>(Current)];
		if (CurrentNode.bClosed != 0)
		{
			continue;
		}
		CurrentNode.bClosed = 1;
		OutPath.VisitedNodes += 1;

		if (Current == GoalPoly)
		{
			bReached = true;
			break;
		}
		if (static_cast<std::int32_t>(OutPath.VisitedNodes) >= KNavMaxVisitedNodes)
		{
			break;
		}

		const FNavQueryPoly& Poly        = QueryMesh.Polys[static_cast<std::size_t>(Current)];
		const float          CurrentCost = AreaCostOf(Filter, Poly.AreaType);

		const auto Relax = [this, &Heuristic, &Filter, PolyCount](std::int32_t Next, float Candidate,
							   std::int32_t Parent, std::int32_t ViaOffMesh, float EntryX,
							   float EntryZ)
		{
			if (Next < 0 || Next >= PolyCount)
			{
				return;
			}
			FNavSearchNode& Node = SearchNodes[static_cast<std::size_t>(Next)];
			if (Node.bClosed != 0 || !(Candidate < Node.G) || Candidate > Filter.MaxPathCost)
			{
				return;
			}
			Node.G          = Candidate;
			Node.F          = Candidate + Heuristic(Next);
			Node.Parent     = Parent;
			Node.ViaOffMesh = ViaOffMesh;
			Node.EntryX     = EntryX;
			Node.EntryZ     = EntryZ;
			OpenHeap.push_back(Next);
			std::push_heap(OpenHeap.begin(), OpenHeap.end(),
				[this](std::int32_t Left, std::int32_t Right) noexcept
				{
					const FNavSearchNode& Lhs = SearchNodes[static_cast<std::size_t>(Left)];
					const FNavSearchNode& Rhs = SearchNodes[static_cast<std::size_t>(Right)];
					if (Lhs.F != Rhs.F)
					{
						return Lhs.F > Rhs.F;
					}
					return Left > Right;
				});
		};

		for (std::int32_t Index = 0; Index < Poly.LinkCount; ++Index)
		{
			const FNavQueryLink& Link =
				QueryMesh.Links[static_cast<std::size_t>(Poly.LinkBegin + Index)];
			const std::int32_t Next = Link.PolyB;
			if (Next < 0 || Next >= PolyCount)
			{
				continue;
			}
			if (SearchNodes[static_cast<std::size_t>(Next)].bClosed != 0)
			{
				continue;
			}
			const FNavQueryPoly& NextPoly = QueryMesh.Polys[static_cast<std::size_t>(Next)];
			if (IsBlockedArea(NextPoly.AreaType) && !Filter.bAllowBlockedArea)
			{
				continue;
			}
			const float NextCost = AreaCostOf(Filter, NextPoly.AreaType);
			if (NextCost > Filter.MaxAreaCost)
			{
				continue;
			}

			// The segment between the current entry point and this portal is traversed INSIDE the current
			// polygon, so it is charged at the mean of the two polygons' weights: charging it purely at the
			// destination's weight would let a path slip across a whole Mud polygon for the price of the
			// short hop that touches it.
			const float MidX    = 0.5f * (Link.PortalA.X + Link.PortalB.X);
			const float MidZ    = 0.5f * (Link.PortalA.Z + Link.PortalB.Z);
			const float Segment = DistanceXZ(CurrentNode.EntryX, CurrentNode.EntryZ, MidX, MidZ);
			const float StepCost = 0.5f * (CurrentCost + NextCost) * Segment;
			Relax(Next, CurrentNode.G + StepCost, Current, -1, MidX, MidZ);
		}

		for (std::int32_t Item = OffMeshBegin[static_cast<std::size_t>(Current)];
			 Item < OffMeshBegin[static_cast<std::size_t>(Current) + 1]; ++Item)
		{
			const std::int32_t      LinkIndex = OffMeshItems[static_cast<std::size_t>(Item)];
			const FNavResolvedLink& Resolved  = Links[static_cast<std::size_t>(LinkIndex)];
			if (Resolved.PolyA != Current)
			{
				continue;
			}
			const std::int32_t Next = Resolved.PolyB;
			if (Next < 0 || Next >= PolyCount)
			{
				continue;
			}
			const FNavQueryPoly& NextPoly = QueryMesh.Polys[static_cast<std::size_t>(Next)];
			if (IsBlockedArea(NextPoly.AreaType) && !Filter.bAllowBlockedArea)
			{
				continue;
			}
			const float Cost = AreaCostOf(Filter, NextPoly.AreaType);
			if (Cost > Filter.MaxAreaCost)
			{
				continue;
			}
			Relax(Next, CurrentNode.G + Resolved.Cost * Cost, Current, LinkIndex, Resolved.End.X,
				Resolved.End.Z);
		}
	}

	if (!bReached)
	{
		return false;
	}

	// ---- reconstruct the polygon chain -----------------------------------------------------
	SearchChain.clear();
	for (std::int32_t Cursor = GoalPoly; Cursor >= 0;
		 Cursor              = SearchNodes[static_cast<std::size_t>(Cursor)].Parent)
	{
		SearchChain.push_back(Cursor);
		if (Cursor == StartPoly)
		{
			break;
		}
		if (SearchChain.size() > static_cast<std::size_t>(PolyCount))
		{
			return false;
		}
	}
	if (SearchChain.empty() || SearchChain.back() != StartPoly)
	{
		return false;
	}
	std::reverse(SearchChain.begin(), SearchChain.end());

	// ---- funnel the chain into waypoints --------------------------------------------------
	std::vector<FVec3>      Points;
	std::vector<FNavPortal> Portals;
	Points.push_back(StartPoint);
	FVec3 SegmentStart = StartPoint;

	for (std::size_t Step = 1; Step < SearchChain.size(); ++Step)
	{
		const std::int32_t From = SearchChain[Step - 1];
		const std::int32_t To   = SearchChain[Step];
		const FNavSearchNode& Node = SearchNodes[static_cast<std::size_t>(To)];

		if (Node.ViaOffMesh >= 0)
		{
			const FNavResolvedLink& Resolved = Links[static_cast<std::size_t>(Node.ViaOffMesh)];
			BuildStraightPath(SegmentStart, Resolved.Start, Portals, Points);
			PushWaypoint(Points, Resolved.End);
			SegmentStart = Resolved.End;
			Portals.clear();
			continue;
		}

		FNavPortal Portal;
		if (MakePortal(From, To, Portal))
		{
			Portals.push_back(Portal);
		}
	}
	BuildStraightPath(SegmentStart, GoalPoint, Portals, Points);

	OutPath.Waypoints   = std::move(Points);
	OutPath.TotalLength = 0.0f;
	for (std::size_t Index = 1; Index < OutPath.Waypoints.size(); ++Index)
	{
		OutPath.TotalLength += (OutPath.Waypoints[Index] - OutPath.Waypoints[Index - 1]).Length();
	}
	OutPath.bFound = true;
	return true;
}

bool FNavigationModule::FindPathFiltered(const FVec3& Start, const FVec3& Goal,
	const FNavQueryFilter& Filter, FNavPathResult& OutPath) const
{
	OutPath.bFound       = false;
	OutPath.Waypoints.clear();
	OutPath.TotalLength  = 0.0f;
	OutPath.VisitedNodes = 0;

	if (!IsFinite3(Start) || !IsFinite3(Goal))
	{
		return false;
	}

	FVec3        StartPoint{};
	FVec3        GoalPoint{};
	std::int32_t StartPoly = -1;
	std::int32_t GoalPoly  = -1;
	if (!SnapToNavMesh(Start, KNavSnapRadiusMeters, StartPoint, StartPoly))
	{
		return false;
	}
	if (!SnapToNavMesh(Goal, KNavSnapRadiusMeters, GoalPoint, GoalPoly))
	{
		return false;
	}

	std::vector<FNavResolvedLink> Links;
	ResolveOffMeshLinks(Filter, Links);
	return RunSearch(StartPoint, StartPoly, GoalPoint, GoalPoly, Filter, Links, OutPath);
}

bool FNavigationModule::FindPath(const FVec3& Start, const FVec3& Goal,
	FNavPathResult& OutPath) const
{
	const FNavQueryFilter Filter;
	return FindPathFiltered(Start, Goal, Filter, OutPath);
}

// ---- avoidance -------------------------------------------------------------------------------------

FAvoidanceEvaluation FNavigationModule::EvaluateAvoidanceCandidate(const FRvoAgentDesc& Self,
	std::span<const FRvoAgentDesc> Agents, std::size_t SelfIndex, const FVec3& Candidate)
{
	FAvoidanceEvaluation Result;

	// The agent's own speed is the UNIT of this cost: both terms below are squared speeds, and so is the
	// collision term. `MaxSpeed` is the length the candidate fan spans, i.e. the largest speed a candidate
	// can carry, which is what makes `KNavCollisionCostFactor * MaxSpeed^2` the right scale (see the
	// constant's derivation).
	const float SpeedScale = std::max(0.0f, Self.MaxSpeed);
	const float SpeedSq    = SpeedScale * SpeedScale;

	const FVec3 Deviation = Candidate - Self.PreferredVelocity;
	const FVec3 Smoothing = Candidate - Self.Velocity;
	Result.Cost = Deviation.LengthSq() + KNavSmoothingWeight * Smoothing.LengthSq();

	const float Horizon       = std::max(Self.TimeHorizon, 1.0e-3f);
	const float NeighbourDist = std::max(0.0f, Self.NeighborDist);

	for (std::size_t OtherIndex = 0; OtherIndex < Agents.size(); ++OtherIndex)
	{
		if (OtherIndex == SelfIndex)
		{
			continue;
		}

		const FRvoAgentDesc& Neighbour = Agents[OtherIndex];

		const float DeltaX = Neighbour.Position.X - Self.Position.X;
		const float DeltaZ = Neighbour.Position.Z - Self.Position.Z;
		const float DistSq = DeltaX * DeltaX + DeltaZ * DeltaZ;

		const float CombinedRadius = std::max(0.0f, Self.Radius + Neighbour.Radius);

		// A pair that is ALREADY interpenetrating has a negative clearance whatever the candidate is, so its
		// recovery is ranked by "which candidate leaves the most room", never by the deviation cost.
		if (DistSq < CombinedRadius * CombinedRadius)
		{
			Result.MinClearance = std::min(Result.MinClearance, std::sqrt(DistSq) - CombinedRadius);
		}

		if (DistSq > NeighbourDist * NeighbourDist && DistSq > CombinedRadius * CombinedRadius)
		{
			continue;
		}

		// Velocity of THIS agent relative to the neighbour: the neighbour is assumed to keep its own
		// motion, which is what makes the answer reciprocal when both sides run the same solver.
		const float RelativeX = Candidate.X - Neighbour.Velocity.X;
		const float RelativeZ = Candidate.Z - Neighbour.Velocity.Z;
		const float RelativeSq = RelativeX * RelativeX + RelativeZ * RelativeZ;

		float TimeToClosest = 0.0f;
		if (RelativeSq > KNavTiny)
		{
			// Closest approach of `Delta - Relative * t`: t* = dot(Delta, Relative) / |Relative|^2.
			TimeToClosest = (DeltaX * RelativeX + DeltaZ * RelativeZ) / RelativeSq;
		}
		if (TimeToClosest < 0.0f)
		{
			TimeToClosest = 0.0f;
		}
		if (TimeToClosest > Horizon)
		{
			continue; // the encounter is beyond the agent's planning horizon
		}

		const float ClosestX    = DeltaX - RelativeX * TimeToClosest;
		const float ClosestZ    = DeltaZ - RelativeZ * TimeToClosest;
		const float ClosestDist = std::sqrt(ClosestX * ClosestX + ClosestZ * ClosestZ);

		Result.MinClearance = std::min(Result.MinClearance, ClosestDist - CombinedRadius);

		if (ClosestDist < CombinedRadius)
		{
			const float SafeRadius = CombinedRadius > KNavTiny ? CombinedRadius : 1.0f;
			const float Severity   = 1.0f - ClosestDist / SafeRadius;
			// Dimensionless severity x urgency, expressed in the SAME `MaxSpeed^2` unit as the deviation and
			// chatter terms above -- so the ranking means the same thing at 1 m/s and at 20 m/s.
			Result.Cost += KNavCollisionCostFactor * Severity * (1.0f - TimeToClosest / Horizon) * SpeedSq;
		}
	}

	return Result;
}

void FNavigationModule::ComputeAvoidanceVelocities(std::span<const FRvoAgentDesc> Agents,
	std::vector<FVec3>& OutNewVelocities) const
{
	OutNewVelocities.assign(Agents.size(), FVec3{});
	if (Agents.empty())
	{
		return;
	}

	std::vector<FVec3> Candidates;
	Candidates.reserve(2 + 2 * static_cast<std::size_t>(KNavAvoidanceAngleSamples));

	for (std::size_t Index = 0; Index < Agents.size(); ++Index)
	{
		const FRvoAgentDesc& Self     = Agents[Index];
		const float          MaxSpeed = std::max(0.0f, Self.MaxSpeed);

		FVec3 Preferred = Self.PreferredVelocity;
		if (!IsFinite3(Preferred))
		{
			Preferred = FVec3{};
		}

		const float PreferredLength = Preferred.Length();
		if (PreferredLength > MaxSpeed && PreferredLength > KNavTiny)
		{
			Preferred = Preferred * (MaxSpeed / PreferredLength);
		}

		Candidates.clear();
		Candidates.push_back(Preferred);

		const float PreferredAngle = std::atan2(Preferred.Z, Preferred.X);
		for (int SpeedIndex = 0; SpeedIndex < 2; ++SpeedIndex)
		{
			const float Speed = SpeedIndex == 0 ? MaxSpeed : MaxSpeed * 0.5f;
			for (int AngleIndex = 0; AngleIndex < KNavAvoidanceAngleSamples; ++AngleIndex)
			{
				const float Angle = PreferredAngle
					+ (Maho::KTwoPi * static_cast<float>(AngleIndex)
						/ static_cast<float>(KNavAvoidanceAngleSamples));
				Candidates.push_back(FVec3{ std::cos(Angle) * Speed, 0.0f, std::sin(Angle) * Speed });
			}
		}
		Candidates.push_back(FVec3{});

		// ---- rank: a FEASIBLE candidate (predicted clearance >= 0) always beats an infeasible one ----
		float BestFeasibleCost     = std::numeric_limits<float>::infinity();
		FVec3 BestFeasibleVelocity = Preferred;
		bool  bFoundFeasible       = false;

		float BestClearance         = -std::numeric_limits<float>::infinity();
		float BestClearanceCost     = std::numeric_limits<float>::infinity();
		FVec3 BestClearanceVelocity = Candidates.front();

		for (const FVec3& Candidate : Candidates)
		{
			const FAvoidanceEvaluation Evaluation = EvaluateAvoidanceCandidate(Self, Agents, Index,
				Candidate);

			if (Evaluation.MinClearance >= 0.0f && Evaluation.Cost < BestFeasibleCost)
			{
				BestFeasibleCost     = Evaluation.Cost;
				BestFeasibleVelocity = Candidate;
				bFoundFeasible       = true;
			}

			// Fallback ranking: the candidate that leaves the most room, then the cheapest one.
			if (Evaluation.MinClearance > BestClearance
				|| (Evaluation.MinClearance == BestClearance && Evaluation.Cost < BestClearanceCost))
			{
				BestClearance         = Evaluation.MinClearance;
				BestClearanceCost     = Evaluation.Cost;
				BestClearanceVelocity = Candidate;
			}
		}

		FVec3 BestVelocity = bFoundFeasible ? BestFeasibleVelocity : BestClearanceVelocity;

		const float BestLength = BestVelocity.Length();
		if (BestLength > MaxSpeed && BestLength > KNavTiny)
		{
			BestVelocity = BestVelocity * (MaxSpeed / BestLength);
		}

		OutNewVelocities[Index] = BestVelocity;
	}
}

// ---- introspection / lifetime ----------------------------------------------------------------------

std::size_t FNavigationModule::GetTileCount() const noexcept
{
	return Tiles.size();
}

std::size_t FNavigationModule::GetDirtyTileCount() const noexcept
{
	return DirtyTiles.size();
}

void FNavigationModule::Clear()
{
	Tiles.clear();
	DirtyTiles.clear();
	Obstacles.clear();
	PolyRefs.clear();
	QueryMesh.Polys.clear();
	QueryMesh.Links.clear();
}

} // namespace

// No runtime dependency: the service is CPU geometry over ordered containers, so it installs FIRST in
// any batch and works in a process that never installed Log (the log macros are null-service safe).
static constexpr const char* KNavigationDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FNavigationModule, "Navigation", KNavigationDependencies)
