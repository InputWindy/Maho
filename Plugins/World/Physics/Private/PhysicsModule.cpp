/// @file
/// @brief Anonymous `Physics.dll`: the pure-mechanism physics service behind `IPhysicsService`.
///
/// Structure (why it is shaped this way):
///   - **Two storage layers per shape family.** A generational slot table (`Slots` + `FreeSlots`) owns
///     the shapes, and a uniform 2D XZ grid maps a cell key to the slot indices whose AABB overlaps it.
///     A shape is registered in EVERY cell its XZ extent touches, so a vertical ray (a footprint probe,
///     a dropped shot) only has to look at the single cell column it stands in. Boxes use 4 m cells
///     (many small volumes); triangle meshes use 16 m cells (few, large building hulls) and a mesh whose
///     footprint would span more than `KMeshMaxGridCells` cells is parked in the always-tested
///     `LargeMeshes` list instead of exploding the grid. Height fields need NEITHER a grid nor a slot per
///     cell: their lattice already IS the index (see the Wave 1A paragraphs at the bottom).
///   - **One lock, one granularity.** `std::shared_mutex`: mutations take the exclusive lock, every
///     query takes the shared lock ONCE and then calls the `...Unlocked` helpers. No helper ever
///     re-acquires the lock (a recursive `shared_lock` can deadlock against a queued writer).
///   - **No allocation on the query path.** `Raycast` / `LineOfSight` / `MoveCapsule` /
///     `StepCharacterMovement` only walk a grid + a flat BVH array and fill a value; the BVH traversal
///     stacks are fixed-size arrays on the stack, nothing is copied out of a vector a writer could
///     reallocate.
///   - **Deterministic closest hit.** A ray visits grid cells in traversal order (Amanatides-Woo DDA)
///     and keeps the FIRST shape at the smallest distance, so a tie between two coplanar surfaces does
///     not flicker between frames.
///   - **Bounded work per query.** The grid walk is capped by `KMaxRayCells`: a degenerate or absurdly
///     long ray answers "no hit beyond that point" instead of spinning, which is the only defensible
///     behaviour for a service a script can call with arbitrary numbers.
///
/// Wave B adds, on top of the frozen legacy box path:
///   - **Static triangle meshes.** Every mesh owns a compact Triangle BVH2 (deterministic median split
///     on the longest centroid axis, a total-order comparator so the build never depends on sort
///     stability, four triangles per leaf). Rays use Möller-Trumbore (double sided, the reported normal
///     is flipped to face the ray); the capsule narrow phase uses the exact Ericson closest-point
///     routines (RTCD 5.1.5 point/triangle + 5.1.9 segment/segment) composed into an exact
///     segment/triangle closest pair.
///   - **The character controller.** `StepCharacterMovement` is a pure value-in / value-out function:
///     sub-stepping, walkable-slope classification, step-up, wall slide, floor snap, jump. It touches
///     only the shared lock, never mutates the world and never allocates, so two runs of the same input
///     produce bit-identical trajectories (the Sandbox determinism gate asserts `memcmp == 0`).
///
/// Wave 1A adds the TERRAIN collision surface on top of both:
///   - **Static height fields.** A terrain is NOT expanded into a triangle soup (a 2049 x 2049 landscape
///     would be 8 M triangles and a BVH rebuild per brush stroke). The service keeps the sample lattice
///     it was handed -- deep-copied, pre-scaled, one float per sample -- plus a per-TILE min/max envelope
///     array: a TWO-LEVEL hierarchy where the tile is the pyramid node and a quad is the leaf. A ray walks
///     the tiles in 2D DDA order, rejects a whole tile with two comparisons when the ray's own Y span over
///     that tile cannot reach the tile's `[min, max]`, then refines cell by cell before intersecting the
///     two triangles of one quad with the SAME Moller-Trumbore kernel the meshes use. A capsule query
///     walks the same tiles and runs the exact segment/triangle closest-pair kernel over the few cells its
///     footprint touches.
///   - **A local edit is local.** `UpdateStaticHeightfieldRegion` writes the samples and recomputes ONLY
///     the tiles the rectangle overlaps, so a sculpt stamp is collidable on the very next query at
///     `O(area)` cost, never at `O(field)` -- and there is no rebuild step a frame boundary could hide.
///   - **Both movers consume it.** `StepCharacterMovement` folds the height field into its deepest-contact
///     competition, so the walkable-slope gate, step-up, wall slide and floor snap all classify terrain
///     exactly like a mesh (a 20 degree ramp is climbed, a 60 degree face is a wall the body slides off).
///     `MoveCapsule` lifts its footprint onto the surface before it tests for an overlap, which is what
///     lets the legacy mover walk a slope instead of being stopped by one.
///
/// Wave 1B adds the Chaos-grade half on top of everything above, as a SEPARATE layer that never writes
/// into the static tables:
///   - **Channels + response matrix.** An 8 x 8 symmetric tri-state table decides, per channel PAIR,
///     whether two entities are invisible to each other (`Ignore`), merely reported (`Overlap`) or solid
///     (`Block`). Every new query and the whole solver route through it, so "a bullet passes glass but
///     stops on metal" is data, not an `if` in a caller.
///   - **The convex narrow phase.** `Private/PhysicsNarrowPhase.{h,cpp}` holds the pure geometry: one
///     support function per family, a scalar GJK, an EPA expansion with a diagnostic result, and a
///     clipping manifold builder that produces up to four points sharing ONE exact normal.
///   - **Overlap queries, trigger volumes and the material registry.** Overlaps are answered from a
///     deterministic, sorted hit list; a trigger volume keeps the exact member set of its last query, so
///     Enter / Stay / Exit are a diff rather than a guess; a material is a validated registry entry
///     (friction / restitution / density / combine rules) that a shape or a body references by handle.
///   - **TOI swept CCD.** `SweepShape` advances conservatively on the exact GJK distance to the WORLD
///     (boxes, mesh triangles, height-field triangles and other bodies) and then bisects, so a 5 cm wall
///     cannot be tunnelled at any speed.
///   - **The deterministic rigid-body solver.** Semi-implicit Euler, contact manifolds generated in a
///     fixed `(BodyA, BodyB)` order, sequential impulses with accumulated normal / friction anchors and a
///     Baumgarte bias, energy-based sleeping and an optional CCD clamp. Two identical 120-step runs are
///     byte-identical (`memcmp == 0`), which is what the Sandbox gate asserts.
#include "PhysicsNarrowPhase.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <Physics/IPhysics.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

using Maho::ECharacterMoveModeType;
using Maho::ECollisionChannelType;
using Maho::ECollisionResponseType;
using Maho::EEpaResultType;
using Maho::EPhysicsCombineType;
using Maho::EPhysicsOverlapEntityType;
using Maho::EPhysicsShapeType;
using Maho::EPhysicsTriggerEventType;
using Maho::ESurfaceType;
using Maho::FCapsuleMoveResult;
using Maho::FCollisionResponseMatrix;
using Maho::FCharacterMoveInput;
using Maho::FCharacterMovementConfig;
using Maho::FCharacterMovementState;
using Maho::FContactManifold;
using Maho::FPhysicsBoxDesc;
using Maho::FPhysicsBoxHandle;
using Maho::FPhysicsContactPoint;
using Maho::FPhysicsHeightfieldDesc;
using Maho::FPhysicsHeightfieldHandle;
using Maho::FPhysicsMaterialDesc;
using Maho::FPhysicsMaterialHandle;
using Maho::FPhysicsMeshHandle;
using Maho::FPhysicsOverlapHit;
using Maho::FPhysicsRigidBodyHandle;
using Maho::FPhysicsShapeDesc;
using Maho::FPhysicsSweepHit;
using Maho::FPhysicsTriangleMeshDesc;
using Maho::FPhysicsTriggerEvent;
using Maho::FPhysicsTriggerHandle;
using Maho::FQuat;
using Maho::FRaycastHit;
using Maho::FRigidBodyDesc;
using Maho::FRigidBodyState;
using Maho::FTriggerVolumeDesc;
using Maho::FVec2;
using Maho::FVec3;
using Maho::KCollisionChannelCount;
using Maho::KMaxManifoldPoints;

/// @brief Local alias so the private convex kernel reads as `PhysicsNarrowPhase::...` in this file.
namespace PhysicsNarrowPhase = Maho::PhysicsNarrowPhase;

/// @brief Edge length of one XZ acceleration-grid cell for static boxes, in metres.
inline constexpr float KCellSize = 4.0f;

/// @brief Edge length of one XZ acceleration-grid cell for static triangle meshes, in metres.
inline constexpr float KMeshCellSize = 16.0f;

/// @brief The service's internal gravity (`m/s^2`): a caller that wants another value cancels it.
inline constexpr float KGravity = -20.0f;

/// @brief Contact skin: two surfaces closer than this are "touching", never "overlapping".
inline constexpr float KSkin = 1.0e-4f;

/// @brief Log throttling for a REFUSED character config / capsule scale (A5): first, then one per 256.
///
/// A DIAGNOSTIC cadence, not a physics constant: the refusal counter itself is exact
/// (`IPhysicsService::GetRejectedCharacterConfigCount`), and the stride keeps a per-frame caller from
/// flooding the log while still making the refusal visible.
inline constexpr std::uint64_t KCharacterConfigRejectLogStride = 256;

/// @brief Anti-penetration solver passes (a right-angle wedge resolves inside four pushes).
inline constexpr int KMaxResolveIterations = 4;

/// @brief Hard bound on the number of grid cells one ray may walk (see the file header).
inline constexpr int KMaxRayCells = 4096;

/// @brief A direction whose largest component is below this has no usable axis (degenerate ray).
inline constexpr float KMinDirectionComponent = 1.0e-8f;

/// @brief Degeneracy threshold of the triangle narrow phase (squared-length / determinant scale).
inline constexpr float KGeometryEpsilon = 1.0e-12f;

/// @brief Triangles per BVH leaf (a leaf is one contiguous slice of the reordered index array).
inline constexpr std::int32_t KMeshMaxLeafTriangles = 4;

/// @brief A mesh footprint wider than this many grid cells goes to `LargeMeshes` instead.
inline constexpr std::int64_t KMeshMaxGridCells = 4096;

/// @brief Fixed BVH traversal stack depth (64 is far past the ~20 levels a million triangles need).
inline constexpr int KMeshBvhStackSize = 64;

/// @brief Capsule contact resolution passes per sub-step (a wedge / corner settles well inside six).
inline constexpr int KMaxContactIterations = 6;

/// @brief Upper bound on the character sub-step count (the sub-step length is the real guard).
inline constexpr int KCharacterMaxSubSteps = 8;

// ── Wave 1A: static height fields (terrain collision) ───────────────────────────────────────────
//
// WHY THE LATTICE IS NOT EXPANDED INTO A TRIANGLE MESH
//   A `2049 x 2049` landscape is 8 M triangles. The `FStaticTriangleMesh` path would allocate ~200 MB of
//   vertices + a BVH build (seconds) for ONE terrain, and every brush stroke would have to rebuild it.
//   The height field therefore keeps the samples (the same 16 MB the terrain already owns, deep-copied)
//   plus a per-TILE min/max pyramid: a query walks tiles in 2D DDA order, rejects a whole tile when the
//   ray's own Y span over that tile cannot reach the tile's height range, and only then intersects the
//   two triangles of one quad. An edit recomputes the tiles it overlaps -- O(area / 16), never O(field).

/// @brief Samples per acceleration-tile edge (`16` samples cover `15` cells plus the shared boundary).
inline constexpr std::uint32_t KHeightfieldTileSamples = 16u;

/// @brief Largest accepted sample count per axis (`4097^2` floats == 67 MB, the hard memory bound).
inline constexpr std::uint32_t KMaxHeightfieldResolution = 4097u;

/// @brief Hard bound on the number of TILES one ray may visit (a grazing ray cannot spin forever).
inline constexpr int KMaxHeightfieldRayTiles = 8192;

/// @brief Hard bound on the number of CELLS one ray may test.
inline constexpr int KMaxHeightfieldRayCells = 65536;

/// @brief Hard bound on the number of CELLS one footprint / capsule query may test.
inline constexpr int KMaxHeightfieldFootprintCells = 65536;

/// @brief One static height field: the sample lattice plus the per-tile min/max pyramid.
///
/// `Heights` already carries WORLD Y (`Origin.Y + raw * HeightScale`), so every query reads one float and
/// no per-sample multiply happens on the hot path. The pyramid stores world Y too, which is what lets a
/// ray prune a tile with two comparisons.
struct FStaticHeightfield
{
	std::vector<float> Heights; ///< World Y per sample, row-major (`Z * ResolutionX + X`).
	std::uint32_t      ResolutionX = 0;
	std::uint32_t      ResolutionZ = 0;
	FVec3              Origin{};
	float              CellSizeX = 1.0f;
	float              CellSizeZ = 1.0f;
	/// @brief The multiplier `Add` applied on the way in; `Update` re-applies it to raw brush output.
	float              HeightScale = 1.0f;
	std::uint32_t      TileSize = KHeightfieldTileSamples;
	std::uint32_t      TileCountX = 0;
	std::uint32_t      TileCountZ = 0;
	std::vector<float> TileMinHeights; ///< World Y, row-major (`TileZ * TileCountX + TileX`).
	std::vector<float> TileMaxHeights;
	ESurfaceType       SurfaceType = ESurfaceType::Concrete;
	std::uint32_t      LayerMask   = 0xFFFFFFFFu;
	std::uint32_t      UserTag     = 0;
	/// @brief WAVE 1B: the channel this height field answers on (defaults to the pre-1B implicit one).
	ECollisionChannelType ChannelType = ECollisionChannelType::WorldStatic;
	/// @brief WAVE 1B: the terrain's surface material (invalid == the built-in default material).
	FPhysicsMaterialHandle Material{};
	std::uint32_t      Generation  = 1;
	bool               bUsed       = false;

	[[nodiscard]] std::uint32_t CellCountX() const noexcept
	{
		return (ResolutionX > 0u) ? (ResolutionX - 1u) : 0u;
	}

	[[nodiscard]] std::uint32_t CellCountZ() const noexcept
	{
		return (ResolutionZ > 0u) ? (ResolutionZ - 1u) : 0u;
	}
};

/// @brief The four corner samples of one lattice quad, in world space.
struct FHeightfieldQuad
{
	FVec3 P00{};
	FVec3 P10{};
	FVec3 P01{};
	FVec3 P11{};

	[[nodiscard]] float MinY() const noexcept
	{
		return (std::min)((std::min)(P00.Y, P10.Y), (std::min)(P01.Y, P11.Y));
	}

	[[nodiscard]] float MaxY() const noexcept
	{
		return (std::max)((std::max)(P00.Y, P10.Y), (std::max)(P01.Y, P11.Y));
	}
};

/// @brief One slot of the generational box table (the storage behind `FPhysicsBoxHandle`).
struct FPhysicsBoxSlot
{
	FPhysicsBoxDesc Desc;
	std::uint32_t   Generation = 1;
	bool            bUsed      = false;
};

/// @brief One node of the compact Triangle BVH2 (36 bytes, flat array, index-addressed).
///
/// `Count > 0` marks a leaf whose triangles live in `Triangles[Left * 3 .. (Left + Count) * 3)`;
/// `Count == 0` marks an internal node whose children are `Left` / `Right`.
struct FTriangleBvhNode
{
	FVec3        Min{};
	FVec3        Max{};
	std::int32_t Left  = -1;
	std::int32_t Right = -1;
	std::int32_t Count = 0;
};

/// @brief One static triangle mesh: world-space vertices, BVH-ordered indices and the BVH itself.
struct FStaticTriangleMesh
{
	std::vector<FVec3>            Vertices;
	std::vector<std::uint32_t>    Triangles; ///< BVH (leaf) order, three indices per triangle.
	std::vector<FTriangleBvhNode> Nodes;
	FVec3                         BoundsMin{};
	FVec3                         BoundsMax{};
	ESurfaceType                  SurfaceType = ESurfaceType::Concrete;
	std::uint32_t                 LayerMask   = 0xFFFFFFFFu;
	std::uint32_t                 UserTag     = 0;
	/// @brief WAVE 1B: the channel this mesh answers on (defaults to the pre-1B implicit channel).
	ECollisionChannelType         ChannelType = ECollisionChannelType::WorldStatic;
	/// @brief WAVE 1B: the surface material (invalid == the built-in default material).
	FPhysicsMaterialHandle        Material{};
	std::uint32_t                 Generation  = 1;
	bool                          bUsed       = false;
};

/// @brief One capsule / surface contact: the outward normal plus how deep the capsule sits inside.
struct FCapsuleContact
{
	FVec3         Normal{};
	float         Penetration = 0.0f;
	float         Distance    = 0.0f;
	ESurfaceType  SurfaceType = ESurfaceType::Concrete;
	std::uint32_t UserTag     = 0;
};

/// @brief The sanitized, derived parameters of one `StepCharacterMovement` call.
struct FCharacterStepContext
{
	FCharacterMovementConfig Config{};
	std::uint32_t            LayerMask        = 0xFFFFFFFFu;
	float                    Radius           = 0.38f;
	float                    HalfHeight       = 0.90f;
	float                    WalkCos          = 0.70710678f;
	float                    ContactTolerance = 0.01f;
	float                    SnapDistance     = 0.25f;
};

// ── Wave 1B: channels, materials, trigger volumes and rigid-body dynamics ─────────────────────
//
// THE THREE LAYERS BELOW ARE DELIBERATELY SEPARATE
//   1. CHANNELS (`FCollisionResponseMatrix`) decide whether a pair interacts at all, and how: `Ignore`
//      never sees the other body, `Overlap` reports but never pushes, `Block` pushes.
//   2. MATERIALS (`FPhysicsMaterialDesc`) decide how a `Block` pair responds: friction, restitution,
//      density. A material is a REGISTRY entry (a handle), never a per-shape copy of six floats.
//   3. THE SOLVER owns the only mutable per-body state and runs in a fixed, sorted order, because a
//      deterministic solver is a solver whose contact order is a property of the DATA, not of a hash
//      map's bucket layout.

/// @brief The gravity the rigid-body solver applies (`m/s^2`): a body may scale it, never change it.
inline constexpr float KRigidBodyGravity = -9.81f;

/// @brief Sequential-impulse iterations per sub-step (Chaos' PBD default is 8 positional / 2 velocity;
///        a single velocity pass family is what a value solver can afford here, so 8 velocity sweeps).
inline constexpr int KSolverIterations = 8;

/// @brief Baumgarte factor: the fraction of the penetration a single step removes through velocity.
inline constexpr float KSolverBaumgarte = 0.2f;

/// @brief Penetration below this is left alone (metres): solving it would only add jitter.
inline constexpr float KSolverPenetrationSlop = 0.005f;

/// @brief Cap on the depenetration speed a single step may ask for (m/s), Chaos' `MaxPushOutVelocity`.
inline constexpr float KSolverMaxBiasSpeed = 4.0f;

/// @brief Restitution is only applied above this closing speed (m/s), or a stack would never settle.
inline constexpr float KRestitutionThreshold = 1.0f;

/// @brief A body below BOTH thresholds counts as "at rest" for this many seconds, then sleeps.
inline constexpr float KSleepLinearSpeed    = 0.05f;
inline constexpr float KSleepAngularSpeed   = 0.15f;
inline constexpr float KSleepTimeThreshold  = 0.5f;

/// @brief A moving neighbour faster than this wakes a sleeping body it touches (m/s).
inline constexpr float KWakeSpeedThreshold = 0.05f;

/// @brief Broadphase margin added around a body's bounds while collecting contacts (metres).
inline constexpr float KRigidBodyMargin = 0.02f;

/// @brief A sweep is "in contact" once the GJK distance drops below this (metres).
inline constexpr float KSweepTolerance = 1.0e-4f;

/// @brief Conservative-advancement step cap (each step removes at least `(1 - 0.9)` of the distance).
inline constexpr int KSweepMaxAdvanceSteps = 64;

/// @brief Bisection refinements after the advance brackets the hit (2^-24 of the bracketing interval).
inline constexpr int KSweepBisectionSteps = 24;

/// @brief Hard cap on the mesh triangles one rigid-body contact query may visit.
inline constexpr std::size_t KMaxMeshContactTriangles = 4096;

/// @brief Hard cap on the height-field cells one rigid-body contact query may visit.
inline constexpr int KMaxHeightfieldContactCells = 4096;

/// @brief Hard cap on the static contact manifolds one body may generate in one step.
inline constexpr std::size_t KMaxStaticContactsPerBody = 32;

/// @brief The built-in default material: what an INVALID material handle resolves to.
inline constexpr FPhysicsMaterialDesc KDefaultPhysicsMaterial{};

/// @brief One slot of the material registry (the storage behind `FPhysicsMaterialHandle`).
struct FMaterialSlot
{
	FPhysicsMaterialDesc Desc{};
	std::uint32_t        Generation = 1;
	bool                 bUsed      = false;
};

/// @brief One LIVE trigger volume: a resolved convex shape, its transform and its policy.
struct FTriggerSlot
{
	PhysicsNarrowPhase::FConvexShape Shape{};
	FVec3              Position{};
	FQuat              Rotation{};
	ECollisionChannelType ChannelType = ECollisionChannelType::Trigger;
	std::uint32_t      LayerMask   = 0xFFFFFFFFu;
	std::uint32_t      UserTag     = 0;
	bool               bTestRigidBodies = true;
	bool               bTestStaticBoxes  = false;
	/// @brief `(generation << 32) | index` of every body that was inside at the last event query.
	std::vector<std::uint64_t> PreviousBodies;
	std::vector<std::uint64_t> PreviousBoxes;
	std::uint32_t      Generation = 1;
	bool               bUsed      = false;
};

/// @brief One LIVE dynamic rigid body: the authored policy plus everything the solver derives.
struct FRigidBodySlot
{
	PhysicsNarrowPhase::FConvexShape Shape{};
	FVec3              Position{};
	FQuat              Rotation{};
	FVec3              LinearVelocity{};
	FVec3              AngularVelocity{};
	float              Mass      = 1.0f;
	float              InvMass   = 1.0f;
	FVec3              InertiaDiagonal{};
	FVec3              InvInertiaDiagonal{};
	FPhysicsMaterialHandle Material{};
	ECollisionChannelType ChannelType  = ECollisionChannelType::WorldDynamic;
	std::uint32_t      LayerMask    = 0xFFFFFFFFu;
	std::uint32_t      UserTag      = 0;
	ESurfaceType       SurfaceType  = ESurfaceType::Concrete;
	float              GravityScale = 1.0f;
	float              LinearDamping  = 0.02f;
	float              AngularDamping = 0.05f;
	bool               bEnableCcd  = false;
	bool               bAllowSleep = true;
	bool               bSleeping   = false;
	float              SleepTimer  = 0.0f;
	bool               bOnGround   = false;
	FVec3              GroundNormal{ 0.0f, 1.0f, 0.0f };
	ESurfaceType       GroundSurfaceType = ESurfaceType::Concrete;
	std::uint32_t      GroundUserTag     = 0;
	std::uint32_t      ContactCount      = 0;
	std::uint32_t      CcdSweepCount     = 0;
	std::uint32_t      Generation = 1;
	bool               bUsed      = false;
};

/// @brief One contact point of the solver's constraint set, with its ACCUMULATED impulses.
///
/// The accumulated normal / tangent impulses are the "warm" part of the solve: keeping them across the
/// iterations (and across the sub-steps of one call) is what turns a stack from a jitter machine into a
/// structure that can actually fall asleep. `Anchor` is the world point the contact was CREATED at --
/// the friction anchor: friction is resolved against that fixed point, not against the point the
/// contact would have drifted to.
struct FContactPointState
{
	FVec3 Anchor{};
	FVec3 Normal{ 0.0f, 1.0f, 0.0f };
	float Depth = 0.0f;
	float NormalImpulse = 0.0f;
	float TangentImpulse[2]{ 0.0f, 0.0f };
	FVec3 Tangent[2]{};
	float StaticFriction  = 0.0f;
	float DynamicFriction = 0.0f;
	float Restitution     = 0.0f;
};

/// @brief One contact constraint between a static shape (index 0) or a body, and a body.
struct FContactConstraint
{
	std::uint32_t        BodyA = 0; ///< 0 == the static world (infinite mass).
	std::uint32_t        BodyB = 0;
	std::uint32_t        PointCount = 0;
	FContactPointState   Points[KMaxManifoldPoints];
	FPhysicsBoxHandle         Box{};
	FPhysicsMeshHandle        Mesh{};
	FPhysicsHeightfieldHandle Heightfield{};
	ESurfaceType         SurfaceType = ESurfaceType::Concrete;
	std::uint32_t        UserTag     = 0;
};

[[nodiscard]] bool IsFinite3(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

/// @brief One vector component by axis index (0 = X, 1 = Y, 2 = Z), for the generic slab tests.
[[nodiscard]] float AxisValue(const FVec3& Value, int Axis) noexcept
{
	if (Axis == 0)
	{
		return Value.X;
	}
	if (Axis == 1)
	{
		return Value.Y;
	}
	return Value.Z;
}

/// @brief Packs one grid coordinate pair into a single hash key (sign-preserving, order-preserving).
[[nodiscard]] std::uint64_t MakeCellKey(std::int32_t CellX, std::int32_t CellZ) noexcept
{
	return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(CellX)) << 32)
		| static_cast<std::uint64_t>(static_cast<std::uint32_t>(CellZ));
}

/// @brief Grid coordinate of one world coordinate (clamped so a hostile number cannot overflow).
[[nodiscard]] std::int32_t CellOf(float Coordinate) noexcept
{
	const float Clamped = std::clamp(Coordinate, -1.0e7f, 1.0e7f);
	return static_cast<std::int32_t>(std::floor(Clamped / KCellSize));
}

/// @brief Mesh-grid coordinate of one world coordinate (same clamp, coarser cells).
[[nodiscard]] std::int32_t MeshCellOf(float Coordinate) noexcept
{
	const float Clamped = std::clamp(Coordinate, -1.0e8f, 1.0e8f);
	return static_cast<std::int32_t>(std::floor(Clamped / KMeshCellSize));
}

/// @brief Squared XZ distance from a point to a box's footprint (0 when the point is inside it).
[[nodiscard]] float SquaredDistanceToBoxXZ(float PointX, float PointZ, const FPhysicsBoxDesc& Box) noexcept
{
	const float ClampedX = std::clamp(PointX, Box.Min.X, Box.Max.X);
	const float ClampedZ = std::clamp(PointZ, Box.Min.Z, Box.Max.Z);
	const float DeltaX   = PointX - ClampedX;
	const float DeltaZ   = PointZ - ClampedZ;
	return (DeltaX * DeltaX) + (DeltaZ * DeltaZ);
}

/// @brief Slab-method ray/AABB intersection: hit distance plus the OUTWARD face normal.
///
/// @param Direction A unit-length direction (the caller normalizes once per query).
/// @return `false` when the ray misses, when the box is behind the origin, or when the hit is farther
///         than `MaxDistance`. A ray whose origin is already INSIDE the box reports distance 0 and a
///         normal opposite the direction.
[[nodiscard]] bool RayHitsBox(const FVec3& Origin, const FVec3& Direction, float MaxDistance,
	const FPhysicsBoxDesc& Box, float& OutDistance, FVec3& OutNormal) noexcept
{
	const float Origins[3]    = { Origin.X, Origin.Y, Origin.Z };
	const float Directions[3] = { Direction.X, Direction.Y, Direction.Z };
	const float Minimums[3]   = { Box.Min.X, Box.Min.Y, Box.Min.Z };
	const float Maximums[3]   = { Box.Max.X, Box.Max.Y, Box.Max.Z };

	float Near      = 0.0f;
	float Far       = MaxDistance;
	int   FaceAxis  = -1;
	float FaceSign  = 0.0f;

	for (int Axis = 0; Axis < 3; ++Axis)
	{
		const float AxisOrigin    = Origins[Axis];
		const float AxisDirection = Directions[Axis];

		if (std::fabs(AxisDirection) <= KMinDirectionComponent)
		{
			// Parallel to this slab: the origin must already lie inside it, else the ray can never hit.
			if (AxisOrigin < Minimums[Axis] || AxisOrigin > Maximums[Axis])
			{
				return false;
			}
			continue;
		}

		float Entry = (Minimums[Axis] - AxisOrigin) / AxisDirection;
		float Exit  = (Maximums[Axis] - AxisOrigin) / AxisDirection;
		float EntryNormalSign = -1.0f; // entering through the MIN face: the normal points back down it
		if (Entry > Exit)
		{
			std::swap(Entry, Exit);
			EntryNormalSign = 1.0f; // entering through the MAX face
		}

		if (Entry > Near)
		{
			Near     = Entry;
			FaceAxis = Axis;
			FaceSign = EntryNormalSign;
		}
		if (Exit < Far)
		{
			Far = Exit;
		}
		if (Near > Far)
		{
			return false;
		}
	}

	OutDistance = Near;
	switch (FaceAxis)
	{
	case 0:  OutNormal = FVec3{ FaceSign, 0.0f, 0.0f }; break;
	case 1:  OutNormal = FVec3{ 0.0f, FaceSign, 0.0f }; break;
	case 2:  OutNormal = FVec3{ 0.0f, 0.0f, FaceSign }; break;
	default: OutNormal = (-Direction).Normalized(); break; // origin already inside the box
	}
	return true;
}

// ── Wave B geometry kernels (Christer Ericson, Real-Time Collision Detection) ───────────────────

/// @brief Closest point on a triangle to a point (RTCD §5.1.5, Voronoi-region formulation).
[[nodiscard]] FVec3 ClosestPointOnTriangle(const FVec3& Point, const FVec3& A, const FVec3& B,
	const FVec3& C) noexcept
{
	const FVec3  Ab = B - A;
	const FVec3  Ac = C - A;
	const FVec3  Ap = Point - A;

	const float D1 = Ab.Dot(Ap);
	const float D2 = Ac.Dot(Ap);
	if (D1 <= 0.0f && D2 <= 0.0f)
	{
		return A; // vertex region A
	}

	const FVec3  Bp = Point - B;
	const float D3 = Ab.Dot(Bp);
	const float D4 = Ac.Dot(Bp);
	if (D3 >= 0.0f && D4 <= D3)
	{
		return B; // vertex region B
	}

	const float EdgeAb = (D1 * D4) - (D3 * D2);
	if (EdgeAb <= 0.0f && D1 >= 0.0f && D3 <= 0.0f)
	{
		const float Denominator = D1 - D3; // edge region AB
		const float V = (std::fabs(Denominator) > KGeometryEpsilon) ? (D1 / Denominator) : 0.0f;
		return A + Ab * V;
	}

	const FVec3  Cp = Point - C;
	const float D5 = Ab.Dot(Cp);
	const float D6 = Ac.Dot(Cp);
	if (D6 >= 0.0f && D5 <= D6)
	{
		return C; // vertex region C
	}

	const float EdgeAc = (D5 * D2) - (D1 * D6);
	if (EdgeAc <= 0.0f && D2 >= 0.0f && D6 <= 0.0f)
	{
		const float Denominator = D2 - D6; // edge region AC
		const float W = (std::fabs(Denominator) > KGeometryEpsilon) ? (D2 / Denominator) : 0.0f;
		return A + Ac * W;
	}

	const float EdgeBc = (D3 * D6) - (D5 * D4);
	if (EdgeBc <= 0.0f && (D4 - D3) >= 0.0f && (D5 - D6) >= 0.0f)
	{
		const float Denominator = (D4 - D3) + (D5 - D6); // edge region BC
		const float W = (std::fabs(Denominator) > KGeometryEpsilon) ? ((D4 - D3) / Denominator) : 0.0f;
		return B + (C - B) * W;
	}

	const float Denominator = EdgeAb + EdgeAc + EdgeBc;
	if (!(std::fabs(Denominator) > KGeometryEpsilon))
	{
		return A; // degenerate triangle: any vertex is a valid answer
	}
	const float Inverse = 1.0f / Denominator;
	return A + Ab * (EdgeAc * Inverse) + Ac * (EdgeAb * Inverse);
}

/// @brief Closest points of two segments (RTCD §5.1.9). Returns the squared distance.
[[nodiscard]] float ClosestPointSegmentSegment(const FVec3& FirstStart, const FVec3& FirstEnd,
	const FVec3& SecondStart, const FVec3& SecondEnd, FVec3& OutFirst, FVec3& OutSecond) noexcept
{
	const FVec3 D1 = FirstEnd - FirstStart;
	const FVec3 D2 = SecondEnd - SecondStart;
	const FVec3 R  = FirstStart - SecondStart;

	const float A = D1.Dot(D1);
	const float E = D2.Dot(D2);
	const float F = D2.Dot(R);

	float S = 0.0f;
	float T = 0.0f;

	if (A <= KGeometryEpsilon && E <= KGeometryEpsilon)
	{
		OutFirst  = FirstStart;
		OutSecond = SecondStart;
		return (OutFirst - OutSecond).LengthSq();
	}

	if (A <= KGeometryEpsilon)
	{
		S = 0.0f;
		T = std::clamp(F / E, 0.0f, 1.0f);
	}
	else
	{
		const float C = D1.Dot(R);
		if (E <= KGeometryEpsilon)
		{
			T = 0.0f;
			S = std::clamp(-C / A, 0.0f, 1.0f);
		}
		else
		{
			const float B = D1.Dot(D2);
			const float Denominator = (A * E) - (B * B);
			S = (std::fabs(Denominator) > KGeometryEpsilon)
				? std::clamp(((B * F) - (C * E)) / Denominator, 0.0f, 1.0f)
				: 0.0f;
			T = ((B * S) + F) / E;
			if (T < 0.0f)
			{
				T = 0.0f;
				S = std::clamp(-C / A, 0.0f, 1.0f);
			}
			else if (T > 1.0f)
			{
				T = 1.0f;
				S = std::clamp((B - C) / A, 0.0f, 1.0f);
			}
		}
	}

	OutFirst  = FirstStart + D1 * S;
	OutSecond = SecondStart + D2 * T;
	return (OutFirst - OutSecond).LengthSq();
}

/// @brief Whether a segment crosses the interior of a triangle, and where (double sided).
[[nodiscard]] bool SegmentHitsTriangle(const FVec3& Start, const FVec3& End, const FVec3& V0,
	const FVec3& V1, const FVec3& V2, FVec3& OutPoint) noexcept
{
	const FVec3 Ab         = V1 - V0;
	const FVec3 Ac         = V2 - V0;
	const FVec3 Normal     = Ab.Cross(Ac);
	const float NormalSq   = Normal.LengthSq();
	if (!(NormalSq > KGeometryEpsilon))
	{
		return false; // a degenerate triangle has no interior to cross
	}

	const FVec3 Direction   = End - Start;
	const float Denominator = Direction.Dot(Normal);
	if (std::fabs(Denominator) <= KGeometryEpsilon)
	{
		return false; // the segment is parallel to (or lies in) the triangle plane
	}

	const float Parameter = (V0 - Start).Dot(Normal) / Denominator;
	if (Parameter < 0.0f || Parameter > 1.0f)
	{
		return false;
	}

	const FVec3  Point   = Start + Direction * Parameter;
	const float  Epsilon = NormalSq * 1.0e-6f;
	if ((V1 - V0).Cross(Point - V0).Dot(Normal) < -Epsilon)
	{
		return false;
	}
	if ((V2 - V1).Cross(Point - V1).Dot(Normal) < -Epsilon)
	{
		return false;
	}
	if ((V0 - V2).Cross(Point - V2).Dot(Normal) < -Epsilon)
	{
		return false;
	}

	OutPoint = Point;
	return true;
}

