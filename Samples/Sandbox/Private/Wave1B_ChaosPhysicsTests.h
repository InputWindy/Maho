/// @file
/// @brief REAL-MACHINE ACCEPTANCE SUITE for Wave 1B / Task W1B.1: the Chaos-grade upgrade of
///        `IPhysicsService` (GJK + EPA convex narrow phase, multi-point contact manifolds, the 8 x 8
///        channel / response matrix with overlap queries and trigger volumes, the physics-material
///        registry, TOI swept CCD and a 100% deterministic rigid-body solver).
///
/// Contract of this header (identical in shape to `GameplayS2S4Tests.h` and
/// `Wave1A_TerrainCollisionTests.h`):
///   1. **Install for real.** `Physics.dll` is loaded by the anonymous `Maho::FModuleManager` -- never
///      linked, never stubbed -- and the suite asserts that `GetPhysicsService()` resolves across the
///      DLL boundary while Physics is the only installed module.
///   2. **Grade the mechanism, not a smoke test.** Every claim `IPhysics.h` makes about Wave 1B is
///      driven with geometry the suite builds itself and asserted against an INDEPENDENT value (an
///      analytic inertia, a closed-form fall, a byte comparison), never against "it did not crash".
///   3. **Prove the append-only contract.** Block H drives the Wave 0 / Wave B / Wave 1A slots
///      (`AddStaticBox` / `Raycast` / `AddStaticTriangleMesh` / `AddStaticHeightfield` /
///      `SampleHeightfield` / `StepCharacterMovement`) AFTER the Wave 1B slots were used, so a vtable or
///      behaviour regression in the older slots would fail the suite immediately.
///   4. **No `#pragma warning` and no helper that swallows a failure.** `Expect(...)` from the including
///      translation unit is the only reporting primitive.
///
/// What the numbered blocks grade (the plan's DoD, item by item):
///   A. type ABI: every new handle is 8 bytes, every result is trivially copyable, every appended
///      descriptor field sits after the pre-existing ones;
///   B. the channel matrix: default preset, symmetry, per-pair override, reset, copy isolation;
///   C. the physics-material registry: validation, round trip, default fallback, release;
///   D. overlap queries: sphere / box / capsule against boxes, meshes, height fields, triggers and
///      rigid bodies, with channel + layer filtering, truncation and byte-identical ordering;
///   E. trigger volumes: Enter / Stay / Exit, body removal, trigger removal, deterministic order;
///   F. the convex narrow phase: separated distance + normal, face-face 4-point manifolds with exact
///      per-point depth, round contacts (1 point), hulls, triangle floors, EPA diagnostics, and
///      bit-identical repeats;
///   G. TOI sweeps: a 300 m/s projectile against a 5 cm wall (`0 < HitToi < 1`, no tunnelling), the
///      start-in-contact and end-flush edge cases, mesh / height-field targets, and the "bullet passes
///      glass, stops on metal" channel policy;
///   H. the rigid-body solver: analytic free fall, a resting crate, a 3-crate stack that settles and
///      SLEEPS, closed-form inertia, an off-centre impulse, two friction materials sliding differently
///      on the same ramp, CCD at 300 m/s, stale-handle rejection and byte-identical 120-step runs;
///   I. backward compatibility of every pre-1B slot.
#pragma once

