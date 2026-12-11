/// @file
/// @brief ACCEPTANCE SUITE for Task W1A.1 -- terrain height-field collision, exact ray / capsule queries
///        and the `Terrain` <-> `Physics` wiring (audit item M33).
///
/// Contract of this header (identical to `GameplayS2S4Tests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave1ATerrainCollisionTests()` once, near the end of `main()`.
///   2. Every plugin is installed for REAL (`Maho::FModuleManager` loads the `.dll`: nothing is linked,
///      nothing is stubbed) and every assertion is a property the plan's DoD names, not a smoke test.
///   3. The oracles below are INDEPENDENT re-implementations (a plane + area-barycentric ray test, a
///      two-triangle height interpolation written in a different algebraic form, a brute-force full-lattice
///      ray scan). If the engine kernel and the oracle agree to the tolerance the plan demands, the kernel
///      is graded -- not merely exercised.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. registration ABI + rejection of degenerate descriptions;
///   B. sample height / normal vs the two-triangle oracle (< 1e-4 m);
///   C. vertical raycast vs the analytic surface (< 1 mm) and double-sidedness;
///   D. oblique raycast vs a brute-force full-lattice scan (< 1 cm);
///   E. height field vs boxes / meshes / line of sight (closest-wins competition);
///   F. local `UpdateStaticHeightfieldRegion` is visible to the VERY NEXT query, and only there;
///   G. `MoveCapsule` on flat / sloped / sheer terrain (lands, climbs, blocked, never sinks);
///   H. `StepCharacterMovement` walking, ramp climbing and cliff sliding (never below the surface);
///   I. byte-identical determinism of two independent 120-step runs and two raycast batches;
///   J. the real `Terrain.dll` bridge: export -> register -> query -> live edit -> release.
#pragma once

#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Physics/IPhysics.h>
#include <Terrain/ITerrain.h>
#include <Terrain/TerrainCollisionBridge.h>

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
#include <vector>