/// @brief Exact closest point pair between a segment and a triangle.
///
/// Composed from the RTCD §5.1.5 / §5.1.9 kernels: if the segment crosses the triangle the distance is
/// exactly 0, otherwise the minimum is attained by an endpoint projection or by one of the three
/// segment/edge pairs. That enumeration is provably exhaustive for a convex triangle, so no iteration
/// and no tolerance sweep is involved -- the answer is exact and deterministic.
[[nodiscard]] float ClosestSegmentTriangle(const FVec3& Start, const FVec3& End, const FVec3& V0,
	const FVec3& V1, const FVec3& V2, FVec3& OutSegmentPoint, FVec3& OutTrianglePoint) noexcept
{
	FVec3 CrossingPoint{};
	if (SegmentHitsTriangle(Start, End, V0, V1, V2, CrossingPoint))
	{
		OutSegmentPoint  = CrossingPoint;
		OutTrianglePoint = CrossingPoint;
		return 0.0f;
	}

	float BestSquared = std::numeric_limits<float>::max();
	OutSegmentPoint   = Start;
	OutTrianglePoint  = V0;

	const auto Consider = [&BestSquared, &OutSegmentPoint, &OutTrianglePoint](
		const FVec3& SegmentPoint, const FVec3& TrianglePoint)
	{
		const float Squared = (SegmentPoint - TrianglePoint).LengthSq();
		if (Squared < BestSquared)
		{
			BestSquared      = Squared;
			OutSegmentPoint  = SegmentPoint;
			OutTrianglePoint = TrianglePoint;
		}
	};

	Consider(Start, ClosestPointOnTriangle(Start, V0, V1, V2));
	Consider(End, ClosestPointOnTriangle(End, V0, V1, V2));

	FVec3 First{};
	FVec3 Second{};
	(void)ClosestPointSegmentSegment(Start, End, V0, V1, First, Second);
	Consider(First, Second);
	(void)ClosestPointSegmentSegment(Start, End, V1, V2, First, Second);
	Consider(First, Second);
	(void)ClosestPointSegmentSegment(Start, End, V2, V0, First, Second);
	Consider(First, Second);

	return std::sqrt(BestSquared);
}

/// @brief Möller-Trumbore ray/triangle intersection with a normal flipped to face the ray.
[[nodiscard]] bool RayHitsTriangle(const FVec3& Origin, const FVec3& Direction, const FVec3& V0,
	const FVec3& V1, const FVec3& V2, float& OutDistance, FVec3& OutNormal) noexcept
{
	const FVec3 Edge1       = V1 - V0;
	const FVec3 Edge2       = V2 - V0;
	const FVec3 P           = Direction.Cross(Edge2);
	const float Determinant = Edge1.Dot(P);
	if (std::fabs(Determinant) <= KGeometryEpsilon)
	{
		return false; // parallel to the triangle plane (or a degenerate triangle)
	}

	const float Inverse = 1.0f / Determinant;
	const FVec3 Delta   = Origin - V0;
	const float U       = Delta.Dot(P) * Inverse;
	if (U < 0.0f || U > 1.0f)
	{
		return false;
	}

	const FVec3 Q = Delta.Cross(Edge1);
	const float V = Direction.Dot(Q) * Inverse;
	if (V < 0.0f || (U + V) > 1.0f)
	{
		return false;
	}

	const float Distance = Edge2.Dot(Q) * Inverse;
	if (!(Distance > 0.0f))
	{
		return false; // behind the origin (or exactly on it: the caller owns that point already)
	}

	FVec3       Normal = Edge1.Cross(Edge2);
	const float LengthSq = Normal.LengthSq();
	if (!(LengthSq > KGeometryEpsilon))
	{
		return false;
	}
	Normal = Normal / std::sqrt(LengthSq);
	if (Normal.Dot(Direction) > 0.0f)
	{
		Normal = -Normal; // double sided: the reported normal always faces the ray
	}

	OutDistance = Distance;
	OutNormal   = Normal;
	return true;
}

/// @brief Whether a ray hits an axis-aligned box within `MaxDistance` (BVH node culling).
[[nodiscard]] bool RayHitsAabb(const FVec3& Min, const FVec3& Max, const FVec3& Origin,
	const FVec3& Direction, float MaxDistance) noexcept
{
	float Near = 0.0f;
	float Far  = MaxDistance;

	for (int Axis = 0; Axis < 3; ++Axis)
	{
		const float AxisOrigin    = AxisValue(Origin, Axis);
		const float AxisDirection = AxisValue(Direction, Axis);
		const float AxisMin       = AxisValue(Min, Axis);
		const float AxisMax       = AxisValue(Max, Axis);

		if (std::fabs(AxisDirection) <= KMinDirectionComponent)
		{
			if (AxisOrigin < AxisMin || AxisOrigin > AxisMax)
			{
				return false;
			}
			continue;
		}

		float Entry = (AxisMin - AxisOrigin) / AxisDirection;
		float Exit  = (AxisMax - AxisOrigin) / AxisDirection;
		if (Entry > Exit)
		{
			std::swap(Entry, Exit);
		}
		Near = std::max(Near, Entry);
		Far  = std::min(Far, Exit);
		if (Near > Far)
		{
			return false;
		}
	}
	return true;
}

/// @brief Whether a segment overlaps an AABB grown by `Expansion` (capsule BVH node culling).
[[nodiscard]] bool SegmentOverlapsExpandedAabb(const FVec3& Start, const FVec3& End, const FVec3& Min,
	const FVec3& Max, float Expansion) noexcept
{
	const FVec3 Direction = End - Start;
	float Near = 0.0f;
	float Far  = 1.0f;

	for (int Axis = 0; Axis < 3; ++Axis)
	{
		const float AxisStart     = AxisValue(Start, Axis);
		const float AxisDirection = AxisValue(Direction, Axis);
		const float AxisMin       = AxisValue(Min, Axis) - Expansion;
		const float AxisMax       = AxisValue(Max, Axis) + Expansion;

		if (std::fabs(AxisDirection) <= KMinDirectionComponent)
		{
			if (AxisStart < AxisMin || AxisStart > AxisMax)
			{
				return false;
			}
			continue;
		}

		float Entry = (AxisMin - AxisStart) / AxisDirection;
		float Exit  = (AxisMax - AxisStart) / AxisDirection;
		if (Entry > Exit)
		{
			std::swap(Entry, Exit);
		}
		Near = std::max(Near, Entry);
		Far  = std::min(Far, Exit);
		if (Near > Far)
		{
			return false;
		}
	}
	return true;
}

/// @brief One vertex of one BVH-ordered triangle of a mesh.
[[nodiscard]] FVec3 MeshTriangleVertex(const FStaticTriangleMesh& Mesh, std::uint32_t Triangle,
	std::uint32_t Corner) noexcept
{
	const std::size_t IndexOffset = (static_cast<std::size_t>(Triangle) * 3u) + Corner;
	const std::uint32_t VertexIndex = Mesh.Triangles[IndexOffset];
	return Mesh.Vertices[static_cast<std::size_t>(VertexIndex)];
}

/// @brief Builds the compact Triangle BVH2 of one mesh and reorders its indices into leaf order.
///
/// The split rule is the classic deterministic median on the longest centroid axis, with a TOTAL order
/// comparator (centroid component, then triangle index), so the resulting tree depends only on the
/// input arrays -- never on a sort's stability or an allocator's address.
void BuildMeshAcceleration(FStaticTriangleMesh& Mesh)
{
	Mesh.Nodes.clear();

	const std::size_t TriangleCount = Mesh.Triangles.size() / 3u;
	if (TriangleCount == 0u)
	{
		Mesh.BoundsMin = FVec3{};
		Mesh.BoundsMax = FVec3{};
		return;
	}

	const std::vector<std::uint32_t> Source = Mesh.Triangles;
	const std::uint32_t              Count  = static_cast<std::uint32_t>(TriangleCount);

	std::vector<std::uint32_t> Refs(TriangleCount);
	std::vector<FVec3>         Centroids(TriangleCount);
	for (std::uint32_t Triangle = 0; Triangle < Count; ++Triangle)
	{
		Refs[static_cast<std::size_t>(Triangle)] = Triangle;
		const FVec3 V0 = MeshTriangleVertex(Mesh, Triangle, 0);
		const FVec3 V1 = MeshTriangleVertex(Mesh, Triangle, 1);
		const FVec3 V2 = MeshTriangleVertex(Mesh, Triangle, 2);
		Centroids[static_cast<std::size_t>(Triangle)] = (V0 + V1 + V2) / 3.0f;
	}

	Mesh.Nodes.reserve((static_cast<std::size_t>(Count) * 2u) + 1u);
	Mesh.Nodes.emplace_back();

	struct FBuildTask
	{
		std::uint32_t Begin = 0;
		std::uint32_t End   = 0;
		std::uint32_t Node  = 0;
	};

	std::vector<FBuildTask> Tasks;
	Tasks.push_back(FBuildTask{ 0u, Count, 0u });

	while (!Tasks.empty())
	{
		const FBuildTask Task = Tasks.back();
		Tasks.pop_back();

		FVec3       Min{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
			std::numeric_limits<float>::max() };
		FVec3       Max{ std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
			std::numeric_limits<float>::lowest() };
		FVec3       CentroidMin = Min;
		FVec3       CentroidMax = Max;

		for (std::uint32_t Position = Task.Begin; Position < Task.End; ++Position)
		{
			const std::uint32_t Triangle = Refs[static_cast<std::size_t>(Position)];
			for (std::uint32_t Corner = 0; Corner < 3u; ++Corner)
			{
				const FVec3 Vertex = MeshTriangleVertex(Mesh, Triangle, Corner);
				Min.X = std::min(Min.X, Vertex.X);
				Min.Y = std::min(Min.Y, Vertex.Y);
				Min.Z = std::min(Min.Z, Vertex.Z);
				Max.X = std::max(Max.X, Vertex.X);
				Max.Y = std::max(Max.Y, Vertex.Y);
				Max.Z = std::max(Max.Z, Vertex.Z);
			}
			const FVec3 Centroid = Centroids[static_cast<std::size_t>(Triangle)];
			CentroidMin.X = std::min(CentroidMin.X, Centroid.X);
			CentroidMin.Y = std::min(CentroidMin.Y, Centroid.Y);
			CentroidMin.Z = std::min(CentroidMin.Z, Centroid.Z);
			CentroidMax.X = std::max(CentroidMax.X, Centroid.X);
			CentroidMax.Y = std::max(CentroidMax.Y, Centroid.Y);
			CentroidMax.Z = std::max(CentroidMax.Z, Centroid.Z);
		}

		Mesh.Nodes[static_cast<std::size_t>(Task.Node)].Min = Min;
		Mesh.Nodes[static_cast<std::size_t>(Task.Node)].Max = Max;

		const std::uint32_t Span = Task.End - Task.Begin;
		if (Span <= static_cast<std::uint32_t>(KMeshMaxLeafTriangles))
		{
			Mesh.Nodes[static_cast<std::size_t>(Task.Node)].Left  = static_cast<std::int32_t>(Task.Begin);
			Mesh.Nodes[static_cast<std::size_t>(Task.Node)].Right = -1;
			Mesh.Nodes[static_cast<std::size_t>(Task.Node)].Count = static_cast<std::int32_t>(Span);
			continue;
		}

		const FVec3 Extent = CentroidMax - CentroidMin;
		int Axis = 0;
		if (Extent.Y > Extent.X)
		{
			Axis = 1;
		}
		if (AxisValue(Extent, 2) > AxisValue(Extent, Axis))
		{
			Axis = 2;
		}

		const std::uint32_t Middle = Task.Begin + (Span / 2u);
		std::nth_element(Refs.begin() + Task.Begin, Refs.begin() + Middle, Refs.begin() + Task.End,
			[&Centroids, Axis](std::uint32_t Left, std::uint32_t Right)
			{
				const float LeftValue  = AxisValue(Centroids[static_cast<std::size_t>(Left)], Axis);
				const float RightValue = AxisValue(Centroids[static_cast<std::size_t>(Right)], Axis);
				if (LeftValue < RightValue)
				{
					return true;
				}
				if (LeftValue > RightValue)
				{
					return false;
				}
				return Left < Right;
			});

		const std::uint32_t LeftNode  = static_cast<std::uint32_t>(Mesh.Nodes.size());
		const std::uint32_t RightNode = LeftNode + 1u;
		Mesh.Nodes.emplace_back();
		Mesh.Nodes.emplace_back();

		Mesh.Nodes[static_cast<std::size_t>(Task.Node)].Left  = static_cast<std::int32_t>(LeftNode);
		Mesh.Nodes[static_cast<std::size_t>(Task.Node)].Right = static_cast<std::int32_t>(RightNode);
		Mesh.Nodes[static_cast<std::size_t>(Task.Node)].Count = 0;

		Tasks.push_back(FBuildTask{ Task.Begin, Middle, LeftNode });
		Tasks.push_back(FBuildTask{ Middle, Task.End, RightNode });
	}

	Mesh.BoundsMin = Mesh.Nodes[0].Min;
	Mesh.BoundsMax = Mesh.Nodes[0].Max;

	std::vector<std::uint32_t> Ordered(Mesh.Triangles.size());
	for (std::uint32_t Position = 0; Position < Count; ++Position)
	{
		const std::uint32_t Triangle = Refs[static_cast<std::size_t>(Position)];
		const std::size_t   SourceBase = static_cast<std::size_t>(Triangle) * 3u;
		const std::size_t   TargetBase = static_cast<std::size_t>(Position) * 3u;
		Ordered[TargetBase + 0u] = Source[SourceBase + 0u];
		Ordered[TargetBase + 1u] = Source[SourceBase + 1u];
		Ordered[TargetBase + 2u] = Source[SourceBase + 2u];
	}
	Mesh.Triangles.swap(Ordered);
}

/// @brief Closest hit of one ray against one mesh's BVH (front-to-back stack traversal).
[[nodiscard]] bool RayHitsMesh(const FStaticTriangleMesh& Mesh, const FVec3& Origin,
	const FVec3& Direction, float MaxDistance, float& OutDistance, FVec3& OutNormal) noexcept
{
	if (Mesh.Nodes.empty())
	{
		return false;
	}

	std::int32_t Stack[KMeshBvhStackSize];
	int          StackCount = 0;
	Stack[StackCount++]     = 0;

	float Best     = MaxDistance;
	bool  bHitFound = false;

	while (StackCount > 0)
	{
		const std::int32_t      NodeIndex = Stack[--StackCount];
		const FTriangleBvhNode& Node      = Mesh.Nodes[static_cast<std::size_t>(NodeIndex)];
		if (!RayHitsAabb(Node.Min, Node.Max, Origin, Direction, Best))
		{
			continue;
		}

		if (Node.Count > 0)
		{
			for (std::int32_t Offset = 0; Offset < Node.Count; ++Offset)
			{
				const std::uint32_t Triangle = static_cast<std::uint32_t>(Node.Left + Offset);
				const FVec3 V0 = MeshTriangleVertex(Mesh, Triangle, 0);
				const FVec3 V1 = MeshTriangleVertex(Mesh, Triangle, 1);
				const FVec3 V2 = MeshTriangleVertex(Mesh, Triangle, 2);

				float      Distance = 0.0f;
				FVec3      Normal{};
				if (!RayHitsTriangle(Origin, Direction, V0, V1, V2, Distance, Normal))
				{
					continue;
				}
				// The BVH clip is `Best`, which starts at `MaxDistance`, but that only bounds the NODE
				// box: a leaf entered inside the ray's range can still hold a triangle whose intersection
				// lies past the ray's end. Without this bound the FIRST triangle found wins at any
				// distance (a 5 m query answering a 16 km hit), because the strict-improvement test below
				// is skipped while no hit exists yet. Same bound the height-field kernel applies.
				if (!(Distance <= MaxDistance))
				{
					continue;
				}
				if (bHitFound && !(Distance < Best))
				{
					continue; // strict improvement only: a tie keeps the surface found first
				}
				bHitFound   = true;
				Best        = Distance;
				OutDistance = Distance;
				OutNormal   = Normal;
			}
			continue;
		}

		if ((StackCount + 2) <= KMeshBvhStackSize)
		{
			Stack[StackCount++] = Node.Left;
			Stack[StackCount++] = Node.Right;
		}
	}

	return bHitFound;
}

// ── Wave 1A: height-field lattice kernels ───────────────────────────────────────────────────────

/// @brief World Y of one lattice sample (the index is clamped, so a hostile caller cannot read OOB).
[[nodiscard]] float HeightfieldSampleY(const FStaticHeightfield& Field, std::uint32_t SampleX,
	std::uint32_t SampleZ) noexcept
{
	const std::uint32_t X = (SampleX < Field.ResolutionX) ? SampleX : (Field.ResolutionX - 1u);
	const std::uint32_t Z = (SampleZ < Field.ResolutionZ) ? SampleZ : (Field.ResolutionZ - 1u);
	const std::size_t   Index = (static_cast<std::size_t>(Z) * Field.ResolutionX) + X;
	return (Index < Field.Heights.size()) ? Field.Heights[Index] : Field.Origin.Y;
}

/// @brief World position of one lattice sample.
[[nodiscard]] FVec3 HeightfieldSamplePosition(const FStaticHeightfield& Field, std::uint32_t SampleX,
	std::uint32_t SampleZ) noexcept
{
	return FVec3{ Field.Origin.X + (static_cast<float>(SampleX) * Field.CellSizeX),
		HeightfieldSampleY(Field, SampleX, SampleZ),
		Field.Origin.Z + (static_cast<float>(SampleZ) * Field.CellSizeZ) };
}

/// @brief The four corner samples of one lattice cell (already clamped to the lattice).
[[nodiscard]] FHeightfieldQuad HeightfieldQuadAt(const FStaticHeightfield& Field, std::uint32_t CellX,
	std::uint32_t CellZ) noexcept
{
	FHeightfieldQuad Quad;
	Quad.P00 = HeightfieldSamplePosition(Field, CellX, CellZ);
	Quad.P10 = HeightfieldSamplePosition(Field, CellX + 1u, CellZ);
	Quad.P01 = HeightfieldSamplePosition(Field, CellX, CellZ + 1u);
	Quad.P11 = HeightfieldSamplePosition(Field, CellX + 1u, CellZ + 1u);
	return Quad;
}

/// @brief Exact surface height + the owning triangle's normal at one world XZ (the ONE interpolation).
///
/// The quad is split along the `(X, Z) -> (X + 1, Z + 1)` diagonal, so a point with local coordinates
/// `(fx, fz)` belongs to the LOWER triangle `{P00, P10, P11}` when `fx >= fz` and to the UPPER one
/// `{P00, P11, P01}` otherwise. Both the public `SampleHeightfield` and the capsule's "highest point under
/// the footprint" probe go through this function, which is what makes the three of them agree exactly.
///
/// @return `false` only when the field has no cell (a released / degenerate lattice).
[[nodiscard]] bool HeightfieldSurfaceAt(const FStaticHeightfield& Field, float WorldX, float WorldZ,
	float& OutHeight, FVec3& OutNormal) noexcept
{
	const std::uint32_t CellCountX = Field.CellCountX();
	const std::uint32_t CellCountZ = Field.CellCountZ();
	if (CellCountX == 0u || CellCountZ == 0u || Field.ResolutionX < 2u || Field.ResolutionZ < 2u)
	{
		return false;
	}

	// The lattice coordinate is CLAMPED (never wrapped): a query outside the field answers the nearest
	// edge cell, exactly like the terrain's own `SampleHeight` clamp.
	const float RawU = (WorldX - Field.Origin.X) / Field.CellSizeX;
	const float RawV = (WorldZ - Field.Origin.Z) / Field.CellSizeZ;
	const float ClampedU = std::clamp(RawU, 0.0f, static_cast<float>(CellCountX));
	const float ClampedV = std::clamp(RawV, 0.0f, static_cast<float>(CellCountZ));

	std::uint32_t CellX = static_cast<std::uint32_t>(std::floor(ClampedU));
	std::uint32_t CellZ = static_cast<std::uint32_t>(std::floor(ClampedV));
	CellX = (std::min)(CellX, CellCountX - 1u);
	CellZ = (std::min)(CellZ, CellCountZ - 1u);
	const float LocalX = ClampedU - static_cast<float>(CellX);
	const float LocalZ = ClampedV - static_cast<float>(CellZ);

	const FHeightfieldQuad Quad = HeightfieldQuadAt(Field, CellX, CellZ);
	if (LocalX >= LocalZ)
	{
		OutHeight = Quad.P00.Y + (LocalX * (Quad.P10.Y - Quad.P00.Y))
			+ (LocalZ * (Quad.P11.Y - Quad.P10.Y));
	}
	else
	{
		OutHeight = Quad.P00.Y + (LocalZ * (Quad.P01.Y - Quad.P00.Y))
			+ (LocalX * (Quad.P11.Y - Quad.P01.Y));
	}

	const FVec3& V1 = (LocalX >= LocalZ) ? Quad.P10 : Quad.P11;
	const FVec3& V2 = (LocalX >= LocalZ) ? Quad.P11 : Quad.P01;
	FVec3        Normal = (V1 - Quad.P00).Cross(V2 - Quad.P00);
	const float  LengthSq = Normal.LengthSq();
	Normal = (LengthSq > KGeometryEpsilon) ? (Normal / std::sqrt(LengthSq))
	                                       : FVec3{ 0.0f, 1.0f, 0.0f };
	if (Normal.Y < 0.0f)
	{
		Normal = -Normal; // the lattice's winding is X-then-Z; the surface normal always faces up
	}
	OutNormal = Normal;
	return true;
}

/// @brief Recomputes ONE tile's exact min/max from the samples it covers (never incrementally patched).
inline void RebuildHeightfieldTileAt(FStaticHeightfield& Field, std::uint32_t TileX,
	std::uint32_t TileZ) noexcept
{
	if (Field.TileCountX == 0u || Field.TileCountZ == 0u || TileX >= Field.TileCountX
		|| TileZ >= Field.TileCountZ)
	{
		return;
	}
	const std::size_t TileIndex = (static_cast<std::size_t>(TileZ) * Field.TileCountX) + TileX;
	if (TileIndex >= Field.TileMinHeights.size() || TileIndex >= Field.TileMaxHeights.size())
	{
		return;
	}

	const std::uint32_t ResolutionX = Field.ResolutionX;
	const std::uint32_t ResolutionZ = Field.ResolutionZ;
	const std::uint32_t TileSize = (Field.TileSize == 0u) ? KHeightfieldTileSamples : Field.TileSize;

	// A tile owns the CELLS `[TileX * TileSize, +TileSize)`; its height range therefore spans the SAMPLES
	// `[TileX * TileSize, min(TileX * TileSize + TileSize, ResolutionX - 1)]` -- both edges inclusive,
	// because the two cells on either side of a shared sample both touch it.
	const std::uint32_t SampleX0 = TileX * TileSize;
	const std::uint32_t SampleX1 = (std::min)(SampleX0 + TileSize, ResolutionX - 1u);
	const std::uint32_t SampleZ0 = TileZ * TileSize;
	const std::uint32_t SampleZ1 = (std::min)(SampleZ0 + TileSize, ResolutionZ - 1u);

	float MinHeight = HeightfieldSampleY(Field, SampleX0, SampleZ0);
	float MaxHeight = MinHeight;
	for (std::uint32_t SampleZ = SampleZ0; SampleZ <= SampleZ1; ++SampleZ)
	{
		const std::size_t Row = static_cast<std::size_t>(SampleZ) * ResolutionX;
		for (std::uint32_t SampleX = SampleX0; SampleX <= SampleX1; ++SampleX)
		{
			const std::size_t Index = Row + SampleX;
			if (Index >= Field.Heights.size())
			{
				continue;
			}
			const float Height = Field.Heights[Index];
			MinHeight = (Height < MinHeight) ? Height : MinHeight;
			MaxHeight = (Height > MaxHeight) ? Height : MaxHeight;
		}
	}
	Field.TileMinHeights[TileIndex] = MinHeight;
	Field.TileMaxHeights[TileIndex] = MaxHeight;
}

/// @brief (Re)builds the whole tile pyramid of one height field.
inline void RebuildAllHeightfieldTiles(FStaticHeightfield& Field)
{
	Field.TileSize = (Field.TileSize == 0u) ? KHeightfieldTileSamples : Field.TileSize;
	const std::uint32_t CellCountX = Field.CellCountX();
	const std::uint32_t CellCountZ = Field.CellCountZ();
	Field.TileCountX = (CellCountX + Field.TileSize - 1u) / Field.TileSize;
	Field.TileCountZ = (CellCountZ + Field.TileSize - 1u) / Field.TileSize;

	const std::size_t TileCount = static_cast<std::size_t>(Field.TileCountX) * Field.TileCountZ;
	Field.TileMinHeights.assign(TileCount, 0.0f);
	Field.TileMaxHeights.assign(TileCount, 0.0f);
	for (std::uint32_t TileZ = 0; TileZ < Field.TileCountZ; ++TileZ)
	{
		for (std::uint32_t TileX = 0; TileX < Field.TileCountX; ++TileX)
		{
			RebuildHeightfieldTileAt(Field, TileX, TileZ);
		}
	}
}

/// @brief The t-interval one ray spends inside an axis-aligned slab, or `false` when it never enters it.
[[nodiscard]] bool ClipRayToSlab(float RayOrigin, float RayDirection, float SlabMin, float SlabMax,
	float MaxDistance, float& InOutNear, float& InOutFar) noexcept
{
	if (std::fabs(RayDirection) <= KMinDirectionComponent)
	{
		// Parallel to the slab: the ray stays inside it only when the origin already does.
		return (RayOrigin >= SlabMin) && (RayOrigin <= SlabMax);
	}
	float Entry = (SlabMin - RayOrigin) / RayDirection;
	float Exit  = (SlabMax - RayOrigin) / RayDirection;
	if (Entry > Exit)
	{
		std::swap(Entry, Exit);
	}
	InOutNear = (Entry > InOutNear) ? Entry : InOutNear;
	InOutFar  = (Exit < InOutFar) ? Exit : InOutFar;
	if (!(InOutFar >= InOutNear))
	{
		return false;
	}
	if (InOutFar < 0.0f || InOutNear > MaxDistance)
	{
		return false;
	}
	return true;
}

