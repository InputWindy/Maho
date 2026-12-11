/// @file
/// @brief The Maho convex narrow phase: one support function per shape family, a deterministic scalar
///        GJK, an EPA expansion with a diagnostic result classification, multi-point contact manifolds
///        and exact convex mass properties. PURE GEOMETRY -- no world, no lock, no state, no allocation.
///
/// Why this is a private header behind `Physics.dll` rather than a public interface:
///   - the public contract (`IPhysics.h`) speaks in DESCRIPTIONS (`FPhysicsShapeDesc`, spans) because
///     that is what crosses a DLL boundary safely;
///   - this header speaks in a RESOLVED shape (`FConvexShape`: a fixed vertex array, no span, no
///     allocation) because that is what a support function can consume on a hot path.
///   - `MakeConvexShape` is the single, validated conversion between the two. It rejects a degenerate
///     description (a NaN extent, a negative radius, a hull with zero or > 128 vertices, a non-convex
///     cloud whose support function would be meaningless) instead of letting GJK discover it as an
///     infinite loop.
///
/// The kernel is a deliberate, documented port of the Chaos algorithm family
/// (`Chaos/GJK.h`, `Chaos/EPA.h`) with the SIMD layer replaced by a scalar path (the Maho policy:
/// scalar first, SIMD is an optional backend, never a contract), keeping the exact constants that make
/// the original numerically stable:
///   - `KMaxGjkIterations = 32`, `KMaxEpaIterations = 128`;
///   - GJK convergence tolerance `1e-4` RELATIVE (`v*v - v*w <= tol * v*v`), and a "no progress" exit
///     that returns the best answer so far instead of spinning (a degenerate simplex is a legal answer);
///   - EPA face degeneracy rejected on the FOURTH power of the cross-product length
///     (`|cross|^2 < eps^4` <=> `sqrt(|cross|^2) < eps^2`), the Chaos `EPA.h:69` trick that avoids
///     writing the exponent into the squared domain;
///   - EPA convergence on the RELATIVE gap `upperBound <= (1 + 1e-2) * lowerBound`, and an epoch that
///     tolerates the origin sitting marginally OUTSIDE the polytope (a float artifact of a face that
///     grazes zero).
#pragma once

#include <Math/IMath.h>
#include <Physics/IPhysics.h>

#include <cstddef>
#include <cstdint>
#include <span>