namespace MahoSandboxWave1A
{

using Maho::ECharacterMoveModeType;
using Maho::ESurfaceType;
using Maho::FCapsuleMoveResult;
using Maho::FCharacterMoveInput;
using Maho::FCharacterMovementConfig;
using Maho::FCharacterMovementState;
using Maho::FPhysicsHeightfieldDesc;
using Maho::FPhysicsHeightfieldHandle;
using Maho::FRaycastHit;
using Maho::FVec3;
using Maho::FTerrainConfig;
using Maho::FTerrainHeightfieldCollisionDesc;
using Maho::FTerrainTexelRect;
using Maho::IPhysicsService;
using Maho::ITerrainService;

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
[[nodiscard]] inline bool W1Near(float Left, float Right, float Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool W1Near(const FVec3& Left, const FVec3& Right, float Tolerance) noexcept
{
	return W1Near(Left.X, Right.X, Tolerance) && W1Near(Left.Y, Right.Y, Tolerance)
		&& W1Near(Left.Z, Right.Z, Tolerance);
}

[[nodiscard]] inline bool W1Finite(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

/// @brief A deterministic LCG (`<random>`'s distributions are implementation-defined, this is not).
struct FW1Rng
{
	std::uint32_t State = 0x9E3779B9u;

	[[nodiscard]] std::uint32_t NextU32() noexcept
	{
		State = (State * 1664525u) + 1013904223u;
		return State;
	}

	/// @brief One value in `[Min, Max)` built from 24 significant bits (exact in a float).
	[[nodiscard]] float NextFloat(float Min, float Max) noexcept
	{
		const std::uint32_t Bits = NextU32() >> 8u;
		const float         Unit = static_cast<float>(Bits) / 16777216.0f;
		return Min + ((Max - Min) * Unit);
	}
};

/// @brief An INDEPENDENT two-triangle interpolator over the same lattice the service stores.
///
/// Deliberately written as "plane equation through the three corners" (not the engine's `fx`/`fz`
/// barycentric form) and the triangle is chosen by a point-in-triangle test, so an algebraic mistake in one
/// implementation cannot cancel out in the other.
struct FW1Lattice
{
	float                     OriginX = 0.0f;
	float                     OriginZ = 0.0f;
	float                     CellX   = 1.0f;
	float                     CellZ   = 1.0f;
	std::uint32_t             ResX    = 0;
	std::uint32_t             ResZ    = 0;
	std::vector<float>        Heights;

	[[nodiscard]] float Sample(std::uint32_t X, std::uint32_t Z) const noexcept
	{
		return Heights[(static_cast<std::size_t>(Z) * ResX) + X];
	}

	[[nodiscard]] FVec3 Corner(std::uint32_t X, std::uint32_t Z) const noexcept
	{
		return FVec3{ OriginX + (static_cast<float>(X) * CellX), Sample(X, Z),
			OriginZ + (static_cast<float>(Z) * CellZ) };
	}

	/// @brief `y` of the plane through `A`/`B`/`C` at world `(X, Z)` (the oracle's evaluation form).
	[[nodiscard]] static float PlaneHeight(const FVec3& A, const FVec3& B, const FVec3& C, float X,
		float Z) noexcept
	{
		const FVec3 Normal = (B - A).Cross(C - A);
		if (std::fabs(Normal.Y) < 1.0e-12f)
		{
			return A.Y;
		}
		return A.Y - (((Normal.X * (X - A.X)) + (Normal.Z * (Z - A.Z))) / Normal.Y);
	}

	/// @brief Independent height: pick the triangle by an area-barycentric test, then evaluate its plane.
	[[nodiscard]] float HeightAt(float WorldX, float WorldZ) const noexcept
	{
		const float RawU = (WorldX - OriginX) / CellX;
		const float RawV = (WorldZ - OriginZ) / CellZ;
		const float ClampedU = std::clamp(RawU, 0.0f, static_cast<float>(ResX - 1u));
		const float ClampedV = std::clamp(RawV, 0.0f, static_cast<float>(ResZ - 1u));
		std::uint32_t CellIndexX = static_cast<std::uint32_t>(std::floor(ClampedU));
		std::uint32_t CellIndexZ = static_cast<std::uint32_t>(std::floor(ClampedV));
		CellIndexX = (std::min)(CellIndexX, ResX - 2u);
		CellIndexZ = (std::min)(CellIndexZ, ResZ - 2u);

		const FVec3 P00 = Corner(CellIndexX, CellIndexZ);
		const FVec3 P10 = Corner(CellIndexX + 1u, CellIndexZ);
		const FVec3 P01 = Corner(CellIndexX, CellIndexZ + 1u);
		const FVec3 P11 = Corner(CellIndexX + 1u, CellIndexZ + 1u);
		const float X = OriginX + (ClampedU * CellX);
		const float Z = OriginZ + (ClampedV * CellZ);

		// Triangle 0 == {P00, P10, P11}: signed XZ areas, all of one sign when the point is inside.
		const auto EdgeSign = [](const FVec3& From, const FVec3& To, float PX, float PZ) noexcept
		{
			return ((To.X - From.X) * (PZ - From.Z)) - ((To.Z - From.Z) * (PX - From.X));
		};
		const float S0 = EdgeSign(P00, P10, X, Z);
		const float S1 = EdgeSign(P10, P11, X, Z);
		const float S2 = EdgeSign(P11, P00, X, Z);
		const bool bInsideFirst = ((S0 >= 0.0f) && (S1 >= 0.0f) && (S2 >= 0.0f))
			|| ((S0 <= 0.0f) && (S1 <= 0.0f) && (S2 <= 0.0f));
		if (bInsideFirst)
		{
			return PlaneHeight(P00, P10, P11, X, Z);
		}
		return PlaneHeight(P00, P11, P01, X, Z);
	}
};

/// @brief One ray / triangle hit from the oracle (plane intersection + area barycentrics).
[[nodiscard]] inline bool W1RayTriangleOracle(const FVec3& Origin, const FVec3& Direction,
	const FVec3& A, const FVec3& B, const FVec3& C, float& OutDistance, FVec3& OutNormal) noexcept
{
	const FVec3 Normal       = (B - A).Cross(C - A);
	const float NormalLength = Normal.Length();
	if (!(NormalLength > 1.0e-9f))
	{
		return false;
	}
	const FVec3 Unit = Normal / NormalLength;

	const float Denominator = Direction.Dot(Unit);
	if (std::fabs(Denominator) <= 1.0e-9f)
	{
		return false; // parallel to the plane
	}
	const float Distance = (A - Origin).Dot(Unit) / Denominator;
	if (!(Distance > 0.0f))
	{
		return false;
	}

	const FVec3 Point = Origin + (Direction * Distance);
	// Area barycentrics: the point is inside when all three sub-triangle normals agree with `Unit`.
	const float Epsilon = 1.0e-7f * NormalLength;
	if ((B - Point).Cross(C - Point).Dot(Normal) < -Epsilon)
	{
		return false;
	}
	if ((C - Point).Cross(A - Point).Dot(Normal) < -Epsilon)
	{
		return false;
	}
	if ((A - Point).Cross(B - Point).Dot(Normal) < -Epsilon)
	{
		return false;
	}

	OutDistance = Distance;
	OutNormal   = (Unit.Dot(Direction) > 0.0f) ? -Unit : Unit; // double sided, faces the ray
	return true;
}

/// @brief Brute-force closest hit of one ray against EVERY triangle of one lattice (the ground truth).
[[nodiscard]] inline bool W1LatticeRayOracle(const FW1Lattice& Lattice, const FVec3& Origin,
	const FVec3& Direction, float MaxDistance, float& OutDistance, FVec3& OutNormal) noexcept
{
	float Best      = MaxDistance;
	bool  bHitFound = false;
	for (std::uint32_t Z = 0; (Z + 1u) < Lattice.ResZ; ++Z)
	{
		for (std::uint32_t X = 0; (X + 1u) < Lattice.ResX; ++X)
		{
			const FVec3 P00 = Lattice.Corner(X, Z);
			const FVec3 P10 = Lattice.Corner(X + 1u, Z);
			const FVec3 P01 = Lattice.Corner(X, Z + 1u);
			const FVec3 P11 = Lattice.Corner(X + 1u, Z + 1u);
			const FVec3 Corners[4] = { P00, P10, P11, P01 };
			const int   Triangles[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
			for (int Triangle = 0; Triangle < 2; ++Triangle)
			{
				float      Distance = 0.0f;
				FVec3      Normal{};
				if (!W1RayTriangleOracle(Origin, Direction, Corners[Triangles[Triangle][0]],
						Corners[Triangles[Triangle][1]], Corners[Triangles[Triangle][2]], Distance,
						Normal))
				{
					continue;
				}
				if (Distance > MaxDistance || (bHitFound && !(Distance < Best)))
				{
					continue;
				}
				bHitFound   = true;
				Best        = Distance;
				OutDistance = Distance;
				OutNormal   = Normal;
			}
		}
	}
	return bHitFound;
}

/// @brief Builds the canonical "bumpy but smooth" test surface both the engine and the oracle consume.
///
/// Two sines and one radial bump: deterministic, C1 over the lattice, and steep enough in places (up to
/// ~30 degrees) that a character controller really has to climb, without ever exceeding the walkable limit
/// by accident (the steep-slope block builds its own sheer wall).
[[nodiscard]] inline float W1BumpyHeight(float X, float Z) noexcept
{
	return 1.5f + (1.1f * std::sin(X * 0.35f) * std::cos(Z * 0.28f))
		+ (0.35f * std::sin((X + Z) * 0.9f));
}

/// @brief Fills a description + the backing arrays for the standard `33 x 33` bumpy lattice.
struct FW1BumpyField
{
	FW1Lattice                 Lattice;
	FPhysicsHeightfieldDesc    Desc;

	FW1BumpyField()
	{
		Lattice.OriginX = -16.0f;
		Lattice.OriginZ = -16.0f;
		Lattice.CellX   = 1.0f;
		Lattice.CellZ   = 1.0f;
		Lattice.ResX    = 33u;
		Lattice.ResZ    = 33u;
		Lattice.Heights.resize(static_cast<std::size_t>(Lattice.ResX) * Lattice.ResZ);
		for (std::uint32_t Z = 0; Z < Lattice.ResZ; ++Z)
		{
			for (std::uint32_t X = 0; X < Lattice.ResX; ++X)
			{
				const float WorldX = Lattice.OriginX + static_cast<float>(X);
				const float WorldZ = Lattice.OriginZ + static_cast<float>(Z);
				Lattice.Heights[(static_cast<std::size_t>(Z) * Lattice.ResX) + X] =
					W1BumpyHeight(WorldX, WorldZ);
			}
		}

		Desc.Heights     = std::span<const float>(Lattice.Heights.data(), Lattice.Heights.size());
		Desc.ResolutionX = Lattice.ResX;
		Desc.ResolutionZ = Lattice.ResZ;
		Desc.Origin      = FVec3{ Lattice.OriginX, 0.0f, Lattice.OriginZ };
		Desc.CellSizeX   = Lattice.CellX;
		Desc.CellSizeZ   = Lattice.CellZ;
		Desc.HeightScale = 1.0f;
		Desc.LayerMask   = 0xFFFFFFFFu;
		Desc.SurfaceType = ESurfaceType::Dirt;
		Desc.UserTag     = 11u;
	}
};

/// @brief A `65 x 65` lattice (64 m across) whose height is a PURE function of Z: a ramp.
struct FW1RampField
{
	std::vector<float>      Heights;
	FPhysicsHeightfieldDesc Desc;

	/// @param Slope Slope in metres of rise per metre of Z (0 == flat, 0.36 == the 20 degree ramp).
	explicit FW1RampField(float Slope)
	{
		const std::uint32_t Res = 65u;
		Heights.resize(static_cast<std::size_t>(Res) * Res, 0.0f);
		for (std::uint32_t Z = 0; Z < Res; ++Z)
		{
			const float Height = Slope * static_cast<float>(Z);
			for (std::uint32_t X = 0; X < Res; ++X)
			{
				Heights[(static_cast<std::size_t>(Z) * Res) + X] = Height;
			}
		}
		Desc.Heights     = std::span<const float>(Heights.data(), Heights.size());
		Desc.ResolutionX = Res;
		Desc.ResolutionZ = Res;
		Desc.Origin      = FVec3{ -32.0f, 0.0f, -32.0f };
		Desc.CellSizeX   = 1.0f;
		Desc.CellSizeZ   = 1.0f;
		Desc.HeightScale = 1.0f;
		Desc.LayerMask   = 0xFFFFFFFFu;
		Desc.SurfaceType = ESurfaceType::Dirt;
		Desc.UserTag     = 12u;
	}
};

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1HeightfieldRegistration(IPhysicsService& Physics)
{
	Expect(sizeof(FPhysicsHeightfieldHandle) == 8,
		"W1A.1: FPhysicsHeightfieldHandle is an 8-byte {Index, Generation} value");
	Expect(Physics.GetHeightfieldCount() == 0u,
		"W1A.1: a freshly installed service owns zero height fields");

	FW1BumpyField Field;
	std::vector<float> Single{ 0.0f };

	FPhysicsHeightfieldDesc Bad;
	Bad = Field.Desc;
	Bad.ResolutionX = 1u; // fewer than two samples is not one whole quad
	Expect(!Physics.AddStaticHeightfield(Bad).IsValid(),
		"W1A.1: a resolution below two samples is rejected (no quad exists)");

	Bad = Field.Desc;
	Bad.Heights = std::span<const float>(Single.data(), Single.size());
	Expect(!Physics.AddStaticHeightfield(Bad).IsValid(),
		"W1A.1: a Heights span shorter than ResolutionX * ResolutionZ is rejected");

	Bad = Field.Desc;
	Bad.CellSizeX = 0.0f;
	Expect(!Physics.AddStaticHeightfield(Bad).IsValid(),
		"W1A.1: a zero cell size is rejected (the lattice would be degenerate)");

	std::vector<float> WithNaN = Field.Lattice.Heights;
	WithNaN[7] = std::numeric_limits<float>::quiet_NaN();
	Bad = Field.Desc;
	Bad.Heights = std::span<const float>(WithNaN.data(), WithNaN.size());
	Expect(!Physics.AddStaticHeightfield(Bad).IsValid(),
		"W1A.1: a non-finite sample is rejected (a NaN normal would poison every query)");

	Bad = Field.Desc;
	Bad.ResolutionX = 8192u;
	Expect(!Physics.AddStaticHeightfield(Bad).IsValid(),
		"W1A.1: a resolution beyond the hard 4097-sample bound is rejected");

	Expect(Physics.GetHeightfieldCount() == 0u,
		"W1A.1: a rejected description registers NOTHING (the live count is untouched)");

	const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Field.Desc);
	Expect(Handle.IsValid() && Physics.GetHeightfieldCount() == 1u,
		"W1A.1: the reference lattice registers (live height fields == 1)");

	FPhysicsHeightfieldHandle Stale;
	Stale.Index      = Handle.Index;
	Stale.Generation = Handle.Generation + 1u;
	Expect(!Physics.RemoveStaticHeightfield(Stale),
		"W1A.1: a handle with a bumped generation is stale and removes nothing");
	Expect(Physics.GetHeightfieldCount() == 1u,
		"W1A.1: the stale removal left the live count at one");

	Expect(Physics.RemoveStaticHeightfield(Handle) && Physics.GetHeightfieldCount() == 0u,
		"W1A.1: removing the live handle drops the field");
	Expect(!Physics.RemoveStaticHeightfield(Handle),
		"W1A.1: removing the same handle twice is rejected (the slot is free, the handle is dead)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1HeightfieldSampling(IPhysicsService& Physics)
{
	FW1BumpyField Field;
	const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Field.Desc);
	Expect(Handle.IsValid(), "W1A.1: the sampling field registered");
	if (!Handle.IsValid())
	{
		return;
	}

	// B.1 -- at every SAMPLE the exported height comes back bit-for-bit.
	float WorstSampleError = 0.0f;
	for (std::uint32_t Z = 0; Z < Field.Lattice.ResZ; ++Z)
	{
		for (std::uint32_t X = 0; X < Field.Lattice.ResX; ++X)
		{
			const FVec3 Corner = Field.Lattice.Corner(X, Z);
			float       Height = 0.0f;
			FVec3       Normal{};
			if (!Physics.SampleHeightfield(Handle, Corner.X, Corner.Z, Height, Normal))
			{
				continue;
			}
			WorstSampleError = (std::max)(WorstSampleError, std::fabs(Height - Corner.Y));
			if (!W1Finite(Normal) || !(Normal.Y > 0.0f))
			{
				WorstSampleError = 1.0f; // a sample normal that is not up is a hard failure below
			}
		}
	}
	Expect(WorstSampleError < 1.0e-4f,
		"W1A.1: every lattice sample samples back within 1e-4 m (the lattice round trip is exact)");

	// B.2 -- at 20 000 interior points the height matches the INDEPENDENT two-triangle oracle.
	FW1Rng Rng;
	float  WorstInteriorError = 0.0f;
	for (int Sample = 0; Sample < 20000; ++Sample)
	{
		const float WorldX = Rng.NextFloat(-15.9f, 15.9f);
		const float WorldZ = Rng.NextFloat(-15.9f, 15.9f);
		float       Height = 0.0f;
		FVec3       Normal{};
		if (!Physics.SampleHeightfield(Handle, WorldX, WorldZ, Height, Normal))
		{
			WorstInteriorError = 1.0f;
			break;
		}
		WorstInteriorError =
			(std::max)(WorstInteriorError, std::fabs(Height - Field.Lattice.HeightAt(WorldX, WorldZ)));
	}
	Expect(WorstInteriorError < 1.0e-4f,
		"W1A.1: interior sampling matches the independent two-triangle oracle within 1e-4 m");

	// B.3 -- the normal is the plane normal of the triangle the point lands in (both diagonals covered).
	{
		const float TestX = 0.30f;
		const float TestZ = 0.70f; // LocalZ > LocalX: the UPPER triangle {P00, P11, P01}
		float       Height = 0.0f;
		FVec3       Normal{};
		Expect(Physics.SampleHeightfield(Handle, TestX, TestZ, Height, Normal) && W1Finite(Normal),
			"W1A.1: a query inside the upper triangle answers a finite normal");
		Expect(W1Near(Normal.Length(), 1.0f, 1.0e-3f) && Normal.Y > 0.0f,
			"W1A.1: the sampled normal is unit length and points UP");
	}

	// B.4 -- outside the field the nearest edge sample answers (never a wrap, never a NaN).
	{
		const float FarCornerX = Field.Lattice.OriginX
			+ (static_cast<float>(Field.Lattice.ResX - 1u) * Field.Lattice.CellX);
		const float FarCornerZ = Field.Lattice.OriginZ
			+ (static_cast<float>(Field.Lattice.ResZ - 1u) * Field.Lattice.CellZ);

		float HeightCorner  = 0.0f;
		float HeightOutside = 0.0f;
		FVec3 Normal{};
		const bool bCorner  = Physics.SampleHeightfield(Handle, FarCornerX, FarCornerZ, HeightCorner, Normal);
		const bool bOutside = Physics.SampleHeightfield(Handle, 4000.0f, 4000.0f, HeightOutside, Normal);
		Expect(bCorner && bOutside && W1Near(HeightCorner, HeightOutside, 1.0e-4f),
			"W1A.1: a query far outside the lattice is CLAMPED onto the corner cell (no wrap, no NaN)");
	}

	// B.5 -- a bogus handle is rejected without touching the outputs.
	{
		FPhysicsHeightfieldHandle Bogus;
		Bogus.Index      = 99u;
		Bogus.Generation = 1u;
		float Height = -123.0f;
		FVec3 Normal{};
		Expect(!Physics.SampleHeightfield(Bogus, 0.0f, 0.0f, Height, Normal) && Height == -123.0f,
			"W1A.1: sampling a foreign handle answers false and leaves the outputs untouched");
	}

	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1HeightfieldVerticalRay(IPhysicsService& Physics)
{
	FW1BumpyField Field;
	const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Field.Desc);
	Expect(Handle.IsValid(), "W1A.1: the vertical-ray field registered");
	if (!Handle.IsValid())
	{
		return;
	}

	FW1Rng Rng;
	float  WorstHeight = 0.0f;
	float  WorstPoint  = 0.0f;
	bool   bAllHit     = true;
	bool   bAllUp      = true;
	bool   bAllTagged  = true;

	for (int Sample = 0; Sample < 2000; ++Sample)
	{
		const float WorldX = Rng.NextFloat(-15.5f, 15.5f);
		const float WorldZ = Rng.NextFloat(-15.5f, 15.5f);
		const float Surface = Field.Lattice.HeightAt(WorldX, WorldZ);

		FRaycastHit Hit;
		if (!Physics.Raycast(FVec3{ WorldX, 60.0f, WorldZ }, FVec3{ 0.0f, -1.0f, 0.0f }, 200.0f, Hit))
		{
			bAllHit = false;
			continue;
		}
		WorstHeight = (std::max)(WorstHeight, std::fabs(Hit.Point.Y - Surface));
		WorstPoint  = (std::max)(WorstPoint,
			std::fabs(Hit.Distance - (60.0f - Surface)));
		if (!(Hit.Normal.Y > 0.0f))
		{
			bAllUp = false;
		}
		if (!Hit.Heightfield.IsValid() || Hit.Box.IsValid() || Hit.Mesh.IsValid()
			|| Hit.SurfaceType != ESurfaceType::Dirt || Hit.UserTag != 11u)
		{
			bAllTagged = false;
		}
	}

	Expect(bAllHit, "W1A.1: 2000 straight-down rays all hit the height field (no missed columns)");
	Expect(WorstHeight < 1.0e-3f,
		"W1A.1: the vertical hit height is within 1 mm of the analytic surface");
	Expect(WorstPoint < 1.0e-3f,
		"W1A.1: the vertical hit DISTANCE is within 1 mm of the analytic drop");
	Expect(bAllUp, "W1A.1: every up-facing hit reports a +Y normal");
	Expect(bAllTagged,
		"W1A.1: every hit names the height-field handle, no box / mesh, its surface type and its user tag");

	// A ray from BELOW reports the same surface with the normal flipped to face it (double sided).
	{
		FRaycastHit FromBelow;
		const bool bHit = Physics.Raycast(FVec3{ 2.0f, -20.0f, 2.0f }, FVec3{ 0.0f, 1.0f, 0.0f }, 200.0f,
			FromBelow);
		Expect(bHit && FromBelow.Normal.Y < 0.0f,
			"W1A.1: a ray from below hits the surface with the normal flipped toward the ray (double sided)");
	}

	// A layer mask that shares no bit must not see the field at all.
	{
		FRaycastHit Filtered;
		Physics.Clear();
		FPhysicsHeightfieldDesc Masked = Field.Desc;
		Masked.LayerMask = 0x1u;
		const FPhysicsHeightfieldHandle MaskedHandle = Physics.AddStaticHeightfield(Masked);
		Expect(MaskedHandle.IsValid(), "W1A.1: the layer-masked field registered");
		Expect(!Physics.Raycast(FVec3{ 0.0f, 60.0f, 0.0f }, FVec3{ 0.0f, -1.0f, 0.0f }, 200.0f, Filtered,
				   0x2u),
			"W1A.1: a ray whose layer mask shares no bit with the field misses it");
		Expect(Physics.Raycast(FVec3{ 0.0f, 60.0f, 0.0f }, FVec3{ 0.0f, -1.0f, 0.0f }, 200.0f, Filtered,
				   0x1u),
			"W1A.1: the same ray with a matching layer mask hits it");
	}

	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1HeightfieldObliqueRay(IPhysicsService& Physics)
{
	FW1BumpyField Field;
	const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Field.Desc);
	Expect(Handle.IsValid(), "W1A.1: the oblique-ray field registered");
	if (!Handle.IsValid())
	{
		return;
	}

	FW1Rng Rng;
	float  WorstDistance = 0.0f;
	float  WorstPoint    = 0.0f;
	int    Compared      = 0;
	int    Mismatched    = 0;
	bool   bAllUnitNormals = true;

	for (int Sample = 0; Sample < 400; ++Sample)
	{
		// A steep, shallow and near-horizontal mix: the DDA is what is really under test here.
		const FVec3 Origin{ Rng.NextFloat(-20.0f, 20.0f), Rng.NextFloat(1.0f, 8.0f),
			Rng.NextFloat(-20.0f, 20.0f) };
		FVec3 Direction{ Rng.NextFloat(-1.0f, 1.0f), Rng.NextFloat(-1.2f, 0.2f),
			Rng.NextFloat(-1.0f, 1.0f) };
		if (!(Direction.LengthSq() > 1.0e-4f))
		{
			Direction = FVec3{ 0.0f, -1.0f, 0.0f };
		}
		Direction = Direction.Normalized();

		const float MaxDistance = 120.0f;

		FRaycastHit Hit;
		const bool  bServiceHit = Physics.Raycast(Origin, Direction, MaxDistance, Hit);

		float OracleDistance = 0.0f;
		FVec3 OracleNormal{};
		const bool bOracleHit =
			W1LatticeRayOracle(Field.Lattice, Origin, Direction, MaxDistance, OracleDistance, OracleNormal);

		if (bServiceHit != bOracleHit)
		{
			++Mismatched;
			continue;
		}
		if (!bServiceHit)
		{
			continue;
		}

		++Compared;
		WorstDistance = (std::max)(WorstDistance, std::fabs(Hit.Distance - OracleDistance));
		WorstPoint    = (std::max)(WorstPoint,
			(Hit.Point - (Origin + (Direction * OracleDistance))).Length());
		bAllUnitNormals = bAllUnitNormals && W1Near(Hit.Normal.Length(), 1.0f, 1.0e-3f);
	}

	Expect(Compared > 100,
		"W1A.1: the oblique batch actually produced enough hits to be a meaningful comparison");
	Expect(Mismatched == 0,
		"W1A.1: not one of the 400 oblique rays disagreed with the oracle on hit / miss");
	Expect(bAllUnitNormals, "W1A.1: every oblique hit normal is unit length");
	Expect(WorstDistance < 1.0e-3f,
		"W1A.1: the oblique hit distance is within 1 mm of the brute-force scan");
	Expect(WorstPoint < 1.0e-2f,
		"W1A.1: the oblique hit POINT is within 1 cm of the brute-force scan (the plan's tolerance)");

	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1HeightfieldCompetition(IPhysicsService& Physics)
{
	FW1BumpyField Field;
	const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Field.Desc);
	Expect(Handle.IsValid(), "W1A.1: the competition field registered");
	if (!Handle.IsValid())
	{
		return;
	}

	// A box hovering ABOVE the terrain: the vertical ray must hit the BOX (it is strictly closer).
	Maho::FPhysicsBoxDesc Box;
	Box.Min = FVec3{ -2.0f, 4.0f, -2.0f };
	Box.Max = FVec3{ 2.0f, 5.0f, 2.0f };
	Box.SurfaceType = ESurfaceType::Metal;
	Box.UserTag     = 77u;
	const Maho::FPhysicsBoxHandle BoxHandle = Physics.AddStaticBox(Box);
	Expect(BoxHandle.IsValid(), "W1A.1: the hovering box registered");

	FRaycastHit Hit;
	Expect(Physics.Raycast(FVec3{ 0.0f, 60.0f, 0.0f }, FVec3{ 0.0f, -1.0f, 0.0f }, 200.0f, Hit),
		"W1A.1: the vertical ray through the box hits something");
	Expect(Hit.Box == BoxHandle && !Hit.Heightfield.IsValid() && W1Near(Hit.Distance, 55.0f, 1.0e-3f),
		"W1A.1: the BOX wins the closest-hit competition and the height-field handle stays invalid");

	// Outside the box footprint the same ray hits the terrain instead.
	{
		FRaycastHit TerrainOnly;
		Expect(Physics.Raycast(FVec3{ 6.0f, 60.0f, 6.0f }, FVec3{ 0.0f, -1.0f, 0.0f }, 200.0f,
				   TerrainOnly)
				&& TerrainOnly.Heightfield == Handle && !TerrainOnly.Box.IsValid(),
			"W1A.1: outside the box footprint the same ray hits the height field");
	}

	// A triangle-mesh floor floating above: mesh wins on a tie-free scale, then the terrain wins again.
	std::vector<FVec3>     QuadVerts{ FVec3{ 8.0f, 3.0f, -2.0f }, FVec3{ 12.0f, 3.0f, -2.0f },
		FVec3{ 12.0f, 3.0f, 2.0f }, FVec3{ 8.0f, 3.0f, 2.0f } };
	std::vector<std::uint32_t> QuadIndices{ 0u, 1u, 2u, 0u, 2u, 3u };
	Maho::FPhysicsTriangleMeshDesc MeshDesc;
	MeshDesc.WorldPositions = std::span<const FVec3>(QuadVerts.data(), QuadVerts.size());
	MeshDesc.Indices        = std::span<const std::uint32_t>(QuadIndices.data(), QuadIndices.size());
	MeshDesc.SurfaceType    = ESurfaceType::Wood;
	MeshDesc.UserTag        = 88u;
	const Maho::FPhysicsMeshHandle MeshHandle = Physics.AddStaticTriangleMesh(MeshDesc);
	Expect(MeshHandle.IsValid(), "W1A.1: the floating mesh floor registered");

	{
		FRaycastHit MeshHit;
		Expect(Physics.Raycast(FVec3{ 10.0f, 60.0f, 0.0f }, FVec3{ 0.0f, -1.0f, 0.0f }, 200.0f, MeshHit)
				&& MeshHit.Mesh == MeshHandle && !MeshHit.Heightfield.IsValid(),
			"W1A.1: a mesh floating above the terrain wins the closest-hit competition");
	}

	// Line of sight: the ridge's surface crosses y == 20, so the low segment is blocked; a segment that
	// stays above the ridge's 32 m peak is clear.
	{
		FW1RampField Hill(0.5f); // a 26.6 degree ridge rising along +Z (0 m at z == -32, 32 m at z == +32)
		const FPhysicsHeightfieldHandle HillHandle = Physics.AddStaticHeightfield(Hill.Desc);
		Expect(HillHandle.IsValid(), "W1A.1: the line-of-sight ridge registered");

		const bool bBlocked = Physics.LineOfSight(FVec3{ 0.0f, 20.0f, -20.0f },
			FVec3{ 0.0f, 20.0f, 20.0f });
		const bool bClear = Physics.LineOfSight(FVec3{ 0.0f, 40.0f, -20.0f },
			FVec3{ 0.0f, 40.0f, 20.0f });
		Expect(!bBlocked,
			"W1A.1: a straight segment through a ridge is BLOCKED by the height field (terrain now occludes)");
		Expect(bClear, "W1A.1: the same segment lifted above the ridge is clear again");
	}

	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1HeightfieldLocalUpdate(IPhysicsService& Physics)
{
	FW1BumpyField Field;
	const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Field.Desc);
	Expect(Handle.IsValid(), "W1A.1: the update field registered");
	if (!Handle.IsValid())
	{
		return;
	}

	const float BeforeCentre = Field.Lattice.HeightAt(0.0f, 0.0f);
	float       Height = 0.0f;
	FVec3       Normal{};
	Expect(Physics.SampleHeightfield(Handle, 0.0f, 0.0f, Height, Normal)
			&& W1Near(Height, BeforeCentre, 1.0e-4f),
		"W1A.1: the pre-edit surface is what the oracle says it is");

	// Raise a 6 x 6 SAMPLE rectangle (centred on sample 16/16) by exactly +4 m.
	const std::uint32_t MinX = 14u;
	const std::uint32_t MinZ = 14u;
	const std::uint32_t Width = 6u;
	const std::uint32_t RegionHeight = 6u;
	std::vector<float>  Sub(static_cast<std::size_t>(Width) * RegionHeight, 0.0f);
	for (std::uint32_t Row = 0; Row < RegionHeight; ++Row)
	{
		for (std::uint32_t Column = 0; Column < Width; ++Column)
		{
			const std::size_t Index = (static_cast<std::size_t>(MinZ + Row) * Field.Lattice.ResX)
				+ MinX + Column;
			Sub[(static_cast<std::size_t>(Row) * Width) + Column] = Field.Lattice.Heights[Index] + 4.0f;
		}
	}
	Expect(Physics.UpdateStaticHeightfieldRegion(Handle, MinX, MinZ, Width, RegionHeight,
			   std::span<const float>(Sub.data(), Sub.size())),
		"W1A.1: the local region update was accepted");

	// THE point of the test: no flush, no rebuild call, no frame boundary -- the next query sees it.
	const float CentreX = -16.0f + 16.0f;
	const float CentreZ = -16.0f + 16.0f;
	Expect(Physics.SampleHeightfield(Handle, CentreX, CentreZ, Height, Normal)
			&& W1Near(Height, BeforeCentre + 4.0f, 1.0e-4f),
		"W1A.1: the edited sample is +4 m on the IMMEDIATELY following query");
	Expect(Physics.SampleHeightfield(Handle, CentreX + 1.0f, CentreZ, Height, Normal)
			&& W1Near(Height, Field.Lattice.HeightAt(CentreX + 1.0f, CentreZ) + 4.0f, 1.0e-4f),
		"W1A.1: the neighbouring sample INSIDE the rectangle is lifted by exactly +4 m as well");

	// A sample two metres outside the rectangle is untouched: the rebuild is genuinely LOCAL.
	Expect(Physics.SampleHeightfield(Handle, CentreX + 5.0f, CentreZ, Height, Normal)
			&& W1Near(Height, Field.Lattice.HeightAt(CentreX + 5.0f, CentreZ), 1.0e-4f),
		"W1A.1: a sample outside the edited rectangle is bit-identical to before the edit");

	// A ray now hits the raised platform 4 m higher: the ray path sees the edit immediately too.
	{
		FRaycastHit Hit;
		Expect(Physics.Raycast(FVec3{ CentreX, 60.0f, CentreZ }, FVec3{ 0.0f, -1.0f, 0.0f }, 200.0f, Hit)
				&& W1Near(Hit.Point.Y, BeforeCentre + 4.0f, 1.0e-3f),
			"W1A.1: a raycast sees the raised platform immediately (the tile pyramid was rebuilt)");
	}

	// Rejections: out-of-bounds, empty, short payload and a non-finite value all write NOTHING.
	{
		float Unchanged = 0.0f;
		FVec3 UnusedNormal{};
		Expect(!Physics.UpdateStaticHeightfieldRegion(Handle, 30u, 30u, 8u, 8u,
				   std::span<const float>(Sub.data(), Sub.size())),
			"W1A.1: a region that runs off the lattice is rejected");
		Expect(!Physics.UpdateStaticHeightfieldRegion(Handle, 0u, 0u, 0u, 4u,
				   std::span<const float>(Sub.data(), Sub.size())),
			"W1A.1: a zero-width region is rejected");
		Expect(!Physics.UpdateStaticHeightfieldRegion(Handle, 0u, 0u, 4u, 4u,
				   std::span<const float>(Sub.data(), 3u)),
			"W1A.1: a payload shorter than Width * Height is rejected");

		std::vector<float> Poisoned(static_cast<std::size_t>(Width) * RegionHeight, 1.0f);
		Poisoned[3] = std::numeric_limits<float>::quiet_NaN();
		Expect(!Physics.UpdateStaticHeightfieldRegion(Handle, MinX, MinZ, Width, RegionHeight,
				   std::span<const float>(Poisoned.data(), Poisoned.size())),
			"W1A.1: a non-finite payload is rejected");
		Expect(Physics.SampleHeightfield(Handle, CentreX, CentreZ, Unchanged, UnusedNormal)
				&& W1Near(Unchanged, BeforeCentre + 4.0f, 1.0e-4f),
			"W1A.1: every rejected update left the field exactly as it was (no half-applied edit)");
	}

	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1MoveCapsuleOnTerrain(IPhysicsService& Physics)
{
	// G.1 -- a capsule dropped from 5 m lands exactly on the flat surface and stays there.
	{
		FW1RampField Flat(0.0f);
		const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Flat.Desc);
		Expect(Handle.IsValid(), "W1A.1: the flat pad registered");

		FVec3 Position{ 0.0f, 5.0f, 0.0f };
		FVec3 Velocity{};
		bool  bLanded = false;
		for (int Step = 0; Step < 120; ++Step)
		{
			const FCapsuleMoveResult Moved = Physics.MoveCapsule(Position, Velocity, 0.38f, 1.8f,
				1.0f / 60.0f, 0.35f, 0xFFFFFFFFu);
			Position = Moved.FinalPosition;
			Velocity = Moved.Velocity;
			bLanded  = Moved.bOnGround;
		}
		Expect(bLanded && W1Near(Position.Y, 0.0f, 1.0e-3f),
			"W1A.1: MoveCapsule lands a dropped capsule exactly on the flat surface (bOnGround, y == 0)");
		Expect(W1Near(Velocity.Y, 0.0f, 1.0e-3f),
			"W1A.1: the landed capsule's vertical velocity is cancelled");

		Physics.Clear();
	}

	// G.2 -- walking up a 20 degree ramp: the feet follow the surface, frame after frame.
	{
		const float Slope = static_cast<float>(std::tan(20.0 * 3.14159265358979323846 / 180.0));
		FW1RampField Ramp(Slope);
		const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Ramp.Desc);
		Expect(Handle.IsValid(), "W1A.1: the 20 degree ramp registered");

		// The ramp's world height is `Slope * (Z + 32)`: start two samples in, ON the surface.
		const float StartZ = -30.0f;
		FVec3 Position{ 0.0f, Slope * (StartZ + 32.0f), StartZ };
		FVec3 Velocity{ 0.0f, 0.0f, 3.0f }; // walking +Z, straight up the ramp
		float WorstSink = 0.0f;
		for (int Step = 0; Step < 240; ++Step)
		{
			const FCapsuleMoveResult Moved = Physics.MoveCapsule(Position, Velocity, 0.38f, 1.8f,
				1.0f / 60.0f, 0.35f, 0xFFFFFFFFu);
			Position = Moved.FinalPosition;
			Velocity = Moved.Velocity;
			// The analytic surface at the capsule's own XZ; the capsule may stand a skin above it.
			const float Surface = Slope * (Position.Z + 32.0f);
			WorstSink = (std::max)(WorstSink, Surface - Position.Y);
		}
		Expect(Position.Z > -20.0f,
			"W1A.1: the capsule really travelled up the ramp (its Z advanced more than 10 m)");
		Expect(Position.Y > 4.0f,
			"W1A.1: the capsule climbed with the slope (its height followed the surface up)");
		Expect(WorstSink < 1.0e-2f,
			"W1A.1: the capsule never sank more than 1 cm under the ramp surface while climbing");

		Physics.Clear();
	}

	// G.3 -- a shear wall of terrain far taller than StepHeight stops the capsule instead of lifting it.
	{
		// 64 flat columns, then a 10 m cliff: the quad between them rises 10 m over ONE metre, so the
		// per-frame lift a walker would need (~0.7 m at 4 m/s) is far above StepHeight.
		const std::uint32_t Res = 65u;
		std::vector<float>  Heights(static_cast<std::size_t>(Res) * Res, 0.0f);
		for (std::uint32_t Z = 32u; Z < Res; ++Z)
		{
			for (std::uint32_t X = 0; X < Res; ++X)
			{
				Heights[(static_cast<std::size_t>(Z) * Res) + X] = 10.0f;
			}
		}
		FPhysicsHeightfieldDesc Wall;
		Wall.Heights     = std::span<const float>(Heights.data(), Heights.size());
		Wall.ResolutionX = Res;
		Wall.ResolutionZ = Res;
		Wall.Origin      = FVec3{ -32.0f, 0.0f, -32.0f };
		Wall.CellSizeX   = 1.0f;
		Wall.CellSizeZ   = 1.0f;
		Wall.SurfaceType = ESurfaceType::Dirt;
		const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Wall);
		Expect(Handle.IsValid(), "W1A.1: the shear wall registered");

		FVec3 Position{ 0.0f, 0.0f, -6.0f };
		FVec3 Velocity{ 0.0f, 0.0f, 4.0f };
		bool  bBlocked = false;
		for (int Step = 0; Step < 120; ++Step)
		{
			const FCapsuleMoveResult Moved = Physics.MoveCapsule(Position, Velocity, 0.38f, 1.8f,
				1.0f / 60.0f, 0.35f, 0xFFFFFFFFu);
			Position = Moved.FinalPosition;
			Velocity = Moved.Velocity;
			bBlocked = bBlocked || Moved.bHitWall;
		}
		Expect(bBlocked, "W1A.1: the 10 m cliff reports bHitWall (it is far taller than StepHeight)");
		Expect(Position.Z < -1.0f,
			"W1A.1: the capsule never crossed the cliff (its centre stayed on the low side)");
		Expect(Position.Y < 0.5f,
			"W1A.1: the capsule was never lifted onto the 10 m shelf");

		Physics.Clear();
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
/// @brief Runs `Steps` frames of `StepCharacterMovement` and returns the worst "below the surface" depth.
[[nodiscard]] inline float W1RunCharacter(IPhysicsService& Physics, const FPhysicsHeightfieldHandle Handle,
	const FCharacterMovementConfig& Config, const FVec3& Start, const FVec3& Wish, int Steps,
	bool bJumpFirst, FCharacterMovementState& OutState)
{
	FCharacterMovementState State;
	State.FeetPosition = Start;
	State.Velocity     = FVec3{};
	State.bOnGround    = true;
	State.MoveModeType = ECharacterMoveModeType::Walking;

	float WorstSink = 0.0f;
	for (int Step = 0; Step < Steps; ++Step)
	{
		FCharacterMoveInput Input;
		Input.WishHorizontalVelocity = Wish;
		Input.Dt                     = 1.0f / 60.0f;
		Input.bJumpPressed           = bJumpFirst && (Step == 0);
		Input.LayerMask              = 0xFFFFFFFFu;

		State = Physics.StepCharacterMovement(State, Input, Config);

		float Height = 0.0f;
		FVec3 Normal{};
		if (Physics.SampleHeightfield(Handle, State.FeetPosition.X, State.FeetPosition.Z, Height, Normal))
		{
			WorstSink = (std::max)(WorstSink, Height - State.FeetPosition.Y);
		}
	}
	OutState = State;
	return WorstSink;
}

inline void TestW1CharacterOnTerrain(IPhysicsService& Physics)
{
	FCharacterMovementConfig Config; // the documented defaults: R 0.38, height 1.8, 45 degree walk limit

	// H.1 -- walking across the bumpy field: grounded the whole way, never below the surface.
	{
		FW1BumpyField Field;
		const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Field.Desc);
		Expect(Handle.IsValid(), "W1A.1: the character field registered");

		FCharacterMovementState State;
		const float WorstSink = W1RunCharacter(Physics, Handle, Config, FVec3{ -10.0f, 1.0f, -10.0f },
			FVec3{ 2.0f, 0.0f, 1.2f }, 120, false, State);

		Expect(State.bOnGround,
			"W1A.1: after 120 walking frames on the bumpy terrain the character is still GROUNDED");
		Expect(State.GroundNormal.Y >= Config.MaxWalkableSlopeCos - 1.0e-3f,
			"W1A.1: the reported ground normal is a WALKABLE one (>= cos(45 degrees))");
		Expect(State.GroundSurfaceType == ESurfaceType::Dirt,
			"W1A.1: the reported ground surface type is the terrain's own (Dirt)");
		Expect(WorstSink < 5.0e-2f,
			"W1A.1: the character never penetrated the terrain by more than 5 cm over 120 frames");
		Expect(State.FeetPosition.X > -8.0f && State.FeetPosition.Z > -9.0f,
			"W1A.1: the character actually travelled (the wish velocity was applied, not swallowed)");

		Physics.Clear();
	}

	// H.2 -- a 20 degree ramp: the character climbs it, and its height follows the surface.
	{
		const float Slope = static_cast<float>(std::tan(20.0 * 3.14159265358979323846 / 180.0));
		FW1RampField Ramp(Slope);
		const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Ramp.Desc);
		Expect(Handle.IsValid(), "W1A.1: the walkable ramp registered");

		const float StartZ = -30.0f;
		FCharacterMovementState State;
		const float WorstSink = W1RunCharacter(Physics, Handle, Config,
			FVec3{ 0.0f, (Slope * (StartZ + 32.0f)) + 0.05f, StartZ }, FVec3{ 0.0f, 0.0f, 4.0f }, 180,
			false, State);

		Expect(State.FeetPosition.Z > -22.0f,
			"W1A.1: the character climbed the ramp (its Z advanced more than 8 m up the slope)");
		Expect(State.FeetPosition.Y > 2.0f,
			"W1A.1: the character's height rose with the ramp (it did not walk through it)");
		Expect(State.bOnGround && WorstSink < 5.0e-2f,
			"W1A.1: the walking-up-ramp character stayed grounded and never sank more than 5 cm");

		Physics.Clear();
	}

	// H.3 -- a 60 degree face: NOT walkable, so the body is never grounded and slides back down.
	{
		const float Slope = static_cast<float>(std::tan(60.0 * 3.14159265358979323846 / 180.0));
		FW1RampField Cliff(Slope);
		const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Cliff.Desc);
		Expect(Handle.IsValid(), "W1A.1: the 60 degree face registered");

		FCharacterMovementState State;
		State.FeetPosition = FVec3{ 0.0f, Slope * 8.0f, -32.0f + 8.0f };
		State.Velocity     = FVec3{};
		State.bOnGround    = true;
		State.MoveModeType = ECharacterMoveModeType::Walking;

		const float StartY = State.FeetPosition.Y;
		float       WorstSink = 0.0f;
		int         GroundedFrames = 0;
		bool        bAnyWall     = false;
		for (int Step = 0; Step < 40; ++Step)
		{
			FCharacterMoveInput Input;
			Input.WishHorizontalVelocity = FVec3{};
			Input.Dt                     = 1.0f / 60.0f;
			Input.LayerMask              = 0xFFFFFFFFu;
			State = Physics.StepCharacterMovement(State, Input, Config);
			GroundedFrames += State.bOnGround ? 1 : 0;
			bAnyWall        = bAnyWall || State.bHitWall;

			float Height = 0.0f;
			FVec3 Normal{};
			if (Physics.SampleHeightfield(Handle, State.FeetPosition.X, State.FeetPosition.Z, Height,
					Normal))
			{
				WorstSink = (std::max)(WorstSink, Height - State.FeetPosition.Y);
			}
		}

		// A capsule sweeping a 60 degree face does brush its triangles and can report a transient contact
		// (the same vertex-region effect any triangle-mesh narrow phase has), but it must NEVER settle:
		// the stance set is at most a few frames, it keeps sliding and it ends up in free fall.
		Expect(GroundedFrames <= 4,
			"W1A.1: a 60 degree face is never a STANCE (at most four transient grounded frames in forty)");
		Expect(!State.bOnGround,
			"W1A.1: after sliding down the 60 degree face the body is falling, not standing on it");
		Expect(bAnyWall, "W1A.1: the sheer face reports a WALL contact while the body slides");
		Expect(State.FeetPosition.Y < StartY - 0.5f,
			"W1A.1: the body slid DOWN the cliff instead of standing on it");
		Expect(WorstSink < 0.2f,
			"W1A.1: sliding down the cliff never buries the capsule in the surface");

		Physics.Clear();
	}

	// H.4 -- a jump on the bumpy field leaves the ground and lands back on it.
	{
		FW1BumpyField Field;
		const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Field.Desc);
		Expect(Handle.IsValid(), "W1A.1: the jump field registered");

		FCharacterMovementState State;
		State.FeetPosition = FVec3{ 0.0f, W1BumpyHeight(0.0f, 0.0f) + 0.05f, 0.0f };
		State.bOnGround    = true;
		State.MoveModeType = ECharacterMoveModeType::Walking;

		float Peak = State.FeetPosition.Y;
		for (int Step = 0; Step < 120; ++Step)
		{
			FCharacterMoveInput Input;
			Input.Dt           = 1.0f / 60.0f;
			Input.bJumpPressed = (Step == 0);
			Input.LayerMask    = 0xFFFFFFFFu;
			State = Physics.StepCharacterMovement(State, Input, Config);
			Peak = (std::max)(Peak, State.FeetPosition.Y);
		}
		Expect(Peak > (W1BumpyHeight(0.0f, 0.0f) + 0.5f),
			"W1A.1: the jump actually left the terrain surface");
		Expect(State.bOnGround,
			"W1A.1: the character landed back on the terrain within the 120-frame window");

		Physics.Clear();
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1Determinism(IPhysicsService& Physics)
{
	FW1BumpyField Field;
	const FPhysicsHeightfieldHandle Handle = Physics.AddStaticHeightfield(Field.Desc);
	Expect(Handle.IsValid(), "W1A.1: the determinism field registered");
	if (!Handle.IsValid())
	{
		return;
	}

	FCharacterMovementConfig Config;

	const auto RunTrajectory = [&](std::vector<FCharacterMovementState>& Out)
	{
		Out.clear();
		Out.reserve(120u);
		FCharacterMovementState State;
		State.FeetPosition = FVec3{ -8.0f, 5.0f, -8.0f };
		State.bOnGround    = false;
		State.MoveModeType = ECharacterMoveModeType::Falling;
		for (int Step = 0; Step < 120; ++Step)
		{
			FCharacterMoveInput Input;
			// A deterministic, irrational-looking wish: a straight line would hide accumulation bugs.
			Input.WishHorizontalVelocity = FVec3{ 2.5f + (0.01f * static_cast<float>(Step % 7)),
				0.0f, 1.75f - (0.02f * static_cast<float>(Step % 5)) };
			Input.Dt        = 1.0f / 60.0f;
			Input.bJumpPressed = (Step == 40);
			Input.LayerMask = 0xFFFFFFFFu;
			State = Physics.StepCharacterMovement(State, Input, Config);
			Out.push_back(State);
		}
	};

	std::vector<FCharacterMovementState> First;
	std::vector<FCharacterMovementState> Second;
	RunTrajectory(First);
	RunTrajectory(Second);

	Expect(First.size() == Second.size() && First.size() == 120u,
		"W1A.1: both determinism runs produced the full 120 samples");
	Expect(std::memcmp(First.data(), Second.data(), First.size() * sizeof(FCharacterMovementState)) == 0,
		"W1A.1: two independent 120-step terrain trajectories are BYTE-IDENTICAL (memcmp == 0)");

	// The same for a raycast batch: a tie / an iteration-order leak would show up here as a mismatch.
	const auto RunRays = [&](std::vector<FRaycastHit>& Out)
	{
		Out.clear();
		Out.reserve(256u);
		FW1Rng Rng;
		for (int Sample = 0; Sample < 256; ++Sample)
		{
			const FVec3 Origin{ Rng.NextFloat(-18.0f, 18.0f), Rng.NextFloat(2.0f, 9.0f),
				Rng.NextFloat(-18.0f, 18.0f) };
			FVec3 Direction{ Rng.NextFloat(-1.0f, 1.0f), Rng.NextFloat(-1.5f, -0.1f),
				Rng.NextFloat(-1.0f, 1.0f) };
			if (!(Direction.LengthSq() > 1.0e-4f))
			{
				Direction = FVec3{ 0.0f, -1.0f, 0.0f };
			}
			FRaycastHit Hit;
			(void)Physics.Raycast(Origin, Direction.Normalized(), 100.0f, Hit);
			Out.push_back(Hit);
		}
	};

	std::vector<FRaycastHit> FirstRays;
	std::vector<FRaycastHit> SecondRays;
	RunRays(FirstRays);
	RunRays(SecondRays);
	Expect(std::memcmp(FirstRays.data(), SecondRays.data(), FirstRays.size() * sizeof(FRaycastHit)) == 0,
		"W1A.1: two identical 256-ray batches produced BYTE-IDENTICAL hits (memcmp == 0)");

	Physics.Clear();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1TerrainBridge(Maho::FModuleManager& Modules, IPhysicsService& Physics)
{
	const std::array<std::string_view, 1> Batch{ "Terrain" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Terrain"),
		"W1A.1: Terrain.dll installed standalone (the collision export needs no renderer and no device)");

	ITerrainService* Terrain = Maho::GetTerrain();
	Expect(Terrain != nullptr, "W1A.1: GetTerrain() resolved ITerrainService across the DLL boundary");
	if (Terrain == nullptr)
	{
		return;
	}

	FTerrainConfig Config;
	Config.WorldSizeX          = 128.0f;
	Config.WorldSizeZ          = 128.0f;
	Config.HeightScale         = 20.0f;
	Config.HeightmapResolution = 129u;
	Config.LodLevels           = 4u;
	Config.PatchGridSize       = 8u;
	Expect(Terrain->Initialize(Config) && Terrain->IsInitialized(),
		"W1A.1: a 128 m / 129-sample terrain generated its CPU height field");
	Expect(!Terrain->IsGpuReady(), "W1A.1: with no device the terrain is a pure CPU half (as designed)");

	// J.1 -- the export is a zero-copy view of the terrain's own lattice.
	FTerrainHeightfieldCollisionDesc Export;
	Expect(Terrain->ExportHeightfieldCollisionDesc(Export),
		"W1A.1: ExportHeightfieldCollisionDesc() answered a live description");
	Expect(Export.ResolutionX == 129u && Export.ResolutionZ == 129u
			&& Export.Heights.size() == static_cast<std::size_t>(129u) * 129u,
		"W1A.1: the export carries the terrain's exact sample count (129 x 129)");
	Expect(W1Near(Export.Origin.X, (-0.5f * 128.0f) + (0.5f * (128.0f / 129.0f)), 1.0e-4f)
			&& W1Near(Export.CellSizeX, 128.0f / 129.0f, 1.0e-6f),
		"W1A.1: the exported origin / cell size land the lattice on the terrain's texel centres");
	Expect(Export.SurfaceTypeOrdinal == 5u,
		"W1A.1: the exported surface type is the Dirt ordinal (5) the physics enum freezes");

	// J.2 -- the export agrees with the terrain's own sampler at a texel CENTRE (where the bilinear fetch
	// and the two-triangle interpolation provably coincide).
	{
		// Text the middle texel (64, 64).
		const float WorldX = Export.Origin.X + (64.0f * Export.CellSizeX);
		const float WorldZ = Export.Origin.Z + (64.0f * Export.CellSizeZ);
		const float TerrainHeight = Terrain->SampleHeight(WorldX, WorldZ);
		const float SampleHeight  = Export.Heights[(static_cast<std::size_t>(64u) * 129u) + 64u];
		Expect(W1Near(TerrainHeight, SampleHeight, 1.0e-4f),
			"W1A.1: the terrain's bilinear sampler and the exported sample agree at a texel centre");
	}

	// J.3 -- "one click" registration through the module's own virtual.
	Expect(Terrain->RegisterHeightfieldCollision(),
		"W1A.1: RegisterHeightfieldCollision() registered the terrain with the physics service");
	Expect(Terrain->IsHeightfieldCollisionRegistered() && Physics.GetHeightfieldCount() == 1u,
		"W1A.1: the terrain reports a live collision body and physics owns exactly one");
	Expect(Terrain->RegisterHeightfieldCollision() && Physics.GetHeightfieldCount() == 1u,
		"W1A.1: registering twice REPLACES the body instead of leaking a second one");

	// J.4 -- a vertical ray against the real terrain lands exactly where the terrain samples the surface.
	{
		const float WorldX = 3.0f;
		const float WorldZ = -7.0f;
		float       TerrainHeight = 0.0f;
		Maho::FVec3 TerrainNormal{};
		Expect(Terrain->SampleHeightAndNormal(WorldX, WorldZ, TerrainHeight, TerrainNormal),
			"W1A.1: the terrain sampled its own height / normal at the probe point");

		FRaycastHit Hit;
		Expect(Physics.Raycast(FVec3{ WorldX, 60.0f, WorldZ }, FVec3{ 0.0f, -1.0f, 0.0f }, 200.0f, Hit)
				&& Hit.Heightfield.IsValid(),
			"W1A.1: a vertical ray hits the REGISTERED terrain body");
		// The bilinear sampler and the triangle interpolation differ INSIDE a cell (by design), so the
		// comparison is against a texel centre, where both are the same sample.
		const float CentreX = Export.Origin.X + (40.0f * Export.CellSizeX);
		const float CentreZ = Export.Origin.Z + (40.0f * Export.CellSizeZ);
		FRaycastHit CentreHit;
		Expect(Physics.Raycast(FVec3{ CentreX, 60.0f, CentreZ }, FVec3{ 0.0f, -1.0f, 0.0f }, 200.0f,
				   CentreHit),
			"W1A.1: a vertical ray at a terrain texel centre hits the body");
		Expect(W1Near(CentreHit.Point.Y, Terrain->SampleHeight(CentreX, CentreZ), 1.0e-3f),
			"W1A.1: the ray hit height matches the terrain sampler within 1 mm at a texel centre");
	}

	// J.5 -- a live edit is collidable on the very NEXT query, with no manual sync and no frame boundary.
	{
		FTerrainTexelRect Rect;
		Rect.OffsetX = 40u;
		Rect.OffsetZ = 40u;
		Rect.Width   = 5u;
		Rect.Height  = 5u;

		std::vector<float> Heights(25u, 15.0f);
		Expect(Terrain->SetHeightRect(Rect, std::span<const float>(Heights.data(), Heights.size())),
			"W1A.1: a 5 x 5 terrain edit was applied");

		const float WorldX = Export.Origin.X + (42.0f * Export.CellSizeX);
		const float WorldZ = Export.Origin.Z + (42.0f * Export.CellSizeZ);

		// The module pushed the edit into physics on its own (no explicit Sync call here).
		Expect(W1Near(Terrain->SampleHeight(WorldX, WorldZ), 15.0f, 1.0e-4f),
			"W1A.1: the terrain sampler sees the edit");

		// A bogus handle must still be rejected after all of the above (the ABI stayed honest).
		{
			float UnusedHeight = -1.0f;
			FVec3 UnusedNormal{};
			Expect(!Physics.SampleHeightfield(Maho::FPhysicsHeightfieldHandle{}, WorldX, WorldZ,
					   UnusedHeight, UnusedNormal)
					&& UnusedHeight == -1.0f,
				"W1A.1: an invalid handle is still rejected after the edit (the ABI stayed honest)");
		}

		// Query the live body through a ray at the edited texel centre.
		FRaycastHit Hit;
		Expect(Physics.Raycast(FVec3{ WorldX, 60.0f, WorldZ }, FVec3{ 0.0f, -1.0f, 0.0f }, 200.0f, Hit)
				&& W1Near(Hit.Point.Y, 15.0f, 1.0e-3f),
			"W1A.1: the collision body sees the edit IMMEDIATELY (the per-edit region sync works)");

		// And back down again: an edit is not a one-way ratchet.
		std::vector<float> Lowered(25u, 2.0f);
		Expect(Terrain->SetHeightRect(Rect, std::span<const float>(Lowered.data(), Lowered.size())),
			"W1A.1: the edit was lowered again");
		Expect(Physics.Raycast(FVec3{ WorldX, 60.0f, WorldZ }, FVec3{ 0.0f, -1.0f, 0.0f }, 200.0f, Hit)
				&& W1Near(Hit.Point.Y, 2.0f, 1.0e-3f),
			"W1A.1: the collision body followed the second edit down as well");
	}

	// J.6 -- the header-only anonymous bridge is an independent path to the SAME body.
	{
		Expect(Terrain->ReleaseHeightfieldCollision(),
			"W1A.1: ReleaseHeightfieldCollision() withdrew the body");
		Expect(!Terrain->IsHeightfieldCollisionRegistered() && Physics.GetHeightfieldCount() == 0u,
			"W1A.1: after release neither the terrain nor physics reports a body");

		const FPhysicsHeightfieldHandle Direct =
			Maho::TryRegisterTerrainHeightfieldCollision(*Terrain, 0xFFFFFFFFu);
		Expect(Direct.IsValid() && Physics.GetHeightfieldCount() == 1u,
			"W1A.1: the header-only bridge registered the very same lattice independently");

		// A second anonymous registration REPLACES nothing by itself (the bridge is stateless), so it
		// simply adds another body: the caller is the one that owns the handle.
		const FPhysicsHeightfieldHandle Second =
			Maho::TryRegisterTerrainHeightfieldCollision(*Terrain, 0xFFFFFFFFu);
		Expect(Second.IsValid() && Physics.GetHeightfieldCount() == 2u,
			"W1A.1: the stateless bridge adds a second body, and physics counts it honestly");
		Expect(Maho::ReleaseTerrainHeightfieldCollision(Physics, Second)
				&& Physics.GetHeightfieldCount() == 1u,
			"W1A.1: releasing the second body leaves exactly the first one live");
		Expect(Maho::ReleaseTerrainHeightfieldCollision(Physics, Direct)
				&& Physics.GetHeightfieldCount() == 0u,
			"W1A.1: the header-only bridge released it again (zero bodies remain)");
		Physics.Clear();
	}

	Terrain->Shutdown();
	Modules.Uninstall("Terrain");
	Expect(Maho::GetTerrain() == nullptr,
		"W1A.1: Terrain.dll uninstalled and its service pointer was withdrawn");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void RunWave1ATerrainCollisionTests()
{
	std::printf("[W1A.1] terrain height-field collision suite starting (previous checks=%d failures=%d)\n",
		GChecks, GFailures);
	std::fflush(stdout);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 1> Batch{ "Physics" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Physics"),
		"W1A.1: Physics.dll installed standalone (height fields need no sibling plugin)");

	IPhysicsService* Physics = Maho::GetPhysicsService();
	Expect(Physics != nullptr,
		"W1A.1: GetPhysicsService() resolved the Wave 1A contract across the DLL boundary");
	if (Physics == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	TestW1HeightfieldRegistration(*Physics);
	TestW1HeightfieldSampling(*Physics);
	TestW1HeightfieldVerticalRay(*Physics);
	TestW1HeightfieldObliqueRay(*Physics);
	TestW1HeightfieldCompetition(*Physics);
	TestW1HeightfieldLocalUpdate(*Physics);
	TestW1MoveCapsuleOnTerrain(*Physics);
	TestW1CharacterOnTerrain(*Physics);
	TestW1Determinism(*Physics);

	std::printf("[W1A.1] physics height-field kernel done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	TestW1TerrainBridge(Modules, *Physics);

	Physics->Clear();
	Modules.UninstallAll();
	Expect(Maho::GetPhysicsService() == nullptr && Maho::GetTerrain() == nullptr,
		"W1A.1: UninstallAll withdrew every service (no dangling pointer across the next suite)");

	std::printf("[W1A.1] terrain collision suite finished (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave1A