/// @brief Whether one ray hits one height field, and where (exact two-triangle narrow phase).
///
/// Traversal: clip to the field's XZ rectangle, then walk the tile pyramid in Amanatides-Woo 2D DDA order.
/// A tile is rejected when the ray's own Y span over the interval it spends in that tile cannot reach the
/// tile's `[min, max]` range; a surviving tile is refined cell by cell with the SAME test at cell
/// granularity before the two triangles are intersected. Both bounds are fixed-size, so a degenerate ray
/// answers "no hit beyond this point" instead of spinning.
[[nodiscard]] bool RayHitsHeightfield(const FStaticHeightfield& Field, const FVec3& Origin,
	const FVec3& Direction, float MaxDistance, float& OutDistance, FVec3& OutNormal) noexcept
{
	const std::uint32_t CellCountX = Field.CellCountX();
	const std::uint32_t CellCountZ = Field.CellCountZ();
	if (!Field.bUsed || CellCountX == 0u || CellCountZ == 0u || Field.TileCountX == 0u
		|| Field.TileCountZ == 0u)
	{
		return false;
	}

	const float FieldMinX = Field.Origin.X;
	const float FieldMaxX = Field.Origin.X + (static_cast<float>(CellCountX) * Field.CellSizeX);
	const float FieldMinZ = Field.Origin.Z;
	const float FieldMaxZ = Field.Origin.Z + (static_cast<float>(CellCountZ) * Field.CellSizeZ);

	float Near = 0.0f;
	float Far  = MaxDistance;
	if (!ClipRayToSlab(Origin.X, Direction.X, FieldMinX, FieldMaxX, MaxDistance, Near, Far))
	{
		return false;
	}
	if (!ClipRayToSlab(Origin.Z, Direction.Z, FieldMinZ, FieldMaxZ, MaxDistance, Near, Far))
	{
		return false;
	}
	Near = (Near > 0.0f) ? Near : 0.0f;
	Far  = (Far < MaxDistance) ? Far : MaxDistance;
	if (!(Far >= Near))
	{
		return false;
	}

	const float TileWorldX =
		static_cast<float>((Field.TileSize == 0u) ? KHeightfieldTileSamples : Field.TileSize)
		* Field.CellSizeX;
	const float TileWorldZ =
		static_cast<float>((Field.TileSize == 0u) ? KHeightfieldTileSamples : Field.TileSize)
		* Field.CellSizeZ;

	const FVec3 Start = Origin + Direction * Near;
	const auto  TileIndexOnAxis = [](float Coordinate, float FieldMin, float TileWorld,
		std::uint32_t TileCount) -> std::int32_t
	{
		const float Raw = (Coordinate - FieldMin) / TileWorld;
		const float Floored = std::floor(Raw);
		if (!(Floored > 0.0f))
		{
			return 0;
		}
		const float LastIndex = static_cast<float>(TileCount - 1u);
		if (Floored > LastIndex)
		{
			return static_cast<std::int32_t>(TileCount - 1u);
		}
		return static_cast<std::int32_t>(Floored);
	};

	std::int32_t TileX = TileIndexOnAxis(Start.X, FieldMinX, TileWorldX, Field.TileCountX);
	std::int32_t TileZ = TileIndexOnAxis(Start.Z, FieldMinZ, TileWorldZ, Field.TileCountZ);

	const int   StepX = (Direction.X > 0.0f) ? 1 : ((Direction.X < 0.0f) ? -1 : 0);
	const int   StepZ = (Direction.Z > 0.0f) ? 1 : ((Direction.Z < 0.0f) ? -1 : 0);
	constexpr float KInfinity = std::numeric_limits<float>::infinity();
	const float DeltaX = (StepX != 0) ? (TileWorldX / std::fabs(Direction.X)) : KInfinity;
	const float DeltaZ = (StepZ != 0) ? (TileWorldZ / std::fabs(Direction.Z)) : KInfinity;

	float NextX = KInfinity;
	float NextZ = KInfinity;
	if (StepX != 0)
	{
		const float BoundaryX =
			FieldMinX + (static_cast<float>(TileX + ((StepX > 0) ? 1 : 0)) * TileWorldX);
		NextX = (BoundaryX - Origin.X) / Direction.X;
	}
	if (StepZ != 0)
	{
		const float BoundaryZ =
			FieldMinZ + (static_cast<float>(TileZ + ((StepZ > 0) ? 1 : 0)) * TileWorldZ);
		NextZ = (BoundaryZ - Origin.Z) / Direction.Z;
	}

	float Travelled = Near;
	float Best      = MaxDistance;
	bool  bHitFound = false;
	int   VisitedTiles = 0;
	int   TestedCells  = 0;

	while ((Travelled <= Far) && (VisitedTiles < KMaxHeightfieldRayTiles))
	{
		++VisitedTiles;

		const float TileEnter = Travelled;
		const float TileExit  = (std::min)((std::min)(NextX, NextZ), Far);

		const std::size_t TileIndex = (static_cast<std::size_t>(TileZ) * Field.TileCountX)
			+ static_cast<std::size_t>(TileX);
		if (TileIndex < Field.TileMinHeights.size())
		{
			const float Y0 = Origin.Y + (Direction.Y * TileEnter);
			const float Y1 = Origin.Y + (Direction.Y * TileExit);
			const float RayMinY = (std::min)(Y0, Y1) - KSkin;
			const float RayMaxY = (std::max)(Y0, Y1) + KSkin;

			if ((RayMaxY >= Field.TileMinHeights[TileIndex])
				&& (RayMinY <= Field.TileMaxHeights[TileIndex]))
			{
				const std::uint32_t TileSize =
					(Field.TileSize == 0u) ? KHeightfieldTileSamples : Field.TileSize;
				const std::uint32_t CellX0 = static_cast<std::uint32_t>(TileX) * TileSize;
				const std::uint32_t CellZ0 = static_cast<std::uint32_t>(TileZ) * TileSize;
				const std::uint32_t CellXEnd = (std::min)(CellX0 + TileSize, CellCountX);
				const std::uint32_t CellZEnd = (std::min)(CellZ0 + TileSize, CellCountZ);

				for (std::uint32_t CellZ = CellZ0; CellZ < CellZEnd; ++CellZ)
				{
					for (std::uint32_t CellX = CellX0; CellX < CellXEnd; ++CellX)
					{
						if (TestedCells >= KMaxHeightfieldRayCells)
						{
							return bHitFound;
						}
						++TestedCells;

						const float CellMinX = Field.Origin.X
							+ (static_cast<float>(CellX) * Field.CellSizeX);
						const float CellMaxX = CellMinX + Field.CellSizeX;
						const float CellMinZ = Field.Origin.Z
							+ (static_cast<float>(CellZ) * Field.CellSizeZ);
						const float CellMaxZ = CellMinZ + Field.CellSizeZ;

						float CellNear = TileEnter;
						float CellFar  = (TileExit < Far) ? TileExit : Far;
						if (!ClipRayToSlab(Origin.X, Direction.X, CellMinX, CellMaxX, MaxDistance,
								CellNear, CellFar))
						{
							continue;
						}
						if (!ClipRayToSlab(Origin.Z, Direction.Z, CellMinZ, CellMaxZ, MaxDistance,
								CellNear, CellFar))
						{
							continue;
						}
						if (!(CellFar >= CellNear))
						{
							continue;
						}

						const FHeightfieldQuad Quad = HeightfieldQuadAt(Field, CellX, CellZ);
						const float QuadY0 = Origin.Y + (Direction.Y * CellNear);
						const float QuadY1 = Origin.Y + (Direction.Y * CellFar);
						if (((std::max)(QuadY0, QuadY1) + KSkin) < Quad.MinY())
						{
							continue;
						}
						if (((std::min)(QuadY0, QuadY1) - KSkin) > Quad.MaxY())
						{
							continue;
						}

						const FVec3 Corners[4] = { Quad.P00, Quad.P10, Quad.P11, Quad.P01 };
						const int   Triangles[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
						for (int Triangle = 0; Triangle < 2; ++Triangle)
						{
							float Distance = 0.0f;
							FVec3 Normal{};
							if (!RayHitsTriangle(Origin, Direction, Corners[Triangles[Triangle][0]],
									Corners[Triangles[Triangle][1]], Corners[Triangles[Triangle][2]],
									Distance, Normal))
							{
								continue;
							}
							if (!(Distance <= MaxDistance))
							{
								continue;
							}
							if (bHitFound && !(Distance < Best))
							{
								continue; // strict improvement only: a tie keeps the surface found first
							}
							bHitFound   = true;
							Best        = Distance;
							OutDistance = Distance;
							OutNormal   = Normal;
						}
					}
				}
			}
		}

		if (!std::isfinite(NextX) && !std::isfinite(NextZ))
		{
			break; // a vertical probe only ever touches the tile it stands in
		}
		if (NextX <= NextZ)
		{
			Travelled = NextX;
			NextX += DeltaX;
			TileX += StepX;
		}
		else
		{
			Travelled = NextZ;
			NextZ += DeltaZ;
			TileZ += StepZ;
		}
		if (TileX < 0 || TileZ < 0 || static_cast<std::uint32_t>(TileX) >= Field.TileCountX
			|| static_cast<std::uint32_t>(TileZ) >= Field.TileCountZ)
		{
			break;
		}
		if (bHitFound && (Travelled > Best))
		{
			break; // every later tile is farther than the best hit already found
		}
	}

	return bHitFound;
}

/// @brief Visits every lattice cell whose quad can matter for one XZ box and one Y slab.
///
/// The two-level prune is the whole acceleration story: a TILE whose height range misses the Y slab is
/// skipped with two comparisons, and a surviving tile is refined cell by cell so the caller only pays for
/// the cells it actually needs (a footprint of radius 0.38 m at 1 m cells touches four).
template <typename TVisitor>
void ForEachHeightfieldCell(const FStaticHeightfield& Field, float MinX, float MinZ, float MaxX,
	float MaxZ, float SlabMinY, float SlabMaxY, int MaxCells, TVisitor&& Visit) noexcept
{
	const std::uint32_t CellCountX = Field.CellCountX();
	const std::uint32_t CellCountZ = Field.CellCountZ();
	if (!Field.bUsed || CellCountX == 0u || CellCountZ == 0u || Field.TileCountX == 0u
		|| Field.TileCountZ == 0u)
	{
		return;
	}

	const float FieldMinX = Field.Origin.X;
	const float FieldMaxX = Field.Origin.X + (static_cast<float>(CellCountX) * Field.CellSizeX);
	const float FieldMinZ = Field.Origin.Z;
	const float FieldMaxZ = Field.Origin.Z + (static_cast<float>(CellCountZ) * Field.CellSizeZ);

	const float ClampedMinX = (MinX > FieldMinX) ? MinX : FieldMinX;
	const float ClampedMaxX = (MaxX < FieldMaxX) ? MaxX : FieldMaxX;
	const float ClampedMinZ = (MinZ > FieldMinZ) ? MinZ : FieldMinZ;
	const float ClampedMaxZ = (MaxZ < FieldMaxZ) ? MaxZ : FieldMaxZ;
	if (!(ClampedMinX <= ClampedMaxX) || !(ClampedMinZ <= ClampedMaxZ))
	{
		return;
	}

	const auto CellOnAxis = [](float Coordinate, float FieldMin, float CellSize,
		std::uint32_t CellCount) -> std::uint32_t
	{
		const float Raw = (Coordinate - FieldMin) / CellSize;
		const float Floored = std::floor(Raw);
		if (!(Floored > 0.0f))
		{
			return 0u;
		}
		const float LastIndex = static_cast<float>(CellCount - 1u);
		if (Floored > LastIndex)
		{
			return CellCount - 1u;
		}
		return static_cast<std::uint32_t>(Floored);
	};

	const std::uint32_t CellX0 = CellOnAxis(ClampedMinX, FieldMinX, Field.CellSizeX, CellCountX);
	const std::uint32_t CellX1 = CellOnAxis(ClampedMaxX, FieldMinX, Field.CellSizeX, CellCountX);
	const std::uint32_t CellZ0 = CellOnAxis(ClampedMinZ, FieldMinZ, Field.CellSizeZ, CellCountZ);
	const std::uint32_t CellZ1 = CellOnAxis(ClampedMaxZ, FieldMinZ, Field.CellSizeZ, CellCountZ);

	const std::uint32_t TileSize = (Field.TileSize == 0u) ? KHeightfieldTileSamples : Field.TileSize;
	const std::uint32_t TileX0 = CellX0 / TileSize;
	const std::uint32_t TileX1 = CellX1 / TileSize;
	const std::uint32_t TileZ0 = CellZ0 / TileSize;
	const std::uint32_t TileZ1 = CellZ1 / TileSize;

	int Tested = 0;
	for (std::uint32_t TileZ = TileZ0; TileZ <= TileZ1; ++TileZ)
	{
		for (std::uint32_t TileX = TileX0; TileX <= TileX1; ++TileX)
		{
			const std::size_t TileIndex = (static_cast<std::size_t>(TileZ) * Field.TileCountX) + TileX;
			if (TileIndex >= Field.TileMinHeights.size()
				|| TileIndex >= Field.TileMaxHeights.size())
			{
				continue;
			}
			if (Field.TileMaxHeights[TileIndex] < SlabMinY
				|| Field.TileMinHeights[TileIndex] > SlabMaxY)
			{
				continue; // the whole tile sits above / below the slab: not one cell can touch it
			}

			const std::uint32_t ZBegin = (std::max)(TileZ * TileSize, CellZ0);
			const std::uint32_t ZEnd   = (std::min)(TileZ * TileSize + TileSize, CellZ1 + 1u);
			const std::uint32_t XBegin = (std::max)(TileX * TileSize, CellX0);
			const std::uint32_t XEnd   = (std::min)(TileX * TileSize + TileSize, CellX1 + 1u);

			for (std::uint32_t CellZ = ZBegin; CellZ < ZEnd; ++CellZ)
			{
				for (std::uint32_t CellX = XBegin; CellX < XEnd; ++CellX)
				{
					if (Tested >= MaxCells)
					{
						return;
					}
					++Tested;

					const FHeightfieldQuad Quad = HeightfieldQuadAt(Field, CellX, CellZ);
					if (Quad.MaxY() < SlabMinY || Quad.MinY() > SlabMaxY)
					{
						continue;
					}
					Visit(CellX, CellZ, Quad);
				}
			}
		}
	}
}

/// @brief Closest contact between a vertical capsule segment and one axis-aligned box.
[[nodiscard]] bool ComputeCapsuleBoxContact(const FPhysicsBoxDesc& Box, const FVec3& SegmentA,
	const FVec3& SegmentB, float Radius, FCapsuleContact& OutContact) noexcept
{
	const float BoxX = std::clamp(SegmentA.X, Box.Min.X, Box.Max.X);
	const float BoxZ = std::clamp(SegmentA.Z, Box.Min.Z, Box.Max.Z);

	float SegmentY = 0.0f;
	float BoxY     = 0.0f;
	if (SegmentA.Y > Box.Max.Y)
	{
		SegmentY = SegmentA.Y;
		BoxY     = Box.Max.Y;
	}
	else if (SegmentB.Y < Box.Min.Y)
	{
		SegmentY = SegmentB.Y;
		BoxY     = Box.Min.Y;
	}
	else
	{
		SegmentY = std::clamp(SegmentA.Y, Box.Min.Y, SegmentB.Y);
		BoxY     = SegmentY;
	}

	const FVec3  SegmentPoint{ SegmentA.X, SegmentY, SegmentA.Z };
	const FVec3  BoxPoint{ BoxX, BoxY, BoxZ };
	const FVec3  Delta      = SegmentPoint - BoxPoint;
	const float  Distance   = Delta.Length();

	if (Distance > Radius)
	{
		return false;
	}

	if (Distance > KGeometryEpsilon)
	{
		OutContact.Normal      = Delta / Distance;
		OutContact.Penetration = Radius - Distance;
	}
	else
	{
		// The capsule axis stands inside the box footprint: escape along the cheapest XZ face.
		const float PushPlusX  = Box.Max.X + Radius - SegmentA.X;
		const float PushMinusX = SegmentA.X - (Box.Min.X - Radius);
		const float PushPlusZ  = Box.Max.Z + Radius - SegmentA.Z;
		const float PushMinusZ = SegmentA.Z - (Box.Min.Z - Radius);

		float BestAmount = PushPlusX;
		FVec3 BestNormal{ 1.0f, 0.0f, 0.0f };
		if (PushMinusX < BestAmount)
		{
			BestAmount = PushMinusX;
			BestNormal = FVec3{ -1.0f, 0.0f, 0.0f };
		}
		if (PushPlusZ < BestAmount)
		{
			BestAmount = PushPlusZ;
			BestNormal = FVec3{ 0.0f, 0.0f, 1.0f };
		}
		if (PushMinusZ < BestAmount)
		{
			BestAmount = PushMinusZ;
			BestNormal = FVec3{ 0.0f, 0.0f, -1.0f };
		}

		OutContact.Normal      = BestNormal;
		OutContact.Penetration = BestAmount;
	}

	OutContact.Distance    = Distance;
	OutContact.SurfaceType = Box.SurfaceType;
	OutContact.UserTag     = Box.UserTag;
	return true;
}

/// @brief Derives one caller config into the step context, WITHOUT touching a single value.
///
/// A5: this used to be a sanitizer -- `Sanitize(Value, Fallback, Min, Max)` replaced every non-finite field
/// with a hard-coded character preset (`0.38` / `0.90` / `-19.6` / `0.45` / `7.5` / `6.5` / `1.6`) and
/// silently clamped every finite one. That made the `.cpp` a SECOND source of truth for the defaults in
/// `IPhysics.h`, and it hid caller bugs behind a character that always walked at 6.5 m/s. The config is now
/// validated ONCE, at the API door, by `Maho::ValidateCharacterMovementConfig`, and everything below this
/// line consumes the author's numbers verbatim.
[[nodiscard]] FCharacterStepContext MakeCharacterStepContext(const FCharacterMovementConfig& Config,
	std::uint32_t LayerMask) noexcept
{
	FCharacterStepContext Context;
	Context.LayerMask = LayerMask;
	Context.Config    = Config;

	Context.Radius           = Config.CapsuleRadius;
	Context.HalfHeight       = Config.CapsuleHalfHeight;
	Context.WalkCos          = Config.MaxWalkableSlopeCos;
	Context.ContactTolerance = Config.SkinWidth;
	Context.SnapDistance     = Config.GroundSnapDistance;
	return Context;
}

// ── Wave 1B: value helpers (rotation, material folding, convex-shape construction, triangle walks) ──

/// @brief The world-space vector rotated by the INVERSE of `Rotation` (a unit quaternion).
[[nodiscard]] FVec3 RotateInverse(const FQuat& Rotation, const FVec3& Value) noexcept
{
	const FVec3 Axis = FVec3{ -Rotation.X, -Rotation.Y, -Rotation.Z };
	const FVec3 T    = Axis.Cross(Value) * 2.0f;
	return Value + (T * Rotation.W) + Axis.Cross(T);
}

/// @brief `Rot * diag(InvInertiaDiagonal) * Rot^T * Value`: the WORLD-space inverse inertia.
///
/// A body stores its inertia as a diagonal in its own local frame (what every primitive has), so the
/// transform into world space happens here and nowhere else -- rotating the tensor once per solver
/// iteration would be both slower and less precise.
[[nodiscard]] FVec3 ApplyInvInertia(const FQuat& Rotation, const FVec3& InvInertiaDiagonal,
	const FVec3& Value) noexcept
{
	const FVec3 Local = RotateInverse(Rotation, Value);
	return Rotation.RotateVector(FVec3{ Local.X * InvInertiaDiagonal.X,
		Local.Y * InvInertiaDiagonal.Y, Local.Z * InvInertiaDiagonal.Z });
}

/// @brief Folds two material scalars through one combine rule (the ONLY place the rule lives).
[[nodiscard]] float CombineScalar(EPhysicsCombineType CombineType, float Left, float Right) noexcept
{
	switch (CombineType)
	{
	case EPhysicsCombineType::Min:
		return (std::min)(Left, Right);
	case EPhysicsCombineType::Max:
		return (std::max)(Left, Right);
	case EPhysicsCombineType::Multiply:
		return Left * Right;
	case EPhysicsCombineType::Average:
	default:
		return 0.5f * (Left + Right);
	}
}

/// @brief The quaternion that rotates local `+Y` onto `Direction` (a capsule's axis).
[[nodiscard]] FQuat RotationFromUp(const FVec3& Direction) noexcept
{
	const FVec3 Unit = Direction.Normalized();
	if (Unit.LengthSq() <= KGeometryEpsilon)
	{
		return FQuat{};
	}
	const float Dot = std::clamp(Unit.Y, -1.0f, 1.0f);
	if (Dot > 0.999999f)
	{
		return FQuat{};
	}
	if (Dot < -0.999999f)
	{
		return FQuat::FromAxisAngle(FVec3{ 1.0f, 0.0f, 0.0f }, Maho::KPi);
	}
	const FVec3 Axis = FVec3{ 0.0f, 1.0f, 0.0f }.Cross(Unit);
	return FQuat::FromAxisAngle(Axis, std::acos(Dot));
}

/// @brief The world centre of one static box (the position its convex shape is placed at).
[[nodiscard]] FVec3 BoxCentre(const FPhysicsBoxDesc& Desc) noexcept
{
	return (Desc.Min + Desc.Max) * 0.5f;
}

/// @brief The half extents of one static box (already normalized by `AddStaticBox`).
[[nodiscard]] FVec3 BoxHalfExtents(const FPhysicsBoxDesc& Desc) noexcept
{
	return (Desc.Max - Desc.Min) * 0.5f;
}

/// @brief Packs one generational handle into the `(index << 32) | generation` membership key.
///
/// Index-major on purpose: sorting the keys sorts by entity index (the deterministic order trigger
/// events are emitted in), and the generation survives so an EXIT can still name a since-removed body.
[[nodiscard]] std::uint64_t MakeMembershipKey(std::uint32_t Index, std::uint32_t Generation) noexcept
{
	return (static_cast<std::uint64_t>(Index) << 32) | static_cast<std::uint64_t>(Generation);
}

/// @brief Visits every mesh triangle whose BVH leaf overlaps one world AABB (deterministic order).
///
/// The traversal is a fixed LIFO stack (the same shape `RayHitsMesh` uses), so the triangle order -- and
/// therefore which triangle wins a tie -- is a property of the build, never of the moment of the call.
template <typename TVisitor>
void ForEachMeshTriangleInRange(const FStaticTriangleMesh& Mesh, const FVec3& Min, const FVec3& Max,
	TVisitor&& Visit)
{
	if (Mesh.Nodes.empty())
	{
		return;
	}

	std::int32_t Stack[KMeshBvhStackSize];
	int          StackCount = 0;
	Stack[StackCount++]     = 0;
	std::size_t  Visited    = 0;

	while (StackCount > 0 && Visited < KMaxMeshContactTriangles)
	{
		const std::int32_t      NodeIndex = Stack[--StackCount];
		const FTriangleBvhNode& Node      = Mesh.Nodes[static_cast<std::size_t>(NodeIndex)];
		if (Node.Max.X < Min.X || Node.Min.X > Max.X || Node.Max.Y < Min.Y || Node.Min.Y > Max.Y
			|| Node.Max.Z < Min.Z || Node.Min.Z > Max.Z)
		{
			continue;
		}
		if (Node.Count > 0)
		{
			for (std::int32_t Offset = 0; Offset < Node.Count; ++Offset)
			{
				const std::uint32_t Triangle = static_cast<std::uint32_t>(Node.Left + Offset);
				Visit(MeshTriangleVertex(Mesh, Triangle, 0), MeshTriangleVertex(Mesh, Triangle, 1),
					MeshTriangleVertex(Mesh, Triangle, 2));
				++Visited;
				if (Visited >= KMaxMeshContactTriangles)
				{
					return;
				}
			}
			continue;
		}
		if ((StackCount + 2) <= KMeshBvhStackSize)
		{
			Stack[StackCount++] = Node.Left;
			Stack[StackCount++] = Node.Right;
		}
	}
}

/// @brief Visits the two triangles of every height-field cell overlapping one world XZ rectangle.
///
/// The split matches the documented one exactly -- `{P00, P10, P11}` and `{P00, P11, P01}` -- because a
/// rigid body resting on terrain must see the SAME surface a raycast and the character controller see.
template <typename TVisitor>
void ForEachHeightfieldTriangleInRange(const FStaticHeightfield& Field, float MinX, float MinZ,
	float MaxX, float MaxZ, TVisitor&& Visit)
{
	const std::uint32_t CellCountX = Field.CellCountX();
	const std::uint32_t CellCountZ = Field.CellCountZ();
	if (CellCountX == 0u || CellCountZ == 0u)
	{
		return;
	}

	const float LocalMinX = (MinX - Field.Origin.X) / Field.CellSizeX;
	const float LocalMaxX = (MaxX - Field.Origin.X) / Field.CellSizeX;
	const float LocalMinZ = (MinZ - Field.Origin.Z) / Field.CellSizeZ;
	const float LocalMaxZ = (MaxZ - Field.Origin.Z) / Field.CellSizeZ;

	if (LocalMaxX < 0.0f || LocalMaxZ < 0.0f
		|| LocalMinX > static_cast<float>(CellCountX) || LocalMinZ > static_cast<float>(CellCountZ))
	{
		return;
	}

	const auto ClampCellX = [CellCountX](float Value) -> std::uint32_t
	{
		if (!(Value > 0.0f))
		{
			return 0u;
		}
		const float Limit = static_cast<float>(CellCountX - 1u);
		return static_cast<std::uint32_t>(std::floor((std::min)(Value, Limit)));
	};
	const auto ClampCellZ = [CellCountZ](float Value) -> std::uint32_t
	{
		if (!(Value > 0.0f))
		{
			return 0u;
		}
		const float Limit = static_cast<float>(CellCountZ - 1u);
		return static_cast<std::uint32_t>(std::floor((std::min)(Value, Limit)));
	};

	const std::uint32_t FirstCellX = ClampCellX(LocalMinX);
	const std::uint32_t LastCellX  = ClampCellX(LocalMaxX);
	const std::uint32_t FirstCellZ = ClampCellZ(LocalMinZ);
	const std::uint32_t LastCellZ  = ClampCellZ(LocalMaxZ);

	int Visited = 0;
	for (std::uint32_t CellX = FirstCellX; CellX <= LastCellX; ++CellX)
	{
		for (std::uint32_t CellZ = FirstCellZ; CellZ <= LastCellZ; ++CellZ)
		{
			const FHeightfieldQuad Quad = HeightfieldQuadAt(Field, CellX, CellZ);
			Visit(Quad.P00, Quad.P10, Quad.P11);
			Visit(Quad.P00, Quad.P11, Quad.P01);
			Visited += 2;
			if (Visited >= (KMaxHeightfieldContactCells * 2))
			{
				return;
			}
		}
	}
}

/// @brief One world-space proximity answer: the closest thing a convex shape can touch.
struct FWorldProximity
{
	bool                       bHit        = false;
	float                      Distance    = 0.0f;
	FVec3                      Normal{ 0.0f, 1.0f, 0.0f };
	FVec3                      PointOnShape{};
	FVec3                      PointOnWorld{};
	ESurfaceType               SurfaceType = ESurfaceType::Concrete;
	std::uint32_t              UserTag     = 0;
	ECollisionChannelType      ChannelType = ECollisionChannelType::WorldStatic;
	EPhysicsOverlapEntityType  EntityType  = EPhysicsOverlapEntityType::StaticBox;
	FPhysicsBoxHandle          Box{};
	FPhysicsMeshHandle         Mesh{};
	FPhysicsHeightfieldHandle  Heightfield{};
	FPhysicsRigidBodyHandle    Body{};
};

/// @brief The anonymous `Physics` module: `IModule` + `IPhysicsService`.
class FPhysicsModule final
	: public Maho::IModule
	, public Maho::IPhysicsService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IPhysicsService ───────────────────────────────────────────────────────────────────────
	FPhysicsBoxHandle AddStaticBox(const FPhysicsBoxDesc& Desc) override;
	bool              RemoveStaticBox(FPhysicsBoxHandle Handle) override;
	void              Clear() override;
	[[nodiscard]] std::size_t GetBoxCount() const noexcept override;

	bool Raycast(const FVec3& Origin, const FVec3& Direction, float MaxDistance, FRaycastHit& OutHit,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const override;

	bool LineOfSight(const FVec3& From, const FVec3& To,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const override;

	FCapsuleMoveResult MoveCapsule(const FVec3& Position, const FVec3& Velocity, float Radius,
		float Height, float Dt, float StepHeight = 0.35f,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const override;

	// ── Wave B: static triangle meshes ────────────────────────────────────────────────────────
	FPhysicsMeshHandle AddStaticTriangleMesh(const FPhysicsTriangleMeshDesc& Desc) override;
	bool               RemoveStaticTriangleMesh(FPhysicsMeshHandle Handle) override;
	[[nodiscard]] std::size_t GetTriangleMeshCount() const noexcept override;
	[[nodiscard]] std::size_t GetTotalTriangleCount() const noexcept override;

	// ── Wave B: character controller ──────────────────────────────────────────────────────────
	FCharacterMovementState StepCharacterMovement(const FCharacterMovementState& CurrentState,
		const FCharacterMoveInput& Input, const FCharacterMovementConfig& Config) const override;

	// ── A5: the validated door + its refusal counter (APPENDED, see `IPhysics.h`) ─────────────
	Maho::FCharacterStepOutcome StepCharacterMovementValidated(
		const FCharacterMovementState& CurrentState, const FCharacterMoveInput& Input,
		const FCharacterMovementConfig& Config, FCharacterMovementState& OutState) const override;
	[[nodiscard]] std::uint64_t GetRejectedCharacterConfigCount() const noexcept override;
	[[nodiscard]] std::uint64_t GetRejectedRigidBodyDescCount() const noexcept override;

	// ── Wave 1A: static height fields (terrain collision) ────────────────────────────────────
	FPhysicsHeightfieldHandle AddStaticHeightfield(const FPhysicsHeightfieldDesc& Desc) override;
	bool                      RemoveStaticHeightfield(FPhysicsHeightfieldHandle Handle) override;
	bool                      UpdateStaticHeightfieldRegion(FPhysicsHeightfieldHandle Handle,
		std::uint32_t MinX, std::uint32_t MinZ, std::uint32_t Width, std::uint32_t Height,
		std::span<const float> SubHeights) override;
	bool                      SampleHeightfield(FPhysicsHeightfieldHandle Handle, float WorldX,
		float WorldZ, float& OutHeight, FVec3& OutNormal) const override;
	[[nodiscard]] std::size_t GetHeightfieldCount() const noexcept override;

	// ── Wave 1B: collision channels ───────────────────────────────────────────────────────────
	void SetCollisionResponse(ECollisionChannelType ChannelA, ECollisionChannelType ChannelB,
		ECollisionResponseType ResponseType) override;
	[[nodiscard]] ECollisionResponseType GetCollisionResponse(ECollisionChannelType ChannelA,
		ECollisionChannelType ChannelB) const noexcept override;
	void ResetCollisionResponseMatrix() override;
	[[nodiscard]] FCollisionResponseMatrix GetCollisionResponseMatrix() const noexcept override;

	// ── Wave 1B: overlap queries ──────────────────────────────────────────────────────────────
	[[nodiscard]] std::size_t OverlapSphere(const FVec3& Center, float Radius,
		std::span<FPhysicsOverlapHit> OutHits, ECollisionChannelType Channel,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const override;
	[[nodiscard]] std::size_t OverlapBox(const FVec3& Center, const FVec3& HalfExtents,
		const FQuat& Rotation, std::span<FPhysicsOverlapHit> OutHits, ECollisionChannelType Channel,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const override;
	[[nodiscard]] std::size_t OverlapCapsule(const FVec3& SegmentA, const FVec3& SegmentB,
		float Radius, std::span<FPhysicsOverlapHit> OutHits, ECollisionChannelType Channel,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const override;

	// ── Wave 1B: trigger volumes ──────────────────────────────────────────────────────────────
	FPhysicsTriggerHandle AddTriggerVolume(const FTriggerVolumeDesc& Desc) override;
	bool                  RemoveTriggerVolume(FPhysicsTriggerHandle Handle) override;
	[[nodiscard]] std::size_t GetTriggerVolumeCount() const noexcept override;
	std::size_t           QueryTriggerEvents(std::span<FPhysicsTriggerEvent> OutEvents) override;

	// ── Wave 1B: physics materials ────────────────────────────────────────────────────────────
	FPhysicsMaterialHandle RegisterPhysicsMaterial(const FPhysicsMaterialDesc& Desc) override;
	bool                   UnregisterPhysicsMaterial(FPhysicsMaterialHandle Handle) override;
	[[nodiscard]] bool     GetPhysicsMaterial(FPhysicsMaterialHandle Handle,
		FPhysicsMaterialDesc& OutDesc) const noexcept override;
	[[nodiscard]] FPhysicsMaterialDesc GetPhysicsMaterialOrDefault(
		FPhysicsMaterialHandle Handle) const noexcept override;
	[[nodiscard]] std::size_t GetPhysicsMaterialCount() const noexcept override;

	// ── Wave 1B: convex narrow phase ──────────────────────────────────────────────────────────
	[[nodiscard]] bool ComputeShapeContact(const FPhysicsShapeDesc& ShapeA, const FVec3& PositionA,
		const FQuat& RotationA, const FPhysicsShapeDesc& ShapeB, const FVec3& PositionB,
		const FQuat& RotationB, FContactManifold& OutManifold) const override;
	[[nodiscard]] bool ComputeShapeDistance(const FPhysicsShapeDesc& ShapeA, const FVec3& PositionA,
		const FQuat& RotationA, const FPhysicsShapeDesc& ShapeB, const FVec3& PositionB,
		const FQuat& RotationB, float& OutDistance, FVec3& OutWitnessA, FVec3& OutWitnessB,
		FVec3& OutNormal) const override;

	// ── Wave 1B: TOI swept collision ──────────────────────────────────────────────────────────
	[[nodiscard]] bool SweepShape(const FPhysicsShapeDesc& Shape, const FVec3& StartPos,
		const FQuat& StartRot, const FVec3& EndPos, ECollisionChannelType Channel,
		FPhysicsSweepHit& OutHit, std::uint32_t LayerMask = 0xFFFFFFFFu) const override;

	// ── Wave 1B: deterministic rigid-body dynamics ────────────────────────────────────────────
	FPhysicsRigidBodyHandle AddRigidBody(const FRigidBodyDesc& Desc) override;
	bool                    RemoveRigidBody(FPhysicsRigidBodyHandle Handle) override;
	bool                    SetRigidBodyVelocity(FPhysicsRigidBodyHandle Handle,
		const FVec3& LinearVelocity, const FVec3& AngularVelocity) override;
	bool                    ApplyRigidBodyImpulse(FPhysicsRigidBodyHandle Handle,
		const FVec3& Impulse, const FVec3& AtWorldPoint) override;
	[[nodiscard]] bool      GetRigidBodyState(FPhysicsRigidBodyHandle Handle,
		FRigidBodyState& OutState) const noexcept override;
	void                    StepRigidBodies(float Dt, std::uint32_t SubSteps) override;
	[[nodiscard]] std::size_t GetRigidBodyCount() const noexcept override;

private:
	// ── grid bookkeeping (exclusive lock held) ────────────────────────────────────────────────
	void InsertIntoGrid(std::uint32_t SlotIndex, const FPhysicsBoxDesc& Desc);
	void RemoveFromGrid(std::uint32_t SlotIndex, const FPhysicsBoxDesc& Desc);
	void InsertMeshIntoGrid(std::uint32_t SlotIndex, const FStaticTriangleMesh& Mesh);
	void RemoveMeshFromGrid(std::uint32_t SlotIndex, const FStaticTriangleMesh& Mesh);

	// ── candidate walks (shared lock held) ────────────────────────────────────────────────────
	template <typename TVisitor>
	void ForEachBoxInRange(float MinX, float MinZ, float MaxX, float MaxZ, TVisitor&& Visit) const;

	template <typename TVisitor>
	void ForEachBoxAlongRay(const FVec3& Origin, const FVec3& Direction, float MaxDistance,
		TVisitor&& Visit) const;

	template <typename TVisitor>
	void ForEachMeshInRange(float MinX, float MinZ, float MaxX, float MaxZ, TVisitor&& Visit) const;

	template <typename TVisitor>
	void ForEachMeshAlongRay(const FVec3& Origin, const FVec3& Direction, float MaxDistance,
		const float& StopDistance, TVisitor&& Visit) const;

	// ── query helpers (shared lock held, never re-acquire it) ─────────────────────────────────
	[[nodiscard]] bool RaycastUnlocked(const FVec3& Origin, const FVec3& UnitDirection,
		float MaxDistance, FRaycastHit& OutHit, std::uint32_t LayerMask) const;

	[[nodiscard]] bool RaycastMeshesUnlocked(const FVec3& Origin, const FVec3& UnitDirection,
		float MaxDistance, std::uint32_t LayerMask, FRaycastHit& OutHit) const;

	[[nodiscard]] bool OverlapsCylinder(const FVec3& Feet, float Radius, float Height,
		std::uint32_t LayerMask) const;

	[[nodiscard]] bool FindGround(const FVec3& Feet, float Radius, float MaxDrop,
		std::uint32_t LayerMask, float& OutGroundY, ESurfaceType& OutSurface) const;

	[[nodiscard]] bool FindBestPushOut(const FVec3& Feet, float Radius, float Height,
		std::uint32_t LayerMask, FVec3& OutPush) const;

	[[nodiscard]] static bool ComputePushOut(const FPhysicsBoxDesc& Box, const FVec3& Feet,
		float Radius, float Height, FVec3& OutPush);

	// ── Wave B: capsule narrow phase (the shared lock must already be held) ───────────────────
	void AccumulateMeshContact(const FStaticTriangleMesh& Mesh, const FCharacterStepContext& Context,
		const FVec3& SegmentA, const FVec3& SegmentB, const FVec3& HintDirection,
		bool bRequireWalkable, FCapsuleContact& InOutContact) const;

	[[nodiscard]] bool FindDeepestCapsuleContact(const FCharacterStepContext& Context,
		const FVec3& Feet, const FVec3& HintDirection, FCapsuleContact& OutContact,
		bool bRequireWalkable = false) const;

	// ── Wave B: character locomotion phases (the shared lock must already be held) ────────────
	void MoveWithSlide(const FCharacterStepContext& Context, FVec3& Feet, const FVec3& Delta,
		bool bAllowStepUp, bool& bOutHitWall, bool& bOutStepped) const;

	[[nodiscard]] bool TryStepUp(const FCharacterStepContext& Context, const FVec3& Feet,
		const FVec3& Delta, FVec3& OutFeet) const;

	void ResolveHorizontalPenetration(const FCharacterStepContext& Context, FVec3& Feet,
		bool& bOutHitWall) const;

	[[nodiscard]] bool SnapToGround(const FCharacterStepContext& Context, FVec3& Feet,
		FCapsuleContact& OutContact) const;

	void StepCharacterSubStep(const FCharacterStepContext& Context, FCharacterMovementState& State,
		const FVec3& WishVelocity, float SubDt) const;

	[[nodiscard]] const FPhysicsBoxSlot& SlotAt(std::uint32_t SlotIndex) const noexcept
	{
		return Boxes[static_cast<std::size_t>(SlotIndex - 1u)];
	}

	[[nodiscard]] const FStaticTriangleMesh& MeshAt(std::uint32_t SlotIndex) const noexcept
	{
		return Meshes[static_cast<std::size_t>(SlotIndex - 1u)];
	}

	// ── Wave 1A: height-field queries (the shared lock must already be held) ──────────────────
	[[nodiscard]] const FStaticHeightfield& HeightfieldAt(std::uint32_t SlotIndex) const noexcept
	{
		return Heightfields[static_cast<std::size_t>(SlotIndex - 1u)];
	}

	/// @brief Closest height-field hit of one ray (the same distance scale as boxes / meshes).
	[[nodiscard]] bool RaycastHeightfieldsUnlocked(const FVec3& Origin, const FVec3& UnitDirection,
		float MaxDistance, std::uint32_t LayerMask, FRaycastHit& OutHit) const;

	/// @brief The highest height-field surface under a circular footprint, ignoring any Y window.
	[[nodiscard]] bool HeightfieldSurfaceInFootprint(const FVec3& Feet, float Radius,
		std::uint32_t LayerMask, float& OutTop, ESurfaceType& OutSurface) const;

	/// @brief The deepest height-field contact of one capsule segment (the Wave B narrow phase).
	void AccumulateHeightfieldContact(const FStaticHeightfield& Field,
		const FCharacterStepContext& Context, const FVec3& SegmentA, const FVec3& SegmentB,
		const FVec3& HintDirection, bool bRequireWalkable, FCapsuleContact& InOutContact) const;

	/// @brief The upward minimum-translation push that lifts a buried capsule onto the terrain surface.
	[[nodiscard]] bool FindHeightfieldPushOut(const FVec3& Feet, float Radius,
		std::uint32_t LayerMask, FVec3& OutPush) const;

	/// @brief The unchanged character solver, run ONLY on a config `ValidateCharacterMovementConfig`
	///        accepted (A5). Both public doors (`StepCharacterMovement` and
	///        `StepCharacterMovementValidated`) funnel through it, so there is exactly one movement
	///        implementation.
	FCharacterMovementState StepCharacterMovementCore(const FCharacterMovementState& CurrentState,
		const FCharacterMoveInput& Input, const FCharacterMovementConfig& Config) const;

	// ── Wave 1B: channels & handles (the shared OR the exclusive lock must already be held) ───
	[[nodiscard]] ECollisionResponseType ResponseUnlocked(ECollisionChannelType ChannelA,
		ECollisionChannelType ChannelB) const noexcept;

	/// @brief Whether a query on `QueryChannel` may see an object, honouring the matrix AND the mask.
	[[nodiscard]] bool ChannelAllowsUnlocked(ECollisionChannelType QueryChannel,
		ECollisionChannelType ObjectChannel, std::uint32_t ObjectMask,
		std::uint32_t QueryMask) const noexcept;

	[[nodiscard]] const FMaterialSlot* MaterialAtUnlocked(FPhysicsMaterialHandle Handle) const noexcept;
	[[nodiscard]] FPhysicsMaterialDesc ResolveMaterialUnlocked(
		FPhysicsMaterialHandle Handle) const noexcept;
	[[nodiscard]] const FRigidBodySlot* BodyAtUnlocked(FPhysicsRigidBodyHandle Handle) const noexcept;
	[[nodiscard]] FRigidBodySlot* MutableBodyAtUnlocked(FPhysicsRigidBodyHandle Handle) noexcept;
	[[nodiscard]] const FTriggerSlot* TriggerAtUnlocked(FPhysicsTriggerHandle Handle) const noexcept;

	// ── Wave 1B: world proximity / contact generation (lock held) ─────────────────────────────
	/// @brief The closest BLOCKING surface (or body) to one convex shape at one transform.
	///
	/// `SearchMargin` grows the broadphase box: a sweep must be able to SEE a surface it has not reached
	/// yet, so the caller passes the distance the shape can still travel. Without it a flat floor would be
	/// invisible to a sweep five metres above it, because the two AABBs never overlap.
	[[nodiscard]] FWorldProximity ComputeWorldProximityUnlocked(
		const PhysicsNarrowPhase::FConvexShape& Shape, const FVec3& Position, const FQuat& Rotation,
		ECollisionChannelType Channel, std::uint32_t LayerMask, bool bIncludeBodies,
		std::uint32_t IgnoreBodyIndex, float SearchMargin) const;

	void CollectStaticContactManifoldsUnlocked(std::uint32_t BodyIndex,
		std::vector<FContactConstraint>& Out);

	void CollectBodyContactManifoldsUnlocked(std::uint32_t BodyAIndex, std::uint32_t BodyBIndex,
		std::vector<FContactConstraint>& Out);

	void SolveContactConstraintsUnlocked(std::vector<FContactConstraint>& Constraints, float Dt);

	void WakeRigidBodyUnlocked(std::uint32_t BodyIndex);

	/// @brief Swept-CCD clamp for one body: returns `true` when the move had to be shortened.
	[[nodiscard]] bool SweepClampRigidBodyUnlocked(std::uint32_t BodyIndex, const FVec3& Delta);

	/// @brief The overlap collector shared by `OverlapSphere` / `OverlapBox` / `OverlapCapsule`.
	[[nodiscard]] std::size_t CollectOverlapsUnlocked(const PhysicsNarrowPhase::FConvexShape& QueryShape,
		const FVec3& QueryPosition, const FQuat& QueryRotation, ECollisionChannelType Channel,
		std::uint32_t LayerMask, std::vector<FPhysicsOverlapHit>& Out) const;

	mutable std::shared_mutex Mutex;
	std::vector<FPhysicsBoxSlot> Boxes;
	std::vector<std::uint32_t>   FreeSlots;
	std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> Grid;
	std::size_t                  LiveBoxCount = 0;

	/// @brief How many character moves this module REFUSED for a hostile config (A5 diag counter).
	///
	/// Atomic because the character step is one of the `const` / thread-safe query slots: any number of
	/// threads may call it at once, and the counter must lose no increment (the same reason the trace /
	/// diag buffers elsewhere are atomic). `mutable` because every door that increments it is `const`.
	mutable std::atomic<std::uint64_t> RejectedCharacterConfigCount{ 0u };

	/// @brief How many rigid-body creations this module REFUSED for a hostile `FRigidBodyDesc`.
	///
	/// Same doctrine and same reason as `RejectedCharacterConfigCount`: a refused descriptor is COUNTED (and
	/// logged on the same throttle) so "the body I asked for does not exist" is distinguishable from "the
	/// body exists and never moved". Atomic for the same reason -- `AddRigidBody` is on the locked path but
	/// the counter is read from any thread through `const` query slots.
	mutable std::atomic<std::uint64_t> RejectedRigidBodyDescCount{ 0u };

	// Wave B storage: one flat BVH per mesh plus a coarse XZ grid over the mesh AABBs.
	std::vector<FStaticTriangleMesh> Meshes;
	std::vector<std::uint32_t>       FreeMeshSlots;
	std::vector<std::uint32_t>       LargeMeshes;
	std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> MeshGrid;
	std::size_t                      LiveMeshCount      = 0;
	std::size_t                      TotalTriangleCount = 0;

	// Wave 1A storage: one sample lattice + tile pyramid per height field (no per-query allocation).
	std::vector<FStaticHeightfield> Heightfields;
	std::vector<std::uint32_t>      FreeHeightfieldSlots;
	std::size_t                     LiveHeightfieldCount = 0;

	// Wave 1B storage: the response matrix, the material registry, trigger volumes and rigid bodies.
	FCollisionResponseMatrix        ResponseMatrix{};
	std::vector<FMaterialSlot>      Materials;
	std::vector<std::uint32_t>      FreeMaterialSlots;
	std::size_t                     LiveMaterialCount = 0;
	std::vector<FTriggerSlot>       Triggers;
	std::vector<std::uint32_t>      FreeTriggerSlots;
	std::size_t                     LiveTriggerCount = 0;
	/// @brief The event buffer `QueryTriggerEvents` fills (cleared at the start of every query).
	std::vector<FPhysicsTriggerEvent> TriggerEvents;
	std::vector<FRigidBodySlot>     RigidBodies;
	std::vector<std::uint32_t>      FreeRigidBodySlots;
	std::size_t                     LiveRigidBodyCount = 0;
};

// ── IModule ──────────────────────────────────────────────────────────────────────────────────────

bool FPhysicsModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetPhysicsService() != nullptr)
	{
		MAHO_LOG_ERROR("Physics", "an IPhysicsService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IPhysicsService>(this))
	{
		MAHO_LOG_ERROR("Physics", "the IPhysicsService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("Physics",
		"light physics service installed (static AABBs + triangle-mesh BVH + height fields + character "
		"controller)");
	return true;
}

void FPhysicsModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IPhysicsService>(this);

	const std::unique_lock Lock(Mutex);
	Boxes.clear();
	FreeSlots.clear();
	Grid.clear();
	LiveBoxCount = 0;
	Meshes.clear();
	FreeMeshSlots.clear();
	LargeMeshes.clear();
	MeshGrid.clear();
	LiveMeshCount      = 0;
	TotalTriangleCount = 0;
	Heightfields.clear();
	FreeHeightfieldSlots.clear();
	LiveHeightfieldCount = 0;

	// Wave 1B: every registry, body and trigger is released with the DLL.
	RigidBodies.clear();
	FreeRigidBodySlots.clear();
	LiveRigidBodyCount = 0;
	Triggers.clear();
	FreeTriggerSlots.clear();
	LiveTriggerCount = 0;
	TriggerEvents.clear();
	Materials.clear();
	FreeMaterialSlots.clear();
	LiveMaterialCount = 0;
	ResponseMatrix.ResetToDefault();

	MAHO_LOG_INFO("Physics", "light physics service shut down (every shape, BVH, height field and grid "
		"cell released)");
}

// ── static box table ─────────────────────────────────────────────────────────────────────────────

FPhysicsBoxHandle FPhysicsModule::AddStaticBox(const FPhysicsBoxDesc& Desc)
{
	if (!IsFinite3(Desc.Min) || !IsFinite3(Desc.Max))
	{
		return FPhysicsBoxHandle{};
	}

	// Per-axis normalization: an inverted corner pair is a caller convenience, never an empty box.
	FPhysicsBoxDesc Normalized = Desc;
	Normalized.Min = FVec3{ std::min(Desc.Min.X, Desc.Max.X), std::min(Desc.Min.Y, Desc.Max.Y),
		std::min(Desc.Min.Z, Desc.Max.Z) };
	Normalized.Max = FVec3{ std::max(Desc.Min.X, Desc.Max.X), std::max(Desc.Min.Y, Desc.Max.Y),
		std::max(Desc.Min.Z, Desc.Max.Z) };

	const std::unique_lock Lock(Mutex);

	std::uint32_t SlotIndex = 0;
	if (!FreeSlots.empty())
	{
		SlotIndex = FreeSlots.back();
		FreeSlots.pop_back();
	}
	else
	{
		Boxes.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(Boxes.size());
	}

	FPhysicsBoxSlot& Target = Boxes[static_cast<std::size_t>(SlotIndex - 1u)];
	Target.Desc = Normalized;
	Target.bUsed = true;

	InsertIntoGrid(SlotIndex, Target.Desc);
	++LiveBoxCount;

	FPhysicsBoxHandle Handle;
	Handle.Index      = SlotIndex;
	Handle.Generation = Target.Generation;
	return Handle;
}

bool FPhysicsModule::RemoveStaticBox(FPhysicsBoxHandle Handle)
{
	const std::unique_lock Lock(Mutex);

	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > Boxes.size())
	{
		return false;
	}

	FPhysicsBoxSlot& Target = Boxes[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Target.bUsed || Target.Generation != Handle.Generation)
	{
		return false; // stale / foreign handle: nothing is removed, nothing is dereferenced
	}

	RemoveFromGrid(Handle.Index, Target.Desc);

	Target.bUsed = false;
	Target.Generation += 1u;
	if (Target.Generation == 0)
	{
		Target.Generation = 1; // a generation is never 0: 0 already means "not a handle"
	}
	FreeSlots.push_back(Handle.Index);
	--LiveBoxCount;
	return true;
}

void FPhysicsModule::Clear()
{
	const std::unique_lock Lock(Mutex);
	Boxes.clear();
	FreeSlots.clear();
	Grid.clear();
	LiveBoxCount = 0;
	Meshes.clear();
	FreeMeshSlots.clear();
	LargeMeshes.clear();
	MeshGrid.clear();
	LiveMeshCount      = 0;
	TotalTriangleCount = 0;
	Heightfields.clear();
	FreeHeightfieldSlots.clear();
	LiveHeightfieldCount = 0;

	// Wave 1B: the dynamic half of the world goes with the static half -- bodies, trigger volumes and the
	// buffered trigger events. The material REGISTRY survives on purpose: it is content (like
	// `ESurfaceType`), not world geometry, and a caller that registers its materials once must not have to
	// re-register them after a level clear. The response matrix returns to its documented default preset,
	// because a stale "bullet ignores metal" rule surviving a clear is exactly the bug that costs a day.
	RigidBodies.clear();
	FreeRigidBodySlots.clear();
	LiveRigidBodyCount = 0;
	Triggers.clear();
	FreeTriggerSlots.clear();
	LiveTriggerCount = 0;
	TriggerEvents.clear();
	ResponseMatrix.ResetToDefault();
}

std::size_t FPhysicsModule::GetBoxCount() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return LiveBoxCount;
}

// ── Wave B: static triangle mesh table ───────────────────────────────────────────────────────────

FPhysicsMeshHandle FPhysicsModule::AddStaticTriangleMesh(const FPhysicsTriangleMeshDesc& Desc)
{
	const std::size_t VertexCount = Desc.WorldPositions.size();
	const std::size_t IndexCount  = Desc.Indices.size();

	if (VertexCount < 3u || IndexCount < 3u || (IndexCount % 3u) != 0u)
	{
		return FPhysicsMeshHandle{}; // not one whole triangle
	}
	for (std::size_t Index = 0; Index < IndexCount; ++Index)
	{
		if (static_cast<std::size_t>(Desc.Indices[Index]) >= VertexCount)
		{
			return FPhysicsMeshHandle{};
		}
	}
	for (std::size_t Vertex = 0; Vertex < VertexCount; ++Vertex)
	{
		if (!IsFinite3(Desc.WorldPositions[Vertex]))
		{
			return FPhysicsMeshHandle{};
		}
	}

	const std::unique_lock Lock(Mutex);

	std::uint32_t SlotIndex = 0;
	if (!FreeMeshSlots.empty())
	{
		SlotIndex = FreeMeshSlots.back();
		FreeMeshSlots.pop_back();
	}
	else
	{
		Meshes.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(Meshes.size());
	}

	FStaticTriangleMesh& Target = Meshes[static_cast<std::size_t>(SlotIndex - 1u)];
	Target.Vertices.assign(Desc.WorldPositions.begin(), Desc.WorldPositions.end());
	Target.Triangles.assign(Desc.Indices.begin(), Desc.Indices.end());
	Target.SurfaceType = Desc.SurfaceType;
	Target.LayerMask   = Desc.LayerMask;
	Target.UserTag     = Desc.UserTag;
	Target.ChannelType = Desc.ChannelType;
	Target.Material    = Desc.Material;
	Target.bUsed       = true;

	BuildMeshAcceleration(Target);
	InsertMeshIntoGrid(SlotIndex, Target);

	++LiveMeshCount;
	TotalTriangleCount += Target.Triangles.size() / 3u;

	FPhysicsMeshHandle Handle;
	Handle.Index      = SlotIndex;
	Handle.Generation = Target.Generation;
	return Handle;
}

bool FPhysicsModule::RemoveStaticTriangleMesh(FPhysicsMeshHandle Handle)
{
	const std::unique_lock Lock(Mutex);

	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > Meshes.size())
	{
		return false;
	}

	FStaticTriangleMesh& Target = Meshes[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Target.bUsed || Target.Generation != Handle.Generation)
	{
		return false; // stale / foreign handle: nothing is removed, nothing is dereferenced
	}

	RemoveMeshFromGrid(Handle.Index, Target);

	TotalTriangleCount -= Target.Triangles.size() / 3u;

	Target.bUsed = false;
	Target.Generation += 1u;
	if (Target.Generation == 0)
	{
		Target.Generation = 1;
	}
	Target.Vertices.clear();
	Target.Vertices.shrink_to_fit();
	Target.Triangles.clear();
	Target.Triangles.shrink_to_fit();
	Target.Nodes.clear();
	Target.Nodes.shrink_to_fit();
	FreeMeshSlots.push_back(Handle.Index);
	--LiveMeshCount;
	return true;
}

std::size_t FPhysicsModule::GetTriangleMeshCount() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return LiveMeshCount;
}

std::size_t FPhysicsModule::GetTotalTriangleCount() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return TotalTriangleCount;
}

// ── Wave 1A: static height-field table (terrain collision) ────────────────────────────────────────

FPhysicsHeightfieldHandle FPhysicsModule::AddStaticHeightfield(const FPhysicsHeightfieldDesc& Desc)
{
	const std::uint32_t ResolutionX = Desc.ResolutionX;
	const std::uint32_t ResolutionZ = Desc.ResolutionZ;
	if (ResolutionX < 2u || ResolutionZ < 2u || ResolutionX > KMaxHeightfieldResolution
		|| ResolutionZ > KMaxHeightfieldResolution)
	{
		return FPhysicsHeightfieldHandle{}; // not one whole quad / a size no query could ever walk
	}
	if (!IsFinite3(Desc.Origin) || !std::isfinite(Desc.CellSizeX) || !std::isfinite(Desc.CellSizeZ)
		|| !std::isfinite(Desc.HeightScale))
	{
		return FPhysicsHeightfieldHandle{};
	}
	if (!(Desc.CellSizeX > 0.0f) || !(Desc.CellSizeZ > 0.0f))
	{
		return FPhysicsHeightfieldHandle{}; // a zero cell size has no lattice
	}

	const std::size_t SampleCount = static_cast<std::size_t>(ResolutionX) * ResolutionZ;
	if (Desc.Heights.size() < SampleCount)
	{
		return FPhysicsHeightfieldHandle{};
	}
	for (std::size_t Sample = 0; Sample < SampleCount; ++Sample)
	{
		if (!std::isfinite(Desc.Heights[Sample]))
		{
			return FPhysicsHeightfieldHandle{}; // a NaN sample would poison every normal it touches
		}
	}

	const std::unique_lock Lock(Mutex);

	std::uint32_t SlotIndex = 0;
	if (!FreeHeightfieldSlots.empty())
	{
		SlotIndex = FreeHeightfieldSlots.back();
		FreeHeightfieldSlots.pop_back();
	}
	else
	{
		Heightfields.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(Heightfields.size());
	}

	FStaticHeightfield& Target = Heightfields[static_cast<std::size_t>(SlotIndex - 1u)];
	Target.Heights.resize(SampleCount);
	for (std::size_t Sample = 0; Sample < SampleCount; ++Sample)
	{
		// The scale is applied ONCE, here: every query below reads a ready world-space height.
		Target.Heights[Sample] = Desc.Origin.Y + (Desc.Heights[Sample] * Desc.HeightScale);
	}
	Target.Origin      = Desc.Origin;
	Target.ResolutionX = ResolutionX;
	Target.ResolutionZ = ResolutionZ;
	Target.CellSizeX   = Desc.CellSizeX;
	Target.CellSizeZ   = Desc.CellSizeZ;
	Target.HeightScale = Desc.HeightScale;
	Target.TileSize    = KHeightfieldTileSamples;
	Target.SurfaceType = Desc.SurfaceType;
	Target.LayerMask   = Desc.LayerMask;
	Target.UserTag     = Desc.UserTag;
	Target.ChannelType = Desc.ChannelType;
	Target.Material    = Desc.Material;
	Target.bUsed       = true;

	RebuildAllHeightfieldTiles(Target);
	++LiveHeightfieldCount;

	FPhysicsHeightfieldHandle Handle;
	Handle.Index      = SlotIndex;
	Handle.Generation = Target.Generation;
	return Handle;
}

bool FPhysicsModule::RemoveStaticHeightfield(FPhysicsHeightfieldHandle Handle)
{
	const std::unique_lock Lock(Mutex);

	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > Heightfields.size())
	{
		return false;
	}

	FStaticHeightfield& Target = Heightfields[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Target.bUsed || Target.Generation != Handle.Generation)
	{
		return false; // stale / foreign handle: nothing is removed, nothing is dereferenced
	}

	Target.bUsed = false;
	Target.Generation += 1u;
	if (Target.Generation == 0u)
	{
		Target.Generation = 1u;
	}
	Target.Heights.clear();
	Target.Heights.shrink_to_fit();
	Target.TileMinHeights.clear();
	Target.TileMinHeights.shrink_to_fit();
	Target.TileMaxHeights.clear();
	Target.TileMaxHeights.shrink_to_fit();
	Target.TileCountX = 0u;
	Target.TileCountZ = 0u;
	Target.ResolutionX = 0u;
	Target.ResolutionZ = 0u;
	FreeHeightfieldSlots.push_back(Handle.Index);
	--LiveHeightfieldCount;
	return true;
}