namespace Maho::PhysicsNarrowPhase
{

using Maho::ECollisionChannelType;
using Maho::EEpaResultType;
using Maho::EPhysicsShapeType;
using Maho::FContactManifold;
using Maho::FPhysicsContactPoint;
using Maho::FPhysicsShapeDesc;
using Maho::FQuat;
using Maho::FVec3;
using Maho::KMaxConvexHullVertices;
using Maho::KMaxManifoldPoints;

/// @brief GJK iteration cap (Chaos `GJK.h:86`; a legal answer is always produced at the cap).
inline constexpr int KMaxGjkIterations = 32;

/// @brief EPA expansion cap (Chaos `EPA.h:507`; the vertices a Maho body can ever need stay far below).
inline constexpr int KMaxEpaIterations = 128;

/// @brief EPA vertex cap: the polytope is bounded so a hostile hull cannot grow without limit.
inline constexpr int KMaxEpaVertices = 64;

/// @brief EPA face cap (4 seed faces + 2 per added vertex, with slack).
inline constexpr int KMaxEpaFaces = 128;

/// @brief GJK relative convergence tolerance (Chaos `GJK.h:557`).
inline constexpr float KGjkRelativeTolerance = 1.0e-4f;

/// @brief EPA relative convergence tolerance (Chaos `EPA.h:452`).
inline constexpr float KEpaRelativeTolerance = 1.0e-2f;

/// @brief A squared length below which a direction / edge has no usable axis.
inline constexpr float KDegenerateSquaredLength = 1.0e-12f;

/// @brief A convex shape resolved into the exact form the support function consumes.
///
/// ONE representation for all four families: `Vertices` holds the box's eight corners, the hull's own
/// cloud, and (for a mesh / height-field triangle) its three corners. Sphere and Capsule ignore the
/// vertex array and use their analytic support, so `VertexCount == 0` there is normal, not an error.
///
/// @note The array is FIXED. A query therefore never allocates, which is what lets `SweepShape` /
///       `OverlapSphere` / `StepRigidBodies` run inside a shared-lock read without touching a heap.
struct FConvexShape
{
	EPhysicsShapeType ShapeType = EPhysicsShapeType::Box;
	FVec3             HalfExtents{ 0.5f, 0.5f, 0.5f };
	float             Radius     = 0.5f;
	float             HalfHeight = 0.5f;
	std::uint32_t     VertexCount = 0;
	FVec3             Vertices[KMaxConvexHullVertices]{};
	FVec3             BoundsMin{};
	FVec3             BoundsMax{};
	float             BoundingRadius = 0.0f;
	bool              bValid         = false;
};

// ── construction ────────────────────────────────────────────────────────────────────────────────

/// @brief Resolves one public description into a validated `FConvexShape`.
/// @return `false` for a degenerate description (a non-finite / non-positive extent or radius, a hull
///         with fewer than four or more than `KMaxConvexHullVertices` vertices, a non-finite vertex, or
///         a cloud with no spatial extent). A cloud's INTERIOR points are harmless: the support function
///         is defined over the cloud's convex hull, so a point inside simply never wins a maximum.
[[nodiscard]] bool MakeConvexShape(const FPhysicsShapeDesc& Desc, FConvexShape& OutShape);

/// @brief A local-space box centred on the origin.
[[nodiscard]] FConvexShape MakeBoxShape(const FVec3& HalfExtents);

/// @brief A single triangle as a convex "shape" (the mesh / height-field leaf primitive).
[[nodiscard]] FConvexShape MakeTriangleShape(const FVec3& A, const FVec3& B, const FVec3& C);

/// @brief World-space bounds of one shape at a transform, written into `OutMin` / `OutMax`.
void ComputeShapeBounds(const FConvexShape& Shape, const FVec3& Position, const FQuat& Rotation,
	FVec3& OutMin, FVec3& OutMax) noexcept;

// ── support mapping ─────────────────────────────────────────────────────────────────────────────

/// @brief The extreme point of `Shape` along `Direction`, in the shape's LOCAL space.
[[nodiscard]] FVec3 SupportLocal(const FConvexShape& Shape, const FVec3& Direction) noexcept;

/// @brief The same extreme point in world space (the direction is rotated into local space first).
[[nodiscard]] FVec3 SupportWorld(const FConvexShape& Shape, const FVec3& Position,
	const FQuat& Rotation, const FVec3& Direction) noexcept;

// ── GJK / EPA ───────────────────────────────────────────────────────────────────────────────────

/// @brief The outcome of one GJK solve (`bIntersecting` decides whether EPA runs).
struct FGjkOutcome
{
	bool          bIntersecting = false;
	float         Distance      = 0.0f; ///< `>= 0`; `0` when touching or overlapping.
	FVec3         Normal{};             ///< Unit, A -> B (the direction B must move to separate).
	FVec3         WitnessA{};           ///< Closest point on A (world).
	FVec3         WitnessB{};           ///< Closest point on B (world).
	int           Iterations    = 0;
	bool          bDegenerate   = false; ///< No progress / a collapsed simplex: the answer is an estimate.
	FVec3         Simplex[4]{};          ///< The CSO simplex at exit (the EPA seed when intersecting).
	FVec3         SimplexA[4]{};         ///< The simplex vertices' parents on shape A (world).
	FVec3         SimplexB[4]{};         ///< The simplex vertices' parents on shape B (world).
	int           SimplexCount  = 0;
};

/// @brief Deterministic scalar GJK: distance + witness points, or an enclosing simplex when overlapping.
[[nodiscard]] FGjkOutcome RunGjk(const FConvexShape& ShapeA, const FVec3& PositionA,
	const FQuat& RotationA, const FConvexShape& ShapeB, const FVec3& PositionB,
	const FQuat& RotationB) noexcept;

/// @brief The outcome of one EPA expansion.
struct FEpaOutcome
{
	EEpaResultType ResultType  = EEpaResultType::Degenerate;
	float          Penetration = 0.0f;
	FVec3          Normal{}; ///< Unit, A -> B (B must move along `+Normal * Penetration`).
	FVec3          WitnessA{};
	FVec3          WitnessB{};
	int            Iterations  = 0;
};

/// @brief Expanding-polytope penetration solve seeded by an enclosing GJK simplex.
[[nodiscard]] FEpaOutcome RunEpa(const FConvexShape& ShapeA, const FVec3& PositionA,
	const FQuat& RotationA, const FConvexShape& ShapeB, const FVec3& PositionB,
	const FQuat& RotationB, const FGjkOutcome& Seed) noexcept;

// ── multi-point manifold ────────────────────────────────────────────────────────────────────────

/// @brief Collects the supporting FACE of `Shape` facing `OutwardNormal`, as a world-space polygon.
///
/// A Box returns its own face's four corners in a consistent winding (the dominant local axis decides
/// which face, so a grazing direction cannot make the corner set flicker); a `ConvexHull` returns every
/// vertex within `Tolerance` of the support distance, ordered counter-clockwise around the normal by a
/// deterministic angular sort; a Sphere / Capsule returns ONE point (it has no face -- a round contact
/// is a point contact, which is a fact about the geometry, not a limitation of the kernel).
///
/// @param Tolerance Absolute distance tolerance for "on the same face" (metres).
/// @return The number of points written (`<= OutPoints.size()`).
[[nodiscard]] std::uint32_t CollectSupportFace(const FConvexShape& Shape, const FVec3& Position,
	const FQuat& Rotation, const FVec3& OutwardNormal, float Tolerance,
	std::span<FVec3> OutPoints) noexcept;

/// @brief Full manifold between two convex shapes: GJK, EPA when needed, then face clipping.
///
/// @param OutManifold Filled in place; `ContactCount == 0` when the shapes do not touch.
/// @return `true` when at least one contact point was produced.
[[nodiscard]] bool BuildContactManifold(const FConvexShape& ShapeA, const FVec3& PositionA,
	const FQuat& RotationA, const FConvexShape& ShapeB, const FVec3& PositionB,
	const FQuat& RotationB, FContactManifold& OutManifold) noexcept;

// ── mass properties ────────────────────────────────────────────────────────────────────────────

/// @brief The mass, volume and diagonal inertia tensor of one convex shape.
struct FMassProperties
{
	float Mass            = 0.0f;
	float Volume          = 0.0f; ///< Cubic metres (`<= 0` when the shape has no closed volume).
	FVec3 InertiaDiagonal{};      ///< Local principal moments (`kg*m^2`), all `> 0` for a valid body.
};

/// @brief Derives the mass and the LOCAL diagonal inertia tensor.
///
/// `RequestedMass > 0` wins over the density (a designer's override); otherwise the mass is
/// `Density * Volume`. The four families use their closed forms:
///   - Box: `V = 8 hx hy hz`, `I = m/12 * (hy'^2 + hz'^2, ...)` on the full extents;
///   - Sphere: `V = 4/3 pi r^3`, `I = 2/5 m r^2` on every axis;
///   - Capsule: cylinder + both hemisphere caps, with the caps' centroid offset `3r/8` folded in
///     through the parallel-axis theorem (the closed form of `Chaos/Capsule.h:485-495` composition);
///   - ConvexHull: a POINT-CLOUD approximation (`sum m_i (|p|^2 I - p p^T)`), documented as such: a hull
///     has no face list here, and an approximate but positive-definite tensor is strictly better than a
///     guessed box extent. A hull should therefore be given an explicit mass when it matters.
[[nodiscard]] FMassProperties ComputeMassProperties(const FConvexShape& Shape, float Density,
	float RequestedMass) noexcept;

// ── small shared helpers (declared here so the module and the tests share ONE definition) ────────

/// @brief `a + (b - a) * t` without the cancellation of `a*(1-t) + b*t`.
[[nodiscard]] inline FVec3 Lerp(const FVec3& A, const FVec3& B, float Alpha) noexcept
{
	return A + ((B - A) * Alpha);
}

/// @brief The zero-safe normalization of `IMath` (`{0,0,0}` for a degenerate vector).
[[nodiscard]] inline FVec3 NormalizeOrZero(const FVec3& Value) noexcept
{
	return Value.Normalized();
}

/// @brief A unit vector perpendicular to `Axis`, chosen deterministically (never a random axis).
[[nodiscard]] FVec3 PerpendicularAxis(const FVec3& Axis) noexcept;

/// @brief Clips a convex polygon against the half space `dot(Point, PlaneNormal) <= PlaneOffset`.
/// @return The number of surviving points (`OutPoints` may alias `InPoints`? NO -- distinct buffers).
[[nodiscard]] std::uint32_t ClipPolygonAgainstPlane(std::span<const FVec3> InPoints,
	const FVec3& PlaneNormal, float PlaneOffset, std::span<FVec3> OutPoints) noexcept;

} // namespace Maho::PhysicsNarrowPhase