#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Physics/IPhysics.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace MahoSandboxWave1B
{

using Maho::ECollisionChannelType;
using Maho::ECollisionResponseType;
using Maho::EEpaResultType;
using Maho::EPhysicsCombineType;
using Maho::EPhysicsOverlapEntityType;
using Maho::EPhysicsShapeType;
using Maho::EPhysicsTriggerEventType;
using Maho::ESurfaceType;
using Maho::FContactManifold;
using Maho::FCollisionResponseMatrix;
using Maho::FPhysicsBoxDesc;
using Maho::FPhysicsContactPoint;
using Maho::FPhysicsHeightfieldDesc;
using Maho::FPhysicsMaterialDesc;
using Maho::FPhysicsMaterialHandle;
using Maho::FPhysicsOverlapHit;
using Maho::FPhysicsRigidBodyHandle;
using Maho::FPhysicsShapeDesc;
using Maho::FPhysicsSweepHit;
using Maho::FPhysicsTriangleMeshDesc;
using Maho::FPhysicsTriggerEvent;
using Maho::FPhysicsTriggerHandle;
using Maho::FQuat;
using Maho::FRigidBodyDesc;
using Maho::FRigidBodyState;
using Maho::FTriggerVolumeDesc;
using Maho::FVec3;
using Maho::IPhysicsService;

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The gravity the solver applies (`KRigidBodyGravity`); the suite re-derives it from a fall.
inline constexpr float W1BGravity = -9.81f;

[[nodiscard]] inline bool W1BNear(float Left, float Right, float Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool W1BNear(const FVec3& Left, const FVec3& Right, float Tolerance) noexcept
{
	return W1BNear(Left.X, Right.X, Tolerance) && W1BNear(Left.Y, Right.Y, Tolerance)
		&& W1BNear(Left.Z, Right.Z, Tolerance);
}

[[nodiscard]] inline bool W1BFinite(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

/// @brief A deterministic LCG (`<random>`'s distributions are implementation-defined, this is not).
struct FW1BRng
{
	std::uint32_t State = 0x9E3779B9u;

	[[nodiscard]] std::uint32_t NextU32() noexcept
	{
		State = (State * 1664525u) + 1013904223u;
		return State;
	}

	[[nodiscard]] float NextFloat(float Min, float Max) noexcept
	{
		const std::uint32_t Bits = NextU32() >> 8u;
		const float         Unit = static_cast<float>(Bits) / 16777216.0f;
		return Min + ((Max - Min) * Unit);
	}
};

/// @brief A box shape description in LOCAL space.
[[nodiscard]] inline FPhysicsShapeDesc W1BBoxShape(float HalfX, float HalfY, float HalfZ) noexcept
{
	FPhysicsShapeDesc Shape;
	Shape.ShapeType   = EPhysicsShapeType::Box;
	Shape.HalfExtents = FVec3{ HalfX, HalfY, HalfZ };
	return Shape;
}

/// @brief A sphere shape description.
[[nodiscard]] inline FPhysicsShapeDesc W1BSphereShape(float Radius) noexcept
{
	FPhysicsShapeDesc Shape;
	Shape.ShapeType = EPhysicsShapeType::Sphere;
	Shape.Radius    = Radius;
	return Shape;
}

/// @brief A capsule shape description (`HalfHeight` is the INNER SEGMENT half length).
[[nodiscard]] inline FPhysicsShapeDesc W1BCapsuleShape(float Radius, float HalfHeight) noexcept
{
	FPhysicsShapeDesc Shape;
	Shape.ShapeType  = EPhysicsShapeType::Capsule;
	Shape.Radius     = Radius;
	Shape.HalfHeight = HalfHeight;
	return Shape;
}

/// @brief A convex-hull shape description over a caller-owned vertex array (keep it alive!).
[[nodiscard]] inline FPhysicsShapeDesc W1BHullShape(std::span<const FVec3> Vertices) noexcept
{
	FPhysicsShapeDesc Shape;
	Shape.ShapeType      = EPhysicsShapeType::ConvexHull;
	Shape.ConvexVertices = Vertices;
	return Shape;
}

/// @brief Registers a 1 m static floor slab centered on the origin (top face at `Y == 0`).
[[nodiscard]] inline bool W1BAddFloor(IPhysicsService& Physics, float HalfExtent = 10.0f,
	ECollisionChannelType Channel = ECollisionChannelType::WorldStatic,
	FPhysicsMaterialHandle Material = {})
{
	FPhysicsBoxDesc Floor;
	Floor.Min         = FVec3{ -HalfExtent, -1.0f, -HalfExtent };
	Floor.Max         = FVec3{ HalfExtent, 0.0f, HalfExtent };
	Floor.SurfaceType = ESurfaceType::Concrete;
	Floor.ChannelType = Channel;
	Floor.Material    = Material;
	return Physics.AddStaticBox(Floor).IsValid();
}

/// @brief Adds one 1 m crate (half extents 0.5) of `Mass` kg at `Position`.
[[nodiscard]] inline FPhysicsRigidBodyHandle W1BAddCrate(IPhysicsService& Physics,
	const FVec3& Position, float Mass = 1.0f, FPhysicsMaterialHandle Material = {},
	bool bCcd = false, ECollisionChannelType Channel = ECollisionChannelType::WorldDynamic)
{
	FRigidBodyDesc Desc;
	Desc.Shape       = W1BBoxShape(0.5f, 0.5f, 0.5f);
	Desc.Position    = Position;
	Desc.Mass        = Mass;
	Desc.Material    = Material;
	Desc.bEnableCcd  = bCcd;
	Desc.ChannelType = Channel;
	return Physics.AddRigidBody(Desc);
}

/// @brief Runs `Steps` fixed 1/60 s solver steps.
inline void W1BStep(IPhysicsService& Physics, int Steps, std::uint32_t SubSteps = 2u,
	float Dt = 1.0f / 60.0f)
{
	for (int Step = 0; Step < Steps; ++Step)
	{
		Physics.StepRigidBodies(Dt, SubSteps);
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A. Type ABI -- the append-only promise, checked at compile time and again at run time.
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BTypeAbi(IPhysicsService& Physics)
{
	// A.1 -- compile-time: every new handle is 8 bytes, every crossing value is trivially copyable.
	static_assert(sizeof(FPhysicsMaterialHandle) == 8, "material handle is an 8-byte value");
	static_assert(sizeof(FPhysicsTriggerHandle) == 8, "trigger handle is an 8-byte value");
	static_assert(sizeof(FPhysicsRigidBodyHandle) == 8, "rigid-body handle is an 8-byte value");
	static_assert(std::is_trivially_copyable_v<FRigidBodyState>,
		"FRigidBodyState crosses the DLL boundary by value and is memcmp-compared");
	static_assert(std::is_trivially_copyable_v<FContactManifold>,
		"FContactManifold crosses the DLL boundary by value");
	static_assert(std::is_trivially_copyable_v<FPhysicsOverlapHit>
			&& std::is_trivially_copyable_v<FPhysicsSweepHit>
			&& std::is_trivially_copyable_v<FPhysicsTriggerEvent>,
		"every Wave 1B result is trivially copyable");
	static_assert(Maho::KMaxManifoldPoints == 4u, "the manifold contract is <= 4 points");
	static_assert(Maho::KCollisionChannelCount == 8u, "the matrix is 8 x 8");

	// A.2 -- run time: the values the ABI promises are what the DLL actually reports.
	Expect(sizeof(FCollisionResponseMatrix) == 64u,
		"W1B.1: the response matrix is exactly 64 bytes (8 x 8 tri-state ordinals)");
	Expect(sizeof(FPhysicsOverlapHit) >= 64u && sizeof(FRigidBodyState) >= 96u,
		"W1B.1: the overlap hit and rigid-body state carry the documented payload");
	Expect(static_cast<std::uint32_t>(ECollisionChannelType::WorldStatic) == 0u
			&& static_cast<std::uint32_t>(ECollisionChannelType::Custom0) == 7u,
		"W1B.1: the channel ordinals are the FROZEN 0..7 range a script binding packs");
	Expect(static_cast<std::uint32_t>(ECollisionResponseType::Ignore) == 0u
			&& static_cast<std::uint32_t>(ECollisionResponseType::Overlap) == 1u
			&& static_cast<std::uint32_t>(ECollisionResponseType::Block) == 2u,
		"W1B.1: the response ordinals are Ignore=0 / Overlap=1 / Block=2");
	Expect(static_cast<std::uint32_t>(EEpaResultType::Ok) == 0u
			&& static_cast<std::uint32_t>(EEpaResultType::MaxIterations) == 1u
			&& static_cast<std::uint32_t>(EEpaResultType::Degenerate) == 2u
			&& static_cast<std::uint32_t>(EEpaResultType::NoValidContact) == 3u,
		"W1B.1: the EPA diagnostic ordinals are Ok=0 / MaxIterations=1 / Degenerate=2 / "
		"NoValidContact=3");
	Expect(Physics.GetRigidBodyCount() == 0u && Physics.GetTriggerVolumeCount() == 0u,
		"W1B.1: a fresh service owns no bodies and no triggers");
	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// B. The 8 x 8 collision-channel response matrix.
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BChannelMatrix(IPhysicsService& Physics)
{
	Physics.Clear();

	// B.1 -- the default preset is the documented one: Visibility and Trigger only report.
	for (std::uint32_t Ordinal = 0; Ordinal < Maho::KCollisionChannelCount; ++Ordinal)
	{
		const auto Channel = static_cast<ECollisionChannelType>(Ordinal);
		Expect(Physics.GetCollisionResponse(ECollisionChannelType::Visibility, Channel)
				== ECollisionResponseType::Overlap,
			"W1B.1: Visibility overlaps every channel by default (a sight probe never stops a bullet)");
		Expect(Physics.GetCollisionResponse(ECollisionChannelType::Trigger, Channel)
				== ECollisionResponseType::Overlap,
			"W1B.1: Trigger overlaps every channel by default (a volume is not an obstacle)");
	}
	Expect(Physics.GetCollisionResponse(ECollisionChannelType::WorldStatic,
			   ECollisionChannelType::Projectile) == ECollisionResponseType::Block,
		"W1B.1: WorldStatic blocks Projectile by default");
	Expect(Physics.GetCollisionResponse(ECollisionChannelType::Debris,
			   ECollisionChannelType::Debris) == ECollisionResponseType::Block,
		"W1B.1: Debris blocks Debris by default (the conservative answer)");

	// B.2 -- SetCollisionResponse is SYMMETRIC: one call answers both directions.
	Physics.SetCollisionResponse(ECollisionChannelType::Projectile, ECollisionChannelType::Debris,
		ECollisionResponseType::Overlap);
	Expect(Physics.GetCollisionResponse(ECollisionChannelType::Projectile,
			   ECollisionChannelType::Debris) == ECollisionResponseType::Overlap,
		"W1B.1: the written pair answers Overlap");
	Expect(Physics.GetCollisionResponse(ECollisionChannelType::Debris,
			   ECollisionChannelType::Projectile) == ECollisionResponseType::Overlap,
		"W1B.1: the reversed pair answers Overlap too (the table is symmetric by construction)");

	// B.3 -- a copy, not an alias: mutating the returned matrix must not touch the service.
	const FCollisionResponseMatrix Copy = Physics.GetCollisionResponseMatrix();
	FCollisionResponseMatrix       Scratch = Copy;
	Scratch.SetAll(ECollisionResponseType::Ignore);
	Expect(Physics.GetCollisionResponse(ECollisionChannelType::WorldStatic,
			   ECollisionChannelType::WorldStatic) == ECollisionResponseType::Block,
		"W1B.1: GetCollisionResponseMatrix returns a COPY (the service is untouched)");
	Expect(Copy.Get(ECollisionChannelType::Projectile, ECollisionChannelType::Debris)
			== ECollisionResponseType::Overlap,
		"W1B.1: the returned copy carries the live table");

	// B.4 -- an out-of-range channel is IGNORED on write and fails CLOSED on read.
	const auto Bogus = static_cast<ECollisionChannelType>(200u);
	Physics.SetCollisionResponse(Bogus, ECollisionChannelType::WorldStatic,
		ECollisionResponseType::Ignore);
	Expect(Physics.GetCollisionResponse(ECollisionChannelType::WorldStatic,
			   ECollisionChannelType::WorldDynamic) == ECollisionResponseType::Block,
		"W1B.1: a hostile channel ordinal cannot corrupt the table");
	Expect(Physics.GetCollisionResponse(Bogus, ECollisionChannelType::WorldStatic)
			== ECollisionResponseType::Block,
		"W1B.1: an out-of-range read fails CLOSED (Block, never Ignore)");

	// B.5 -- ResetCollisionResponseMatrix restores the preset.
	Physics.SetCollisionResponse(ECollisionChannelType::Pawn, ECollisionChannelType::WorldStatic,
		ECollisionResponseType::Ignore);
	Expect(Physics.GetCollisionResponse(ECollisionChannelType::Pawn,
			   ECollisionChannelType::WorldStatic) == ECollisionResponseType::Ignore,
		"W1B.1: the Pawn/WorldStatic pair was overridden to Ignore");
	Physics.ResetCollisionResponseMatrix();
	Expect(Physics.GetCollisionResponse(ECollisionChannelType::Pawn,
			   ECollisionChannelType::WorldStatic) == ECollisionResponseType::Block,
		"W1B.1: ResetCollisionResponseMatrix restored the default preset");
	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// C. The physics-material registry.
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BMaterials(IPhysicsService& Physics)
{
	Physics.Clear();
	const std::size_t Baseline = Physics.GetPhysicsMaterialCount();

	FPhysicsMaterialDesc Rubber;
	Rubber.StaticFriction       = 1.1f;
	Rubber.DynamicFriction      = 0.9f;
	Rubber.Restitution          = 0.25f;
	Rubber.Density              = 1200.0f;
	Rubber.FrictionCombineType  = EPhysicsCombineType::Max;
	Rubber.RestitutionCombineType = EPhysicsCombineType::Average;
	const FPhysicsMaterialHandle RubberHandle = Physics.RegisterPhysicsMaterial(Rubber);
	Expect(RubberHandle.IsValid(), "W1B.1: a valid material registered");
	Expect(Physics.GetPhysicsMaterialCount() == Baseline + 1u,
		"W1B.1: the material count grew by exactly one");

	FPhysicsMaterialDesc ReadBack;
	Expect(Physics.GetPhysicsMaterial(RubberHandle, ReadBack),
		"W1B.1: GetPhysicsMaterial answered a live handle");
	Expect(W1BNear(ReadBack.StaticFriction, 1.1f, 1.0e-6f)
			&& W1BNear(ReadBack.DynamicFriction, 0.9f, 1.0e-6f)
			&& W1BNear(ReadBack.Restitution, 0.25f, 1.0e-6f)
			&& W1BNear(ReadBack.Density, 1200.0f, 1.0e-3f),
		"W1B.1: the material round-trips every scalar exactly");
	Expect(ReadBack.FrictionCombineType == EPhysicsCombineType::Max
			&& ReadBack.RestitutionCombineType == EPhysicsCombineType::Average,
		"W1B.1: the combine modes round-trip too");

	// C.1 -- validation: a NaN / negative friction / zero density is REJECTED, not clamped.
	FPhysicsMaterialDesc Bad = Rubber;
	Bad.StaticFriction       = std::numeric_limits<float>::quiet_NaN();
	Expect(!Physics.RegisterPhysicsMaterial(Bad).IsValid(),
		"W1B.1: a NaN static friction is rejected");
	Bad = Rubber;
	Bad.DynamicFriction = -0.5f;
	Expect(!Physics.RegisterPhysicsMaterial(Bad).IsValid(),
		"W1B.1: a negative dynamic friction is rejected");
	Bad = Rubber;
	Bad.Density = 0.0f;
	Expect(!Physics.RegisterPhysicsMaterial(Bad).IsValid(),
		"W1B.1: a zero density is rejected (a body could never derive its mass)");
	Expect(Physics.GetPhysicsMaterialCount() == Baseline + 1u,
		"W1B.1: a rejected registration registered nothing");

	// C.2 -- an INVALID handle resolves to the built-in default material, never to garbage.
	const FPhysicsMaterialDesc Defaults = Physics.GetPhysicsMaterialOrDefault({});
	Expect(W1BNear(Defaults.StaticFriction, 0.6f, 1.0e-6f)
			&& W1BNear(Defaults.DynamicFriction, 0.4f, 1.0e-6f)
			&& W1BNear(Defaults.Restitution, 0.0f, 1.0e-6f)
			&& W1BNear(Defaults.Density, 1000.0f, 1.0e-6f),
		"W1B.1: an invalid handle resolves to the documented default material");
	FPhysicsMaterialDesc Untouched;
	Untouched.Density = -123.0f;
	Expect(!Physics.GetPhysicsMaterial({}, Untouched) && W1BNear(Untouched.Density, -123.0f, 0.0f),
		"W1B.1: GetPhysicsMaterial on an invalid handle leaves the output untouched");

	// C.3 -- release: a stale handle stops resolving and the count returns to the baseline.
	Expect(Physics.UnregisterPhysicsMaterial(RubberHandle),
		"W1B.1: the material was released");
	Expect(!Physics.GetPhysicsMaterial(RubberHandle, Untouched),
		"W1B.1: the released handle is stale (a recycled slot is NOT addressable)");
	Expect(!Physics.UnregisterPhysicsMaterial(RubberHandle),
		"W1B.1: releasing a stale handle answers false and releases nothing");
	Expect(Physics.GetPhysicsMaterialCount() == Baseline,
		"W1B.1: the material count returned to the baseline");
	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// D. Overlap queries (sphere / box / capsule).
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BOverlapQueries(IPhysicsService& Physics)
{
	Physics.Clear();

	// D.1 -- a floor slab, one crate on it and a trigger above: an overlap must find all three families.
	Expect(W1BAddFloor(Physics), "W1B.1: the overlap floor registered");
	const FPhysicsRigidBodyHandle Crate = W1BAddCrate(Physics, FVec3{ 0.0f, 0.5f, 0.0f });
	Expect(Crate.IsValid(), "W1B.1: the overlap crate registered");
	FTriggerVolumeDesc TriggerDesc;
	TriggerDesc.Shape.ShapeType = EPhysicsShapeType::Box;
	TriggerDesc.Shape.HalfExtents = FVec3{ 2.0f, 2.0f, 2.0f };
	TriggerDesc.Position        = FVec3{ 0.0f, 0.5f, 0.0f };
	TriggerDesc.UserTag         = 4242u;
	const FPhysicsTriggerHandle Trigger = Physics.AddTriggerVolume(TriggerDesc);
	Expect(Trigger.IsValid(), "W1B.1: the overlap trigger registered");

	std::array<FPhysicsOverlapHit, 16> Hits{};
	const std::size_t SphereCount = Physics.OverlapSphere(FVec3{ 0.0f, 0.6f, 0.0f }, 1.5f,
		std::span<FPhysicsOverlapHit>(Hits.data(), Hits.size()), ECollisionChannelType::WorldDynamic);
	Expect(SphereCount >= 3u, "W1B.1: the sphere overlap found the slab, the crate and the trigger");
	bool bSawSlab   = false;
	bool bSawCrate  = false;
	bool bSawTrigger = false;
	for (std::size_t Index = 0; Index < (std::min)(SphereCount, Hits.size()); ++Index)
	{
		bSawSlab    = bSawSlab || (Hits[Index].EntityType == EPhysicsOverlapEntityType::StaticBox);
		bSawCrate   = bSawCrate || (Hits[Index].EntityType == EPhysicsOverlapEntityType::RigidBody);
		bSawTrigger = bSawTrigger || (Hits[Index].EntityType == EPhysicsOverlapEntityType::TriggerVolume);
		Expect(Hits[Index].Depth >= 0.0f && W1BFinite(Hits[Index].Point) && W1BFinite(Hits[Index].Normal),
			"W1B.1: every overlap hit carries a finite point, normal and non-negative depth");
	}
	Expect(bSawSlab && bSawCrate && bSawTrigger,
		"W1B.1: every entity family appears in the overlap answer");
	Expect(Hits[0].EntityType == EPhysicsOverlapEntityType::StaticBox,
		"W1B.1: hits are ordered by entity type (statics first)");

	// D.2 -- the entity handles really name the objects that were registered.
	for (std::size_t Index = 0; Index < (std::min)(SphereCount, Hits.size()); ++Index)
	{
		if (Hits[Index].EntityType == EPhysicsOverlapEntityType::RigidBody)
		{
			Expect(Hits[Index].Body == Crate, "W1B.1: the crate hit carries the crate's own handle");
		}
		if (Hits[Index].EntityType == EPhysicsOverlapEntityType::TriggerVolume)
		{
			Expect(Hits[Index].Trigger == Trigger && Hits[Index].UserTag == 4242u,
				"W1B.1: the trigger hit carries the trigger handle and its user tag");
		}
	}

	// D.3 -- the channel matrix filters: a Projectile query cannot see the slab once it is Ignored.
	Physics.SetCollisionResponse(ECollisionChannelType::Projectile,
		ECollisionChannelType::WorldStatic, ECollisionResponseType::Ignore);
	const std::size_t Hidden = Physics.OverlapSphere(FVec3{ 0.0f, 0.6f, 0.0f }, 1.5f,
		std::span<FPhysicsOverlapHit>(Hits.data(), Hits.size()), ECollisionChannelType::Projectile);
	bool bHiddenSlab = false;
	for (std::size_t Index = 0; Index < (std::min)(Hidden, Hits.size()); ++Index)
	{
		bHiddenSlab = bHiddenSlab || (Hits[Index].EntityType == EPhysicsOverlapEntityType::StaticBox);
	}
	Expect(!bHiddenSlab,
		"W1B.1: an Ignore pair hides the slab from a Projectile overlap query");
	Physics.ResetCollisionResponseMatrix();

	// D.4 -- the layer mask filters independently of the channel matrix.
	FPhysicsBoxDesc Masked;
	Masked.Min       = FVec3{ -1.0f, 0.0f, -1.0f };
	Masked.Max       = FVec3{ 1.0f, 1.0f, 1.0f };
	Masked.LayerMask = 0x2u;
	Expect(Physics.AddStaticBox(Masked).IsValid(), "W1B.1: the layer-masked box registered");
	const std::size_t WithMask = Physics.OverlapSphere(FVec3{ 0.0f, 0.5f, 0.0f }, 1.5f,
		std::span<FPhysicsOverlapHit>(Hits.data(), Hits.size()), ECollisionChannelType::WorldDynamic,
		0x1u);
	const std::size_t WithoutMask = Physics.OverlapSphere(FVec3{ 0.0f, 0.5f, 0.0f }, 1.5f,
		std::span<FPhysicsOverlapHit>(Hits.data(), Hits.size()), ECollisionChannelType::WorldDynamic,
		0x2u);
	Expect(WithoutMask > WithMask,
		"W1B.1: the layer mask admits the masked box only for a matching query mask");

	// D.5 -- truncation reports the TOTAL, so a caller can size its buffer exactly.
	std::array<FPhysicsOverlapHit, 1> Single{};
	const std::size_t Total  = Physics.OverlapBox(FVec3{ 0.0f, 0.5f, 0.0f }, FVec3{ 3.0f, 3.0f, 3.0f },
		FQuat{}, std::span<FPhysicsOverlapHit>(Hits.data(), Hits.size()),
		ECollisionChannelType::WorldDynamic);
	const std::size_t Capped = Physics.OverlapBox(FVec3{ 0.0f, 0.5f, 0.0f }, FVec3{ 3.0f, 3.0f, 3.0f },
		FQuat{}, std::span<FPhysicsOverlapHit>(Single.data(), Single.size()),
		ECollisionChannelType::WorldDynamic);
	Expect(Capped == Total && Capped > 1u,
		"W1B.1: a truncated overlap still reports the total hit count");

	// D.6 -- two identical queries are BYTE-IDENTICAL (the ordering is a property of the data).
	std::array<FPhysicsOverlapHit, 16> First{};
	std::array<FPhysicsOverlapHit, 16> Second{};
	const std::size_t FirstCount = Physics.OverlapCapsule(FVec3{ 0.0f, 0.2f, 0.0f },
		FVec3{ 0.0f, 1.4f, 0.0f }, 0.6f, std::span<FPhysicsOverlapHit>(First.data(), First.size()),
		ECollisionChannelType::WorldDynamic);
	const std::size_t SecondCount = Physics.OverlapCapsule(FVec3{ 0.0f, 0.2f, 0.0f },
		FVec3{ 0.0f, 1.4f, 0.0f }, 0.6f, std::span<FPhysicsOverlapHit>(Second.data(), Second.size()),
		ECollisionChannelType::WorldDynamic);
	Expect(FirstCount == SecondCount && FirstCount > 0u,
		"W1B.1: both capsule overlaps answered the same count");
	Expect(std::memcmp(First.data(), Second.data(),
			   (std::min)(FirstCount, First.size()) * sizeof(FPhysicsOverlapHit)) == 0,
		"W1B.1: two identical capsule overlaps are BYTE-IDENTICAL (memcmp == 0)");

	// D.7 -- a degenerate query answers zero hits instead of reading out of bounds.
	Expect(Physics.OverlapSphere(FVec3{}, -1.0f, std::span<FPhysicsOverlapHit>(Hits.data(), Hits.size()),
			   ECollisionChannelType::WorldDynamic) == 0u,
		"W1B.1: a negative radius answers no hits");
	Expect(Physics.OverlapBox(FVec3{}, FVec3{ 0.0f, 1.0f, 1.0f }, FQuat{},
			   std::span<FPhysicsOverlapHit>(Hits.data(), Hits.size()),
			   ECollisionChannelType::WorldDynamic) == 0u,
		"W1B.1: a zero-extent box answers no hits");
	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// E. Trigger volumes: Enter / Stay / Exit.
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BTriggers(IPhysicsService& Physics)
{
	Physics.Clear();

	// E.1 -- a ball is dropped through a sphere trigger: one Enter, several Stay, one Exit.
	FTriggerVolumeDesc Desc;
	Desc.Shape.ShapeType = EPhysicsShapeType::Sphere;
	Desc.Shape.Radius    = 1.0f;
	Desc.Position        = FVec3{ 0.0f, 3.0f, 0.0f };
	Desc.UserTag         = 9001u;
	const FPhysicsTriggerHandle Trigger = Physics.AddTriggerVolume(Desc);
	Expect(Trigger.IsValid(), "W1B.1: the sphere trigger registered");

	FRigidBodyDesc BallDesc;
	BallDesc.Shape          = W1BSphereShape(0.4f);
	BallDesc.Position       = FVec3{ 0.0f, 8.0f, 0.0f };
	BallDesc.Mass           = 1.0f;
	BallDesc.GravityScale   = 1.0f;
	BallDesc.LinearDamping  = 0.0f;
	BallDesc.AngularDamping = 0.0f;
	const FPhysicsRigidBodyHandle Ball = Physics.AddRigidBody(BallDesc);
	Expect(Ball.IsValid(), "W1B.1: the trigger test ball registered");

	int  Enters = 0;
	int  Stays  = 0;
	int  Exits  = 0;
	bool bOrderValid = true;
	for (int Step = 0; Step < 180; ++Step)
	{
		W1BStep(Physics, 1);
		std::array<FPhysicsTriggerEvent, 8> Events{};
		const std::size_t                   Count = Physics.QueryTriggerEvents(
			std::span<FPhysicsTriggerEvent>(Events.data(), Events.size()));
		for (std::size_t Index = 0; Index < (std::min)(Count, Events.size()); ++Index)
		{
			const FPhysicsTriggerEvent& Event = Events[Index];
			Expect(Event.Trigger == Trigger && Event.TriggerUserTag == 9001u,
				"W1B.1: every trigger event names its trigger and user tag");
			if (Event.EventType == EPhysicsTriggerEventType::Enter)
			{
				++Enters;
			}
			else if (Event.EventType == EPhysicsTriggerEventType::Stay)
			{
				++Stays;
				bOrderValid = bOrderValid && (Enters >= 1);
			}
			else
			{
				++Exits;
				bOrderValid = bOrderValid && (Enters >= 1);
			}
			if (Event.EntityType == EPhysicsOverlapEntityType::RigidBody)
			{
				Expect(Event.Body == Ball,
					"W1B.1: the trigger event names the body that crossed it");
			}
		}
	}
	Expect(Enters == 1, "W1B.1: exactly ONE Enter fired for a single pass");
	Expect(Stays >= 3, "W1B.1: several Stay events fired while the ball was inside");
	Expect(Exits == 1, "W1B.1: exactly ONE Exit fired after the ball left");
	Expect(bOrderValid, "W1B.1: no Stay/Exit was ever reported before its Enter");

	// E.2 -- removing a body while it is inside still produces exactly one Exit.
	std::array<FPhysicsTriggerEvent, 8> Sweep{};
	(void)Physics.QueryTriggerEvents(std::span<FPhysicsTriggerEvent>(Sweep.data(), Sweep.size()));

	FPhysicsRigidBodyHandle Resident = W1BAddCrate(Physics, FVec3{ 0.0f, 3.0f, 0.0f });
	Expect(Resident.IsValid(), "W1B.1: the resident crate registered");
	std::array<FPhysicsTriggerEvent, 8> EnterEvents{};
	const std::size_t                   EnterCount = Physics.QueryTriggerEvents(
		std::span<FPhysicsTriggerEvent>(EnterEvents.data(), EnterEvents.size()));
	Expect(EnterCount == 1u && EnterEvents[0].EventType == EPhysicsTriggerEventType::Enter,
		"W1B.1: a body created inside the trigger reports Enter on the next query");
	Expect(Physics.RemoveRigidBody(Resident), "W1B.1: the resident crate was removed");
	std::array<FPhysicsTriggerEvent, 8> ExitEvents{};
	const std::size_t                   ExitCount = Physics.QueryTriggerEvents(
		std::span<FPhysicsTriggerEvent>(ExitEvents.data(), ExitEvents.size()));
	Expect(ExitCount == 1u && ExitEvents[0].EventType == EPhysicsTriggerEventType::Exit,
		"W1B.1: removing the body produced exactly one Exit");

	// E.3 -- removing the TRIGGER also reports the Exit of everyone still inside it.
	FPhysicsRigidBodyHandle Inside = W1BAddCrate(Physics, FVec3{ 0.0f, 3.0f, 0.0f });
	Expect(Inside.IsValid(), "W1B.1: the second resident crate registered");
	std::array<FPhysicsTriggerEvent, 8> InsideEvents{};
	(void)Physics.QueryTriggerEvents(std::span<FPhysicsTriggerEvent>(InsideEvents.data(),
		InsideEvents.size()));
	Expect(Physics.RemoveTriggerVolume(Trigger), "W1B.1: the trigger was removed");
	std::array<FPhysicsTriggerEvent, 8> RemovalEvents{};
	const std::size_t                   RemovalCount = Physics.QueryTriggerEvents(
		std::span<FPhysicsTriggerEvent>(RemovalEvents.data(), RemovalEvents.size()));
	bool bSawRemovalExit = false;
	for (std::size_t Index = 0; Index < (std::min)(RemovalCount, RemovalEvents.size()); ++Index)
	{
		bSawRemovalExit = bSawRemovalExit
			|| (RemovalEvents[Index].EventType == EPhysicsTriggerEventType::Exit
				&& RemovalEvents[Index].Body == Inside);
	}
	Expect(bSawRemovalExit,
		"W1B.1: deleting a trigger reported the Exit of the body that was still inside");
	Expect(Physics.GetTriggerVolumeCount() == 0u,
		"W1B.1: the trigger count returned to zero");
	Expect(!Physics.RemoveTriggerVolume(Trigger),
		"W1B.1: removing a stale trigger handle answers false");

	// E.4 -- two triggers, two bodies: the event order is deterministic across two identical runs.
	const auto RunEventOrder = [&Physics](std::vector<FPhysicsTriggerEvent>& Out)
	{
		Physics.Clear();
		FTriggerVolumeDesc FirstDesc;
		FirstDesc.Shape.ShapeType = EPhysicsShapeType::Box;
		FirstDesc.Shape.HalfExtents = FVec3{ 1.5f, 1.5f, 1.5f };
		FirstDesc.Position        = FVec3{ 0.0f, 0.0f, 0.0f };
		FTriggerVolumeDesc SecondDesc = FirstDesc;
		SecondDesc.Position           = FVec3{ 3.0f, 0.0f, 0.0f };
		Physics.AddTriggerVolume(FirstDesc);
		Physics.AddTriggerVolume(SecondDesc);
		(void)W1BAddCrate(Physics, FVec3{ 0.0f, 0.0f, 0.0f });
		(void)W1BAddCrate(Physics, FVec3{ 3.0f, 0.0f, 0.0f });
		Out.clear();
		for (int Step = 0; Step < 3; ++Step)
		{
			W1BStep(Physics, 1);
			std::array<FPhysicsTriggerEvent, 16> Events{};
			const std::size_t                   Count = Physics.QueryTriggerEvents(
				std::span<FPhysicsTriggerEvent>(Events.data(), Events.size()));
			for (std::size_t Index = 0; Index < (std::min)(Count, Events.size()); ++Index)
			{
				// `memcpy` (not `push_back`) so the zeroed padding the service wrote travels with the copy:
				// a member-wise copy would leave the vector element's padding indeterminate and make the
				// `memcmp` below compare stack garbage.
				const std::size_t Slot = Out.size();
				Out.resize(Slot + 1u);
				std::memcpy(static_cast<void*>(&Out[Slot]),
					static_cast<const void*>(&Events[Index]), sizeof(FPhysicsTriggerEvent));
			}
		}
	};
	std::vector<FPhysicsTriggerEvent> FirstOrder;
	std::vector<FPhysicsTriggerEvent> SecondOrder;
	RunEventOrder(FirstOrder);
	RunEventOrder(SecondOrder);
	Expect(FirstOrder.size() == SecondOrder.size() && FirstOrder.size() >= 4u,
		"W1B.1: both trigger runs produced the same number of events");
	Expect(std::memcmp(FirstOrder.data(), SecondOrder.data(),
			   FirstOrder.size() * sizeof(FPhysicsTriggerEvent)) == 0,
		"W1B.1: two identical trigger scenarios are BYTE-IDENTICAL (memcmp == 0)");

	// E.5 -- a trigger that watches STATIC boxes too (`bTestStaticBoxes`) reports the same three edges.
	{
		Physics.Clear();
		FPhysicsBoxDesc Watched;
		Watched.Min     = FVec3{ -1.0f, -1.0f, -1.0f };
		Watched.Max     = FVec3{ 1.0f, 1.0f, 1.0f };
		Watched.UserTag = 12u;
		const Maho::FPhysicsBoxHandle WatchedHandle = Physics.AddStaticBox(Watched);
		Expect(WatchedHandle.IsValid(), "W1B.1: the watched static box registered");

		FTriggerVolumeDesc WatcherDesc;
		WatcherDesc.Shape.ShapeType   = EPhysicsShapeType::Box;
		WatcherDesc.Shape.HalfExtents = FVec3{ 2.0f, 2.0f, 2.0f };
		WatcherDesc.Position          = FVec3{};
		WatcherDesc.bTestRigidBodies  = true;
		WatcherDesc.bTestStaticBoxes  = true;
		const FPhysicsTriggerHandle Watcher = Physics.AddTriggerVolume(WatcherDesc);
		Expect(Watcher.IsValid(), "W1B.1: the box-watching trigger registered");

		std::array<FPhysicsTriggerEvent, 8> WatcherEvents{};
		std::size_t WatcherCount = Physics.QueryTriggerEvents(
			std::span<FPhysicsTriggerEvent>(WatcherEvents.data(), WatcherEvents.size()));
		Expect(WatcherCount == 1u && WatcherEvents[0].EventType == EPhysicsTriggerEventType::Enter
				&& WatcherEvents[0].EntityType == EPhysicsOverlapEntityType::StaticBox
				&& WatcherEvents[0].Box == WatchedHandle && WatcherEvents[0].UserTag == 12u,
			"W1B.1: a static box inside the trigger reports Enter with its own handle and tag");

		WatcherCount = Physics.QueryTriggerEvents(
			std::span<FPhysicsTriggerEvent>(WatcherEvents.data(), WatcherEvents.size()));
		Expect(WatcherCount == 1u && WatcherEvents[0].EventType == EPhysicsTriggerEventType::Stay,
			"W1B.1: the same static box reports Stay on the next query");

		Expect(Physics.RemoveStaticBox(WatchedHandle), "W1B.1: the watched box was removed");
		WatcherCount = Physics.QueryTriggerEvents(
			std::span<FPhysicsTriggerEvent>(WatcherEvents.data(), WatcherEvents.size()));
		Expect(WatcherCount == 1u && WatcherEvents[0].EventType == EPhysicsTriggerEventType::Exit
				&& WatcherEvents[0].Box == WatchedHandle,
			"W1B.1: removing the static box reported exactly one Exit");
	}
	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// F. Convex narrow phase: GJK distance, EPA depth, multi-point manifolds.
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BNarrowPhase(IPhysicsService& Physics)
{
	Physics.Clear();

	const FPhysicsShapeDesc UnitBox = W1BBoxShape(0.5f, 0.5f, 0.5f);

	// F.1 -- separated boxes: the GJK distance is exact and the normal points A -> B.
	{
		float Distance = 0.0f;
		FVec3 WitnessA{};
		FVec3 WitnessB{};
		FVec3 Normal{};
		const bool bSeparated = Physics.ComputeShapeDistance(UnitBox, FVec3{}, FQuat{}, UnitBox,
			FVec3{ 1.5f, 0.0f, 0.0f }, FQuat{}, Distance, WitnessA, WitnessB, Normal);
		Expect(bSeparated, "W1B.1: two boxes 1.5 m apart are reported as separated");
		Expect(W1BNear(Distance, 0.5f, 1.0e-4f), "W1B.1: the GJK distance is exactly 0.5 m");
		Expect(Normal.X > 0.999f && W1BNear(Normal.Length(), 1.0f, 1.0e-4f),
			"W1B.1: the GJK normal is unit and points from A to B");
		// The closest FEATURE pair of two parallel faces is not unique, so the assertion is the geometric
		// invariant: each witness lies on its own facing plane, and the pair spans the reported distance
		// along the reported normal.
		Expect(W1BNear(WitnessA.X, 0.5f, 1.0e-4f) && W1BNear(WitnessB.X, 1.0f, 1.0e-4f),
			"W1B.1: both witness points sit on the facing faces (x == 0.5 and x == 1.0)");
		Expect(W1BNear((WitnessB - WitnessA).Length(), Distance, 1.0e-3f)
				&& W1BNear((WitnessB - WitnessA).Normalized().X, 1.0f, 1.0e-3f),
			"W1B.1: the witness pair spans exactly the reported distance along the normal");

		FContactManifold Manifold;
		Expect(!Physics.ComputeShapeContact(UnitBox, FVec3{}, FQuat{}, UnitBox,
				   FVec3{ 1.5f, 0.0f, 0.0f }, FQuat{}, Manifold),
			"W1B.1: a separated pair produces NO manifold");
		Expect(Manifold.ContactCount == 0u
				&& Manifold.EpaResultType == Maho::EEpaResultType::NoValidContact,
			"W1B.1: an empty manifold reports NoValidContact and a positive separation");
		Expect(W1BNear(Manifold.Separation, 0.5f, 1.0e-3f),
			"W1B.1: the empty manifold still carries the separation distance");
	}

	// F.2 -- face-face: four points, ONE normal, per-point depth exact to a millimetre.
	{
		FContactManifold Manifold;
		Expect(Physics.ComputeShapeContact(UnitBox, FVec3{}, FQuat{}, UnitBox,
				   FVec3{ 0.0f, 0.9f, 0.0f }, FQuat{}, Manifold),
			"W1B.1: two boxes overlapping by 0.1 produce a manifold");
		Expect(Manifold.ContactCount == 4u,
			"W1B.1: the face-face manifold carries FOUR points (not one)");
		Expect(Manifold.Normal.Y > 0.9999f && W1BNear(Manifold.Normal.Length(), 1.0f, 1.0e-4f),
			"W1B.1: the manifold shares ONE exact +Y normal (the reference face's own normal)");
		for (std::uint32_t Index = 0; Index < Manifold.ContactCount; ++Index)
		{
			Expect(W1BNear(Manifold.Points[Index].Depth, 0.1f, 2.0e-3f),
				"W1B.1: every one of the four contact points reports depth 0.1 m");
			Expect(W1BNear(Manifold.Points[Index].Normal.Y, 1.0f, 1.0e-4f),
				"W1B.1: every contact point carries the shared normal");
			Expect(W1BFinite(Manifold.Points[Index].PointA)
					&& W1BFinite(Manifold.Points[Index].PointB),
				"W1B.1: both witnesses of every contact point are finite");
		}
		// The four points really are four DIFFERENT corners of the shared face.
		bool bDistinct = true;
		for (std::uint32_t Left = 0; Left < Manifold.ContactCount; ++Left)
		{
			for (std::uint32_t Right = Left + 1u; Right < Manifold.ContactCount; ++Right)
			{
				bDistinct = bDistinct
					&& ((Manifold.Points[Left].Position - Manifold.Points[Right].Position).Length()
						> 0.5f);
			}
		}
		Expect(bDistinct, "W1B.1: the four points are the four corners, not four copies of one");
	}

	// F.3 -- a round contact is ONE point with an exact depth (no face to clip).
	{
		FContactManifold Manifold;
		Expect(Physics.ComputeShapeContact(W1BBoxShape(2.0f, 0.5f, 2.0f), FVec3{ 0.0f, -0.5f, 0.0f },
				   FQuat{}, W1BSphereShape(0.5f), FVec3{ 0.0f, 0.49f, 0.0f }, FQuat{}, Manifold),
			"W1B.1: a sphere resting on a slab produces a contact");
		Expect(Manifold.ContactCount == 1u,
			"W1B.1: a sphere contact is exactly ONE point (a round contact is a point contact)");
		Expect(Manifold.Normal.Y > 0.9999f, "W1B.1: the sphere contact normal is exactly +Y");
		Expect(W1BNear(Manifold.Points[0].Depth, 0.01f, 1.0e-3f),
			"W1B.1: the sphere penetration is exactly 0.01 m");
	}

	// F.4 -- a capsule, a convex hull and a triangle floor all produce usable manifolds.
	{
		FContactManifold Manifold;
		Expect(Physics.ComputeShapeContact(W1BBoxShape(3.0f, 0.5f, 3.0f), FVec3{ 0.0f, -0.5f, 0.0f },
				   FQuat{}, W1BCapsuleShape(0.4f, 0.5f), FVec3{ 0.0f, 0.89f, 0.0f }, FQuat{}, Manifold),
			"W1B.1: a capsule resting on a slab produces a contact");
		Expect(Manifold.Normal.Y > 0.99f && Manifold.Points[0].Depth > 0.0f,
			"W1B.1: the capsule contact normal is +Y with a positive depth");

		const FVec3 Hull[4]{ FVec3{ 0.0f, 1.0f, 0.0f }, FVec3{ -1.0f, 0.0f, -1.0f },
			FVec3{ 1.0f, 0.0f, -1.0f }, FVec3{ 0.0f, 0.0f, 1.0f } };
		const FPhysicsShapeDesc HullShape = W1BHullShape(std::span<const FVec3>(Hull, 4));
		Expect(Physics.ComputeShapeContact(W1BBoxShape(3.0f, 0.5f, 3.0f), FVec3{ 0.0f, -0.5f, 0.0f },
				   FQuat{}, HullShape, FVec3{ 0.0f, -0.01f, 0.0f }, FQuat{}, Manifold),
			"W1B.1: a convex hull resting on a slab produces a contact");
		Expect(Manifold.Normal.Y > 0.9f, "W1B.1: the hull contact normal points up");

		const FVec3 TriA{ -5.0f, 0.0f, -5.0f };
		const FVec3 TriB{ 5.0f, 0.0f, -5.0f };
		const FVec3 TriC{ 0.0f, 0.0f, 5.0f };
		const FVec3 TriVertices[3]{ TriA, TriB, TriC };
		const FPhysicsShapeDesc TriangleShape = W1BHullShape(std::span<const FVec3>(TriVertices, 3));
		Expect(Physics.ComputeShapeContact(TriangleShape, FVec3{}, FQuat{}, UnitBox,
				   FVec3{ 0.0f, 0.48f, 0.0f }, FQuat{}, Manifold),
			"W1B.1: a crate resting on a single-triangle floor produces a contact");
		Expect(Manifold.ContactCount >= 3u,
			"W1B.1: the triangle floor yields a real POLYGON manifold (>= 3 points)");
		Expect(Manifold.Normal.Y > 0.99f, "W1B.1: the triangle floor normal is +Y");
	}

	// F.5 -- a yawed crate keeps its four-point manifold (the clip is orientation agnostic).
	{
		const FQuat Yaw = FQuat::FromAxisAngle(FVec3{ 0.0f, 1.0f, 0.0f }, 0.4f);
		FContactManifold Manifold;
		Expect(Physics.ComputeShapeContact(W1BBoxShape(5.0f, 0.5f, 5.0f), FVec3{ 0.0f, -0.5f, 0.0f },
				   FQuat{}, UnitBox, FVec3{ 0.0f, 0.49f, 0.0f }, Yaw, Manifold),
			"W1B.1: a yawed crate still contacts the slab");
		Expect(Manifold.ContactCount == 4u && Manifold.Normal.Y > 0.99f,
			"W1B.1: the yawed crate keeps four points and the slab's exact normal");
	}

	// F.6 -- determinism: the whole kernel is bit-identical across two identical calls.
	{
		const FQuat RotationA = FQuat::FromAxisAngle(FVec3{ 0.0f, 1.0f, 0.0f }, 0.73f);
		FContactManifold First;
		FContactManifold Second;
		(void)Physics.ComputeShapeContact(W1BBoxShape(0.5f, 0.7f, 0.9f), FVec3{ 0.1f, 0.2f, 0.3f },
			RotationA, W1BCapsuleShape(0.3f, 0.6f), FVec3{ 0.5f, 0.25f, 0.1f }, FQuat{}, First);
		(void)Physics.ComputeShapeContact(W1BBoxShape(0.5f, 0.7f, 0.9f), FVec3{ 0.1f, 0.2f, 0.3f },
			RotationA, W1BCapsuleShape(0.3f, 0.6f), FVec3{ 0.5f, 0.25f, 0.1f }, FQuat{}, Second);
		Expect(std::memcmp(&First, &Second, sizeof(FContactManifold)) == 0,
			"W1B.1: two identical narrow-phase calls are BYTE-IDENTICAL (memcmp == 0)");
		Expect(First.ContactCount > 0u, "W1B.1: the determinism probe really produced a contact");
		Expect(First.EpaResultType == Maho::EEpaResultType::Ok
				|| First.EpaResultType == Maho::EEpaResultType::MaxIterations,
			"W1B.1: a real penetration reports a usable EPA diagnostic (Ok / MaxIterations)");
	}

	// F.7 -- a degenerate description is rejected instead of producing a bogus contact.
	{
		FContactManifold Manifold;
		Expect(!Physics.ComputeShapeContact(W1BBoxShape(0.0f, 0.5f, 0.5f), FVec3{}, FQuat{}, UnitBox,
				   FVec3{}, FQuat{}, Manifold),
			"W1B.1: a zero-extent box description produces no contact");
		const FVec3 Duplicated[4]{ FVec3{}, FVec3{}, FVec3{}, FVec3{} };
		Expect(!Physics.ComputeShapeContact(W1BHullShape(std::span<const FVec3>(Duplicated, 4)),
				   FVec3{}, FQuat{}, UnitBox, FVec3{}, FQuat{}, Manifold),
			"W1B.1: a hull cloud with no spatial extent produces no contact");
	}

	// F.8 -- HULL vs HULL: the plan's "convex-convex GJK/EPA contact precision" case.
	{
		// A unit cube expressed as an eight-vertex hull (no axes involved: the kernel only sees support
		// points), so the analytic answer is exactly the box answer.
		FVec3 CubeVertices[8];
		std::size_t CubeCount = 0;
		for (int SignX = -1; SignX <= 1; SignX += 2)
		{
			for (int SignY = -1; SignY <= 1; SignY += 2)
			{
				for (int SignZ = -1; SignZ <= 1; SignZ += 2)
				{
					CubeVertices[CubeCount] = FVec3{ 0.5f * static_cast<float>(SignX),
						0.5f * static_cast<float>(SignY), 0.5f * static_cast<float>(SignZ) };
					++CubeCount;
				}
			}
		}
		const FPhysicsShapeDesc Hull = W1BHullShape(std::span<const FVec3>(CubeVertices, CubeCount));

		FContactManifold Manifold;
		Expect(Physics.ComputeShapeContact(Hull, FVec3{}, FQuat{}, Hull, FVec3{ 0.0f, 0.9f, 0.0f },
				   FQuat{}, Manifold),
			"W1B.1: hull-hull (two eight-vertex cubes) produces a contact");
		Expect(Manifold.ContactCount == 4u && Manifold.Normal.Y > 0.999f,
			"W1B.1: the hull-hull manifold has four points and an exact +Y normal");
		for (std::uint32_t Index = 0; Index < Manifold.ContactCount; ++Index)
		{
			Expect(W1BNear(Manifold.Points[Index].Depth, 0.1f, 2.0e-3f),
				"W1B.1: every hull-hull contact point reports the analytic depth 0.1 m");
		}

		// A tetrahedron (a genuinely non-box hull) resting on the cube's top face.
		const FVec3 Tetra[4]{ FVec3{ 0.0f, 1.0f, 0.0f }, FVec3{ -1.0f, 0.0f, -1.0f },
			FVec3{ 1.0f, 0.0f, -1.0f }, FVec3{ 0.0f, 0.0f, 1.0f } };
		const FPhysicsShapeDesc TetraShape = W1BHullShape(std::span<const FVec3>(Tetra, 4));
		Expect(Physics.ComputeShapeContact(Hull, FVec3{}, FQuat{}, TetraShape,
				   FVec3{ 0.0f, 0.45f, 0.0f }, FQuat{}, Manifold),
			"W1B.1: a tetrahedron hull resting on a cube hull produces a contact");
		Expect(Manifold.Normal.Y > 0.99f, "W1B.1: the tetrahedron-cube normal is +Y");
		Expect(Manifold.ContactCount >= 3u,
			"W1B.1: the tetrahedron's base triangle yields a polygon manifold (>= 3 points)");
		Expect(W1BNear(Manifold.Points[0].Depth, 0.05f, 2.0e-3f),
			"W1B.1: the tetrahedron-cube depth is the analytic 0.05 m");
	}
	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// G. TOI swept CCD.
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BSweeps(IPhysicsService& Physics)
{
	Physics.Clear();

	// G.1 -- the plan's headline case: 300 m/s at a 5 cm wall.
	FPhysicsBoxDesc Wall;
	Wall.Min         = FVec3{ 1.0f, -2.0f, -5.0f };
	Wall.Max         = FVec3{ 1.05f, 2.0f, 5.0f };
	Wall.SurfaceType = ESurfaceType::Metal;
	Wall.UserTag     = 555u;
	const auto WallHandle = Physics.AddStaticBox(Wall);
	Expect(WallHandle.IsValid(), "W1B.1: the 5 cm wall registered");

	const FPhysicsShapeDesc Ball = W1BSphereShape(0.1f);
	const FVec3             Start{ 0.0f, 0.0f, 0.0f };
	const float             Dt    = 1.0f / 60.0f;
	const FVec3             End   = Start + (FVec3{ 1.0f, 0.0f, 0.0f } * (300.0f * Dt));
	FPhysicsSweepHit        Hit;
	Expect(Physics.SweepShape(Ball, Start, FQuat{}, End, ECollisionChannelType::Projectile, Hit),
		"W1B.1: the 300 m/s sweep hit the thin wall (it did NOT tunnel)");
	Expect(Hit.HitToi > 0.0f && Hit.HitToi < 1.0f,
		"W1B.1: HitToi is strictly inside (0, 1) for a projectile that starts clear");
	Expect(Hit.Point.X > 0.88f && Hit.Point.X < 1.001f,
		"W1B.1: the reported contact point sits on the wall's near face");
	Expect(Hit.Normal.X < -0.99f, "W1B.1: the hit normal faces the incoming projectile");
	Expect(Hit.Box == WallHandle && Hit.EntityType == EPhysicsOverlapEntityType::StaticBox,
		"W1B.1: the sweep names the box it hit");
	Expect(Hit.UserTag == 555u && Hit.SurfaceType == ESurfaceType::Metal,
		"W1B.1: the sweep echoes the surface type and user tag of the hit box");
	Expect(W1BNear(Hit.Distance, Hit.HitToi * (End - Start).Length(), 1.0e-3f),
		"W1B.1: the reported distance is HitToi times the sweep length");

	// G.2 -- the SAME sweep at a third of the speed must produce a LATER Toi, not a different answer.
	{
		FPhysicsSweepHit SlowHit;
		const FVec3      SlowEnd = Start + (FVec3{ 1.0f, 0.0f, 0.0f } * (100.0f * Dt));
		Expect(Physics.SweepShape(Ball, Start, FQuat{}, SlowEnd,
				   ECollisionChannelType::Projectile, SlowHit),
			"W1B.1: the slow sweep also hits");
		Expect(SlowHit.HitToi > Hit.HitToi * 1.5f,
			"W1B.1: a slower sweep reports a LATER Toi (the Toi is a real fraction, not a constant)");
	}

	// G.3 -- start-in-contact answers Toi == 0.
	{
		FPhysicsSweepHit ContactHit;
		Expect(Physics.SweepShape(Ball, FVec3{ 0.9f, 0.0f, 0.0f }, FQuat{},
				   FVec3{ 1.0f, 0.0f, 0.0f }, ECollisionChannelType::Projectile, ContactHit),
			"W1B.1: a sweep that starts in contact still reports a hit");
		Expect(ContactHit.HitToi <= 1.0e-3f, "W1B.1: starting in contact reports HitToi == 0");
	}

	// G.4 -- ending exactly flush answers Toi == 1 (a legal hit, not a miss).
	{
		FPhysicsSweepHit FlushHit;
		Expect(Physics.SweepShape(Ball, FVec3{ 0.0f, 0.0f, 0.0f }, FQuat{},
				   FVec3{ 0.9f, 0.0f, 0.0f }, ECollisionChannelType::Projectile, FlushHit),
			"W1B.1: a sweep that ends flush against the wall reports a hit");
		Expect(FlushHit.HitToi >= 0.99f, "W1B.1: the flush sweep reports HitToi == 1");
	}

	// G.5 -- nothing in the way -> a clean miss with no stale data.
	{
		FPhysicsSweepHit Miss;
		Miss.HitToi = 0.5f;
		Expect(!Physics.SweepShape(Ball, FVec3{ 0.0f, 10.0f, 0.0f }, FQuat{},
				   FVec3{ 0.0f, 10.0f, 5.0f }, ECollisionChannelType::Projectile, Miss),
			"W1B.1: a sweep through empty space reports no hit");
		Expect(!Miss.bHit && Miss.HitToi == 1.0f,
			"W1B.1: a miss zeroes the hit and resets HitToi to 1");
	}

	// G.6 -- the channel policy: the bullet passes GLASS and stops on METAL.
	{
		Physics.SetCollisionResponse(ECollisionChannelType::Projectile,
			ECollisionChannelType::Debris, ECollisionResponseType::Overlap);
		FPhysicsBoxDesc Glass;
		Glass.Min         = FVec3{ 0.4f, -2.0f, -5.0f };
		Glass.Max         = FVec3{ 0.45f, 2.0f, 5.0f };
		Glass.ChannelType = ECollisionChannelType::Debris;
		Expect(Physics.AddStaticBox(Glass).IsValid(), "W1B.1: the glass pane registered");

		FPhysicsSweepHit ThroughGlass;
		Expect(Physics.SweepShape(Ball, Start, FQuat{}, End, ECollisionChannelType::Projectile,
				   ThroughGlass),
			"W1B.1: the bullet hit something on its way");
		Expect(ThroughGlass.Box == WallHandle && ThroughGlass.Point.X > 0.88f,
			"W1B.1: the bullet passed THROUGH the glass and stopped on the metal wall");
		Physics.ResetCollisionResponseMatrix();
	}

	// G.7 -- mesh and height-field targets are swept too.
	{
		Physics.Clear();
		const FVec3 Positions[4]{ FVec3{ -4.0f, 0.0f, -4.0f }, FVec3{ 4.0f, 0.0f, -4.0f },
			FVec3{ 4.0f, 0.0f, 4.0f }, FVec3{ -4.0f, 0.0f, 4.0f } };
		const std::uint32_t Indices[6]{ 0u, 1u, 2u, 0u, 2u, 3u };
		FPhysicsTriangleMeshDesc MeshDesc;
		MeshDesc.WorldPositions = std::span<const FVec3>(Positions, 4);
		MeshDesc.Indices        = std::span<const std::uint32_t>(Indices, 6);
		Expect(Physics.AddStaticTriangleMesh(MeshDesc).IsValid(), "W1B.1: the sweep floor mesh registered");

		FPhysicsSweepHit DownHit;
		Expect(Physics.SweepShape(W1BSphereShape(0.2f), FVec3{ 0.0f, 5.0f, 0.0f }, FQuat{},
				   FVec3{ 0.0f, -5.0f, 0.0f }, ECollisionChannelType::Projectile, DownHit),
			"W1B.1: a downward sweep hit the triangle-mesh floor");
		Expect(DownHit.HitToi > 0.45f && DownHit.HitToi < 0.55f,
			"W1B.1: the mesh hit lands at the geometric half of a symmetric sweep");
		Expect(DownHit.Normal.Y > 0.99f, "W1B.1: the mesh floor normal points up");
		Expect(DownHit.Mesh.IsValid(), "W1B.1: the mesh hit carries the mesh handle");

		std::vector<float> Heights(9u * 9u, 0.0f);
		FPhysicsHeightfieldDesc FieldDesc;
		FieldDesc.Heights     = std::span<const float>(Heights.data(), Heights.size());
		FieldDesc.ResolutionX = 9u;
		FieldDesc.ResolutionZ = 9u;
		FieldDesc.Origin      = FVec3{ -20.0f, 2.0f, -20.0f };
		FieldDesc.CellSizeX   = 5.0f;
		FieldDesc.CellSizeZ   = 5.0f;
		Expect(Physics.AddStaticHeightfield(FieldDesc).IsValid(),
			"W1B.1: the sweep terrain registered");
		FPhysicsSweepHit FieldHit;
		Expect(Physics.SweepShape(W1BSphereShape(0.1f), FVec3{ 0.0f, 20.0f, 0.0f }, FQuat{},
				   FVec3{ 0.0f, 0.0f, 0.0f }, ECollisionChannelType::Projectile, FieldHit),
			"W1B.1: a downward sweep hit the height field");
		Expect(FieldHit.Heightfield.IsValid() && FieldHit.Normal.Y > 0.99f,
			"W1B.1: the terrain hit carries the field handle and an up normal");
		Expect(W1BNear(FieldHit.Point.Y, 2.0f, 1.0e-2f),
			"W1B.1: the terrain hit lands exactly on the 2 m plateau");
	}
	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// G2. `RayHitsMesh`'s MaxDistance bound -- the P0 route-A engine bug's regression gate.
//
// The bug (`PhysicsModule.cpp::RayHitsMesh`): the strict-improvement test `Distance < Best` is skipped
// while no hit exists yet, so the FIRST triangle any entered leaf held won at ANY distance -- a 5 m
// query answered a 16 km hit. The BVH clip (`Best`, which starts at `MaxDistance`) only bounds the NODE
// box, and a leaf entered inside the ray's range can still hold a triangle past the ray's end. The fix
// is the `!(Distance <= MaxDistance) -> continue` bound the height-field kernel already applied, and
// these five cases pin it from every side: a far-only mesh, a far + near pair, the exact boundary, one
// ULP past the boundary, and an origin INSIDE the mesh AABB whose triangles are all out of range.
// ════════════════════════════════════════════════════════════════════════════════════════════════
/// @brief One static triangle mesh out of three world-space corners (the caller freed its arrays).
[[nodiscard]] inline Maho::FPhysicsMeshHandle W1BAddTriangleMesh(IPhysicsService& Physics, FVec3 A, FVec3 B,
	FVec3 C)
{
	const FVec3         Positions[3]{ A, B, C };
	const std::uint32_t Indices[3]{ 0u, 1u, 2u };
	FPhysicsTriangleMeshDesc Desc;
	Desc.WorldPositions = std::span<const FVec3>(Positions, 3);
	Desc.Indices        = std::span<const std::uint32_t>(Indices, 3);
	return Physics.AddStaticTriangleMesh(Desc);
}

inline void TestW1BMeshRayDistanceBound(IPhysicsService& Physics)
{
	Physics.Clear();

	// A triangle standing in the Y/Z plane at `X`, 2 m across: the ray is along +X from the origin.
	const auto PlaneTriangleAt = [&Physics](float X)
	{
		return W1BAddTriangleMesh(Physics, FVec3{ X, -1.0f, -1.0f }, FVec3{ X, -1.0f, 1.0f },
			FVec3{ X, 1.0f, 0.0f });
	};

	// ── R.1: a 5 m ray must NOT reach a triangle 100 m away ──────────────────────────────────────
	{
		const Maho::FPhysicsMeshHandle Far = PlaneTriangleAt(100.0f);
		Expect(Far.IsValid(), "Wave B2c/R.1: the 100 m triangle mesh registered");

		Maho::FRaycastHit Hit;
		Expect(!Physics.Raycast(FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.0f, 0.0f, 0.0f }, 5.0f, Hit),
			"Wave B2c/R.1: HARD: a 5 m ray reports NO hit on a triangle 100 m away (the pre-fix kernel "
			"answered a 100 m 'hit' at 5 m because the first triangle won unconditionally)");
		Expect(!Hit.bHit && Hit.Mesh.IsValid() == false,
			"Wave B2c/R.1: a miss leaves the answer zeroed (no stale mesh / distance)");

		// The SAME ray with a reach that really contains the triangle hits it at ~100 m: this is what
		// proves the miss above is the DISTANCE bound and not a broken mesh / direction / BVH.
		Maho::FRaycastHit Reachable;
		Expect(Physics.Raycast(FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.0f, 0.0f, 0.0f }, 200.0f,
				   Reachable),
			"Wave B2c/R.1: the same ray with a 200 m reach DOES hit the 100 m triangle");
		Expect(Reachable.bHit && Reachable.Mesh == Far && W1BNear(Reachable.Distance, 100.0f, 1.0e-2f),
			"Wave B2c/R.1: the long-reach hit lands at 100 m and names the triangle mesh");
		(void)Physics.RemoveStaticTriangleMesh(Far);
	}

	// ── R.2: far (100 m) + near (3 m) in ONE mesh: the 3 m one wins, the far one is not even a candidate
	{
		const FVec3 Positions[6]{ FVec3{ 100.0f, -1.0f, -1.0f }, FVec3{ 100.0f, -1.0f, 1.0f },
			FVec3{ 100.0f, 1.0f, 0.0f }, FVec3{ 3.0f, -1.0f, -1.0f }, FVec3{ 3.0f, -1.0f, 1.0f },
			FVec3{ 3.0f, 1.0f, 0.0f } };
		const std::uint32_t Indices[6]{ 0u, 1u, 2u, 3u, 4u, 5u };
		FPhysicsTriangleMeshDesc Desc;
		Desc.WorldPositions = std::span<const FVec3>(Positions, 6);
		Desc.Indices        = std::span<const std::uint32_t>(Indices, 6);
		const Maho::FPhysicsMeshHandle Pair = Physics.AddStaticTriangleMesh(Desc);
		Expect(Pair.IsValid(), "Wave B2c/R.2: the far + near mesh registered");

		// The RAY ORDER is what makes this a regression gate: the far triangle is triangle 0, i.e. the
		// one a front-to-back traversal may meet FIRST inside a leaf that was entered because the ray's
		// origin is inside the mesh's own (huge) AABB.
		Maho::FRaycastHit Hit;
		Expect(Physics.Raycast(FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.0f, 0.0f, 0.0f }, 5.0f, Hit),
			"Wave B2c/R.2: the 5 m ray hits the NEAR triangle of the pair");
		Expect(Hit.bHit && W1BNear(Hit.Distance, 3.0f, 1.0e-3f),
			"Wave B2c/R.2: HARD: the reported distance is 3 m -- the 100 m triangle was rejected by the "
			"MaxDistance bound instead of winning as the first candidate");
		Expect(Hit.Normal.X < -0.99f, "Wave B2c/R.2: the near hit's normal faces the incoming ray");
		(void)Physics.RemoveStaticTriangleMesh(Pair);
	}

	// ── R.3: the exact boundary is ACCEPTED (`<= MaxDistance`, not `<`) ──────────────────────────
	{
		const Maho::FPhysicsMeshHandle Exact = PlaneTriangleAt(3.0f);
		Expect(Exact.IsValid(), "Wave B2c/R.3: the 3 m triangle mesh registered");

		Maho::FRaycastHit Hit;
		Expect(Physics.Raycast(FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.0f, 0.0f, 0.0f }, 3.0f, Hit),
			"Wave B2c/R.3: HARD: a ray whose reach EQUALS the triangle's distance still hits it "
			"(the bound is `Distance <= MaxDistance`, the height-field kernel's own form)");
		Expect(Hit.bHit && W1BNear(Hit.Distance, 3.0f, 1.0e-3f),
			"Wave B2c/R.3: the boundary hit reports the 3 m distance");

		// One ULP short of the distance is a MISS: the bound is not a tolerance.
		const float JustShort = std::nextafter(3.0f, 0.0f);
		Maho::FRaycastHit ShortHit;
		Expect(!Physics.Raycast(FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.0f, 0.0f, 0.0f }, JustShort,
				   ShortHit),
			"Wave B2c/R.3: HARD: a reach one ULP BELOW the distance is a MISS (no epsilon widening of "
			"the bound)");
		Expect(!ShortHit.bHit, "Wave B2c/R.3: the ULP-short miss leaves the answer zeroed");

		// One ULP past the distance is a HIT.
		Maho::FRaycastHit PastHit;
		Expect(Physics.Raycast(FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.0f, 0.0f, 0.0f },
				   std::nextafter(3.0f, 4.0f), PastHit),
			"Wave B2c/R.3: a reach one ULP ABOVE the distance is a HIT");
		(void)Physics.RemoveStaticTriangleMesh(Exact);
	}

	// ── R.4: the origin is INSIDE the mesh AABB but every triangle is out of range ────────────────
	//
	// This is the case the BVH alone cannot answer: the root node's box contains the origin, so the
	// traversal really enters it, and both triangles lie outside the ray's reach (one far ahead, one
	// behind). Only the per-triangle bound can turn it into a miss.
	{
		const FVec3 Positions[6]{ FVec3{ 100.0f, -1.0f, -1.0f }, FVec3{ 100.0f, -1.0f, 1.0f },
			FVec3{ 100.0f, 1.0f, 0.0f }, FVec3{ -100.0f, -1.0f, -1.0f }, FVec3{ -100.0f, -1.0f, 1.0f },
			FVec3{ -100.0f, 1.0f, 0.0f } };
		const std::uint32_t Indices[6]{ 0u, 1u, 2u, 3u, 4u, 5u };
		FPhysicsTriangleMeshDesc Desc;
		Desc.WorldPositions = std::span<const FVec3>(Positions, 6);
		Desc.Indices        = std::span<const std::uint32_t>(Indices, 6);
		const Maho::FPhysicsMeshHandle Straddle = Physics.AddStaticTriangleMesh(Desc);
		Expect(Straddle.IsValid(),
			"Wave B2c/R.4: the straddling mesh (triangles at +/-100 m) registered");

		Maho::FRaycastHit Hit;
		Expect(!Physics.Raycast(FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.0f, 0.0f, 0.0f }, 5.0f, Hit),
			"Wave B2c/R.4: HARD: an origin INSIDE the mesh AABB with every triangle out of range "
			"answers NO hit (the node box alone would have admitted both)");
		Expect(!Hit.bHit, "Wave B2c/R.4: the in-AABB miss leaves the answer zeroed");

		// The reach that really contains the far triangle still works, so the miss is the bound again.
		Maho::FRaycastHit FarHit;
		Expect(Physics.Raycast(FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.0f, 0.0f, 0.0f }, 150.0f,
				   FarHit)
				&& W1BNear(FarHit.Distance, 100.0f, 1.0e-2f),
			"Wave B2c/R.4: a 150 m reach hits the +100 m triangle of the same mesh");
		(void)Physics.RemoveStaticTriangleMesh(Straddle);
	}

	Expect(Physics.GetTriangleMeshCount() == 0u,
		"Wave B2c/R: every probe mesh was unregistered (the bound tests leak nothing)");
	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// H. The deterministic rigid-body solver.
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BRigidBodies(IPhysicsService& Physics)
{
	Physics.Clear();

	// H.1 -- analytic free fall: semi-implicit Euler integrates gravity exactly as documented.
	{
		FRigidBodyDesc Desc;
		Desc.Shape           = W1BSphereShape(0.2f);
		Desc.Position        = FVec3{ 0.0f, 100.0f, 0.0f };
		Desc.Mass            = 2.0f;
		Desc.LinearDamping   = 0.0f;
		Desc.AngularDamping  = 0.0f;
		Desc.GravityScale    = 1.0f;
		const FPhysicsRigidBodyHandle Faller = Physics.AddRigidBody(Desc);
		Expect(Faller.IsValid(), "W1B.1: the falling body registered");

		W1BStep(Physics, 60, 1u);
		FRigidBodyState State;
		Expect(Physics.GetRigidBodyState(Faller, State), "W1B.1: the falling body's state is readable");
		Expect(W1BNear(State.LinearVelocity.Y, W1BGravity, 1.0e-3f),
			"W1B.1: after 1 s the velocity is exactly g*1 s (9.81 m/s down)");
		// Semi-implicit Euler: `y_n = y_0 + g * dt^2 * n * (n + 1) / 2` for `n == 60` steps.
		const float StepDt      = 1.0f / 60.0f;
		const float StepCount   = 60.0f;
		const float ExpectedY   = 100.0f
			+ (W1BGravity * 0.5f * StepDt * StepDt * StepCount * (StepCount + 1.0f));
		Expect(W1BNear(State.Position.Y, ExpectedY, 2.0e-2f),
			"W1B.1: the position matches the closed-form semi-implicit Euler sum");
		Expect(!State.bSleeping, "W1B.1: a free-falling body never sleeps");
		Expect(Physics.RemoveRigidBody(Faller), "W1B.1: the falling body was removed");
		Expect(!Physics.RemoveRigidBody(Faller),
			"W1B.1: a stale rigid-body handle answers false");
	}

	// H.2 -- a crate falls onto a static slab and comes to REST (and sleeps).
	{
		Physics.Clear();
		Expect(W1BAddFloor(Physics), "W1B.1: the rest floor registered");
		const FPhysicsRigidBodyHandle Crate = W1BAddCrate(Physics, FVec3{ 0.0f, 2.0f, 0.0f });
		Expect(Crate.IsValid(), "W1B.1: the resting crate registered");
		W1BStep(Physics, 120);

		FRigidBodyState State;
		Expect(Physics.GetRigidBodyState(Crate, State), "W1B.1: the resting crate's state is readable");
		Expect(W1BNear(State.Position.Y, 0.5f, 0.02f),
			"W1B.1: the crate rests exactly on the slab (y == 0.5)");
		Expect(State.bOnGround, "W1B.1: the resting crate reports bOnGround");
		Expect(State.GroundNormal.Y > 0.99f, "W1B.1: the ground normal is +Y");
		Expect(State.bSleeping, "W1B.1: the resting crate fell ASLEEP (energy sleep)");
		Expect(State.KineticEnergy < 1.0e-4f, "W1B.1: a sleeping crate has ~zero kinetic energy");
		Expect(W1BNear(State.InertiaDiagonal.X, 1.0f / 6.0f, 1.0e-5f)
				&& W1BNear(State.InertiaDiagonal.Y, 1.0f / 6.0f, 1.0e-5f),
			"W1B.1: a 1 kg / 1 m cube reports the closed-form inertia 1/6 kg m^2");
		Expect(W1BNear(State.Mass, 1.0f, 1.0e-6f), "W1B.1: the authored mass is what the body reports");
	}

	// H.3 -- three crates stacked: they settle, they do not jitter, they all sleep.
	{
		Physics.Clear();
		Expect(W1BAddFloor(Physics), "W1B.1: the stack floor registered");
		const FPhysicsRigidBodyHandle Bottom = W1BAddCrate(Physics, FVec3{ 0.0f, 0.5f, 0.0f });
		const FPhysicsRigidBodyHandle Middle = W1BAddCrate(Physics, FVec3{ 0.0f, 1.52f, 0.0f });
		const FPhysicsRigidBodyHandle Top    = W1BAddCrate(Physics, FVec3{ 0.0f, 2.54f, 0.0f });
		Expect(Bottom.IsValid() && Middle.IsValid() && Top.IsValid(),
			"W1B.1: the three stack crates registered");

		W1BStep(Physics, 120);
		FRigidBodyState S0;
		FRigidBodyState S1;
		FRigidBodyState S2;
		(void)Physics.GetRigidBodyState(Bottom, S0);
		(void)Physics.GetRigidBodyState(Middle, S1);
		(void)Physics.GetRigidBodyState(Top, S2);
		Expect(W1BNear(S0.Position.Y, 0.5f, 0.05f), "W1B.1: the bottom crate stays on the floor");
		Expect(W1BNear(S1.Position.Y, 1.5f, 0.08f), "W1B.1: the middle crate stays at 1.5 m");
		Expect(W1BNear(S2.Position.Y, 2.5f, 0.10f), "W1B.1: the top crate stays at 2.5 m");
		Expect(S0.bSleeping && S1.bSleeping && S2.bSleeping,
			"W1B.1: the whole 3-crate stack SLEEPS (no permanent jitter)");
		Expect(std::fabs(S0.Position.X) < 0.1f && std::fabs(S2.Position.X) < 0.15f
				&& std::fabs(S2.Position.Z) < 0.15f,
			"W1B.1: the stack does not drift sideways while it settles");
		Expect(S2.KineticEnergy < 1.0e-3f, "W1B.1: the top crate's residual energy is ~zero");
	}

	// H.4 -- an off-centre impulse produces the closed-form linear AND angular response.
	{
		Physics.Clear();
		const FPhysicsRigidBodyHandle Body = W1BAddCrate(Physics, FVec3{ 0.0f, 0.0f, 0.0f });
		FRigidBodyState Before;
		(void)Physics.GetRigidBodyState(Body, Before);
		Expect(Before.AngularVelocity.Length() < 1.0e-6f, "W1B.1: the body starts at rest");

		Expect(Physics.ApplyRigidBodyImpulse(Body, FVec3{ 0.0f, 0.0f, 10.0f },
				   FVec3{ 0.5f, 0.0f, 0.0f }),
			"W1B.1: the off-centre impulse was accepted");
		FRigidBodyState After;
		(void)Physics.GetRigidBodyState(Body, After);
		Expect(W1BNear(After.LinearVelocity.Z, 10.0f, 1.0e-3f),
			"W1B.1: impulse / mass is exactly the linear velocity (10 N s / 1 kg)");
		// r x J = (0.5,0,0) x (0,0,10) = (0,-5,0); Iyy = 1/6  =>  w = -30 rad/s.
		Expect(W1BNear(After.AngularVelocity.Y, -30.0f, 0.05f),
			"W1B.1: the angular response matches inv(I) * (r x J) == -30 rad/s");
		Expect(After.KineticEnergy > 0.0f && std::isfinite(After.KineticEnergy),
			"W1B.1: the kinetic energy is finite and positive after the impulse");
	}

	// H.5 -- two materials, one ramp: ice slides further than rubber.
	{
		Physics.Clear();
		FPhysicsMaterialDesc Ice;
		Ice.StaticFriction  = 0.02f;
		Ice.DynamicFriction = 0.02f;
		const FPhysicsMaterialHandle IceHandle = Physics.RegisterPhysicsMaterial(Ice);
		FPhysicsMaterialDesc Rubber;
		Rubber.StaticFriction  = 1.2f;
		Rubber.DynamicFriction = 1.0f;
		const FPhysicsMaterialHandle RubberHandle = Physics.RegisterPhysicsMaterial(Rubber);
		Expect(IceHandle.IsValid() && RubberHandle.IsValid(), "W1B.1: both ramp materials registered");

		// A 20 degree ramp out of two triangles (static box descriptors are axis aligned).
		const FVec3 RampPositions[4]{ FVec3{ -5.0f, 0.0f, -5.0f }, FVec3{ 5.0f, 0.0f, -5.0f },
			FVec3{ 5.0f, 3.64f, 5.0f }, FVec3{ -5.0f, 3.64f, 5.0f } };
		const std::uint32_t RampIndices[6]{ 0u, 1u, 2u, 0u, 2u, 3u };
		FPhysicsTriangleMeshDesc RampDesc;
		RampDesc.WorldPositions = std::span<const FVec3>(RampPositions, 4);
		RampDesc.Indices        = std::span<const std::uint32_t>(RampIndices, 6);
		Expect(Physics.AddStaticTriangleMesh(RampDesc).IsValid(), "W1B.1: the 20 degree ramp registered");

		const auto Slide = [&Physics](FPhysicsMaterialHandle Material, float& OutZ)
		{
			const FPhysicsRigidBodyHandle Body = W1BAddCrate(Physics, FVec3{ 0.0f, 2.2f, 0.0f }, 1.0f,
				Material);
			W1BStep(Physics, 120);
			FRigidBodyState State;
			(void)Physics.GetRigidBodyState(Body, State);
			OutZ = State.Position.Z;
			Expect(Physics.RemoveRigidBody(Body), "W1B.1: the ramp probe was removed");
		};
		float IceZ = 0.0f;
		float RubberZ = 0.0f;
		Slide(IceHandle, IceZ);
		Slide(RubberHandle, RubberZ);
		// The ramp descends towards -Z, so "slid further" means a MORE NEGATIVE z.
		Expect(IceZ < RubberZ - 0.3f,
			"W1B.1: the ice crate slides measurably further down the same ramp than the rubber crate");
	}

	// H.6 -- CCD at 300 m/s: the body stops at the wall instead of tunnelling through it.
	{
		Physics.Clear();
		FPhysicsBoxDesc Wall;
		Wall.Min = FVec3{ 1.0f, -2.0f, -5.0f };
		Wall.Max = FVec3{ 1.05f, 2.0f, 5.0f };
		Expect(Physics.AddStaticBox(Wall).IsValid(), "W1B.1: the CCD wall registered");

		FRigidBodyDesc Desc;
		Desc.Shape          = W1BSphereShape(0.1f);
		Desc.Position       = FVec3{ 0.0f, 0.0f, 0.0f };
		Desc.LinearVelocity = FVec3{ 300.0f, 0.0f, 0.0f };
		Desc.Mass           = 0.05f;
		Desc.GravityScale   = 0.0f;
		Desc.bEnableCcd     = true;
		Desc.ChannelType    = ECollisionChannelType::Projectile;
		const FPhysicsRigidBodyHandle Projectile = Physics.AddRigidBody(Desc);
		Expect(Projectile.IsValid(), "W1B.1: the CCD projectile registered");

		float WorstX = 0.0f;
		const float CcdDt = 1.0f / 60.0f;
		for (int Step = 0; Step < 8; ++Step)
		{
			Physics.StepRigidBodies(CcdDt, 1u);
			FRigidBodyState State;
			(void)Physics.GetRigidBodyState(Projectile, State);
			WorstX = (std::max)(WorstX, State.Position.X);
		}
		Expect(WorstX < 1.0f,
			"W1B.1: the 300 m/s CCD body never crossed the wall face (no tunnelling)");
	}

	// H.7 -- SetRigidBodyVelocity wakes a sleeping body (a kick must not be ignored).
	{
		Physics.Clear();
		Expect(W1BAddFloor(Physics), "W1B.1: the wake floor registered");
		const FPhysicsRigidBodyHandle Body = W1BAddCrate(Physics, FVec3{ 0.0f, 0.5f, 0.0f });
		W1BStep(Physics, 120);
		FRigidBodyState Sleeping;
		(void)Physics.GetRigidBodyState(Body, Sleeping);
		Expect(Sleeping.bSleeping, "W1B.1: the crate slept before the kick");
		Expect(Physics.SetRigidBodyVelocity(Body, FVec3{ 0.0f, 6.0f, 0.0f }, FVec3{}),
			"W1B.1: the velocity set was accepted");
		FRigidBodyState Woken;
		(void)Physics.GetRigidBodyState(Body, Woken);
		Expect(!Woken.bSleeping && W1BNear(Woken.LinearVelocity.Y, 6.0f, 1.0e-6f),
			"W1B.1: setting a velocity WOKE the body and applied the velocity");
		W1BStep(Physics, 6);
		FRigidBodyState Rising;
		(void)Physics.GetRigidBodyState(Body, Rising);
		Expect(Rising.Position.Y > 0.6f, "W1B.1: the woken crate actually left the ground");
	}

	// H.8 -- 120 steps, twice, byte for byte.
	{
		const auto RunScene = [&Physics](std::vector<FRigidBodyState>& Out)
		{
			Physics.Clear();
			(void)W1BAddFloor(Physics);
			FPhysicsMaterialDesc Slick;
			Slick.StaticFriction  = 0.3f;
			Slick.DynamicFriction = 0.2f;
			const FPhysicsMaterialHandle SlickHandle = Physics.RegisterPhysicsMaterial(Slick);
			std::array<FPhysicsRigidBodyHandle, 5> Bodies{};
			for (std::size_t Index = 0; Index < Bodies.size(); ++Index)
			{
				const float X = -1.5f + (1.0f * static_cast<float>(Index));
				const float Y = 1.2f + (0.9f * static_cast<float>(Index));
				Bodies[Index] = W1BAddCrate(Physics, FVec3{ X, Y, 0.3f }, 1.0f + (0.25f * static_cast<float>(Index)),
					(Index == 2u) ? SlickHandle : FPhysicsMaterialHandle{});
			}
			Out.clear();
			for (int Step = 0; Step < 120; ++Step)
			{
				Physics.StepRigidBodies(1.0f / 60.0f, 2u);
				for (const FPhysicsRigidBodyHandle Handle : Bodies)
				{
					// Fill the vector element IN PLACE: `GetRigidBodyState` zeroes the whole struct
					// (padding included), which is what makes the `memcmp` below a byte comparison that
					// really says "the simulation was identical", not "the stack happened to match".
					const std::size_t Slot = Out.size();
					Out.resize(Slot + 1u);
					if (!Physics.GetRigidBodyState(Handle, Out[Slot]))
					{
						Out.resize(Slot);
					}
				}
			}
		};
		std::vector<FRigidBodyState> First;
		std::vector<FRigidBodyState> Second;
		RunScene(First);
		RunScene(Second);
		Expect(First.size() == Second.size() && First.size() == (120u * 5u),
			"W1B.1: both determinism runs produced 120 x 5 states");
		Expect(std::memcmp(First.data(), Second.data(), First.size() * sizeof(FRigidBodyState)) == 0,
			"W1B.1: two independent 120-step rigid-body runs are BYTE-IDENTICAL (memcmp == 0)");
	}

	// H.9 -- a hostile step (NaN / zero / negative dt) advances nothing.
	{
		Physics.Clear();
		const FPhysicsRigidBodyHandle Body = W1BAddCrate(Physics, FVec3{ 0.0f, 5.0f, 0.0f });
		FRigidBodyState Before;
		(void)Physics.GetRigidBodyState(Body, Before);
		Physics.StepRigidBodies(0.0f, 2u);
		Physics.StepRigidBodies(-1.0f, 2u);
		Physics.StepRigidBodies(std::numeric_limits<float>::quiet_NaN(), 2u);
		FRigidBodyState After;
		(void)Physics.GetRigidBodyState(Body, After);
		Expect(std::memcmp(&Before, &After, sizeof(FRigidBodyState)) == 0,
			"W1B.1: a zero / negative / NaN dt advances nothing at all");
		Expect(Physics.GetRigidBodyCount() == 1u, "W1B.1: the body count is one");
	}
	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// I. Backward compatibility of every pre-1B slot (the append-only red line).
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BBackwardCompatibility(IPhysicsService& Physics)
{
	Physics.Clear();

	// I.1 -- Wave 0 boxes + raycast.
	FPhysicsBoxDesc Box;
	Box.Min         = FVec3{ -2.0f, -1.0f, -2.0f };
	Box.Max         = FVec3{ 2.0f, 1.0f, 2.0f };
	Box.SurfaceType = ESurfaceType::Metal;
	Box.UserTag     = 321u;
	const auto BoxHandle = Physics.AddStaticBox(Box);
	Expect(BoxHandle.IsValid() && Physics.GetBoxCount() == 1u,
		"W1B.1: a Wave 0 box still registers and counts");
	Maho::FRaycastHit Hit;
	Expect(Physics.Raycast(FVec3{ 0.0f, 10.0f, 0.0f }, FVec3{ 0.0f, -1.0f, 0.0f }, 100.0f, Hit),
		"W1B.1: a Wave 0 raycast still hits its box");
	Expect(Hit.Box == BoxHandle && W1BNear(Hit.Distance, 9.0f, 1.0e-3f)
			&& Hit.SurfaceType == ESurfaceType::Metal && Hit.UserTag == 321u,
		"W1B.1: the Wave 0 raycast still reports distance / surface / tag exactly");
	Expect(Physics.LineOfSight(FVec3{ 0.0f, 10.0f, 0.0f }, FVec3{ 0.0f, 5.0f, 0.0f }),
		"W1B.1: Wave 0 line of sight above the box is still clear");
	Expect(!Physics.LineOfSight(FVec3{ 0.0f, 10.0f, 0.0f }, FVec3{ 0.0f, -10.0f, 0.0f }),
		"W1B.1: Wave 0 line of sight through the box is still blocked");

	// I.2 -- Wave B triangle meshes.
	const FVec3 Positions[4]{ FVec3{ 10.0f, 5.0f, -2.0f }, FVec3{ 14.0f, 5.0f, -2.0f },
		FVec3{ 14.0f, 5.0f, 2.0f }, FVec3{ 10.0f, 5.0f, 2.0f } };
	const std::uint32_t Indices[6]{ 0u, 1u, 2u, 0u, 2u, 3u };
	FPhysicsTriangleMeshDesc MeshDesc;
	MeshDesc.WorldPositions = std::span<const FVec3>(Positions, 4);
	MeshDesc.Indices        = std::span<const std::uint32_t>(Indices, 6);
	MeshDesc.UserTag        = 654u;
	const auto MeshHandle = Physics.AddStaticTriangleMesh(MeshDesc);
	Expect(MeshHandle.IsValid() && Physics.GetTriangleMeshCount() == 1u
			&& Physics.GetTotalTriangleCount() == 2u,
		"W1B.1: a Wave B mesh still registers with its two triangles");
	Expect(Physics.Raycast(FVec3{ 12.0f, 20.0f, 0.0f }, FVec3{ 0.0f, -1.0f, 0.0f }, 100.0f, Hit)
			&& Hit.Mesh == MeshHandle && W1BNear(Hit.Distance, 15.0f, 1.0e-3f),
		"W1B.1: a Wave B mesh raycast still hits at the exact distance");

	// I.3 -- Wave 1A height fields.
	std::vector<float> Heights(5u * 5u, 0.0f);
	FPhysicsHeightfieldDesc FieldDesc;
	FieldDesc.Heights     = std::span<const float>(Heights.data(), Heights.size());
	FieldDesc.ResolutionX = 5u;
	FieldDesc.ResolutionZ = 5u;
	FieldDesc.Origin      = FVec3{ -40.0f, 3.0f, -40.0f };
	FieldDesc.CellSizeX   = 4.0f;
	FieldDesc.CellSizeZ   = 4.0f;
	const auto FieldHandle = Physics.AddStaticHeightfield(FieldDesc);
	Expect(FieldHandle.IsValid() && Physics.GetHeightfieldCount() == 1u,
		"W1B.1: a Wave 1A height field still registers");
	float SampleHeight = 0.0f;
	FVec3 SampleNormal{};
	Expect(Physics.SampleHeightfield(FieldHandle, -40.0f, -40.0f, SampleHeight, SampleNormal)
			&& W1BNear(SampleHeight, 3.0f, 1.0e-4f) && SampleNormal.Y > 0.99f,
		"W1B.1: SampleHeightfield still answers the exact plateau height and an up normal");

	// I.4 -- the Wave B character controller.
	Maho::FCharacterMovementState State;
	State.FeetPosition = FVec3{ -40.0f, 8.0f, -40.0f };
	State.bOnGround    = false;
	State.MoveModeType = Maho::ECharacterMoveModeType::Falling;
	Maho::FCharacterMoveInput Input;
	Input.WishHorizontalVelocity = FVec3{ 0.0f, 0.0f, 0.0f };
	Input.Dt                     = 1.0f / 60.0f;
	Maho::FCharacterMovementConfig Config;
	for (int Step = 0; Step < 180; ++Step)
	{
		State = Physics.StepCharacterMovement(State, Input, Config);
	}
	Expect(State.bOnGround && W1BNear(State.FeetPosition.Y, 3.0f, 1.0e-2f),
		"W1B.1: StepCharacterMovement still lands on the terrain at exactly 3 m");

	// I.5 -- the legacy capsule mover (it applies ONE internal gravity step per call, so it falls on the
	//        caller's cadence: 120 frames from 6 m to the 3 m plateau).
	Maho::FCapsuleMoveResult Moved;
	Moved.FinalPosition = FVec3{ -40.0f, 6.0f, -40.0f };
	Moved.Velocity      = FVec3{};
	for (int Step = 0; Step < 120; ++Step)
	{
		Moved = Physics.MoveCapsule(Moved.FinalPosition, Moved.Velocity, 0.4f, 1.8f, 1.0f / 60.0f);
	}
	Expect(Moved.bOnGround && W1BNear(Moved.FinalPosition.Y, 3.0f, 1.0e-2f),
		"W1B.1: MoveCapsule still lands on the terrain at exactly 3 m");

	// I.6 -- Clear() reset the world but kept the material registry semantics documented above.
	Expect(Physics.GetBoxCount() == 1u && Physics.GetTriangleMeshCount() == 1u
			&& Physics.GetHeightfieldCount() == 1u,
		"W1B.1: the three legacy shape families coexist with the Wave 1B state");
	Physics.Clear();
	Expect(Physics.GetBoxCount() == 0u && Physics.GetTriangleMeshCount() == 0u
			&& Physics.GetHeightfieldCount() == 0u && Physics.GetRigidBodyCount() == 0u
			&& Physics.GetTriggerVolumeCount() == 0u,
		"W1B.1: Clear() releases every shape family, body and trigger");
	Expect(Physics.GetCollisionResponse(ECollisionChannelType::Projectile,
			   ECollisionChannelType::WorldStatic) == ECollisionResponseType::Block,
		"W1B.1: Clear() restored the default response preset");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void RunWave1BChaosPhysicsTests()
{
	std::printf("[W1B.1] Chaos-grade physics suite starting (previous checks=%d failures=%d)\n",
		GChecks, GFailures);
	std::fflush(stdout);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 1> Batch{ "Physics" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Physics"),
		"W1B.1: Physics.dll installed standalone (the Chaos kernel needs no sibling plugin)");

	IPhysicsService* Physics = Maho::GetPhysicsService();
	Expect(Physics != nullptr,
		"W1B.1: GetPhysicsService() resolved the Wave 1B contract across the DLL boundary");
	if (Physics == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	TestW1BTypeAbi(*Physics);
	TestW1BChannelMatrix(*Physics);
	TestW1BMaterials(*Physics);
	TestW1BOverlapQueries(*Physics);
	TestW1BTriggers(*Physics);
	TestW1BNarrowPhase(*Physics);
	TestW1BSweeps(*Physics);
	// P0 route-A engine bug 2: `RayHitsMesh`'s MaxDistance bound (a 5 m ray once answered 16 km).
	TestW1BMeshRayDistanceBound(*Physics);
	TestW1BRigidBodies(*Physics);
	TestW1BBackwardCompatibility(*Physics);

	std::printf("[W1B.1] physics Chaos kernel done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	Physics->Clear();
	Modules.UninstallAll();
	Expect(Maho::GetPhysicsService() == nullptr,
		"W1B.1: UninstallAll withdrew the service (no dangling pointer across the next suite)");

	std::printf("[W1B.1] Chaos-grade physics suite finished (checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave1B