bool FPhysicsModule::UpdateStaticHeightfieldRegion(FPhysicsHeightfieldHandle Handle, std::uint32_t MinX,
	std::uint32_t MinZ, std::uint32_t Width, std::uint32_t Height, std::span<const float> SubHeights)
{
	const std::unique_lock Lock(Mutex);

	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > Heightfields.size())
	{
		return false;
	}
	FStaticHeightfield& Target = Heightfields[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Target.bUsed || Target.Generation != Handle.Generation)
	{
		return false;
	}
	if (Width == 0u || Height == 0u || MinX >= Target.ResolutionX || MinZ >= Target.ResolutionZ
		|| Width > (Target.ResolutionX - MinX) || Height > (Target.ResolutionZ - MinZ))
	{
		return false;
	}
	if (SubHeights.size() < (static_cast<std::size_t>(Width) * Height))
	{
		return false;
	}

	// Validate BEFORE the first write, so a rejected call is a true no-op (never a half-applied edit).
	const std::size_t ValueCount = static_cast<std::size_t>(Width) * Height;
	for (std::size_t Value = 0; Value < ValueCount; ++Value)
	{
		if (!std::isfinite(SubHeights[Value]))
		{
			return false;
		}
	}

	const float BaseY = Target.Origin.Y;
	for (std::uint32_t Row = 0; Row < Height; ++Row)
	{
		const std::size_t Destination = (static_cast<std::size_t>(MinZ + Row) * Target.ResolutionX) + MinX;
		const std::size_t Source      = static_cast<std::size_t>(Row) * Width;
		for (std::uint32_t Column = 0; Column < Width; ++Column)
		{
			// `SubHeights` is in the field's ORIGINAL (unscaled) sample space, exactly like the array the
			// caller handed to `AddStaticHeightfield`: the origin and the scale are re-applied here so an
			// editor can push raw brush output without knowing anything about the service's storage.
			Target.Heights[Destination + Column] =
				BaseY + (SubHeights[Source + Column] * Target.HeightScale);
		}
	}

	// Only the tiles this rectangle overlaps are recomputed: an edit of one brush stamp costs
	// `O(area / 256)` tile rebuilds, never a walk of the field.
	const std::uint32_t TileSize = (Target.TileSize == 0u) ? KHeightfieldTileSamples : Target.TileSize;
	const std::uint32_t LastX = (std::min)(MinX + Width - 1u, Target.ResolutionX - 1u);
	const std::uint32_t LastZ = (std::min)(MinZ + Height - 1u, Target.ResolutionZ - 1u);
	const std::uint32_t TileX0 = (std::min)(MinX / TileSize, Target.TileCountX - 1u);
	const std::uint32_t TileX1 = (std::min)(LastX / TileSize, Target.TileCountX - 1u);
	const std::uint32_t TileZ0 = (std::min)(MinZ / TileSize, Target.TileCountZ - 1u);
	const std::uint32_t TileZ1 = (std::min)(LastZ / TileSize, Target.TileCountZ - 1u);
	for (std::uint32_t TileZ = TileZ0; TileZ <= TileZ1; ++TileZ)
	{
		for (std::uint32_t TileX = TileX0; TileX <= TileX1; ++TileX)
		{
			RebuildHeightfieldTileAt(Target, TileX, TileZ);
		}
	}
	return true;
}

bool FPhysicsModule::SampleHeightfield(FPhysicsHeightfieldHandle Handle, float WorldX, float WorldZ,
	float& OutHeight, FVec3& OutNormal) const
{
	if (!std::isfinite(WorldX) || !std::isfinite(WorldZ))
	{
		return false;
	}

	const std::shared_lock Lock(Mutex);

	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > Heightfields.size())
	{
		return false;
	}
	const FStaticHeightfield& Field = HeightfieldAt(Handle.Index);
	if (!Field.bUsed || Field.Generation != Handle.Generation)
	{
		return false;
	}
	return HeightfieldSurfaceAt(Field, WorldX, WorldZ, OutHeight, OutNormal);
}

std::size_t FPhysicsModule::GetHeightfieldCount() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return LiveHeightfieldCount;
}

// ── grid bookkeeping ─────────────────────────────────────────────────────────────────────────────

void FPhysicsModule::InsertIntoGrid(std::uint32_t SlotIndex, const FPhysicsBoxDesc& Desc)
{
	const std::int32_t MinCellX = CellOf(Desc.Min.X);
	const std::int32_t MaxCellX = CellOf(Desc.Max.X);
	const std::int32_t MinCellZ = CellOf(Desc.Min.Z);
	const std::int32_t MaxCellZ = CellOf(Desc.Max.Z);

	for (std::int32_t CellX = MinCellX; CellX <= MaxCellX; ++CellX)
	{
		for (std::int32_t CellZ = MinCellZ; CellZ <= MaxCellZ; ++CellZ)
		{
			Grid[MakeCellKey(CellX, CellZ)].push_back(SlotIndex);
		}
	}
}

void FPhysicsModule::RemoveFromGrid(std::uint32_t SlotIndex, const FPhysicsBoxDesc& Desc)
{
	const std::int32_t MinCellX = CellOf(Desc.Min.X);
	const std::int32_t MaxCellX = CellOf(Desc.Max.X);
	const std::int32_t MinCellZ = CellOf(Desc.Min.Z);
	const std::int32_t MaxCellZ = CellOf(Desc.Max.Z);

	for (std::int32_t CellX = MinCellX; CellX <= MaxCellX; ++CellX)
	{
		for (std::int32_t CellZ = MinCellZ; CellZ <= MaxCellZ; ++CellZ)
		{
			const auto It = Grid.find(MakeCellKey(CellX, CellZ));
			if (It == Grid.end())
			{
				continue;
			}
			std::vector<std::uint32_t>& Entries = It->second;
			Entries.erase(std::remove(Entries.begin(), Entries.end(), SlotIndex), Entries.end());
			if (Entries.empty())
			{
				Grid.erase(It);
			}
		}
	}
}

void FPhysicsModule::InsertMeshIntoGrid(std::uint32_t SlotIndex, const FStaticTriangleMesh& Mesh)
{
	const std::int32_t MinCellX = MeshCellOf(Mesh.BoundsMin.X);
	const std::int32_t MaxCellX = MeshCellOf(Mesh.BoundsMax.X);
	const std::int32_t MinCellZ = MeshCellOf(Mesh.BoundsMin.Z);
	const std::int32_t MaxCellZ = MeshCellOf(Mesh.BoundsMax.Z);

	const std::int64_t SpanX = static_cast<std::int64_t>(MaxCellX) - static_cast<std::int64_t>(MinCellX) + 1;
	const std::int64_t SpanZ = static_cast<std::int64_t>(MaxCellZ) - static_cast<std::int64_t>(MinCellZ) + 1;
	if ((SpanX * SpanZ) > KMeshMaxGridCells)
	{
		LargeMeshes.push_back(SlotIndex); // a whole-level hull: always tested, never gridded
		return;
	}

	for (std::int32_t CellX = MinCellX; CellX <= MaxCellX; ++CellX)
	{
		for (std::int32_t CellZ = MinCellZ; CellZ <= MaxCellZ; ++CellZ)
		{
			MeshGrid[MakeCellKey(CellX, CellZ)].push_back(SlotIndex);
		}
	}
}

void FPhysicsModule::RemoveMeshFromGrid(std::uint32_t SlotIndex, const FStaticTriangleMesh& Mesh)
{
	const std::int32_t MinCellX = MeshCellOf(Mesh.BoundsMin.X);
	const std::int32_t MaxCellX = MeshCellOf(Mesh.BoundsMax.X);
	const std::int32_t MinCellZ = MeshCellOf(Mesh.BoundsMin.Z);
	const std::int32_t MaxCellZ = MeshCellOf(Mesh.BoundsMax.Z);

	const std::int64_t SpanX = static_cast<std::int64_t>(MaxCellX) - static_cast<std::int64_t>(MinCellX) + 1;
	const std::int64_t SpanZ = static_cast<std::int64_t>(MaxCellZ) - static_cast<std::int64_t>(MinCellZ) + 1;
	if ((SpanX * SpanZ) > KMeshMaxGridCells)
	{
		LargeMeshes.erase(std::remove(LargeMeshes.begin(), LargeMeshes.end(), SlotIndex),
			LargeMeshes.end());
		return;
	}

	for (std::int32_t CellX = MinCellX; CellX <= MaxCellX; ++CellX)
	{
		for (std::int32_t CellZ = MinCellZ; CellZ <= MaxCellZ; ++CellZ)
		{
			const auto It = MeshGrid.find(MakeCellKey(CellX, CellZ));
			if (It == MeshGrid.end())
			{
				continue;
			}
			std::vector<std::uint32_t>& Entries = It->second;
			Entries.erase(std::remove(Entries.begin(), Entries.end(), SlotIndex), Entries.end());
			if (Entries.empty())
			{
				MeshGrid.erase(It);
			}
		}
	}
}

// ── candidate walks ──────────────────────────────────────────────────────────────────────────────

template <typename TVisitor>
void FPhysicsModule::ForEachBoxInRange(float MinX, float MinZ, float MaxX, float MaxZ,
	TVisitor&& Visit) const
{
	const std::int32_t MinCellX = CellOf(MinX);
	const std::int32_t MaxCellX = CellOf(MaxX);
	const std::int32_t MinCellZ = CellOf(MinZ);
	const std::int32_t MaxCellZ = CellOf(MaxZ);

	for (std::int32_t CellX = MinCellX; CellX <= MaxCellX; ++CellX)
	{
		for (std::int32_t CellZ = MinCellZ; CellZ <= MaxCellZ; ++CellZ)
		{
			const auto It = Grid.find(MakeCellKey(CellX, CellZ));
			if (It == Grid.end())
			{
				continue;
			}
			for (const std::uint32_t SlotIndex : It->second)
			{
				Visit(SlotIndex);
			}
		}
	}
}

template <typename TVisitor>
void FPhysicsModule::ForEachBoxAlongRay(const FVec3& Origin, const FVec3& Direction,
	float MaxDistance, TVisitor&& Visit) const
{
	std::int32_t CellX = CellOf(Origin.X);
	std::int32_t CellZ = CellOf(Origin.Z);

	const int StepX = (Direction.X > 0.0f) ? 1 : ((Direction.X < 0.0f) ? -1 : 0);
	const int StepZ = (Direction.Z > 0.0f) ? 1 : ((Direction.Z < 0.0f) ? -1 : 0);

	constexpr float KInfinity = std::numeric_limits<float>::infinity();

	const float DeltaX = (StepX != 0) ? (KCellSize / std::fabs(Direction.X)) : KInfinity;
	const float DeltaZ = (StepZ != 0) ? (KCellSize / std::fabs(Direction.Z)) : KInfinity;

	// Distance along the ray to the FIRST cell boundary of each axis.
	float NextX = KInfinity;
	float NextZ = KInfinity;
	if (StepX != 0)
	{
		const float BoundaryX = static_cast<float>(CellX + ((StepX > 0) ? 1 : 0)) * KCellSize;
		NextX = (BoundaryX - Origin.X) / Direction.X;
	}
	if (StepZ != 0)
	{
		const float BoundaryZ = static_cast<float>(CellZ + ((StepZ > 0) ? 1 : 0)) * KCellSize;
		NextZ = (BoundaryZ - Origin.Z) / Direction.Z;
	}

	float Travelled = 0.0f;
	int   Visited   = 0;
	while (Travelled <= MaxDistance && Visited < KMaxRayCells)
	{
		++Visited;
		const auto It = Grid.find(MakeCellKey(CellX, CellZ));
		if (It != Grid.end())
		{
			for (const std::uint32_t SlotIndex : It->second)
			{
				Visit(SlotIndex);
			}
		}

		// A ray with no XZ component (a straight-down probe) only ever touches the cell it stands in.
		if (!std::isfinite(NextX) && !std::isfinite(NextZ))
		{
			break;
		}
		if (NextX <= NextZ)
		{
			Travelled = NextX;
			NextX += DeltaX;
			CellX += StepX;
		}
		else
		{
			Travelled = NextZ;
			NextZ += DeltaZ;
			CellZ += StepZ;
		}
	}
}

template <typename TVisitor>
void FPhysicsModule::ForEachMeshInRange(float MinX, float MinZ, float MaxX, float MaxZ,
	TVisitor&& Visit) const
{
	const std::int32_t MinCellX = MeshCellOf(MinX);
	const std::int32_t MaxCellX = MeshCellOf(MaxX);
	const std::int32_t MinCellZ = MeshCellOf(MinZ);
	const std::int32_t MaxCellZ = MeshCellOf(MaxZ);

	for (std::int32_t CellX = MinCellX; CellX <= MaxCellX; ++CellX)
	{
		for (std::int32_t CellZ = MinCellZ; CellZ <= MaxCellZ; ++CellZ)
		{
			const auto It = MeshGrid.find(MakeCellKey(CellX, CellZ));
			if (It == MeshGrid.end())
			{
				continue;
			}
			for (const std::uint32_t SlotIndex : It->second)
			{
				Visit(SlotIndex);
			}
		}
	}
}

template <typename TVisitor>
void FPhysicsModule::ForEachMeshAlongRay(const FVec3& Origin, const FVec3& Direction,
	float MaxDistance, const float& StopDistance, TVisitor&& Visit) const
{
	std::int32_t CellX = MeshCellOf(Origin.X);
	std::int32_t CellZ = MeshCellOf(Origin.Z);

	const int StepX = (Direction.X > 0.0f) ? 1 : ((Direction.X < 0.0f) ? -1 : 0);
	const int StepZ = (Direction.Z > 0.0f) ? 1 : ((Direction.Z < 0.0f) ? -1 : 0);

	constexpr float KInfinity = std::numeric_limits<float>::infinity();

	const float DeltaX = (StepX != 0) ? (KMeshCellSize / std::fabs(Direction.X)) : KInfinity;
	const float DeltaZ = (StepZ != 0) ? (KMeshCellSize / std::fabs(Direction.Z)) : KInfinity;

	float NextX = KInfinity;
	float NextZ = KInfinity;
	if (StepX != 0)
	{
		const float BoundaryX =
			static_cast<float>(CellX + ((StepX > 0) ? 1 : 0)) * KMeshCellSize;
		NextX = (BoundaryX - Origin.X) / Direction.X;
	}
	if (StepZ != 0)
	{
		const float BoundaryZ =
			static_cast<float>(CellZ + ((StepZ > 0) ? 1 : 0)) * KMeshCellSize;
		NextZ = (BoundaryZ - Origin.Z) / Direction.Z;
	}

	float Travelled = 0.0f;
	int   Visited   = 0;
	// The best distance found so far bounds the walk: nothing farther can win, so stop early.
	while (Travelled <= MaxDistance && Travelled <= StopDistance && Visited < KMaxRayCells)
	{
		++Visited;
		const auto It = MeshGrid.find(MakeCellKey(CellX, CellZ));
		if (It != MeshGrid.end())
		{
			for (const std::uint32_t SlotIndex : It->second)
			{
				Visit(SlotIndex);
			}
		}

		if (!std::isfinite(NextX) && !std::isfinite(NextZ))
		{
			break;
		}
		if (NextX <= NextZ)
		{
			Travelled = NextX;
			NextX += DeltaX;
			CellX += StepX;
		}
		else
		{
			Travelled = NextZ;
			NextZ += DeltaZ;
			CellZ += StepZ;
		}
	}
}

// ── queries ──────────────────────────────────────────────────────────────────────────────────────

bool FPhysicsModule::Raycast(const FVec3& Origin, const FVec3& Direction, float MaxDistance,
	FRaycastHit& OutHit, std::uint32_t LayerMask) const
{
	OutHit = FRaycastHit{};

	if (!IsFinite3(Origin) || !IsFinite3(Direction) || !(MaxDistance > 0.0f))
	{
		return false;
	}

	const float Length = Direction.Length();
	if (!(Length > KMinDirectionComponent))
	{
		return false; // a zero-length direction has no ray to walk
	}

	const std::shared_lock Lock(Mutex);
	return RaycastUnlocked(Origin, Direction / Length, MaxDistance, OutHit, LayerMask);
}

bool FPhysicsModule::RaycastUnlocked(const FVec3& Origin, const FVec3& UnitDirection,
	float MaxDistance, FRaycastHit& OutHit, std::uint32_t LayerMask) const
{
	float             BestDistance = MaxDistance;
	FRaycastHit       Best;
	bool              bHitFound    = false;

	ForEachBoxAlongRay(Origin, UnitDirection, MaxDistance, [&](std::uint32_t SlotIndex)
	{
		const FPhysicsBoxSlot& Candidate = SlotAt(SlotIndex);
		if (!Candidate.bUsed || (Candidate.Desc.LayerMask & LayerMask) == 0u)
		{
			return;
		}

		float Distance = 0.0f;
		FVec3 Normal{};
		if (!RayHitsBox(Origin, UnitDirection, MaxDistance, Candidate.Desc, Distance, Normal))
		{
			return;
		}
		// Strict improvement only: a distance tie keeps the box found first, so the answer is stable.
		if (bHitFound && !(Distance < BestDistance))
		{
			return;
		}

		bHitFound           = true;
		BestDistance        = Distance;
		Best.bHit           = true;
		Best.Distance       = Distance;
		Best.Point          = Origin + UnitDirection * Distance;
		Best.Normal         = Normal;
		Best.SurfaceType    = Candidate.Desc.SurfaceType;
		Best.Box.Index      = SlotIndex;
		Best.Box.Generation = Candidate.Generation;
		Best.UserTag        = Candidate.Desc.UserTag;
	});

	// Wave B: the triangle meshes compete on the same distance scale. A mesh only wins when it is
	// STRICTLY closer, so a tie still resolves to the legacy box answer (frozen behaviour).
	FRaycastHit MeshHit;
	if (RaycastMeshesUnlocked(Origin, UnitDirection, BestDistance, LayerMask, MeshHit))
	{
		if (!bHitFound || MeshHit.Distance < BestDistance)
		{
			bHitFound    = true;
			BestDistance = MeshHit.Distance;
			Best         = MeshHit;
		}
	}

	// Wave 1A: the static height fields (terrain) compete on the same scale, and lose a tie for exactly
	// the same reason a mesh does -- the answer a pre-1A caller saw never changes when the distances agree.
	FRaycastHit HeightfieldHit;
	if (RaycastHeightfieldsUnlocked(Origin, UnitDirection, BestDistance, LayerMask, HeightfieldHit))
	{
		if (!bHitFound || HeightfieldHit.Distance < BestDistance)
		{
			bHitFound    = true;
			BestDistance = HeightfieldHit.Distance;
			Best         = HeightfieldHit;
		}
	}

	if (!bHitFound)
	{
		return false;
	}
	OutHit = Best;
	return true;
}

bool FPhysicsModule::RaycastHeightfieldsUnlocked(const FVec3& Origin, const FVec3& UnitDirection,
	float MaxDistance, std::uint32_t LayerMask, FRaycastHit& OutHit) const
{
	float       BestDistance = MaxDistance;
	FRaycastHit Best;
	bool        bHitFound = false;

	for (std::size_t Slot = 0; Slot < Heightfields.size(); ++Slot)
	{
		const FStaticHeightfield& Field = Heightfields[Slot];
		if (!Field.bUsed || (Field.LayerMask & LayerMask) == 0u)
		{
			continue;
		}

		float Distance = 0.0f;
		FVec3 Normal{};
		if (!RayHitsHeightfield(Field, Origin, UnitDirection, BestDistance, Distance, Normal))
		{
			continue;
		}
		if (bHitFound && !(Distance < BestDistance))
		{
			continue; // strict improvement only: a tie keeps the surface found first
		}

		bHitFound                = true;
		BestDistance             = Distance;
		Best                     = FRaycastHit{};
		Best.bHit                = true;
		Best.Distance            = Distance;
		Best.Point               = Origin + UnitDirection * Distance;
		Best.Normal              = Normal;
		Best.SurfaceType         = Field.SurfaceType;
		Best.UserTag             = Field.UserTag;
		Best.Heightfield.Index   = static_cast<std::uint32_t>(Slot + 1u);
		Best.Heightfield.Generation = Field.Generation;
	}

	if (!bHitFound)
	{
		return false;
	}
	OutHit = Best;
	return true;
}

bool FPhysicsModule::RaycastMeshesUnlocked(const FVec3& Origin, const FVec3& UnitDirection,
	float MaxDistance, std::uint32_t LayerMask, FRaycastHit& OutHit) const
{
	float       BestDistance = MaxDistance;
	FRaycastHit Best;
	bool        bHitFound = false;

	const auto Consider = [&](std::uint32_t SlotIndex)
	{
		const FStaticTriangleMesh& Mesh = MeshAt(SlotIndex);
		if (!Mesh.bUsed || (Mesh.LayerMask & LayerMask) == 0u)
		{
			return;
		}

		float Distance = 0.0f;
		FVec3 Normal{};
		if (!RayHitsMesh(Mesh, Origin, UnitDirection, BestDistance, Distance, Normal))
		{
			return;
		}
		if (bHitFound && !(Distance < BestDistance))
		{
			return;
		}

		bHitFound         = true;
		BestDistance      = Distance;
		Best              = FRaycastHit{};
		Best.bHit         = true;
		Best.Distance     = Distance;
		Best.Point        = Origin + UnitDirection * Distance;
		Best.Normal       = Normal;
		Best.SurfaceType  = Mesh.SurfaceType;
		Best.UserTag      = Mesh.UserTag;
		Best.Mesh.Index   = SlotIndex;
		Best.Mesh.Generation = Mesh.Generation;
	};

	for (const std::uint32_t SlotIndex : LargeMeshes)
	{
		Consider(SlotIndex);
	}
	ForEachMeshAlongRay(Origin, UnitDirection, MaxDistance, BestDistance, Consider);

	if (!bHitFound)
	{
		return false;
	}
	OutHit = Best;
	return true;
}

bool FPhysicsModule::LineOfSight(const FVec3& From, const FVec3& To, std::uint32_t LayerMask) const
{
	if (!IsFinite3(From) || !IsFinite3(To))
	{
		return false; // an unanswerable question is a blocked line of sight, never an open one
	}

	const FVec3 Delta    = To - From;
	const float Distance = Delta.Length();
	if (!(Distance > KSkin))
	{
		return true; // the two points coincide: nothing can stand between them
	}

	FRaycastHit Hit;
	// A blocker strictly BETWEEN the two points: a surface the segment merely ends on does not count.
	return !Raycast(From, Delta / Distance, Distance - KSkin, Hit, LayerMask);
}

// ── capsule collision helpers ────────────────────────────────────────────────────────────────────

bool FPhysicsModule::OverlapsCylinder(const FVec3& Feet, float Radius, float Height,
	std::uint32_t LayerMask) const
{
	const float Top = Feet.Y + Height;
	const float RadiusSq = Radius * Radius;

	bool bOverlap = false;
	ForEachBoxInRange(Feet.X - Radius, Feet.Z - Radius, Feet.X + Radius, Feet.Z + Radius,
		[&](std::uint32_t SlotIndex)
		{
			if (bOverlap)
			{
				return;
			}
			const FPhysicsBoxSlot& Box = SlotAt(SlotIndex);
			if (!Box.bUsed || (Box.Desc.LayerMask & LayerMask) == 0u)
			{
				return;
			}
			if (!(Top > Box.Desc.Min.Y) || !(Feet.Y < Box.Desc.Max.Y))
			{
				return;
			}
			if (SquaredDistanceToBoxXZ(Feet.X, Feet.Z, Box.Desc) >= RadiusSq)
			{
				return;
			}
			bOverlap = true;
		});

	// Wave 1A: a height field is a SURFACE, not a solid, so it counts as an overlap only when the terrain
	// stands ABOVE the feet -- that single comparison is what lets a capsule walk up a slope (its feet are
	// lifted onto the surface first) while a cliff still blocks it.
	if (!bOverlap)
	{
		float        TerrainTop     = 0.0f;
		ESurfaceType TerrainSurface = ESurfaceType::Concrete;
		if (HeightfieldSurfaceInFootprint(Feet, Radius, LayerMask, TerrainTop, TerrainSurface))
		{
			bOverlap = TerrainTop > (Feet.Y + KSkin);
		}
	}
	return bOverlap;
}

bool FPhysicsModule::FindGround(const FVec3& Feet, float Radius, float MaxDrop,
	std::uint32_t LayerMask, float& OutGroundY, ESurfaceType& OutSurface) const
{
	const float Highest    = Feet.Y + KSkin;
	const float Lowest     = Feet.Y - std::max(MaxDrop, 0.0f);
	const float RadiusSq   = Radius * Radius;

	bool         bFound      = false;
	float        BestTop     = Lowest;
	ESurfaceType BestSurface = ESurfaceType::Concrete;

	ForEachBoxInRange(Feet.X - Radius, Feet.Z - Radius, Feet.X + Radius, Feet.Z + Radius,
		[&](std::uint32_t SlotIndex)
		{
			const FPhysicsBoxSlot& Box = SlotAt(SlotIndex);
			if (!Box.bUsed || (Box.Desc.LayerMask & LayerMask) == 0u)
			{
				return;
			}

			const float Top = Box.Desc.Max.Y;
			if (Top > Highest || Top < Lowest)
			{
				return; // strictly above the feet (a ceiling) or out of reach below them
			}
			if (SquaredDistanceToBoxXZ(Feet.X, Feet.Z, Box.Desc) > RadiusSq)
			{
				return; // the footprint does not stand on this box
			}
			if (!bFound || Top > BestTop)
			{
				bFound      = true;
				BestTop     = Top;
				BestSurface = Box.Desc.SurfaceType;
			}
		});

	// Wave 1A: the terrain competes on exactly the same "highest support under the footprint" rule, so a
	// character standing on a hill lands on the hill and one standing on a box on the hill lands on the box.
	float        TerrainTop     = 0.0f;
	ESurfaceType TerrainSurface = ESurfaceType::Concrete;
	if (HeightfieldSurfaceInFootprint(Feet, Radius, LayerMask, TerrainTop, TerrainSurface))
	{
		if (TerrainTop <= Highest && TerrainTop >= Lowest && (!bFound || TerrainTop > BestTop))
		{
			bFound      = true;
			BestTop     = TerrainTop;
			BestSurface = TerrainSurface;
		}
	}

	if (!bFound)
	{
		return false;
	}
	OutGroundY = BestTop;
	OutSurface = BestSurface;
	return true;
}

bool FPhysicsModule::HeightfieldSurfaceInFootprint(const FVec3& Feet, float Radius,
	std::uint32_t LayerMask, float& OutTop, ESurfaceType& OutSurface) const
{
	bool         bFound      = false;
	float        BestTop     = 0.0f;
	ESurfaceType BestSurface = ESurfaceType::Concrete;

	// WHY NINE EXACT SAMPLES AND NOT "the max over the touched cells"
	//   A cell is a metre-sized quad; a 0.38 m capsule touches a whole cell but rests only on the part of it
	//   under its footprint. Taking the cell's corner maximum would lift the body by the cell's UPHILL
	//   corner -- up to a full cell away -- and on a long ramp that lift feeds itself frame after frame
	//   until the capsule floats above the terrain. Nine exact evaluations (the centre, the four axis
	//   points at `Radius` and the four diagonals) bound the true maximum of the piecewise-linear surface
	//   over the disc to the sampling error of that disc, which is what a capsule standing on a slope
	//   physically rests on.
	const float Diagonal = Radius * 0.70710678f;
	const FVec2 Offsets[9] = { { 0.0f, 0.0f }, { Radius, 0.0f }, { -Radius, 0.0f }, { 0.0f, Radius },
		{ 0.0f, -Radius }, { Diagonal, Diagonal }, { Diagonal, -Diagonal }, { -Diagonal, Diagonal },
		{ -Diagonal, -Diagonal } };

	for (std::size_t Slot = 0; Slot < Heightfields.size(); ++Slot)
	{
		const FStaticHeightfield& Field = Heightfields[Slot];
		if (!Field.bUsed || (Field.LayerMask & LayerMask) == 0u)
		{
			continue;
		}

		float Highest  = 0.0f;
		bool  bHasCell = false;
		for (const FVec2& Offset : Offsets)
		{
			float Height = 0.0f;
			FVec3 Normal{};
			if (!HeightfieldSurfaceAt(Field, Feet.X + Offset.X, Feet.Z + Offset.Y, Height, Normal))
			{
				continue;
			}
			if (!bHasCell || Height > Highest)
			{
				Highest  = Height;
				bHasCell = true;
			}
		}

		if (!bHasCell)
		{
			continue;
		}
		// A strictly greater top wins, so two overlapping fields answer deterministically (slot order).
		if (!bFound || Highest > BestTop)
		{
			bFound      = true;
			BestTop     = Highest;
			BestSurface = Field.SurfaceType;
		}
	}

	if (!bFound)
	{
		return false;
	}
	OutTop     = BestTop;
	OutSurface = BestSurface;
	return true;
}

bool FPhysicsModule::ComputePushOut(const FPhysicsBoxDesc& Box, const FVec3& Feet, float Radius,
	float Height, FVec3& OutPush)
{
	const float Top = Feet.Y + Height;
	if (!(Top > Box.Min.Y) || !(Feet.Y < Box.Max.Y))
	{
		return false; // no vertical overlap: this box is a floor or a ceiling, not a penetration
	}
	if (SquaredDistanceToBoxXZ(Feet.X, Feet.Z, Box) >= Radius * Radius)
	{
		return false;
	}

	// The six minimum-translation candidates; the cheapest one is the direction that costs the least.
	float BestAmount = std::numeric_limits<float>::max();
	FVec3 BestPush{};
	bool  bFound = false;

	const auto Consider = [&](float Amount, const FVec3& Push)
	{
		if (!(Amount > 0.0f) || Amount >= BestAmount)
		{
			return;
		}
		BestAmount = Amount;
		BestPush   = Push;
		bFound     = true;
	};

	const float PushPlusX  = Box.Max.X + Radius - Feet.X;
	const float PushMinusX = Feet.X - (Box.Min.X - Radius);
	const float PushPlusZ  = Box.Max.Z + Radius - Feet.Z;
	const float PushMinusZ = Feet.Z - (Box.Min.Z - Radius);
	const float PushUp     = Box.Max.Y - Feet.Y;
	const float PushDown   = Top - Box.Min.Y;

	Consider(PushPlusX, FVec3{ PushPlusX, 0.0f, 0.0f });
	Consider(PushMinusX, FVec3{ -PushMinusX, 0.0f, 0.0f });
	Consider(PushPlusZ, FVec3{ 0.0f, 0.0f, PushPlusZ });
	Consider(PushMinusZ, FVec3{ 0.0f, 0.0f, -PushMinusZ });
	Consider(PushUp, FVec3{ 0.0f, PushUp, 0.0f });
	Consider(PushDown, FVec3{ 0.0f, -PushDown, 0.0f });

	if (!bFound)
	{
		return false;
	}

	// A hair of extra separation, so the very next overlap test is clean instead of marginal.
	OutPush = BestPush + BestPush.Normalized() * KSkin;
	return true;
}

bool FPhysicsModule::FindBestPushOut(const FVec3& Feet, float Radius, float Height,
	std::uint32_t LayerMask, FVec3& OutPush) const
{
	float BestAmountSq = std::numeric_limits<float>::max();
	FVec3 BestPush{};
	bool  bFound = false;

	ForEachBoxInRange(Feet.X - Radius, Feet.Z - Radius, Feet.X + Radius, Feet.Z + Radius,
		[&](std::uint32_t SlotIndex)
		{
			const FPhysicsBoxSlot& Box = SlotAt(SlotIndex);
			if (!Box.bUsed || (Box.Desc.LayerMask & LayerMask) == 0u)
			{
				return;
			}

			FVec3 Push{};
			if (!ComputePushOut(Box.Desc, Feet, Radius, Height, Push))
			{
				return;
			}

			const float AmountSq = Push.LengthSq();
			if (bFound && !(AmountSq < BestAmountSq))
			{
				return;
			}
			bFound       = true;
			BestAmountSq = AmountSq;
			BestPush     = Push;
		});

	OutPush = BestPush;
	return bFound;
}

bool FPhysicsModule::FindHeightfieldPushOut(const FVec3& Feet, float Radius, std::uint32_t LayerMask,
	FVec3& OutPush) const
{
	float        TerrainTop     = 0.0f;
	ESurfaceType TerrainSurface = ESurfaceType::Concrete;
	if (!HeightfieldSurfaceInFootprint(Feet, Radius, LayerMask, TerrainTop, TerrainSurface))
	{
		return false;
	}
	if (!(TerrainTop > (Feet.Y + KSkin)))
	{
		return false; // the capsule is on top of the surface: nothing to resolve
	}
	OutPush = FVec3{ 0.0f, (TerrainTop - Feet.Y) + KSkin, 0.0f };
	return true;
}

FCapsuleMoveResult FPhysicsModule::MoveCapsule(const FVec3& Position, const FVec3& Velocity,
	float Radius, float Height, float Dt, float StepHeight, std::uint32_t LayerMask) const
{
	FCapsuleMoveResult Result;
	Result.FinalPosition = Position;
	Result.Velocity      = Velocity;

	if (!IsFinite3(Position) || !IsFinite3(Velocity) || !std::isfinite(Dt) || !(Dt > 0.0f))
	{
		return Result; // an unanswerable step leaves the body exactly where (and how fast) it was
	}

	// A5: the capsule SCALE is caller data too. These three values used to be silently rewritten
	// (a floored radius, a height raised to `2 * radius`, a step height floored at zero), which turned a
	// caller's zero-radius query into a 1 cm cylinder and a negative step height into "climbs nothing"
	// without a word. A geometry that cannot exist is REFUSED (the result is the untouched input) and
	// COUNTED, exactly like a hostile character config -- the domain is the same one the validated step
	// enforces (see `ValidateCharacterMovementConfig`).
	if (!std::isfinite(Radius) || !(Radius > 0.0f) || !std::isfinite(Height)
		|| !(Height >= 2.0f * Radius) || !std::isfinite(StepHeight) || !(StepHeight >= 0.0f))
	{
		const std::uint64_t Refusals = RejectedCharacterConfigCount.fetch_add(1u) + 1u;
		if (Refusals == 1u || (Refusals % KCharacterConfigRejectLogStride) == 0u)
		{
			MAHO_LOG_WARN("Physics",
				"MoveCapsule REFUSED a capsule scale ({} refusal(s) so far): radius {}, height {}, step {} "
				"-- the geometry is used as authored or not at all",
				Refusals, static_cast<double>(Radius), static_cast<double>(Height),
				static_cast<double>(StepHeight));
		}
		return Result;
	}

	const std::shared_lock Lock(Mutex);

	FVec3 Feet  = Position;
	FVec3 Speed = Velocity;
	Speed.Y += KGravity * Dt;

	// Wave 1A: one horizontal advance, with the terrain slope folded in. A height field is a SURFACE, so
	// the candidate footprint is first LIFTED onto the highest terrain point under it (that is what walks a
	// ramp up frame after frame), and only a lift taller than `StepHeight` is treated as a wall -- which is
	// exactly the "climb the slope, slide off the cliff" rule the character controller uses.
	const auto TryHorizontal = [&](const FVec3& Delta, FVec3& OutFeet)
	{
		FVec3        Candidate      = Feet + Delta;
		float        TerrainTop     = 0.0f;
		ESurfaceType TerrainSurface = ESurfaceType::Concrete;
		if (HeightfieldSurfaceInFootprint(Candidate, Radius, LayerMask, TerrainTop, TerrainSurface))
		{
			const float MaxLift = std::max(StepHeight, KSkin);
			if (TerrainTop > (Feet.Y + MaxLift))
			{
				return false; // a cliff / a step taller than the mover may climb
			}
			if (TerrainTop > Candidate.Y)
			{
				Candidate.Y = TerrainTop;
			}
		}
		if (OverlapsCylinder(Candidate, Radius, Height, LayerMask))
		{
			return false;
		}
		OutFeet = Candidate;
		return true;
	};

	// ── 1) horizontal: direct, else step-up, else axis-separated slide ────────────────────────
	const FVec3 Horizontal{ Speed.X * Dt, 0.0f, Speed.Z * Dt };
	if (Horizontal.LengthSq() > 0.0f)
	{
		FVec3 Advanced{};
		if (TryHorizontal(Horizontal, Advanced))
		{
			Feet = Advanced;
		}
		else
		{
			bool bClimbed = false;
			if (StepHeight > 0.0f)
			{
				FVec3 Raised = Feet;
				Raised.Y += StepHeight;
				if (!OverlapsCylinder(Raised, Radius, Height, LayerMask))
				{
					const FVec3 Target = Raised + Horizontal;
					if (!OverlapsCylinder(Target, Radius, Height, LayerMask))
					{
						float        GroundY = 0.0f;
						ESurfaceType Surface = ESurfaceType::Concrete;
						if (FindGround(Target, Radius, StepHeight, LayerMask, GroundY, Surface))
						{
							Feet     = FVec3{ Target.X, GroundY, Target.Z };
							bClimbed = true;
							Result.bOnGround     = true;
							Result.GroundSurface = Surface;
						}
					}
				}
			}

			if (!bClimbed)
			{
				// Decoupled per axis: a diagonal into a wall keeps its tangential component.
				Result.bHitWall = true;

				const FVec3 StepX{ Horizontal.X, 0.0f, 0.0f };
				FVec3       AdvancedX{};
				if (TryHorizontal(StepX, AdvancedX))
				{
					Feet = AdvancedX;
				}
				else
				{
					Speed.X = 0.0f;
				}

				const FVec3 StepZ{ 0.0f, 0.0f, Horizontal.Z };
				FVec3       AdvancedZ{};
				if (TryHorizontal(StepZ, AdvancedZ))
				{
					Feet = AdvancedZ;
				}
				else
				{
					Speed.Z = 0.0f;
				}
			}
		}
	}

	// ── 2) vertical: land on the highest support, or stop under a ceiling ────────────────────
	const float DeltaY = Speed.Y * Dt;
	if (DeltaY < 0.0f)
	{
		float        GroundY = 0.0f;
		ESurfaceType Surface = ESurfaceType::Concrete;
		if (FindGround(Feet, Radius, -DeltaY + KSkin, LayerMask, GroundY, Surface))
		{
			Feet.Y               = GroundY;
			Speed.Y              = 0.0f;
			Result.bOnGround     = true;
			Result.GroundSurface = Surface;
		}
		else
		{
			Feet.Y += DeltaY;
		}
	}
	else if (DeltaY > 0.0f)
	{
		FVec3 Probe = Feet;
		Probe.Y += DeltaY;
		if (OverlapsCylinder(Probe, Radius, Height, LayerMask))
		{
			Result.bHitCeiling = true;
			Speed.Y            = 0.0f;
		}
		else
		{
			Feet = Probe;
		}
	}

	// ── 3) support probe: a caller that cancels gravity still gets a truthful bOnGround ───────
	if (!Result.bOnGround)
	{
		float        GroundY = 0.0f;
		ESurfaceType Surface = ESurfaceType::Concrete;
		if (FindGround(Feet, Radius, KSkin, LayerMask, GroundY, Surface))
		{
			Feet.Y               = GroundY;
			Result.bOnGround     = true;
			Result.GroundSurface = Surface;
			if (Speed.Y < 0.0f)
			{
				Speed.Y = 0.0f;
			}
		}
	}

	// ── 4) anti-penetration: up to four minimum-translation push-outs (wedges, tight corners) ──
	//
	// Wave 1A runs the terrain resolution FIRST and alone per iteration: a height field is a surface, so
	// the only meaningful minimum translation is "lift the capsule back onto it", and letting a box push
	// compete with that would let a wedge shove the body DOWN through the ground.
	for (int Iteration = 0; Iteration < KMaxResolveIterations; ++Iteration)
	{
		FVec3 TerrainPush{};
		if (FindHeightfieldPushOut(Feet, Radius, LayerMask, TerrainPush))
		{
			Feet += TerrainPush;
			Result.bOnGround = true;
			if (Speed.Y < 0.0f)
			{
				Speed.Y = 0.0f;
			}
			continue;
		}

		FVec3 Push{};
		if (!FindBestPushOut(Feet, Radius, Height, LayerMask, Push))
		{
			break;
		}

		Feet += Push;
		if (Push.Y > 0.0f)
		{
			Result.bOnGround = true;
			if (Speed.Y < 0.0f)
			{
				Speed.Y = 0.0f;
			}
		}
	}

	Result.FinalPosition = Feet;
	Result.Velocity      = Speed;
	return Result;
}

// ── Wave B: capsule narrow phase ────────────────────────────────────────────────────────────────

void FPhysicsModule::AccumulateMeshContact(const FStaticTriangleMesh& Mesh,
	const FCharacterStepContext& Context, const FVec3& SegmentA, const FVec3& SegmentB,
	const FVec3& HintDirection, bool bRequireWalkable, FCapsuleContact& InOutContact) const
{
	if (Mesh.Nodes.empty())
	{
		return;
	}

	std::int32_t Stack[KMeshBvhStackSize];
	int          StackCount = 0;
	Stack[StackCount++]     = 0;

	while (StackCount > 0)
	{
		const std::int32_t      NodeIndex = Stack[--StackCount];
		const FTriangleBvhNode& Node      = Mesh.Nodes[static_cast<std::size_t>(NodeIndex)];
		if (!SegmentOverlapsExpandedAabb(SegmentA, SegmentB, Node.Min, Node.Max, Context.Radius))
		{
			continue;
		}

		if (Node.Count > 0)
		{
			for (std::int32_t Offset = 0; Offset < Node.Count; ++Offset)
			{
				const std::uint32_t Triangle = static_cast<std::uint32_t>(Node.Left + Offset);
				const FVec3 V0 = MeshTriangleVertex(Mesh, Triangle, 0);
				const FVec3 V1 = MeshTriangleVertex(Mesh, Triangle, 1);
				const FVec3 V2 = MeshTriangleVertex(Mesh, Triangle, 2);

				FVec3       SegmentPoint{};
				FVec3       TrianglePoint{};
				const float Distance = ClosestSegmentTriangle(
					SegmentA, SegmentB, V0, V1, V2, SegmentPoint, TrianglePoint);
				const float Penetration = Context.Radius - Distance;
				if (!(Penetration > InOutContact.Penetration))
				{
					continue;
				}

				FVec3 Normal{};
				if (Distance > KGeometryEpsilon)
				{
					Normal = (SegmentPoint - TrianglePoint) / Distance;
				}
				else
				{
					// The axis crosses the triangle: the geometric normal is the only sane direction.
					Normal = (V1 - V0).Cross(V2 - V0);
					const float LengthSq = Normal.LengthSq();
					Normal = (LengthSq > KGeometryEpsilon) ? (Normal / std::sqrt(LengthSq))
					                                       : FVec3{ 0.0f, 1.0f, 0.0f };
					if (Normal.Dot(HintDirection) < 0.0f)
					{
						Normal = -Normal;
					}
				}

				if (bRequireWalkable && Normal.Y < Context.WalkCos)
				{
					continue;
				}

				InOutContact.Normal      = Normal;
				InOutContact.Penetration = Penetration;
				InOutContact.Distance    = Distance;
				InOutContact.SurfaceType = Mesh.SurfaceType;
				InOutContact.UserTag     = Mesh.UserTag;
			}
			continue;
		}

		if ((StackCount + 2) <= KMeshBvhStackSize)
		{
			Stack[StackCount++] = Node.Left;
			Stack[StackCount++] = Node.Right;
		}
	}
}

bool FPhysicsModule::FindDeepestCapsuleContact(const FCharacterStepContext& Context,
	const FVec3& Feet, const FVec3& HintDirection, FCapsuleContact& OutContact,
	bool bRequireWalkable) const
{
	const FVec3 SegmentA{ Feet.X, Feet.Y + Context.Radius, Feet.Z };
	const FVec3 SegmentB{ Feet.X,
		Feet.Y + (2.0f * Context.HalfHeight) - Context.Radius, Feet.Z };

	FCapsuleContact Best;

	const auto ConsiderMesh = [&](std::uint32_t SlotIndex)
	{
		const FStaticTriangleMesh& Mesh = MeshAt(SlotIndex);
		if (!Mesh.bUsed || (Mesh.LayerMask & Context.LayerMask) == 0u)
		{
			return;
		}
		AccumulateMeshContact(Mesh, Context, SegmentA, SegmentB, HintDirection, bRequireWalkable, Best);
	};

	const float MinX = Feet.X - Context.Radius;
	const float MaxX = Feet.X + Context.Radius;
	const float MinZ = Feet.Z - Context.Radius;
	const float MaxZ = Feet.Z + Context.Radius;

	ForEachMeshInRange(MinX, MinZ, MaxX, MaxZ, ConsiderMesh);
	for (const std::uint32_t SlotIndex : LargeMeshes)
	{
		ConsiderMesh(SlotIndex);
	}

	ForEachBoxInRange(MinX, MinZ, MaxX, MaxZ, [&](std::uint32_t SlotIndex)
	{
		const FPhysicsBoxSlot& Slot = SlotAt(SlotIndex);
		if (!Slot.bUsed || (Slot.Desc.LayerMask & Context.LayerMask) == 0u)
		{
			return;
		}

		FCapsuleContact Contact;
		if (!ComputeCapsuleBoxContact(Slot.Desc, SegmentA, SegmentB, Context.Radius, Contact))
		{
			return;
		}
		if (bRequireWalkable && Contact.Normal.Y < Context.WalkCos)
		{
			return;
		}
		if (!(Contact.Penetration > Best.Penetration))
		{
			return;
		}
		Best = Contact;
	});

	// Wave 1A: the static height fields join the SAME deepest-contact competition. A capsule resting on a
	// hillside therefore reports the hillside's exact triangle normal, which is what the walkable-slope
	// classification, the step-up probe and the floor snap all read -- no separate terrain path exists.
	for (std::size_t HeightfieldSlot = 0; HeightfieldSlot < Heightfields.size(); ++HeightfieldSlot)
	{
		const FStaticHeightfield& Field = Heightfields[HeightfieldSlot];
		if (!Field.bUsed || (Field.LayerMask & Context.LayerMask) == 0u)
		{
			continue;
		}
		AccumulateHeightfieldContact(Field, Context, SegmentA, SegmentB, HintDirection, bRequireWalkable,
			Best);
	}

	if (!(Best.Penetration > 0.0f))
	{
		return false;
	}
	OutContact = Best;
	return true;
}

void FPhysicsModule::AccumulateHeightfieldContact(const FStaticHeightfield& Field,
	const FCharacterStepContext& Context, const FVec3& SegmentA, const FVec3& SegmentB,
	const FVec3& HintDirection, bool bRequireWalkable, FCapsuleContact& InOutContact) const
{
	const float MinY = (std::min)(SegmentA.Y, SegmentB.Y) - Context.Radius;
	const float MaxY = (std::max)(SegmentA.Y, SegmentB.Y) + Context.Radius;

	ForEachHeightfieldCell(Field, SegmentA.X - Context.Radius, SegmentA.Z - Context.Radius,
		SegmentA.X + Context.Radius, SegmentA.Z + Context.Radius, MinY, MaxY,
		KMaxHeightfieldFootprintCells,
		[&](std::uint32_t, std::uint32_t, const FHeightfieldQuad& Quad)
		{
			const FVec3 Corners[4] = { Quad.P00, Quad.P10, Quad.P11, Quad.P01 };
			const int   Triangles[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
			for (int Triangle = 0; Triangle < 2; ++Triangle)
			{
				const FVec3& V0 = Corners[Triangles[Triangle][0]];
				const FVec3& V1 = Corners[Triangles[Triangle][1]];
				const FVec3& V2 = Corners[Triangles[Triangle][2]];

				FVec3       SegmentPoint{};
				FVec3       TrianglePoint{};
				const float Distance = ClosestSegmentTriangle(
					SegmentA, SegmentB, V0, V1, V2, SegmentPoint, TrianglePoint);
				const float Penetration = Context.Radius - Distance;
				if (!(Penetration > InOutContact.Penetration))
				{
					continue;
				}

				FVec3 Normal{};
				if (Distance > KGeometryEpsilon)
				{
					Normal = (SegmentPoint - TrianglePoint) / Distance;
				}
				else
				{
					// The capsule axis crosses the surface: the quad's own normal is the only sane answer.
					Normal = (V1 - V0).Cross(V2 - V0);
					const float LengthSq = Normal.LengthSq();
					Normal = (LengthSq > KGeometryEpsilon) ? (Normal / std::sqrt(LengthSq))
					                                       : FVec3{ 0.0f, 1.0f, 0.0f };
					if (Normal.Dot(HintDirection) < 0.0f)
					{
						Normal = -Normal;
					}
				}

				if (bRequireWalkable && Normal.Y < Context.WalkCos)
				{
					continue;
				}

				InOutContact.Normal      = Normal;
				InOutContact.Penetration = Penetration;
				InOutContact.Distance    = Distance;
				InOutContact.SurfaceType = Field.SurfaceType;
				InOutContact.UserTag     = Field.UserTag;
			}
		});
}

// ── Wave B: character locomotion phases ────────────────────────────────────────────────────────

void FPhysicsModule::ResolveHorizontalPenetration(const FCharacterStepContext& Context, FVec3& Feet,
	bool& bOutHitWall) const
{
	for (int Iteration = 0; Iteration < KMaxContactIterations; ++Iteration)
	{
		FCapsuleContact Contact;
		if (!FindDeepestCapsuleContact(Context, Feet, FVec3{ 0.0f, 1.0f, 0.0f }, Contact))
		{
			break;
		}
		if (!(Contact.Penetration > 0.0f))
		{
			break;
		}

		if (Contact.Normal.Y >= Context.WalkCos)
		{
			// A walkable surface: climb along its own normal (this is what walks a ramp up).
			Feet += Contact.Normal * (Contact.Penetration + Context.ContactTolerance);
			continue;
		}

		// A steep face or a wall: push OUT horizontally only, so the surface can never lift the body.
		const FVec3 Horizontal{ Contact.Normal.X, 0.0f, Contact.Normal.Z };
		const float HorizontalLength = Horizontal.Length();
		if (HorizontalLength > 1.0e-4f)
		{
			Feet += (Horizontal / HorizontalLength)
				* ((Contact.Penetration + Context.ContactTolerance) / HorizontalLength);
			bOutHitWall = true;
		}
		else
		{
			Feet += Contact.Normal * (Contact.Penetration + Context.ContactTolerance);
		}
	}
}

bool FPhysicsModule::TryStepUp(const FCharacterStepContext& Context, const FVec3& Feet,
	const FVec3& Delta, FVec3& OutFeet) const
{
	const float StepHeight = Context.Config.MaxStepHeight;
	if (!(StepHeight > 0.0f))
	{
		return false;
	}

	FCapsuleContact Contact;

	// 1) Headroom: the raised capsule must be clear, otherwise the ledge has a ceiling over it.
	FVec3 Raised = Feet;
	Raised.Y += StepHeight;
	if (FindDeepestCapsuleContact(Context, Raised, FVec3{ 0.0f, 1.0f, 0.0f }, Contact)
		&& Contact.Penetration > 0.0f)
	{
		return false;
	}

	// 2) The advance at the raised height must be clear (otherwise it is a wall, not a step).
	//
	// The advance is at least one capsule RADIUS: a rounded capsule is blocked by the riser while its
	// centre is still a radius away from the ledge, so standing on the ledge geometrically REQUIRES
	// moving the footprint onto it. Advancing by the (possibly tiny) frame delta alone would always
	// land back on the lower floor and reject every real step -- which is exactly the failure mode this
	// bound removes. The bound is a radius, so the accepted move is never larger than what the contact
	// geometry itself demands.
	const FVec3 AdvanceDirection = Delta.Normalized();
	if (AdvanceDirection.LengthSq() <= 0.0f)
	{
		return false;
	}
	const float AdvanceLength = std::max(Delta.Length(), Context.Radius + Context.ContactTolerance);
	FVec3       Advanced      = Raised + AdvanceDirection * AdvanceLength;
	if (FindDeepestCapsuleContact(Context, Advanced, FVec3{ 0.0f, 1.0f, 0.0f }, Contact)
		&& Contact.Penetration > 0.0f)
	{
		return false;
	}

	// 3) Drop back down onto the support: it has to be walkable and no deeper than the step itself.
	FVec3 Probe = Advanced;
	Probe.Y -= (StepHeight + Context.ContactTolerance);
	FCapsuleContact Drop;
	if (!FindDeepestCapsuleContact(Context, Probe, FVec3{ 0.0f, -1.0f, 0.0f }, Drop, true))
	{
		return false;
	}
	if (!(Drop.Penetration > 0.0f))
	{
		return false;
	}

	const FVec3 Landed = Probe + Drop.Normal * Drop.Penetration;

	// 4) Acceptance: a genuine climb (above the start, never above the raised height, clear of geometry).
	if (!(Landed.Y > Feet.Y + 1.0e-4f))
	{
		return false;
	}	if (Landed.Y > Advanced.Y + 1.0e-4f)
	{
		return false;
	}
	if (FindDeepestCapsuleContact(Context, Landed, FVec3{ 0.0f, 1.0f, 0.0f }, Contact)
		&& Contact.Penetration > Context.ContactTolerance)
	{
		return false;
	}

	OutFeet = Landed;
	return true;
}

void FPhysicsModule::MoveWithSlide(const FCharacterStepContext& Context, FVec3& Feet,
	const FVec3& Delta, bool bAllowStepUp, bool& bOutHitWall, bool& bOutStepped) const
{
	const FVec3 Target = Feet + Delta;

	FCapsuleContact BlockContact;
	const bool bBlocked = FindDeepestCapsuleContact(Context, Target, -Delta.Normalized(), BlockContact)
		&& BlockContact.Penetration > 0.0f;

	// Step-up is only worth a try when a NON-walkable face blocks the move: a walkable contact is a
	// slope the ordinary climb handles, and a step that climbs a slope would be nonsense.
	if (bBlocked && bAllowStepUp && BlockContact.Normal.Y < Context.WalkCos)
	{
		FVec3 Stepped{};
		if (TryStepUp(Context, Feet, Delta, Stepped))
		{
			Feet        = Stepped;
			bOutStepped = true;
			return;
		}
	}

	Feet = Target;
	ResolveHorizontalPenetration(Context, Feet, bOutHitWall);
}

bool FPhysicsModule::SnapToGround(const FCharacterStepContext& Context, FVec3& Feet,
	FCapsuleContact& OutContact) const
{
	if (!(Context.SnapDistance > 0.0f))
	{
		return false;
	}

	FVec3 Probe = Feet;
	Probe.Y -= Context.SnapDistance;

	FCapsuleContact Contact;
	if (!FindDeepestCapsuleContact(Context, Probe, FVec3{ 0.0f, -1.0f, 0.0f }, Contact, true))
	{
		return false;
	}
	if (!(Contact.Penetration > 0.0f))
	{
		return false;
	}

	// Re-seat exactly on the surface. The correction is applied VERTICALLY, never along the surface
	// normal: the horizontal position is owned by the movement phase, and a normal-space push would
	// slide the capsule back down every slope it walks up (which cancels the climb frame for frame).
	const float VerticalCorrection = Contact.Penetration / std::max(Contact.Normal.Y, 0.1f);
	Probe.Y += VerticalCorrection;

	for (int Iteration = 0; Iteration < KMaxResolveIterations; ++Iteration)
	{
		FCapsuleContact Residual;
		if (!FindDeepestCapsuleContact(Context, Probe, FVec3{ 0.0f, 1.0f, 0.0f }, Residual, true))
		{
			break;
		}
		if (!(Residual.Penetration > 0.0f))
		{
			break;
		}
		Probe.Y += Residual.Penetration / std::max(Residual.Normal.Y, 0.1f);
	}

	Feet        = Probe;
	OutContact  = Contact;
	return true;
}

void FPhysicsModule::StepCharacterSubStep(const FCharacterStepContext& Context,
	FCharacterMovementState& State, const FVec3& WishVelocity, float SubDt) const
{
	const bool bFlying  = (State.MoveModeType == ECharacterMoveModeType::Flying);
	bool       bGrounded = State.bOnGround && !bFlying;

	FVec3 Feet     = State.FeetPosition;
	FVec3 Velocity = State.Velocity;

	// 1) gravity: an airborne body integrates it, a grounded one keeps its vertical speed at zero.
	if (!bFlying)
	{
		if (bGrounded)
		{
			if (Velocity.Y < 0.0f)
			{
				Velocity.Y = 0.0f;
			}
		}
		else
		{
			Velocity.Y += Context.Config.Gravity * SubDt;
		}
	}

	// 2) horizontal move (climb / step-up / wall slide).
	const FVec3 Horizontal{ WishVelocity.X * SubDt, 0.0f, WishVelocity.Z * SubDt };
	if (Horizontal.LengthSq() > 0.0f)
	{
		bool bHitWall = false;
		bool bStepped = false;
		MoveWithSlide(Context, Feet, Horizontal, bGrounded, bHitWall, bStepped);
		(void)bStepped; // no public "stepped" flag: the climb shows up as the Y change itself
		if (bHitWall)
		{
			State.bHitWall = true;
		}
	}

	// 2b) THIN-FLOOR SUPPORT: after the horizontal pass, re-seat a grounded body onto the exact surface
	// beneath it with a downward capsule sweep. A step onto a 2 cm steel plate / a seam between two floor
	// panels must be detected HERE, before gravity integrates the body through it.
	if (bGrounded && !bFlying)
	{
		FVec3           Supported = Feet;
		FCapsuleContact Support;
		if (SnapToGround(Context, Supported, Support)
			&& std::fabs(Supported.Y - Feet.Y) <= Context.Config.MaxStepHeight + 1.0e-3f)
		{
			Feet                   = Supported;
			State.GroundNormal     = Support.Normal;
			State.GroundSurfaceType = Support.SurfaceType;
			State.GroundUserTag    = Support.UserTag;
		}
	}

	// 3) vertical move: penetration is resolved along the true contact normal.
	//
	// A SINGLE `Feet.Y += DeltaY` teleports the capsule past a thin floor: a 1.8 m/s fall over a 16 ms
	// frame travels 3 cm, but a sprint-jump landing reaches ~0.5 m per frame -- past a 2 cm plate, where
	// no contact is found and the body tunnels into the void. The vertical displacement is therefore
	// subdivided so no sub-step exceeds half a capsule radius (bounded to 8 swept steps), and each
	// sub-step resolves its own contacts.
	const float DeltaY = Velocity.Y * SubDt;
	if (DeltaY != 0.0f)
	{
		bool bLanded = false;
		const float MaxVerticalStep = (std::max)(Context.Radius * 0.5f, 5.0e-3f);
		int VerticalSteps = 1;
		if (std::fabs(DeltaY) > MaxVerticalStep)
		{
			VerticalSteps = static_cast<int>(std::ceil(std::fabs(DeltaY) / MaxVerticalStep));
			VerticalSteps = (std::min)((std::max)(VerticalSteps, 1), 8);
		}
		const float StepY = DeltaY / static_cast<float>(VerticalSteps);

		for (int VerticalStep = 0; VerticalStep < VerticalSteps; ++VerticalStep)
		{
			Feet.Y += StepY;

			FCapsuleContact Contact;
			for (int Iteration = 0; Iteration < KMaxContactIterations; ++Iteration)
			{
				if (!FindDeepestCapsuleContact(Context, Feet, FVec3{ 0.0f, -1.0f, 0.0f }, Contact))
				{
					break;
				}
				if (!(Contact.Penetration > 0.0f))
				{
					break;
				}

				Feet += Contact.Normal * Contact.Penetration;
				if (Contact.Normal.Y >= Context.WalkCos)
				{
					bLanded                 = true;
					State.GroundNormal      = Contact.Normal;
					State.GroundSurfaceType = Contact.SurfaceType;
					State.GroundUserTag     = Contact.UserTag;
				}
				else if (Contact.Normal.Y < 0.0f && DeltaY > 0.0f)
				{
					State.bHitCeiling = true;
				}
				else
				{
					State.bHitWall = true;
				}
			}

			if (bLanded)
			{
				// A landed sub-step owns no further downward travel: stop the sweep here.
				break;
			}
		}

		if (bLanded && Velocity.Y < 0.0f)
		{
			Velocity.Y = 0.0f;
		}
	}

	// 4) residual depenetration (a corner can need one more horizontal pass after the lift).
	bool bResidualWall = false;
	ResolveHorizontalPenetration(Context, Feet, bResidualWall);
	if (bResidualWall)
	{
		State.bHitWall = true;
	}

	// 5) floor snap: stay welded to a downhill slope, and notice when the ledge is gone.
	bool bGroundedNow = false;
	if (!bFlying && Velocity.Y <= 0.0f)
	{
		FVec3           Snapped = Feet;
		FCapsuleContact Ground;
		if (SnapToGround(Context, Snapped, Ground) && Snapped.Y <= (Feet.Y + 1.0e-3f))
		{
			Feet                      = Snapped;
			bGroundedNow              = true;
			State.GroundNormal        = Ground.Normal;
			State.GroundSurfaceType   = Ground.SurfaceType;
			State.GroundUserTag       = Ground.UserTag;
		}
	}

	State.FeetPosition = Feet;
	State.Velocity     = Velocity;
	State.bOnGround    = bGroundedNow;

	if (bFlying)
	{
		State.MoveModeType = ECharacterMoveModeType::Flying;
		State.bOnGround    = false;
	}
	else
	{
		State.MoveModeType = bGroundedNow ? ECharacterMoveModeType::Walking
		                                  : ECharacterMoveModeType::Falling;
	}
}

// ── A5: the ONE implementation behind both character-step doors ─────────────────────────────────
//
// `StepCharacterMovementValidated` validates the caller's config FIRST (rejecting, never rewriting) and
// then runs the unchanged solver; `StepCharacterMovement` is the legacy slot and delegates to it, so the
// two doors cannot disagree about what a config means. The log throttle the refusals share is
// `KCharacterConfigRejectLogStride` (declared with the other constants above).

Maho::FCharacterStepOutcome FPhysicsModule::StepCharacterMovementValidated(
	const FCharacterMovementState& CurrentState, const FCharacterMoveInput& Input,
	const FCharacterMovementConfig& Config, FCharacterMovementState& OutState) const
{
	Maho::FCharacterStepOutcome Outcome;
	if (!Maho::ValidateCharacterMovementConfig(Config, Outcome.ResultType, Outcome.FieldType))
	{
		// A refusal advances NOTHING: the caller's state is returned untouched, and the reason is both
		// returned (as an error code) and counted (for a test / a log that never sees the return value).
		OutState = CurrentState;
		const std::uint64_t Rejections = RejectedCharacterConfigCount.fetch_add(1u) + 1u;
		if (Rejections == 1u || (Rejections % KCharacterConfigRejectLogStride) == 0u)
		{
			MAHO_LOG_WARN("Physics",
				"StepCharacterMovement REFUSED a character config ({} refusal(s) so far): field {}, reason {} "
				"-- the config is used as authored or not at all",
				Rejections, static_cast<int>(Outcome.FieldType), static_cast<int>(Outcome.ResultType));
		}
		return Outcome;
	}

	OutState = StepCharacterMovementCore(CurrentState, Input, Config);
	return Outcome;
}

std::uint64_t FPhysicsModule::GetRejectedCharacterConfigCount() const noexcept
{
	return RejectedCharacterConfigCount.load();
}

std::uint64_t FPhysicsModule::GetRejectedRigidBodyDescCount() const noexcept
{
	return RejectedRigidBodyDescCount.load();
}

FCharacterMovementState FPhysicsModule::StepCharacterMovement(
	const FCharacterMovementState& CurrentState, const FCharacterMoveInput& Input,
	const FCharacterMovementConfig& Config) const
{
	FCharacterMovementState State;
	(void)StepCharacterMovementValidated(CurrentState, Input, Config, State);
	return State;
}

FCharacterMovementState FPhysicsModule::StepCharacterMovementCore(
	const FCharacterMovementState& CurrentState, const FCharacterMoveInput& Input,
	const FCharacterMovementConfig& Config) const
{
	FCharacterMovementState State = CurrentState;

	// A hostile state value is repaired instead of propagated: a NaN feet position can never leak out.
	if (!IsFinite3(State.FeetPosition))
	{
		State.FeetPosition = FVec3{};
	}
	if (!IsFinite3(State.Velocity))
	{
		State.Velocity = FVec3{};
	}
	if (!IsFinite3(State.GroundNormal))
	{
		State.GroundNormal = FVec3{ 0.0f, 1.0f, 0.0f };
	}

	FVec3 Wish = Input.WishHorizontalVelocity;
	if (!IsFinite3(Wish))
	{
		Wish = FVec3{};
	}
	Wish.Y = 0.0f; // the wish is horizontal by contract; a vertical one is ignored, never applied

	const float Dt = Input.Dt;
	if (!std::isfinite(Dt) || !(Dt > 0.0f))
	{
		return State; // an unanswerable step advances nothing
	}

	const FCharacterStepContext Context = MakeCharacterStepContext(Config, Input.LayerMask);

	// The contact flags describe THIS call, never a stale one.
	State.bHitWall    = false;
	State.bHitCeiling = false;

	// The shared lock spans the whole step: every helper below reads the world and never re-locks.
	const std::shared_lock Lock(Mutex);

	// Jump: only from the ground, only in a gravity-bound mode. A mid-air press is ignored.
	if (Input.bJumpPressed && State.bOnGround && State.MoveModeType != ECharacterMoveModeType::Flying
		&& Context.Config.JumpSpeed > 0.0f)
	{
		State.Velocity.Y = Context.Config.JumpSpeed;
		State.bOnGround  = false;
		State.MoveModeType = ECharacterMoveModeType::Falling;
	}
	else if (State.bOnGround && State.MoveModeType != ECharacterMoveModeType::Flying)
	{
		State.Velocity.Y = 0.0f;
	}

	// Sub-stepping: no sub-step travels farther than half a radius, so a thin wall or a single-triangle
	// floor can never be tunnelled, whatever speed a caller hands in.
	const float FastestSpeed = std::max(State.Velocity.Length(), Wish.Length());
	const float Travel       = FastestSpeed * Dt;
	const float MaxStepTravel = 0.5f * Context.Radius;

	int SubStepCount = 1;
	if (Travel > MaxStepTravel)
	{
		SubStepCount = static_cast<int>(std::ceil(Travel / MaxStepTravel));
		if (SubStepCount < 1)
		{
			SubStepCount = 1;
		}
		else if (SubStepCount > KCharacterMaxSubSteps)
		{
			SubStepCount = KCharacterMaxSubSteps;
		}
	}

	const float SubDt = Dt / static_cast<float>(SubStepCount);
	for (int Index = 0; Index < SubStepCount; ++Index)
	{
		StepCharacterSubStep(Context, State, Wish, SubDt);
	}

	return State;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 1B: collision channels, overlap queries, trigger volumes, physics materials, the convex narrow
// phase queries, the TOI sweep and the deterministic rigid-body solver.
// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════

// ── channels ─────────────────────────────────────────────────────────────────────────────────────

ECollisionResponseType FPhysicsModule::ResponseUnlocked(ECollisionChannelType ChannelA,
	ECollisionChannelType ChannelB) const noexcept
{
	return ResponseMatrix.Get(ChannelA, ChannelB);
}

bool FPhysicsModule::ChannelAllowsUnlocked(ECollisionChannelType QueryChannel,
	ECollisionChannelType ObjectChannel, std::uint32_t ObjectMask,
	std::uint32_t QueryMask) const noexcept
{
	if ((ObjectMask & QueryMask) == 0u)
	{
		return false; // the layer masks say no, whatever the channel matrix thinks
	}
	return ResponseMatrix.Get(QueryChannel, ObjectChannel) != ECollisionResponseType::Ignore;
}

void FPhysicsModule::SetCollisionResponse(ECollisionChannelType ChannelA,
	ECollisionChannelType ChannelB, ECollisionResponseType ResponseType)
{
	const std::unique_lock Lock(Mutex);
	ResponseMatrix.Set(ChannelA, ChannelB, ResponseType);
}

ECollisionResponseType FPhysicsModule::GetCollisionResponse(ECollisionChannelType ChannelA,
	ECollisionChannelType ChannelB) const noexcept
{
	const std::shared_lock Lock(Mutex);
	return ResponseMatrix.Get(ChannelA, ChannelB);
}

void FPhysicsModule::ResetCollisionResponseMatrix()
{
	const std::unique_lock Lock(Mutex);
	ResponseMatrix.ResetToDefault();
}

FCollisionResponseMatrix FPhysicsModule::GetCollisionResponseMatrix() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return ResponseMatrix;
}

// ── physics materials ───────────────────────────────────────────────────────────────────────────

const FMaterialSlot* FPhysicsModule::MaterialAtUnlocked(FPhysicsMaterialHandle Handle) const noexcept
{
	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > Materials.size())
	{
		return nullptr;
	}
	const FMaterialSlot& Slot = Materials[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Slot.bUsed || Slot.Generation != Handle.Generation)
	{
		return nullptr;
	}
	return &Slot;
}

FPhysicsMaterialDesc FPhysicsModule::ResolveMaterialUnlocked(FPhysicsMaterialHandle Handle) const noexcept
{
	const FMaterialSlot* Slot = MaterialAtUnlocked(Handle);
	return (Slot != nullptr) ? Slot->Desc : KDefaultPhysicsMaterial;
}

FPhysicsMaterialHandle FPhysicsModule::RegisterPhysicsMaterial(const FPhysicsMaterialDesc& Desc)
{
	// Every value is validated HERE, so the solver never has to sanitize what it reads: a NaN friction
	// would propagate into an impulse and from there into a body's position.
	if (!std::isfinite(Desc.StaticFriction) || !std::isfinite(Desc.DynamicFriction)
		|| !std::isfinite(Desc.Restitution) || !std::isfinite(Desc.Density)
		|| Desc.StaticFriction < 0.0f || Desc.DynamicFriction < 0.0f || Desc.Restitution < 0.0f
		|| Desc.Density <= 0.0f)
	{
		return FPhysicsMaterialHandle{};
	}

	const std::unique_lock Lock(Mutex);

	std::uint32_t SlotIndex = 0;
	if (!FreeMaterialSlots.empty())
	{
		SlotIndex = FreeMaterialSlots.back();
		FreeMaterialSlots.pop_back();
	}
	else
	{
		Materials.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(Materials.size());
	}

	FMaterialSlot& Target = Materials[static_cast<std::size_t>(SlotIndex - 1u)];
	Target.Desc           = Desc;
	Target.Desc.Restitution = (std::min)(Desc.Restitution, 1.0f);
	Target.bUsed          = true;
	++LiveMaterialCount;

	FPhysicsMaterialHandle Handle;
	Handle.Index      = SlotIndex;
	Handle.Generation = Target.Generation;
	return Handle;
}

bool FPhysicsModule::UnregisterPhysicsMaterial(FPhysicsMaterialHandle Handle)
{
	const std::unique_lock Lock(Mutex);

	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > Materials.size())
	{
		return false;
	}
	FMaterialSlot& Target = Materials[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Target.bUsed || Target.Generation != Handle.Generation)
	{
		return false;
	}
	Target.bUsed = false;
	++Target.Generation;
	FreeMaterialSlots.push_back(Handle.Index);
	--LiveMaterialCount;
	return true;
}

bool FPhysicsModule::GetPhysicsMaterial(FPhysicsMaterialHandle Handle,
	FPhysicsMaterialDesc& OutDesc) const noexcept
{
	const std::shared_lock Lock(Mutex);
	const FMaterialSlot*   Slot = MaterialAtUnlocked(Handle);
	if (Slot == nullptr)
	{
		return false;
	}
	OutDesc = Slot->Desc;
	return true;
}

FPhysicsMaterialDesc FPhysicsModule::GetPhysicsMaterialOrDefault(
	FPhysicsMaterialHandle Handle) const noexcept
{
	const std::shared_lock Lock(Mutex);
	return ResolveMaterialUnlocked(Handle);
}

std::size_t FPhysicsModule::GetPhysicsMaterialCount() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return LiveMaterialCount;
}

// ── convex narrow phase (pure geometry, still under the shared lock for consistency) ────────────

bool FPhysicsModule::ComputeShapeContact(const FPhysicsShapeDesc& ShapeA, const FVec3& PositionA,
	const FQuat& RotationA, const FPhysicsShapeDesc& ShapeB, const FVec3& PositionB,
	const FQuat& RotationB, FContactManifold& OutManifold) const
{
	// Zero the caller's storage FIRST (padding included): the plan's determinism gate compares two
	// answers with `memcmp`, and a struct whose padding is whatever the caller's stack held would make
	// that comparison meaningless. The kernel then fills every member explicitly (never by whole-struct
	// assignment, which would copy a temporary's padding straight back in).
	std::memset(static_cast<void*>(&OutManifold), 0, sizeof(OutManifold));
	OutManifold.Normal        = FVec3{ 0.0f, 1.0f, 0.0f };
	OutManifold.EpaResultType = EEpaResultType::NoValidContact;

	PhysicsNarrowPhase::FConvexShape ConvexA;
	PhysicsNarrowPhase::FConvexShape ConvexB;
	if (!PhysicsNarrowPhase::MakeConvexShape(ShapeA, ConvexA)
		|| !PhysicsNarrowPhase::MakeConvexShape(ShapeB, ConvexB))
	{
		return false;
	}
	if (!IsFinite3(PositionA) || !IsFinite3(PositionB))
	{
		return false;
	}
	if (!std::isfinite(RotationA.X) || !std::isfinite(RotationA.Y) || !std::isfinite(RotationA.Z)
		|| !std::isfinite(RotationA.W) || !std::isfinite(RotationB.X) || !std::isfinite(RotationB.Y)
		|| !std::isfinite(RotationB.Z) || !std::isfinite(RotationB.W))
	{
		return false;
	}

	return PhysicsNarrowPhase::BuildContactManifold(ConvexA, PositionA, RotationA.Normalized(),
		ConvexB, PositionB, RotationB.Normalized(), OutManifold);
}

bool FPhysicsModule::ComputeShapeDistance(const FPhysicsShapeDesc& ShapeA, const FVec3& PositionA,
	const FQuat& RotationA, const FPhysicsShapeDesc& ShapeB, const FVec3& PositionB,
	const FQuat& RotationB, float& OutDistance, FVec3& OutWitnessA, FVec3& OutWitnessB,
	FVec3& OutNormal) const
{
	PhysicsNarrowPhase::FConvexShape ConvexA;
	PhysicsNarrowPhase::FConvexShape ConvexB;
	if (!PhysicsNarrowPhase::MakeConvexShape(ShapeA, ConvexA)
		|| !PhysicsNarrowPhase::MakeConvexShape(ShapeB, ConvexB))
	{
		return false;
	}
	if (!IsFinite3(PositionA) || !IsFinite3(PositionB))
	{
		return false;
	}

	const PhysicsNarrowPhase::FGjkOutcome Gjk = PhysicsNarrowPhase::RunGjk(ConvexA, PositionA,
		RotationA.Normalized(), ConvexB, PositionB, RotationB.Normalized());
	OutDistance = Gjk.Distance;
	OutWitnessA = Gjk.WitnessA;
	OutWitnessB = Gjk.WitnessB;
	OutNormal   = Gjk.Normal;
	return !Gjk.bIntersecting;
}

// ── world proximity (the shared kernel of the sweep, the CCD and the contact broadphase) ────────

FWorldProximity FPhysicsModule::ComputeWorldProximityUnlocked(
	const PhysicsNarrowPhase::FConvexShape& Shape, const FVec3& Position, const FQuat& Rotation,
	ECollisionChannelType Channel, std::uint32_t LayerMask, bool bIncludeBodies,
	std::uint32_t IgnoreBodyIndex, float SearchMargin) const
{
	FWorldProximity Best;
	if (!Shape.bValid)
	{
		return Best;
	}

	FVec3 Min;
	FVec3 Max;
	PhysicsNarrowPhase::ComputeShapeBounds(Shape, Position, Rotation, Min, Max);

	// The broadphase box grows by the distance the shape can still travel (see the declaration): a
	// surface that is farther away than that cannot possibly be hit, so this bound is exact, not a
	// heuristic -- and it is what makes a sweep see the floor it is falling towards.
	const float Margin = (std::isfinite(SearchMargin) && SearchMargin > 0.0f) ? SearchMargin : 0.0f;
	Min -= FVec3{ Margin, Margin, Margin };
	Max += FVec3{ Margin, Margin, Margin };

	// Only a BLOCK pair can stop anything: `Overlap` reports, `Ignore` is invisible.
	const auto ConsiderBlock = [this, Channel, LayerMask](ECollisionChannelType ObjectChannel,
		std::uint32_t ObjectMask) -> bool
	{
		return ChannelAllowsUnlocked(Channel, ObjectChannel, ObjectMask, LayerMask)
			&& (ResponseUnlocked(Channel, ObjectChannel) == ECollisionResponseType::Block);
	};

	// The caller's world distance is the minimum over every candidate; a tie keeps the FIRST candidate
	// found (boxes before meshes before height fields before bodies), which is a stable rule.
	const auto Accept = [&Best](float Distance, const FVec3& Normal, const FVec3& PointOnShape,
		const FVec3& PointOnWorld) -> bool
	{
		if (Best.bHit && !(Distance < Best.Distance))
		{
			return false;
		}
		Best.bHit         = true;
		Best.Distance     = Distance;
		Best.Normal       = Normal;
		Best.PointOnShape = PointOnShape;
		Best.PointOnWorld = PointOnWorld;
		return true;
	};

	// 1. static boxes.
	std::vector<std::uint32_t> BoxCandidates;
	ForEachBoxInRange(Min.X, Min.Z, Max.X, Max.Z, [&BoxCandidates](std::uint32_t SlotIndex)
	{
		BoxCandidates.push_back(SlotIndex);
	});
	std::sort(BoxCandidates.begin(), BoxCandidates.end());
	BoxCandidates.erase(std::unique(BoxCandidates.begin(), BoxCandidates.end()), BoxCandidates.end());

	for (const std::uint32_t SlotIndex : BoxCandidates)
	{
		const FPhysicsBoxSlot& Slot = SlotAt(SlotIndex);
		if (!Slot.bUsed || !ConsiderBlock(Slot.Desc.ChannelType, Slot.Desc.LayerMask))
		{
			continue;
		}
		if (Slot.Desc.Max.Y < Min.Y || Slot.Desc.Min.Y > Max.Y)
		{
			continue; // the XZ grid is 2D; the Y slab is this pass's job
		}
		const PhysicsNarrowPhase::FConvexShape BoxShape =
			PhysicsNarrowPhase::MakeBoxShape(BoxHalfExtents(Slot.Desc));
		const PhysicsNarrowPhase::FGjkOutcome Gjk = PhysicsNarrowPhase::RunGjk(Shape, Position, Rotation,
			BoxShape, BoxCentre(Slot.Desc), FQuat{});
		const float Distance = Gjk.bIntersecting ? 0.0f : Gjk.Distance;
		if (Accept(Distance, -Gjk.Normal, Gjk.WitnessA, Gjk.WitnessB))
		{
			Best.SurfaceType = Slot.Desc.SurfaceType;
			Best.UserTag     = Slot.Desc.UserTag;
			Best.ChannelType = Slot.Desc.ChannelType;
			Best.EntityType  = EPhysicsOverlapEntityType::StaticBox;
			Best.Box         = FPhysicsBoxHandle{ SlotIndex, Slot.Generation };
			Best.Mesh        = FPhysicsMeshHandle{};
			Best.Heightfield = FPhysicsHeightfieldHandle{};
			Best.Body        = FPhysicsRigidBodyHandle{};
		}
	}

	// 2. static triangle meshes (leaf triangles only, so a 100 k-triangle building costs its BVH walk).
	std::vector<std::uint32_t> MeshCandidates;
	ForEachMeshInRange(Min.X, Min.Z, Max.X, Max.Z, [&MeshCandidates](std::uint32_t SlotIndex)
	{
		MeshCandidates.push_back(SlotIndex);
	});
	std::sort(MeshCandidates.begin(), MeshCandidates.end());
	MeshCandidates.erase(std::unique(MeshCandidates.begin(), MeshCandidates.end()),
		MeshCandidates.end());

	for (const std::uint32_t SlotIndex : MeshCandidates)
	{
		const FStaticTriangleMesh& Mesh = MeshAt(SlotIndex);
		if (!Mesh.bUsed || !ConsiderBlock(Mesh.ChannelType, Mesh.LayerMask))
		{
			continue;
		}
		bool  bMeshHit     = false;
		float MeshDistance = std::numeric_limits<float>::infinity();
		FVec3 MeshNormal{};
		FVec3 MeshOnShape{};
		FVec3 MeshOnWorld{};

		ForEachMeshTriangleInRange(Mesh, Min, Max,
			[&](const FVec3& V0, const FVec3& V1, const FVec3& V2)
			{
				const PhysicsNarrowPhase::FConvexShape Triangle =
					PhysicsNarrowPhase::MakeTriangleShape(V0, V1, V2);
				const PhysicsNarrowPhase::FGjkOutcome Gjk = PhysicsNarrowPhase::RunGjk(Shape, Position,
					Rotation, Triangle, FVec3{}, FQuat{});
				const float Distance = Gjk.bIntersecting ? 0.0f : Gjk.Distance;
				if (bMeshHit && !(Distance < MeshDistance))
				{
					return;
				}
				bMeshHit     = true;
				MeshDistance = Distance;
				MeshNormal   = -Gjk.Normal;
				MeshOnShape  = Gjk.WitnessA;
				MeshOnWorld  = Gjk.WitnessB;
			});
		if (!bMeshHit)
		{
			continue;
		}
		if (Accept(MeshDistance, MeshNormal, MeshOnShape, MeshOnWorld))
		{
			Best.SurfaceType = Mesh.SurfaceType;
			Best.UserTag     = Mesh.UserTag;
			Best.ChannelType = Mesh.ChannelType;
			Best.EntityType  = EPhysicsOverlapEntityType::StaticTriangleMesh;
			Best.Box         = FPhysicsBoxHandle{};
			Best.Mesh        = FPhysicsMeshHandle{ SlotIndex, Mesh.Generation };
			Best.Heightfield = FPhysicsHeightfieldHandle{};
			Best.Body        = FPhysicsRigidBodyHandle{};
		}
	}

	// 3. static height fields (cells -> the same two triangles a raycast / a character walks on).
	for (std::uint32_t SlotIndex = 1; SlotIndex <= Heightfields.size(); ++SlotIndex)
	{
		const FStaticHeightfield& Field = HeightfieldAt(SlotIndex);
		if (!Field.bUsed || !ConsiderBlock(Field.ChannelType, Field.LayerMask))
		{
			continue;
		}
		bool  bFieldHit     = false;
		float FieldDistance = std::numeric_limits<float>::infinity();
		FVec3 FieldNormal{};
		FVec3 FieldOnShape{};
		FVec3 FieldOnWorld{};

		ForEachHeightfieldTriangleInRange(Field, Min.X, Min.Z, Max.X, Max.Z,
			[&](const FVec3& V0, const FVec3& V1, const FVec3& V2)
			{
				const PhysicsNarrowPhase::FConvexShape Triangle =
					PhysicsNarrowPhase::MakeTriangleShape(V0, V1, V2);
				const PhysicsNarrowPhase::FGjkOutcome Gjk = PhysicsNarrowPhase::RunGjk(Shape, Position,
					Rotation, Triangle, FVec3{}, FQuat{});
				const float Distance = Gjk.bIntersecting ? 0.0f : Gjk.Distance;
				if (bFieldHit && !(Distance < FieldDistance))
				{
					return;
				}
				bFieldHit     = true;
				FieldDistance = Distance;
				FieldNormal   = -Gjk.Normal;
				FieldOnShape  = Gjk.WitnessA;
				FieldOnWorld  = Gjk.WitnessB;
			});
		if (!bFieldHit)
		{
			continue;
		}
		if (Accept(FieldDistance, FieldNormal, FieldOnShape, FieldOnWorld))
		{
			Best.SurfaceType = Field.SurfaceType;
			Best.UserTag     = Field.UserTag;
			Best.ChannelType = Field.ChannelType;
			Best.EntityType  = EPhysicsOverlapEntityType::StaticHeightfield;
			Best.Box         = FPhysicsBoxHandle{};
			Best.Mesh        = FPhysicsMeshHandle{};
			Best.Heightfield = FPhysicsHeightfieldHandle{ SlotIndex, Field.Generation };
			Best.Body        = FPhysicsRigidBodyHandle{};
		}
	}

	// 4. dynamic rigid bodies (a projectile must be able to hit a crate).
	if (bIncludeBodies)
	{
		for (std::uint32_t SlotIndex = 1; SlotIndex <= RigidBodies.size(); ++SlotIndex)
		{
			if (SlotIndex == IgnoreBodyIndex)
			{
				continue;
			}
			const FRigidBodySlot& Body = RigidBodies[static_cast<std::size_t>(SlotIndex - 1u)];
			if (!Body.bUsed || !ConsiderBlock(Body.ChannelType, Body.LayerMask))
			{
				continue;
			}
			const PhysicsNarrowPhase::FGjkOutcome Gjk = PhysicsNarrowPhase::RunGjk(Shape, Position,
				Rotation, Body.Shape, Body.Position, Body.Rotation);
			const float Distance = Gjk.bIntersecting ? 0.0f : Gjk.Distance;
			if (Accept(Distance, -Gjk.Normal, Gjk.WitnessA, Gjk.WitnessB))
			{
				Best.SurfaceType = Body.SurfaceType;
				Best.UserTag     = Body.UserTag;
				Best.ChannelType = Body.ChannelType;
				Best.EntityType  = EPhysicsOverlapEntityType::RigidBody;
				Best.Box         = FPhysicsBoxHandle{};
				Best.Mesh        = FPhysicsMeshHandle{};
				Best.Heightfield = FPhysicsHeightfieldHandle{};
				Best.Body        = FPhysicsRigidBodyHandle{ SlotIndex, Body.Generation };
			}
		}
	}

	return Best;
}

// ── TOI sweep (conservative advancement + bisection) ────────────────────────────────────────────

bool FPhysicsModule::SweepShape(const FPhysicsShapeDesc& Shape, const FVec3& StartPos,
	const FQuat& StartRot, const FVec3& EndPos, ECollisionChannelType Channel,
	FPhysicsSweepHit& OutHit, std::uint32_t LayerMask) const
{
	// Zero the caller's storage (padding included) so `HitToi`/`bHit` are never stale, and so two
	// identical sweeps are byte-comparable.
	std::memset(static_cast<void*>(&OutHit), 0, sizeof(OutHit));
	OutHit.HitToi = 1.0f;

	PhysicsNarrowPhase::FConvexShape Convex;
	if (!PhysicsNarrowPhase::MakeConvexShape(Shape, Convex) || !IsFinite3(StartPos)
		|| !IsFinite3(EndPos))
	{
		return false;
	}

	const FQuat Rotation = StartRot.Normalized();
	const FVec3 Delta    = EndPos - StartPos;
	const float Travel   = Delta.Length();

	const std::shared_lock Lock(Mutex);

	const auto DistanceAt = [&](float Toi, FWorldProximity& Out) -> bool
	{
		// The remaining travel is the exact upper bound of the clearance that can still matter.
		const float Remaining = Travel * (1.0f - std::clamp(Toi, 0.0f, 1.0f));
		Out = ComputeWorldProximityUnlocked(Convex, StartPos + (Delta * Toi), Rotation, Channel,
			LayerMask, true, 0u, Remaining);
		return Out.bHit;
	};

	FWorldProximity Proximity;
	if (!DistanceAt(0.0f, Proximity))
	{
		return false; // nothing in the world to hit at all
	}

	float  Low  = 0.0f;
	float  High = 0.0f;
	bool   bHit = false;

	if (Proximity.Distance <= KSweepTolerance)
	{
		bHit = true; // the sweep STARTS in contact: `HitToi == 0` is the honest answer
	}
	else if (Travel > 1.0e-6f)
	{
		float Toi = 0.0f;
		for (int Step = 0; Step < KSweepMaxAdvanceSteps; ++Step)
		{
			if (!Proximity.bHit)
			{
				break;
			}
			if (Proximity.Distance <= KSweepTolerance)
			{
				bHit = true;
				break;
			}
			// Conservative advancement: never advance further than the measured clearance, so the sweep
			// CANNOT step over a 5 cm wall at any speed -- the step is bounded by the exact distance.
			const float Advance = (0.9f * Proximity.Distance) / Travel;
			Low  = Toi;
			Toi  = (std::min)(Toi + (std::max)(Advance, 1.0e-6f), 1.0f);
			FWorldProximity Next;
			const bool      bHasNext = DistanceAt(Toi, Next);
			++OutHit.AdvanceSteps;
			if (!bHasNext)
			{
				break;
			}
			Proximity = Next;
			if (Toi >= 1.0f)
			{
				if (Proximity.Distance <= KSweepTolerance)
				{
					bHit = true;
				}
				break;
			}
		}
		High = Toi;
	}

	if (!bHit)
	{
		std::memset(static_cast<void*>(&OutHit), 0, sizeof(OutHit));
		OutHit.HitToi = 1.0f;
		return false;
	}

	// Bisection refinement: the bracketing interval is `[Low, High]`, with `Low` still clear (or zero when
	// the sweep started in contact). 24 halvings put `HitToi` well inside the 1e-5 the plan demands.
	if (High > Low)
	{
		float LowClear = Low;
		float HighHit  = High;
		for (int Step = 0; Step < KSweepBisectionSteps; ++Step)
		{
			const float Mid = 0.5f * (LowClear + HighHit);
			FWorldProximity MidProx;
			if (DistanceAt(Mid, MidProx) && MidProx.Distance <= KSweepTolerance)
			{
				HighHit = Mid;
			}
			else
			{
				LowClear = Mid;
			}
		}
		High = HighHit;
	}

	FWorldProximity Final;
	if (!DistanceAt(High, Final))
	{
		Final = Proximity;
	}
	OutHit.bHit          = true;
	OutHit.HitToi        = std::clamp(High, 0.0f, 1.0f);
	OutHit.Distance      = Travel * OutHit.HitToi;
	OutHit.Point         = Final.PointOnShape;
	OutHit.Normal        = Final.Normal;
	OutHit.SurfaceType   = Final.SurfaceType;
	OutHit.UserTag       = Final.UserTag;
	OutHit.ChannelType   = Final.ChannelType;
	OutHit.EntityType    = Final.EntityType;
	OutHit.Box           = Final.Box;
	OutHit.Mesh          = Final.Mesh;
	OutHit.Heightfield   = Final.Heightfield;
	OutHit.Body          = Final.Body;
	return true;
}

// ── overlap queries ────────────────────────────────────────────────────────────────────────────

std::size_t FPhysicsModule::CollectOverlapsUnlocked(const PhysicsNarrowPhase::FConvexShape& QueryShape,
	const FVec3& QueryPosition, const FQuat& QueryRotation, ECollisionChannelType Channel,
	std::uint32_t LayerMask, std::vector<FPhysicsOverlapHit>& Out) const
{
	Out.clear();
	if (!QueryShape.bValid)
	{
		return 0;
	}

	FVec3 Min;
	FVec3 Max;
	PhysicsNarrowPhase::ComputeShapeBounds(QueryShape, QueryPosition, QueryRotation, Min, Max);

	const auto Allows = [this, Channel, LayerMask](ECollisionChannelType ObjectChannel,
		std::uint32_t ObjectMask) -> bool
	{
		return ChannelAllowsUnlocked(Channel, ObjectChannel, ObjectMask, LayerMask);
	};

	// The contact test is the SAME manifold kernel the solver uses, so an overlap reports the depth and
	// the normal the solver would apply -- not a second, subtly different distance estimate.
	const auto MakeHit = [&](const PhysicsNarrowPhase::FConvexShape& TargetShape,
		const FVec3& TargetPosition, const FQuat& TargetRotation) -> bool
	{
		FContactManifold Manifold;
		if (!PhysicsNarrowPhase::BuildContactManifold(QueryShape, QueryPosition, QueryRotation,
				TargetShape, TargetPosition, TargetRotation, Manifold))
		{
			return false;
		}
		FPhysicsOverlapHit Hit;
		std::memset(static_cast<void*>(&Hit), 0, sizeof(Hit));
		Hit.Depth    = (Manifold.ContactCount > 0u) ? Manifold.Points[0].Depth : 0.0f;
		Hit.Normal   = -Manifold.Normal; // push the QUERY volume out
		Hit.Point    = (Manifold.ContactCount > 0u) ? Manifold.Points[0].Position
		                                           : ((QueryPosition + TargetPosition) * 0.5f);
		Out.push_back(Hit);
		return true;
	};

	// 1. static boxes.
	std::vector<std::uint32_t> BoxCandidates;
	ForEachBoxInRange(Min.X, Min.Z, Max.X, Max.Z, [&BoxCandidates](std::uint32_t SlotIndex)
	{
		BoxCandidates.push_back(SlotIndex);
	});
	std::sort(BoxCandidates.begin(), BoxCandidates.end());
	BoxCandidates.erase(std::unique(BoxCandidates.begin(), BoxCandidates.end()), BoxCandidates.end());

	for (const std::uint32_t SlotIndex : BoxCandidates)
	{
		const FPhysicsBoxSlot& Slot = SlotAt(SlotIndex);
		if (!Slot.bUsed || !Allows(Slot.Desc.ChannelType, Slot.Desc.LayerMask)
			|| Slot.Desc.Max.Y < Min.Y || Slot.Desc.Min.Y > Max.Y)
		{
			continue;
		}
		const PhysicsNarrowPhase::FConvexShape BoxShape =
			PhysicsNarrowPhase::MakeBoxShape(BoxHalfExtents(Slot.Desc));
		if (!MakeHit(BoxShape, BoxCentre(Slot.Desc), FQuat{}))
		{
			continue;
		}
		FPhysicsOverlapHit& Hit = Out.back();
		Hit.EntityType  = EPhysicsOverlapEntityType::StaticBox;
		Hit.Box         = FPhysicsBoxHandle{ SlotIndex, Slot.Generation };
		Hit.ChannelType = Slot.Desc.ChannelType;
		Hit.SurfaceType = Slot.Desc.SurfaceType;
		Hit.UserTag     = Slot.Desc.UserTag;
	}

	// 2. static triangle meshes (one hit per mesh, however many of its triangles are inside).
	std::vector<std::uint32_t> MeshCandidates;
	ForEachMeshInRange(Min.X, Min.Z, Max.X, Max.Z, [&MeshCandidates](std::uint32_t SlotIndex)
	{
		MeshCandidates.push_back(SlotIndex);
	});
	std::sort(MeshCandidates.begin(), MeshCandidates.end());
	MeshCandidates.erase(std::unique(MeshCandidates.begin(), MeshCandidates.end()),
		MeshCandidates.end());

	for (const std::uint32_t SlotIndex : MeshCandidates)
	{
		const FStaticTriangleMesh& Mesh = MeshAt(SlotIndex);
		if (!Mesh.bUsed || !Allows(Mesh.ChannelType, Mesh.LayerMask))
		{
			continue;
		}
		bool bHitMesh = false;
		ForEachMeshTriangleInRange(Mesh, Min, Max,
			[&](const FVec3& V0, const FVec3& V1, const FVec3& V2)
			{
				if (bHitMesh)
				{
					return;
				}
				const PhysicsNarrowPhase::FConvexShape Triangle =
					PhysicsNarrowPhase::MakeTriangleShape(V0, V1, V2);
				bHitMesh = MakeHit(Triangle, FVec3{}, FQuat{});
			});
		if (!bHitMesh)
		{
			continue;
		}
		FPhysicsOverlapHit& Hit = Out.back();
		Hit.EntityType  = EPhysicsOverlapEntityType::StaticTriangleMesh;
		Hit.Mesh        = FPhysicsMeshHandle{ SlotIndex, Mesh.Generation };
		Hit.ChannelType = Mesh.ChannelType;
		Hit.SurfaceType = Mesh.SurfaceType;
		Hit.UserTag     = Mesh.UserTag;
	}

	// 3. static height fields: the footprint surface the character controller and a raycast both see.
	for (std::uint32_t SlotIndex = 1; SlotIndex <= Heightfields.size(); ++SlotIndex)
	{
		const FStaticHeightfield& Field = HeightfieldAt(SlotIndex);
		if (!Field.bUsed || !Allows(Field.ChannelType, Field.LayerMask))
		{
			continue;
		}
		const float FieldMinX = Field.Origin.X;
		const float FieldMinZ = Field.Origin.Z;
		const float FieldMaxX = Field.Origin.X
			+ (Field.CellSizeX * static_cast<float>(Field.CellCountX()));
		const float FieldMaxZ = Field.Origin.Z
			+ (Field.CellSizeZ * static_cast<float>(Field.CellCountZ()));
		if (Max.X < FieldMinX || Min.X > FieldMaxX || Max.Z < FieldMinZ || Min.Z > FieldMaxZ)
		{
			continue;
		}
		const float FootprintRadius = 0.5f * (std::max)(Max.X - Min.X, Max.Z - Min.Z);
		float       SurfaceTop      = 0.0f;
		ESurfaceType SurfaceType    = ESurfaceType::Concrete;
		if (!HeightfieldSurfaceInFootprint(FVec3{ QueryPosition.X, 0.0f, QueryPosition.Z },
				FootprintRadius, LayerMask, SurfaceTop, SurfaceType))
		{
			continue;
		}
		if (SurfaceTop < Min.Y || SurfaceTop > Max.Y)
		{
			continue;
		}
		FPhysicsOverlapHit Hit;
		std::memset(static_cast<void*>(&Hit), 0, sizeof(Hit));
		Hit.EntityType  = EPhysicsOverlapEntityType::StaticHeightfield;
		Hit.Heightfield = FPhysicsHeightfieldHandle{ SlotIndex, Field.Generation };
		Hit.ChannelType = Field.ChannelType;
		Hit.SurfaceType = Field.SurfaceType;
		Hit.UserTag     = Field.UserTag;
		Hit.Depth       = (std::min)((std::max)(Max.Y - SurfaceTop, 0.0f),
			(std::max)(SurfaceTop - Min.Y, 0.0f));
		Hit.Point    = FVec3{ QueryPosition.X, SurfaceTop, QueryPosition.Z };
		Hit.Normal   = FVec3{ 0.0f, 1.0f, 0.0f };
		Out.push_back(Hit);
	}

	// 4. trigger volumes.
	for (std::uint32_t SlotIndex = 1; SlotIndex <= Triggers.size(); ++SlotIndex)
	{
		const FTriggerSlot& Trigger = Triggers[static_cast<std::size_t>(SlotIndex - 1u)];
		if (!Trigger.bUsed || !Allows(Trigger.ChannelType, Trigger.LayerMask))
		{
			continue;
		}
		if (!MakeHit(Trigger.Shape, Trigger.Position, Trigger.Rotation))
		{
			continue;
		}
		FPhysicsOverlapHit& Hit = Out.back();
		Hit.EntityType  = EPhysicsOverlapEntityType::TriggerVolume;
		Hit.Trigger     = FPhysicsTriggerHandle{ SlotIndex, Trigger.Generation };
		Hit.ChannelType = Trigger.ChannelType;
		Hit.UserTag     = Trigger.UserTag;
	}

	// 5. dynamic rigid bodies.
	for (std::uint32_t SlotIndex = 1; SlotIndex <= RigidBodies.size(); ++SlotIndex)
	{
		const FRigidBodySlot& Body = RigidBodies[static_cast<std::size_t>(SlotIndex - 1u)];
		if (!Body.bUsed || !Allows(Body.ChannelType, Body.LayerMask))
		{
			continue;
		}
		if (!MakeHit(Body.Shape, Body.Position, Body.Rotation))
		{
			continue;
		}
		FPhysicsOverlapHit& Hit = Out.back();
		Hit.EntityType  = EPhysicsOverlapEntityType::RigidBody;
		Hit.Body        = FPhysicsRigidBodyHandle{ SlotIndex, Body.Generation };
		Hit.ChannelType = Body.ChannelType;
		Hit.SurfaceType = Body.SurfaceType;
		Hit.UserTag     = Body.UserTag;
	}

	// Deterministic order: entity type, then ascending entity index. Two identical queries therefore
	// return byte-identical arrays, which is what the Sandbox determinism gate compares.
	const auto HandleIndexOf = [](const FPhysicsOverlapHit& Hit) -> std::uint32_t
	{
		switch (Hit.EntityType)
		{
		case EPhysicsOverlapEntityType::StaticBox:
			return Hit.Box.Index;
		case EPhysicsOverlapEntityType::StaticTriangleMesh:
			return Hit.Mesh.Index;
		case EPhysicsOverlapEntityType::StaticHeightfield:
			return Hit.Heightfield.Index;
		case EPhysicsOverlapEntityType::TriggerVolume:
			return Hit.Trigger.Index;
		case EPhysicsOverlapEntityType::RigidBody:
		default:
			return Hit.Body.Index;
		}
	};
	std::sort(Out.begin(), Out.end(), [&HandleIndexOf](const FPhysicsOverlapHit& Left,
		const FPhysicsOverlapHit& Right)
	{
		if (Left.EntityType != Right.EntityType)
		{
			return static_cast<std::uint8_t>(Left.EntityType)
				< static_cast<std::uint8_t>(Right.EntityType);
		}
		return HandleIndexOf(Left) < HandleIndexOf(Right);
	});

	return Out.size();
}

std::size_t FPhysicsModule::OverlapSphere(const FVec3& Center, float Radius,
	std::span<FPhysicsOverlapHit> OutHits, ECollisionChannelType Channel,
	std::uint32_t LayerMask) const
{
	FPhysicsShapeDesc Shape;
	Shape.ShapeType = EPhysicsShapeType::Sphere;
	Shape.Radius    = Radius;

	PhysicsNarrowPhase::FConvexShape Convex;
	if (!PhysicsNarrowPhase::MakeConvexShape(Shape, Convex) || !IsFinite3(Center))
	{
		return 0;
	}

	const std::shared_lock Lock(Mutex);
	std::vector<FPhysicsOverlapHit> Hits;
	const std::size_t               Total = CollectOverlapsUnlocked(Convex, Center, FQuat{}, Channel,
		LayerMask, Hits);
	const std::size_t               Written = (std::min)(Total, OutHits.size());
	if (Written > 0u)
	{
		// Zero the caller's storage (padding included) before writing, so two identical overlap queries
		// produce byte-identical arrays -- the determinism gate compares them with memcmp.
		std::memset(static_cast<void*>(OutHits.data()), 0, Written * sizeof(FPhysicsOverlapHit));
		for (std::size_t Index = 0; Index < Written; ++Index)
		{
			OutHits[Index] = Hits[Index];
		}
	}
	return Total;
}

std::size_t FPhysicsModule::OverlapBox(const FVec3& Center, const FVec3& HalfExtents,
	const FQuat& Rotation, std::span<FPhysicsOverlapHit> OutHits, ECollisionChannelType Channel,
	std::uint32_t LayerMask) const
{
	FPhysicsShapeDesc Shape;
	Shape.ShapeType   = EPhysicsShapeType::Box;
	Shape.HalfExtents = HalfExtents;

	PhysicsNarrowPhase::FConvexShape Convex;
	if (!PhysicsNarrowPhase::MakeConvexShape(Shape, Convex) || !IsFinite3(Center)
		|| !std::isfinite(Rotation.X) || !std::isfinite(Rotation.Y) || !std::isfinite(Rotation.Z)
		|| !std::isfinite(Rotation.W))
	{
		return 0;
	}

	const std::shared_lock Lock(Mutex);
	std::vector<FPhysicsOverlapHit> Hits;
	const std::size_t               Total = CollectOverlapsUnlocked(Convex, Center,
		Rotation.Normalized(), Channel, LayerMask, Hits);
	const std::size_t               Written = (std::min)(Total, OutHits.size());
	if (Written > 0u)
	{
		// Zero the caller's storage (padding included) before writing, so two identical overlap queries
		// produce byte-identical arrays -- the determinism gate compares them with memcmp.
		std::memset(static_cast<void*>(OutHits.data()), 0, Written * sizeof(FPhysicsOverlapHit));
		for (std::size_t Index = 0; Index < Written; ++Index)
		{
			OutHits[Index] = Hits[Index];
		}
	}
	return Total;
}

std::size_t FPhysicsModule::OverlapCapsule(const FVec3& SegmentA, const FVec3& SegmentB,
	float Radius, std::span<FPhysicsOverlapHit> OutHits, ECollisionChannelType Channel,
	std::uint32_t LayerMask) const
{
	if (!IsFinite3(SegmentA) || !IsFinite3(SegmentB) || !(Radius > 0.0f))
	{
		return 0;
	}
	const FVec3 Axis = SegmentB - SegmentA;
	FPhysicsShapeDesc Shape;
	Shape.ShapeType  = EPhysicsShapeType::Capsule;
	Shape.Radius     = Radius;
	Shape.HalfHeight = 0.5f * Axis.Length();

	PhysicsNarrowPhase::FConvexShape Convex;
	if (!PhysicsNarrowPhase::MakeConvexShape(Shape, Convex))
	{
		return 0;
	}
	const FVec3 Centre   = (SegmentA + SegmentB) * 0.5f;
	const FQuat Rotation = RotationFromUp(Axis);

	const std::shared_lock Lock(Mutex);
	std::vector<FPhysicsOverlapHit> Hits;
	const std::size_t               Total = CollectOverlapsUnlocked(Convex, Centre, Rotation, Channel,
		LayerMask, Hits);
	const std::size_t               Written = (std::min)(Total, OutHits.size());
	if (Written > 0u)
	{
		// Zero the caller's storage (padding included) before writing, so two identical overlap queries
		// produce byte-identical arrays -- the determinism gate compares them with memcmp.
		std::memset(static_cast<void*>(OutHits.data()), 0, Written * sizeof(FPhysicsOverlapHit));
		for (std::size_t Index = 0; Index < Written; ++Index)
		{
			OutHits[Index] = Hits[Index];
		}
	}
	return Total;
}

// ── trigger volumes ───────────────────────────────────────────────────────────────────────────

const FTriggerSlot* FPhysicsModule::TriggerAtUnlocked(FPhysicsTriggerHandle Handle) const noexcept
{
	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > Triggers.size())
	{
		return nullptr;
	}
	const FTriggerSlot& Slot = Triggers[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Slot.bUsed || Slot.Generation != Handle.Generation)
	{
		return nullptr;
	}
	return &Slot;
}

FPhysicsTriggerHandle FPhysicsModule::AddTriggerVolume(const FTriggerVolumeDesc& Desc)
{
	PhysicsNarrowPhase::FConvexShape Shape;
	if (!PhysicsNarrowPhase::MakeConvexShape(Desc.Shape, Shape) || !IsFinite3(Desc.Position))
	{
		return FPhysicsTriggerHandle{};
	}
	if (!std::isfinite(Desc.Rotation.X) || !std::isfinite(Desc.Rotation.Y)
		|| !std::isfinite(Desc.Rotation.Z) || !std::isfinite(Desc.Rotation.W))
	{
		return FPhysicsTriggerHandle{};
	}

	const std::unique_lock Lock(Mutex);

	std::uint32_t SlotIndex = 0;
	if (!FreeTriggerSlots.empty())
	{
		SlotIndex = FreeTriggerSlots.back();
		FreeTriggerSlots.pop_back();
	}
	else
	{
		Triggers.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(Triggers.size());
	}

	FTriggerSlot& Target = Triggers[static_cast<std::size_t>(SlotIndex - 1u)];
	Target.Shape            = Shape;
	Target.Position         = Desc.Position;
	Target.Rotation         = Desc.Rotation.Normalized();
	Target.ChannelType      = Desc.ChannelType;
	Target.LayerMask        = Desc.LayerMask;
	Target.UserTag          = Desc.UserTag;
	Target.bTestRigidBodies = Desc.bTestRigidBodies;
	Target.bTestStaticBoxes = Desc.bTestStaticBoxes;
	Target.PreviousBodies.clear();
	Target.PreviousBoxes.clear();
	Target.bUsed = true;
	++LiveTriggerCount;

	FPhysicsTriggerHandle Handle;
	Handle.Index      = SlotIndex;
	Handle.Generation = Target.Generation;
	return Handle;
}

bool FPhysicsModule::RemoveTriggerVolume(FPhysicsTriggerHandle Handle)
{
	const std::unique_lock Lock(Mutex);

	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > Triggers.size())
	{
		return false;
	}
	FTriggerSlot& Target = Triggers[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Target.bUsed || Target.Generation != Handle.Generation)
	{
		return false;
	}

	// Every body still listed as "inside" gets an EXIT on the next query (its key outlives the trigger),
	// so a caller's on-exit handler still fires exactly once when a trigger is deleted under a body.
	for (const std::uint64_t Key : Target.PreviousBodies)
	{
		FPhysicsTriggerEvent Event;
		Event.Trigger       = Handle;
		Event.TriggerUserTag = Target.UserTag;
		Event.EventType      = EPhysicsTriggerEventType::Exit;
		Event.EntityType     = EPhysicsOverlapEntityType::RigidBody;
		Event.Body           = FPhysicsRigidBodyHandle{ static_cast<std::uint32_t>(Key >> 32),
			static_cast<std::uint32_t>(Key & 0xFFFFFFFFu) };
		TriggerEvents.push_back(Event);
	}
	for (const std::uint64_t Key : Target.PreviousBoxes)
	{
		FPhysicsTriggerEvent Event;
		Event.Trigger        = Handle;
		Event.TriggerUserTag = Target.UserTag;
		Event.EventType      = EPhysicsTriggerEventType::Exit;
		Event.EntityType     = EPhysicsOverlapEntityType::StaticBox;
		Event.Box            = FPhysicsBoxHandle{ static_cast<std::uint32_t>(Key >> 32),
			static_cast<std::uint32_t>(Key & 0xFFFFFFFFu) };
		TriggerEvents.push_back(Event);
	}

	Target.PreviousBodies.clear();
	Target.PreviousBoxes.clear();
	Target.bUsed = false;
	++Target.Generation;
	FreeTriggerSlots.push_back(Handle.Index);
	--LiveTriggerCount;
	return true;
}

std::size_t FPhysicsModule::GetTriggerVolumeCount() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return LiveTriggerCount;
}

std::size_t FPhysicsModule::QueryTriggerEvents(std::span<FPhysicsTriggerEvent> OutEvents)
{
	const std::unique_lock Lock(Mutex);

	// The removal-time EXIT events buffered by `RemoveTriggerVolume` come FIRST, then this query's own
	// transitions: a caller that polls once per frame therefore sees every exit exactly once.
	std::vector<FPhysicsTriggerEvent> Events;
	Events.swap(TriggerEvents);

	for (std::uint32_t SlotIndex = 1; SlotIndex <= Triggers.size(); ++SlotIndex)
	{
		FTriggerSlot& Trigger = Triggers[static_cast<std::size_t>(SlotIndex - 1u)];
		if (!Trigger.bUsed)
		{
			continue;
		}
		const FPhysicsTriggerHandle Handle{ SlotIndex, Trigger.Generation };

		// The current membership, in ascending slot order (deterministic by construction).
		std::vector<std::uint64_t> CurrentBodies;
		if (Trigger.bTestRigidBodies)
		{
			for (std::uint32_t BodyIndex = 1; BodyIndex <= RigidBodies.size(); ++BodyIndex)
			{
				const FRigidBodySlot& Body = RigidBodies[static_cast<std::size_t>(BodyIndex - 1u)];
				if (!Body.bUsed
					|| !ChannelAllowsUnlocked(Trigger.ChannelType, Body.ChannelType, Body.LayerMask,
						Trigger.LayerMask))
				{
					continue;
				}
				FContactManifold Manifold;
				if (PhysicsNarrowPhase::BuildContactManifold(Trigger.Shape, Trigger.Position,
						Trigger.Rotation, Body.Shape, Body.Position, Body.Rotation, Manifold))
				{
					CurrentBodies.push_back(MakeMembershipKey(BodyIndex, Body.Generation));
				}
			}
		}

		std::vector<std::uint64_t> CurrentBoxes;
		if (Trigger.bTestStaticBoxes)
		{
			for (std::uint32_t BoxIndex = 1; BoxIndex <= Boxes.size(); ++BoxIndex)
			{
				const FPhysicsBoxSlot& Box = Boxes[static_cast<std::size_t>(BoxIndex - 1u)];
				if (!Box.bUsed
					|| !ChannelAllowsUnlocked(Trigger.ChannelType, Box.Desc.ChannelType,
						Box.Desc.LayerMask, Trigger.LayerMask))
				{
					continue;
				}
				const PhysicsNarrowPhase::FConvexShape BoxShape =
					PhysicsNarrowPhase::MakeBoxShape(BoxHalfExtents(Box.Desc));
				FContactManifold Manifold;
				if (PhysicsNarrowPhase::BuildContactManifold(Trigger.Shape, Trigger.Position,
						Trigger.Rotation, BoxShape, BoxCentre(Box.Desc), FQuat{}, Manifold))
				{
					CurrentBoxes.push_back(MakeMembershipKey(BoxIndex, Box.Generation));
				}
			}
		}

		// ENTER / STAY: everything inside now, in ascending key order (= ascending entity index).
		for (const std::uint64_t Key : CurrentBodies)
		{
			bool bWasInside = false;
			for (const std::uint64_t Previous : Trigger.PreviousBodies)
			{
				if (Previous == Key)
				{
					bWasInside = true;
					break;
				}
			}
			FPhysicsTriggerEvent Event;
			std::memset(static_cast<void*>(&Event), 0, sizeof(Event));
			Event.Trigger        = Handle;
			Event.TriggerUserTag = Trigger.UserTag;
			Event.EventType      = bWasInside ? EPhysicsTriggerEventType::Stay
			                                 : EPhysicsTriggerEventType::Enter;
			Event.EntityType     = EPhysicsOverlapEntityType::RigidBody;
			Event.Body           = FPhysicsRigidBodyHandle{ static_cast<std::uint32_t>(Key >> 32),
				static_cast<std::uint32_t>(Key & 0xFFFFFFFFu) };
			const FRigidBodySlot* Body = nullptr;
			if (Event.Body.Index != 0
				&& static_cast<std::size_t>(Event.Body.Index) <= RigidBodies.size())
			{
				const FRigidBodySlot& Candidate =
					RigidBodies[static_cast<std::size_t>(Event.Body.Index - 1u)];
				if (Candidate.bUsed && Candidate.Generation == Event.Body.Generation)
				{
					Body = &Candidate;
				}
			}
			Event.ChannelType = (Body != nullptr) ? Body->ChannelType
			                                     : ECollisionChannelType::WorldDynamic;
			Event.UserTag     = (Body != nullptr) ? Body->UserTag : 0u;
			Events.push_back(Event);
		}

		// EXIT: everything that was inside and is not any more (removed, or it walked out).
		for (const std::uint64_t Previous : Trigger.PreviousBodies)
		{
			bool bStillInside = false;
			for (const std::uint64_t Key : CurrentBodies)
			{
				if (Previous == Key)
				{
					bStillInside = true;
					break;
				}
			}
			if (bStillInside)
			{
				continue;
			}
			FPhysicsTriggerEvent Event;
			std::memset(static_cast<void*>(&Event), 0, sizeof(Event));
			Event.Trigger        = Handle;
			Event.TriggerUserTag = Trigger.UserTag;
			Event.EventType      = EPhysicsTriggerEventType::Exit;
			Event.EntityType     = EPhysicsOverlapEntityType::RigidBody;
			Event.Body           = FPhysicsRigidBodyHandle{ static_cast<std::uint32_t>(Previous >> 32),
				static_cast<std::uint32_t>(Previous & 0xFFFFFFFFu) };
			Events.push_back(Event);
		}

		for (const std::uint64_t Key : CurrentBoxes)
		{
			bool bWasInside = false;
			for (const std::uint64_t Previous : Trigger.PreviousBoxes)
			{
				if (Previous == Key)
				{
					bWasInside = true;
					break;
				}
			}
			FPhysicsTriggerEvent Event;
			std::memset(static_cast<void*>(&Event), 0, sizeof(Event));
			Event.Trigger        = Handle;
			Event.TriggerUserTag = Trigger.UserTag;
			Event.EventType      = bWasInside ? EPhysicsTriggerEventType::Stay
			                                 : EPhysicsTriggerEventType::Enter;
			Event.EntityType     = EPhysicsOverlapEntityType::StaticBox;
			Event.Box            = FPhysicsBoxHandle{ static_cast<std::uint32_t>(Key >> 32),
				static_cast<std::uint32_t>(Key & 0xFFFFFFFFu) };
			// Echo the box's own channel / tag while the box is still alive (an EXIT after a removal has
			// no live slot to read, and then the defaults are the honest answer).
			if (Event.Box.Index != 0 && static_cast<std::size_t>(Event.Box.Index) <= Boxes.size())
			{
				const FPhysicsBoxSlot& WatchedBox = Boxes[static_cast<std::size_t>(Event.Box.Index - 1u)];
				if (WatchedBox.bUsed && WatchedBox.Generation == Event.Box.Generation)
				{
					Event.ChannelType = WatchedBox.Desc.ChannelType;
					Event.UserTag     = WatchedBox.Desc.UserTag;
				}
			}
			Events.push_back(Event);
		}
		for (const std::uint64_t Previous : Trigger.PreviousBoxes)
		{
			bool bStillInside = false;
			for (const std::uint64_t Key : CurrentBoxes)
			{
				if (Previous == Key)
				{
					bStillInside = true;
					break;
				}
			}
			if (bStillInside)
			{
				continue;
			}
			FPhysicsTriggerEvent Event;
			std::memset(static_cast<void*>(&Event), 0, sizeof(Event));
			Event.Trigger        = Handle;
			Event.TriggerUserTag = Trigger.UserTag;
			Event.EventType      = EPhysicsTriggerEventType::Exit;
			Event.EntityType     = EPhysicsOverlapEntityType::StaticBox;
			Event.Box            = FPhysicsBoxHandle{ static_cast<std::uint32_t>(Previous >> 32),
				static_cast<std::uint32_t>(Previous & 0xFFFFFFFFu) };
			Events.push_back(Event);
		}

		Trigger.PreviousBodies = CurrentBodies;
		Trigger.PreviousBoxes  = CurrentBoxes;
	}

	// The buffer handed back to the caller is the priority queue for the NEXT call: it starts empty, so a
	// buffered exit is never delivered twice.
	TriggerEvents.clear();

	const std::size_t Written = (std::min)(Events.size(), OutEvents.size());
	if (Written > 0u)
	{
		// Zero the caller's storage (padding included) so two identical runs are byte-comparable.
		std::memset(static_cast<void*>(OutEvents.data()), 0, Written * sizeof(FPhysicsTriggerEvent));
		for (std::size_t Index = 0; Index < Written; ++Index)
		{
			OutEvents[Index] = Events[Index];
		}
	}
	return Events.size();
}


// ── rigid bodies: storage ─────────────────────────────────────────────────────────────────────

const FRigidBodySlot* FPhysicsModule::BodyAtUnlocked(FPhysicsRigidBodyHandle Handle) const noexcept
{
	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > RigidBodies.size())
	{
		return nullptr;
	}
	const FRigidBodySlot& Slot = RigidBodies[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Slot.bUsed || Slot.Generation != Handle.Generation)
	{
		return nullptr;
	}
	return &Slot;
}

FRigidBodySlot* FPhysicsModule::MutableBodyAtUnlocked(FPhysicsRigidBodyHandle Handle) noexcept
{
	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > RigidBodies.size())
	{
		return nullptr;
	}
	FRigidBodySlot& Slot = RigidBodies[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Slot.bUsed || Slot.Generation != Handle.Generation)
	{
		return nullptr;
	}
	return &Slot;
}

FPhysicsRigidBodyHandle FPhysicsModule::AddRigidBody(const FRigidBodyDesc& Desc)
{
	PhysicsNarrowPhase::FConvexShape Shape;
	if (!PhysicsNarrowPhase::MakeConvexShape(Desc.Shape, Shape))
	{
		return FPhysicsRigidBodyHandle{};
	}
	if (!IsFinite3(Desc.Position) || !IsFinite3(Desc.LinearVelocity)
		|| !IsFinite3(Desc.AngularVelocity) || !std::isfinite(Desc.Mass)
		|| !std::isfinite(Desc.GravityScale) || !std::isfinite(Desc.LinearDamping)
		|| !std::isfinite(Desc.AngularDamping))
	{
		// A5 doctrine, applied to the rigid-body door: a descriptor that is not a set of real numbers is
		// REFUSED and COUNTED, never repaired. It returns an invalid handle and inserts nothing, so the
		// caller's own state is the only state that exists.
		const std::uint64_t Refusals = RejectedRigidBodyDescCount.fetch_add(1u) + 1u;
		if (Refusals == 1u || (Refusals % KCharacterConfigRejectLogStride) == 0u)
		{
			MAHO_LOG_WARN("Physics",
				"AddRigidBody REFUSED a rigid-body descriptor ({} refusal(s) so far): mass {}, gravity scale {}, "
				"linear damping {} -- a body that cannot exist is not created",
				Refusals, static_cast<double>(Desc.Mass), static_cast<double>(Desc.GravityScale),
				static_cast<double>(Desc.LinearDamping));
		}
		return FPhysicsRigidBodyHandle{};
	}

	const std::unique_lock Lock(Mutex);

	const FPhysicsMaterialDesc                Material = ResolveMaterialUnlocked(Desc.Material);
	const PhysicsNarrowPhase::FMassProperties Properties =
		PhysicsNarrowPhase::ComputeMassProperties(Shape, Material.Density, Desc.Mass);

	std::uint32_t SlotIndex = 0;
	if (!FreeRigidBodySlots.empty())
	{
		SlotIndex = FreeRigidBodySlots.back();
		FreeRigidBodySlots.pop_back();
	}
	else
	{
		RigidBodies.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(RigidBodies.size());
	}

	FRigidBodySlot& Target        = RigidBodies[static_cast<std::size_t>(SlotIndex - 1u)];
	Target.Shape                  = Shape;
	Target.Position               = Desc.Position;
	Target.Rotation               = Desc.Rotation.Normalized();
	Target.LinearVelocity         = Desc.LinearVelocity;
	Target.AngularVelocity        = Desc.AngularVelocity;
	Target.Mass                   = Properties.Mass;
	Target.InvMass                = (Properties.Mass > 0.0f) ? (1.0f / Properties.Mass) : 0.0f;
	Target.InertiaDiagonal        = Properties.InertiaDiagonal;
	Target.InvInertiaDiagonal     = FVec3{
		(Properties.InertiaDiagonal.X > 0.0f) ? (1.0f / Properties.InertiaDiagonal.X) : 0.0f,
		(Properties.InertiaDiagonal.Y > 0.0f) ? (1.0f / Properties.InertiaDiagonal.Y) : 0.0f,
		(Properties.InertiaDiagonal.Z > 0.0f) ? (1.0f / Properties.InertiaDiagonal.Z) : 0.0f };
	Target.Material        = Desc.Material;
	Target.ChannelType     = Desc.ChannelType;
	Target.LayerMask       = Desc.LayerMask;
	Target.UserTag         = Desc.UserTag;
	Target.SurfaceType     = Desc.SurfaceType;
	// `GravityScale` is CALLER data with NO authoring domain to be clamped into: UE's `Gravity` declares no
	// `ClampMin`/`UIMax` (`CharacterMovementComponent.h:153-155`) precisely because gravity is signed, so the
	// only rule is "a real number" -- which the finiteness refusal above already enforces. The clamp that used
	// to stand here (`[-4, 4]`) silently rewrote an authored inverted gravity of `-9` into `-4` and made the
	// rigid-body door disagree with the character door about the same quantity (`IPhysics.h:499`). The value
	// is now used EXACTLY as authored, and a hostile one is refused rather than rescaled.
	Target.GravityScale    = Desc.GravityScale;
	Target.LinearDamping   = (std::max)(Desc.LinearDamping, 0.0f);
	Target.AngularDamping  = (std::max)(Desc.AngularDamping, 0.0f);
	Target.bEnableCcd      = Desc.bEnableCcd;
	Target.bAllowSleep     = Desc.bAllowSleep;
	Target.bSleeping       = false;
	Target.SleepTimer      = 0.0f;
	Target.bOnGround       = false;
	Target.GroundNormal    = FVec3{ 0.0f, 1.0f, 0.0f };
	Target.GroundSurfaceType = ESurfaceType::Concrete;
	Target.GroundUserTag     = 0;
	Target.ContactCount      = 0;
	Target.CcdSweepCount     = 0;
	Target.bUsed             = true;
	++LiveRigidBodyCount;

	FPhysicsRigidBodyHandle Handle;
	Handle.Index      = SlotIndex;
	Handle.Generation = Target.Generation;
	return Handle;
}

bool FPhysicsModule::RemoveRigidBody(FPhysicsRigidBodyHandle Handle)
{
	const std::unique_lock Lock(Mutex);

	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > RigidBodies.size())
	{
		return false;
	}
	FRigidBodySlot& Target = RigidBodies[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Target.bUsed || Target.Generation != Handle.Generation)
	{
		return false;
	}
	Target.bUsed = false;
	++Target.Generation;
	FreeRigidBodySlots.push_back(Handle.Index);
	--LiveRigidBodyCount;
	return true;
}

bool FPhysicsModule::SetRigidBodyVelocity(FPhysicsRigidBodyHandle Handle,
	const FVec3& LinearVelocity, const FVec3& AngularVelocity)
{
	if (!IsFinite3(LinearVelocity) || !IsFinite3(AngularVelocity))
	{
		return false;
	}
	const std::unique_lock Lock(Mutex);
	FRigidBodySlot*        Body = MutableBodyAtUnlocked(Handle);
	if (Body == nullptr)
	{
		return false;
	}
	Body->LinearVelocity  = LinearVelocity;
	Body->AngularVelocity = AngularVelocity;
	Body->bSleeping       = false;
	Body->SleepTimer      = 0.0f;
	return true;
}

bool FPhysicsModule::ApplyRigidBodyImpulse(FPhysicsRigidBodyHandle Handle, const FVec3& Impulse,
	const FVec3& AtWorldPoint)
{
	if (!IsFinite3(Impulse) || !IsFinite3(AtWorldPoint))
	{
		return false;
	}
	const std::unique_lock Lock(Mutex);
	FRigidBodySlot*        Body = MutableBodyAtUnlocked(Handle);
	if (Body == nullptr)
	{
		return false;
	}

	Body->bSleeping  = false;
	Body->SleepTimer = 0.0f;
	Body->LinearVelocity += Impulse * Body->InvMass;

	const FVec3 Arm     = AtWorldPoint - Body->Position;
	const FVec3 Angular = Arm.Cross(Impulse);
	Body->AngularVelocity += ApplyInvInertia(Body->Rotation, Body->InvInertiaDiagonal, Angular);
	return true;
}

bool FPhysicsModule::GetRigidBodyState(FPhysicsRigidBodyHandle Handle,
	FRigidBodyState& OutState) const noexcept
{
	const std::shared_lock Lock(Mutex);
	const FRigidBodySlot*  Body = BodyAtUnlocked(Handle);
	if (Body == nullptr)
	{
		return false;
	}

	// Zero first (padding included): the determinism gate compares two runs of this struct with `memcmp`,
	// so the answer must not inherit whatever the caller's stack happened to hold. Every member is then
	// written explicitly below (never a whole-struct assignment, which would copy a padding back in).
	std::memset(static_cast<void*>(&OutState), 0, sizeof(OutState));
	OutState.Position          = Body->Position;
	OutState.Rotation          = Body->Rotation;
	OutState.LinearVelocity    = Body->LinearVelocity;
	OutState.AngularVelocity   = Body->AngularVelocity;
	OutState.Mass              = Body->Mass;
	OutState.InertiaDiagonal   = Body->InertiaDiagonal;
	OutState.bSleeping         = Body->bSleeping;
	OutState.bOnGround         = Body->bOnGround;
	OutState.SleepTimer        = Body->SleepTimer;
	OutState.GroundNormal      = Body->GroundNormal;
	OutState.GroundSurfaceType = Body->GroundSurfaceType;
	OutState.GroundUserTag     = Body->GroundUserTag;
	OutState.ContactCount      = Body->ContactCount;
	OutState.CcdSweepCount     = Body->CcdSweepCount;

	// Kinetic energy: `0.5 m |v|^2 + 0.5 w . I_world . w` -- the number a sleep gate can be defined on
	// (and the number a Sandbox test prints when a stack refuses to settle).
	const FVec3 LocalSpin = RotateInverse(Body->Rotation, Body->AngularVelocity);
	const FVec3 WorldSpin = Body->Rotation.RotateVector(FVec3{ LocalSpin.X * Body->InertiaDiagonal.X,
		LocalSpin.Y * Body->InertiaDiagonal.Y, LocalSpin.Z * Body->InertiaDiagonal.Z });
	OutState.KineticEnergy = (0.5f * Body->Mass * Body->LinearVelocity.LengthSq())
		+ (0.5f * Body->AngularVelocity.Dot(WorldSpin));
	return true;
}

std::size_t FPhysicsModule::GetRigidBodyCount() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return LiveRigidBodyCount;
}

void FPhysicsModule::WakeRigidBodyUnlocked(std::uint32_t BodyIndex)
{
	if (BodyIndex == 0 || static_cast<std::size_t>(BodyIndex) > RigidBodies.size())
	{
		return;
	}
	FRigidBodySlot& Body = RigidBodies[static_cast<std::size_t>(BodyIndex - 1u)];
	if (!Body.bUsed)
	{
		return;
	}
	Body.bSleeping  = false;
	Body.SleepTimer = 0.0f;
}

// ── rigid bodies: contact generation ─────────────────────────────────────────────────────────

namespace
{

/// @brief Turns one manifold into a solver constraint (anchors, friction basis, folded material).
void FillContactConstraint(FContactConstraint& Constraint, const FContactManifold& Manifold,
	const FPhysicsMaterialDesc& MaterialA, const FPhysicsMaterialDesc& MaterialB)
{
	Constraint.PointCount = (std::min)(Manifold.ContactCount, KMaxManifoldPoints);
	const FVec3 Normal   = Manifold.Normal.Normalized();
	const FVec3 Tangent0 = PhysicsNarrowPhase::PerpendicularAxis(Normal);
	const FVec3 Tangent1 = Normal.Cross(Tangent0).Normalized();

	// Both sides carry a combine rule; the STATIC / lower-index side's rule wins, which is the side a
	// designer authors the contact on (a ramp's "ice" rule, not the crate's "wood" rule).
	const float StaticFriction = CombineScalar(MaterialA.FrictionCombineType, MaterialA.StaticFriction,
		MaterialB.StaticFriction);
	const float DynamicFriction = CombineScalar(MaterialA.FrictionCombineType,
		MaterialA.DynamicFriction, MaterialB.DynamicFriction);
	const float Restitution = CombineScalar(MaterialA.RestitutionCombineType, MaterialA.Restitution,
		MaterialB.Restitution);

	for (std::uint32_t Index = 0; Index < Constraint.PointCount; ++Index)
	{
		FContactPointState& Point = Constraint.Points[Index];
		Point.Anchor          = Manifold.Points[Index].Position;
		Point.Normal          = Normal;
		Point.Depth           = Manifold.Points[Index].Depth;
		Point.Tangent[0]      = Tangent0;
		Point.Tangent[1]      = Tangent1;
		Point.StaticFriction  = StaticFriction;
		Point.DynamicFriction = DynamicFriction;
		Point.Restitution     = Restitution;
	}
}

} // namespace

void FPhysicsModule::CollectStaticContactManifoldsUnlocked(std::uint32_t BodyIndex,
	std::vector<FContactConstraint>& Out)
{
	if (BodyIndex == 0 || static_cast<std::size_t>(BodyIndex) > RigidBodies.size())
	{
		return;
	}
	FRigidBodySlot& Body = RigidBodies[static_cast<std::size_t>(BodyIndex - 1u)];
	if (!Body.bUsed)
	{
		return;
	}
	const FPhysicsMaterialDesc BodyMaterial = ResolveMaterialUnlocked(Body.Material);

	FVec3 Min;
	FVec3 Max;
	PhysicsNarrowPhase::ComputeShapeBounds(Body.Shape, Body.Position, Body.Rotation, Min, Max);
	Min -= FVec3{ KRigidBodyMargin, KRigidBodyMargin, KRigidBodyMargin };
	Max += FVec3{ KRigidBodyMargin, KRigidBodyMargin, KRigidBodyMargin };

	std::size_t Added = 0;

	// 1. static boxes.
	std::vector<std::uint32_t> BoxCandidates;
	ForEachBoxInRange(Min.X, Min.Z, Max.X, Max.Z, [&BoxCandidates](std::uint32_t SlotIndex)
	{
		BoxCandidates.push_back(SlotIndex);
	});
	std::sort(BoxCandidates.begin(), BoxCandidates.end());
	BoxCandidates.erase(std::unique(BoxCandidates.begin(), BoxCandidates.end()), BoxCandidates.end());

	for (const std::uint32_t SlotIndex : BoxCandidates)
	{
		if (Added >= KMaxStaticContactsPerBody)
		{
			return;
		}
		const FPhysicsBoxSlot& Box = SlotAt(SlotIndex);
		if (!Box.bUsed
			|| !ChannelAllowsUnlocked(Body.ChannelType, Box.Desc.ChannelType, Box.Desc.LayerMask,
				Body.LayerMask)
			|| ResponseUnlocked(Body.ChannelType, Box.Desc.ChannelType)
				!= ECollisionResponseType::Block)
		{
			continue;
		}
		if (Box.Desc.Max.Y < Min.Y || Box.Desc.Min.Y > Max.Y)
		{
			continue;
		}
		// The BOX is shape A and the BODY is shape B, so the manifold normal already points the way the
		// body has to move -- the solver never has to flip a sign here.
		const PhysicsNarrowPhase::FConvexShape BoxShape =
			PhysicsNarrowPhase::MakeBoxShape(BoxHalfExtents(Box.Desc));
		FContactManifold Manifold;
		if (!PhysicsNarrowPhase::BuildContactManifold(BoxShape, BoxCentre(Box.Desc), FQuat{}, Body.Shape,
				Body.Position, Body.Rotation, Manifold))
		{
			continue;
		}
		FContactConstraint Constraint;
		Constraint.BodyA       = 0;
		Constraint.BodyB       = BodyIndex;
		Constraint.Box         = FPhysicsBoxHandle{ SlotIndex, Box.Generation };
		Constraint.SurfaceType = Box.Desc.SurfaceType;
		Constraint.UserTag     = Box.Desc.UserTag;
		FillContactConstraint(Constraint, Manifold, ResolveMaterialUnlocked(Box.Desc.Material),
			BodyMaterial);
		Out.push_back(Constraint);
		++Added;

		if (Manifold.Normal.Y >= 0.7f)
		{
			Body.bOnGround         = true;
			Body.GroundNormal      = Manifold.Normal;
			Body.GroundSurfaceType = Box.Desc.SurfaceType;
			Body.GroundUserTag     = Box.Desc.UserTag;
		}
	}

	// 2. static triangle meshes.
	std::vector<std::uint32_t> MeshCandidates;
	ForEachMeshInRange(Min.X, Min.Z, Max.X, Max.Z, [&MeshCandidates](std::uint32_t SlotIndex)
	{
		MeshCandidates.push_back(SlotIndex);
	});
	std::sort(MeshCandidates.begin(), MeshCandidates.end());
	MeshCandidates.erase(std::unique(MeshCandidates.begin(), MeshCandidates.end()),
		MeshCandidates.end());

	for (const std::uint32_t SlotIndex : MeshCandidates)
	{
		if (Added >= KMaxStaticContactsPerBody)
		{
			return;
		}
		const FStaticTriangleMesh& Mesh = MeshAt(SlotIndex);
		if (!Mesh.bUsed
			|| !ChannelAllowsUnlocked(Body.ChannelType, Mesh.ChannelType, Mesh.LayerMask, Body.LayerMask)
			|| ResponseUnlocked(Body.ChannelType, Mesh.ChannelType) != ECollisionResponseType::Block)
		{
			continue;
		}
		ForEachMeshTriangleInRange(Mesh, Min, Max,
			[&](const FVec3& V0, const FVec3& V1, const FVec3& V2)
			{
				if (Added >= KMaxStaticContactsPerBody)
				{
					return;
				}
				const PhysicsNarrowPhase::FConvexShape Triangle =
					PhysicsNarrowPhase::MakeTriangleShape(V0, V1, V2);
				FContactManifold Manifold;
				if (!PhysicsNarrowPhase::BuildContactManifold(Triangle, FVec3{}, FQuat{}, Body.Shape,
						Body.Position, Body.Rotation, Manifold))
				{
					return;
				}
				FContactConstraint Constraint;
				Constraint.BodyA       = 0;
				Constraint.BodyB       = BodyIndex;
				Constraint.Mesh        = FPhysicsMeshHandle{ SlotIndex, Mesh.Generation };
				Constraint.SurfaceType = Mesh.SurfaceType;
				Constraint.UserTag     = Mesh.UserTag;
				FillContactConstraint(Constraint, Manifold, ResolveMaterialUnlocked(Mesh.Material),
					BodyMaterial);
				Out.push_back(Constraint);
				++Added;
				if (Manifold.Normal.Y >= 0.7f)
				{
					Body.bOnGround         = true;
					Body.GroundNormal      = Manifold.Normal;
					Body.GroundSurfaceType = Mesh.SurfaceType;
					Body.GroundUserTag     = Mesh.UserTag;
				}
			});
	}

	// 3. static height fields (the SAME two triangles per cell a raycast and the character walk on).
	for (std::uint32_t SlotIndex = 1; SlotIndex <= Heightfields.size(); ++SlotIndex)
	{
		if (Added >= KMaxStaticContactsPerBody)
		{
			return;
		}
		const FStaticHeightfield& Field = HeightfieldAt(SlotIndex);
		if (!Field.bUsed
			|| !ChannelAllowsUnlocked(Body.ChannelType, Field.ChannelType, Field.LayerMask,
				Body.LayerMask)
			|| ResponseUnlocked(Body.ChannelType, Field.ChannelType) != ECollisionResponseType::Block)
		{
			continue;
		}
		ForEachHeightfieldTriangleInRange(Field, Min.X, Min.Z, Max.X, Max.Z,
			[&](const FVec3& V0, const FVec3& V1, const FVec3& V2)
			{
				if (Added >= KMaxStaticContactsPerBody)
				{
					return;
				}
				const PhysicsNarrowPhase::FConvexShape Triangle =
					PhysicsNarrowPhase::MakeTriangleShape(V0, V1, V2);
				FContactManifold Manifold;
				if (!PhysicsNarrowPhase::BuildContactManifold(Triangle, FVec3{}, FQuat{}, Body.Shape,
						Body.Position, Body.Rotation, Manifold))
				{
					return;
				}
				FContactConstraint Constraint;
				Constraint.BodyA       = 0;
				Constraint.BodyB       = BodyIndex;
				Constraint.Heightfield = FPhysicsHeightfieldHandle{ SlotIndex, Field.Generation };
				Constraint.SurfaceType = Field.SurfaceType;
				Constraint.UserTag     = Field.UserTag;
				FillContactConstraint(Constraint, Manifold, ResolveMaterialUnlocked(Field.Material),
					BodyMaterial);
				Out.push_back(Constraint);
				++Added;
				if (Manifold.Normal.Y >= 0.7f)
				{
					Body.bOnGround         = true;
					Body.GroundNormal      = Manifold.Normal;
					Body.GroundSurfaceType = Field.SurfaceType;
					Body.GroundUserTag     = Field.UserTag;
				}
			});
	}
}

void FPhysicsModule::CollectBodyContactManifoldsUnlocked(std::uint32_t BodyAIndex,
	std::uint32_t BodyBIndex, std::vector<FContactConstraint>& Out)
{
	if (BodyAIndex == 0 || BodyBIndex == 0 || BodyAIndex == BodyBIndex
		|| static_cast<std::size_t>(BodyAIndex) > RigidBodies.size()
		|| static_cast<std::size_t>(BodyBIndex) > RigidBodies.size())
	{
		return;
	}
	FRigidBodySlot& BodyA = RigidBodies[static_cast<std::size_t>(BodyAIndex - 1u)];
	FRigidBodySlot& BodyB = RigidBodies[static_cast<std::size_t>(BodyBIndex - 1u)];
	if (!BodyA.bUsed || !BodyB.bUsed)
	{
		return;
	}
	if (BodyA.bSleeping && BodyB.bSleeping)
	{
		return; // two sleeping bodies cannot disturb each other: skipping them is what lets a stack rest
	}
	if (!ChannelAllowsUnlocked(BodyA.ChannelType, BodyB.ChannelType, BodyB.LayerMask, BodyA.LayerMask)
		|| ResponseUnlocked(BodyA.ChannelType, BodyB.ChannelType) != ECollisionResponseType::Block)
	{
		return;
	}

	// Broadphase: two bounding spheres that do not overlap cannot produce a manifold.
	const float RadiusSum = BodyA.Shape.BoundingRadius + BodyB.Shape.BoundingRadius + KRigidBodyMargin;
	if ((BodyA.Position - BodyB.Position).LengthSq() > (RadiusSum * RadiusSum))
	{
		return;
	}

	FContactManifold Manifold;
	if (!PhysicsNarrowPhase::BuildContactManifold(BodyA.Shape, BodyA.Position, BodyA.Rotation,
			BodyB.Shape, BodyB.Position, BodyB.Rotation, Manifold))
	{
		return;
	}

	FContactConstraint Constraint;
	Constraint.BodyA       = BodyAIndex;
	Constraint.BodyB       = BodyBIndex;
	Constraint.SurfaceType = BodyB.SurfaceType;
	Constraint.UserTag     = BodyB.UserTag;
	FillContactConstraint(Constraint, Manifold, ResolveMaterialUnlocked(BodyA.Material),
		ResolveMaterialUnlocked(BodyB.Material));
	Out.push_back(Constraint);

	if (Manifold.Normal.Y <= -0.7f || Manifold.Normal.Y >= 0.7f)
	{
		// A body standing on another body is "on ground" too (a crate pyramid is a floor).
		const bool      bBAboveA  = Manifold.Normal.Y >= 0.7f;
		FRigidBodySlot& Supported = bBAboveA ? BodyB : BodyA;
		FRigidBodySlot& Support   = bBAboveA ? BodyA : BodyB;
		Supported.bOnGround         = true;
		Supported.GroundNormal      = bBAboveA ? Manifold.Normal : -Manifold.Normal;
		Supported.GroundSurfaceType = Support.SurfaceType;
		Supported.GroundUserTag     = Support.UserTag;
	}

	// A fast neighbour wakes a parked body: a crate dropped onto a sleeping stack has to disturb it.
	const float SpeedA = BodyA.LinearVelocity.Length();
	const float SpeedB = BodyB.LinearVelocity.Length();
	if (BodyA.bSleeping && SpeedB > KWakeSpeedThreshold)
	{
		WakeRigidBodyUnlocked(BodyAIndex);
	}
	if (BodyB.bSleeping && SpeedA > KWakeSpeedThreshold)
	{
		WakeRigidBodyUnlocked(BodyBIndex);
	}
}

// ── rigid bodies: sequential-impulse solver ───────────────────────────────────────────────────

void FPhysicsModule::SolveContactConstraintsUnlocked(std::vector<FContactConstraint>& Constraints,
	float Dt)
{
	if (Constraints.empty() || !(Dt > 0.0f))
	{
		return;
	}
	const float InvDt = 1.0f / Dt;

	const auto EffectiveMass = [](float InvMassA, float InvMassB, const FVec3& InvInertiaA,
		const FQuat& RotationA, const FVec3& InvInertiaB, const FQuat& RotationB,
		const FVec3& ArmA, const FVec3& ArmB, const FVec3& Direction) -> float
	{
		const FVec3 AngularA = ArmA.Cross(Direction);
		const FVec3 AngularB = ArmB.Cross(Direction);
		const float TermA    = (InvMassA > 0.0f)
			? AngularA.Dot(ApplyInvInertia(RotationA, InvInertiaA, AngularA))
			: 0.0f;
		const float TermB    = (InvMassB > 0.0f)
			? AngularB.Dot(ApplyInvInertia(RotationB, InvInertiaB, AngularB))
			: 0.0f;
		return InvMassA + InvMassB + TermA + TermB;
	};

	for (int Iteration = 0; Iteration < KSolverIterations; ++Iteration)
	{
		for (FContactConstraint& Constraint : Constraints)
		{
			FRigidBodySlot* BodyA = (Constraint.BodyA != 0)
				? &RigidBodies[static_cast<std::size_t>(Constraint.BodyA - 1u)]
				: nullptr;
			FRigidBodySlot* BodyB = (Constraint.BodyB != 0)
				? &RigidBodies[static_cast<std::size_t>(Constraint.BodyB - 1u)]
				: nullptr;
			if (BodyB == nullptr)
			{
				continue;
			}
			// A sleeping body is an IMMOVABLE surface for the solver: its velocity is already zero, and
			// letting it receive impulses would restart the stack every time a neighbour twitches.
			const bool  bDynamicA = (BodyA != nullptr) && !BodyA->bSleeping;
			const bool  bDynamicB = !BodyB->bSleeping;
			const float InvMassA  = bDynamicA ? BodyA->InvMass : 0.0f;
			const float InvMassB  = bDynamicB ? BodyB->InvMass : 0.0f;
			const FVec3 InvInertiaA = bDynamicA ? BodyA->InvInertiaDiagonal : FVec3{};
			const FVec3 InvInertiaB = bDynamicB ? BodyB->InvInertiaDiagonal : FVec3{};
			const FQuat RotationA   = bDynamicA ? BodyA->Rotation : FQuat{};
			const FQuat RotationB   = bDynamicB ? BodyB->Rotation : FQuat{};
			const FVec3 PositionA   = bDynamicA ? BodyA->Position : FVec3{};
			const FVec3 PositionB   = bDynamicB ? BodyB->Position : FVec3{};

			for (std::uint32_t PointIndex = 0; PointIndex < Constraint.PointCount; ++PointIndex)
			{
				FContactPointState& Point = Constraint.Points[PointIndex];
				const FVec3         ArmA  = Point.Anchor - PositionA;
				const FVec3         ArmB  = Point.Anchor - PositionB;

				// ── normal impulse ────────────────────────────────────────────────────────────────
				const float EffectiveNormal = EffectiveMass(InvMassA, InvMassB, InvInertiaA, RotationA,
					InvInertiaB, RotationB, ArmA, ArmB, Point.Normal);
				if (!(EffectiveNormal > 0.0f))
				{
					continue;
				}

				const FVec3 VelocityA = bDynamicA
					? (BodyA->LinearVelocity + BodyA->AngularVelocity.Cross(ArmA))
					: FVec3{};
				const FVec3 VelocityB = bDynamicB
					? (BodyB->LinearVelocity + BodyB->AngularVelocity.Cross(ArmB))
					: FVec3{};
				const FVec3 Relative    = VelocityB - VelocityA;
				const float NormalSpeed = Relative.Dot(Point.Normal);

				const float Bias = (std::min)(
					KSolverBaumgarte * (std::max)(Point.Depth - KSolverPenetrationSlop, 0.0f) * InvDt,
					KSolverMaxBiasSpeed);
				const float RestitutionSpeed =
					(NormalSpeed < -KRestitutionThreshold) ? (-Point.Restitution * NormalSpeed) : 0.0f;
				const float TargetSpeed = (std::max)(Bias, RestitutionSpeed);

				float       Delta = -(NormalSpeed - TargetSpeed) / EffectiveNormal;
				const float Accumulated = (std::max)(Point.NormalImpulse + Delta, 0.0f);
				Delta              = Accumulated - Point.NormalImpulse;
				Point.NormalImpulse = Accumulated;
				if (Delta == 0.0f)
				{
					continue;
				}

				const FVec3 Impulse = Point.Normal * Delta;
				if (bDynamicB)
				{
					BodyB->LinearVelocity += Impulse * InvMassB;
					BodyB->AngularVelocity += ApplyInvInertia(RotationB, InvInertiaB,
						ArmB.Cross(Impulse));
				}
				if (bDynamicA)
				{
					BodyA->LinearVelocity -= Impulse * InvMassA;
					BodyA->AngularVelocity -= ApplyInvInertia(RotationA, InvInertiaA,
						ArmA.Cross(Impulse));
				}

				// ── friction (two tangents, clamped against the accumulated normal impulse) ──────
				for (int TangentIndex = 0; TangentIndex < 2; ++TangentIndex)
				{
					const FVec3& Tangent          = Point.Tangent[TangentIndex];
					const float  EffectiveTangent = EffectiveMass(InvMassA, InvMassB, InvInertiaA,
						RotationA, InvInertiaB, RotationB, ArmA, ArmB, Tangent);
					if (!(EffectiveTangent > 0.0f))
					{
						continue;
					}
					const FVec3 NewVelocityA = bDynamicA
						? (BodyA->LinearVelocity + BodyA->AngularVelocity.Cross(ArmA))
						: FVec3{};
					const FVec3 NewVelocityB = bDynamicB
						? (BodyB->LinearVelocity + BodyB->AngularVelocity.Cross(ArmB))
						: FVec3{};
					const float TangentSpeed = (NewVelocityB - NewVelocityA).Dot(Tangent);

					// Static friction while the contact is (nearly) still, dynamic once it slides: this is
					// what makes a crate on a 20 degree ramp HOLD with rubber and SLIDE with ice.
					const float Mu = (std::fabs(TangentSpeed) < 0.05f) ? Point.StaticFriction
					                                                 : Point.DynamicFriction;
					const float MaxFriction = Mu * Point.NormalImpulse;
					float       TangentDelta = -TangentSpeed / EffectiveTangent;
					const float NewAccumulated = std::clamp(
						Point.TangentImpulse[TangentIndex] + TangentDelta, -MaxFriction, MaxFriction);
					TangentDelta = NewAccumulated - Point.TangentImpulse[TangentIndex];
					Point.TangentImpulse[TangentIndex] = NewAccumulated;
					if (TangentDelta == 0.0f)
					{
						continue;
					}

					const FVec3 FrictionImpulse = Tangent * TangentDelta;
					if (bDynamicB)
					{
						BodyB->LinearVelocity += FrictionImpulse * InvMassB;
						BodyB->AngularVelocity += ApplyInvInertia(RotationB, InvInertiaB,
							ArmB.Cross(FrictionImpulse));
					}
					if (bDynamicA)
					{
						BodyA->LinearVelocity -= FrictionImpulse * InvMassA;
						BodyA->AngularVelocity -= ApplyInvInertia(RotationA, InvInertiaA,
							ArmA.Cross(FrictionImpulse));
					}
				}
			}

			if (bDynamicB)
			{
				BodyB->ContactCount += Constraint.PointCount;
			}
			if (bDynamicA)
			{
				BodyA->ContactCount += Constraint.PointCount;
			}
		}
	}
}

// ── rigid bodies: CCD ────────────────────────────────────────────────────────────────────────

bool FPhysicsModule::SweepClampRigidBodyUnlocked(std::uint32_t BodyIndex, const FVec3& Delta)
{
	if (BodyIndex == 0 || static_cast<std::size_t>(BodyIndex) > RigidBodies.size())
	{
		return false;
	}
	FRigidBodySlot& Body = RigidBodies[static_cast<std::size_t>(BodyIndex - 1u)];
	if (!Body.bUsed || Body.bSleeping)
	{
		return false;
	}
	const float Travel = Delta.Length();
	if (!(Travel > 0.0f))
	{
		return false;
	}
	const FVec3 Direction = Delta / Travel;

	// Conservative advancement along the straight path: each step is bounded by the EXACT clearance, so a
	// 300 m/s body cannot step over a 5 cm wall no matter how few sub-steps the caller asked for.
	float Remaining = Travel;
	for (int Step = 0; Step < 8; ++Step)
	{
		const FWorldProximity Proximity = ComputeWorldProximityUnlocked(Body.Shape, Body.Position,
			Body.Rotation, Body.ChannelType, Body.LayerMask, true, BodyIndex, Remaining);
		if (!Proximity.bHit || Proximity.Distance >= Remaining)
		{
			return false; // the whole remaining move fits inside the clearance
		}
		const float ClosingSpeed = Body.LinearVelocity.Dot(Proximity.Normal);
		if (ClosingSpeed < 0.0f)
		{
			Body.LinearVelocity -= Proximity.Normal * ClosingSpeed;
		}
		if (Proximity.Distance <= KSkin)
		{
			++Body.CcdSweepCount;
			return true; // already touching: stop dead, introduce no penetration
		}
		const float Allowed = Proximity.Distance - KSkin;
		Body.Position += Direction * Allowed;
		Remaining -= Allowed;
		++Body.CcdSweepCount;
		if (Remaining <= KSkin)
		{
			return true;
		}
	}
	return true;
}

// ── rigid bodies: the step ───────────────────────────────────────────────────────────────────

void FPhysicsModule::StepRigidBodies(float Dt, std::uint32_t SubSteps)
{
	if (!std::isfinite(Dt) || !(Dt > 0.0f))
	{
		return; // an unanswerable step advances nothing
	}

	const std::unique_lock Lock(Mutex);
	if (LiveRigidBodyCount == 0)
	{
		return;
	}

	const std::uint32_t Count = std::clamp<std::uint32_t>(SubSteps, 1u, 8u);
	const float         SubDt = Dt / static_cast<float>(Count);

	for (std::uint32_t SubStep = 0; SubStep < Count; ++SubStep)
	{
		// 0. Reset the per-step diagnostics and integrate the velocities (semi-implicit Euler: the velocity
		//    is updated BEFORE it moves anything, which is what keeps a resting stack from gaining energy).
		for (std::size_t Index = 0; Index < RigidBodies.size(); ++Index)
		{
			FRigidBodySlot& Body = RigidBodies[Index];
			if (!Body.bUsed)
			{
				continue;
			}
			Body.ContactCount  = 0;
			Body.CcdSweepCount = 0;
			if (Body.bSleeping)
			{
				// A sleeping body keeps its last ground classification: it did not move, so it cannot have
				// stopped being supported.
				continue;
			}
			Body.bOnGround = false;
			Body.LinearVelocity.Y += KRigidBodyGravity * Body.GravityScale * SubDt;
			Body.LinearVelocity *= 1.0f / (1.0f + (Body.LinearDamping * SubDt));
			Body.AngularVelocity *= 1.0f / (1.0f + (Body.AngularDamping * SubDt));
		}

		// 1. Contact generation in ASCENDING body index order (body pairs as `i < j`, statics first).
		std::vector<FContactConstraint> Constraints;
		for (std::uint32_t BodyIndex = 1; BodyIndex <= RigidBodies.size(); ++BodyIndex)
		{
			const FRigidBodySlot& Body = RigidBodies[static_cast<std::size_t>(BodyIndex - 1u)];
			if (!Body.bUsed)
			{
				continue;
			}
			if (!Body.bSleeping)
			{
				CollectStaticContactManifoldsUnlocked(BodyIndex, Constraints);
			}
			// The PAIR loop runs for a sleeping `BodyIndex` too: an awake crate falling onto a parked one
			// has to generate the contact from the sleeping side's index, or it would fall through.
			for (std::uint32_t OtherIndex = BodyIndex + 1u; OtherIndex <= RigidBodies.size();
				 ++OtherIndex)
			{
				CollectBodyContactManifoldsUnlocked(BodyIndex, OtherIndex, Constraints);
			}
		}

		// 2. Solve (velocity-level sequential impulses with accumulated normal / friction impulses).
		SolveContactConstraintsUnlocked(Constraints, SubDt);

		// 3. Integrate positions, with the optional swept CCD clamp in front of the move.
		for (std::size_t Index = 0; Index < RigidBodies.size(); ++Index)
		{
			FRigidBodySlot& Body = RigidBodies[Index];
			if (!Body.bUsed || Body.bSleeping)
			{
				continue;
			}
			const FVec3 Delta = Body.LinearVelocity * SubDt;
			if (Body.bEnableCcd)
			{
				const float Threshold = 0.25f * (std::max)(Body.Shape.BoundingRadius, 0.05f);
				if (Delta.Length() > Threshold)
				{
					(void)SweepClampRigidBodyUnlocked(static_cast<std::uint32_t>(Index) + 1u, Delta);
				}
			}

			Body.Position += Body.LinearVelocity * SubDt;

			// Rotation: `q' = normalize(q + 0.5 * dt * (w, 0) * q)`.
			const FQuat Spin{ Body.AngularVelocity.X, Body.AngularVelocity.Y,
				Body.AngularVelocity.Z, 0.0f };
			const FQuat Derivative = Spin * Body.Rotation;
			Body.Rotation          = FQuat{ Body.Rotation.X + (0.5f * SubDt * Derivative.X),
				Body.Rotation.Y + (0.5f * SubDt * Derivative.Y),
				Body.Rotation.Z + (0.5f * SubDt * Derivative.Z),
				Body.Rotation.W + (0.5f * SubDt * Derivative.W) }.Normalized();

			// Hard safety clamps: a hostile config cannot launch a body into a NaN trajectory.
			const float Speed = Body.LinearVelocity.Length();
			if (Speed > 500.0f)
			{
				Body.LinearVelocity *= 500.0f / Speed;
			}
			const float SpinSpeed = Body.AngularVelocity.Length();
			if (SpinSpeed > 200.0f)
			{
				Body.AngularVelocity *= 200.0f / SpinSpeed;
			}
			if (!IsFinite3(Body.Position))
			{
				Body.Position = FVec3{};
			}
		}

		// 4. Sleep bookkeeping: a body that stays slow for long enough parks itself (and is then treated as
		//    an immovable surface by the solver), which is what makes a 3-box stack STOP jittering.
		for (std::size_t Index = 0; Index < RigidBodies.size(); ++Index)
		{
			FRigidBodySlot& Body = RigidBodies[Index];
			if (!Body.bUsed || Body.bSleeping)
			{
				continue;
			}
			const bool bSlowEnough = Body.bAllowSleep
				&& (Body.LinearVelocity.LengthSq() <= (KSleepLinearSpeed * KSleepLinearSpeed))
				&& (Body.AngularVelocity.LengthSq() <= (KSleepAngularSpeed * KSleepAngularSpeed));
			if (bSlowEnough)
			{
				Body.SleepTimer += SubDt;
				if (Body.SleepTimer >= KSleepTimeThreshold)
				{
					Body.bSleeping       = true;
					Body.LinearVelocity  = FVec3{};
					Body.AngularVelocity = FVec3{};
				}
			}
			else
			{
				Body.SleepTimer = 0.0f;
			}
		}
	}
}

} // namespace

// No runtime dependency: the service is pure value plumbing plus a grid and a BVH, so it installs
// FIRST in any batch and works in a process that never installed Log (the log macros are
// null-service safe).
static constexpr const char* KPhysicsDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FPhysicsModule, "Physics", KPhysicsDependencies)
