/// @file
/// @brief The pure-CPU mesh-to-SDF baker behind `IVoxelSDFService::BakeMeshSdf`.
///
/// Wave 2 / Task W2-1 rewrote the WHOLE cost structure of this file (VX-06) while keeping the two
/// properties the pre-Wave-2 implementation earned the hard way:
///
///   1. **EXACT unsigned distance.** `ClosestPointOnTriangle` is the Voronoi-region projection from
///      "Real-Time Collision Detection" (Ericson §5.1.5): it tests the vertex, edge and face regions in
///      a fixed order and returns the true closest point, not a plane projection. A plane projection
///      would read a distance that is too small near an edge and too large outside a corner, which is
///      exactly where a sphere trace needs the field to be conservative. That function is UNCHANGED.
///
///   2. **A correct INSIDE / OUTSIDE sign for a closed mesh.** Two implementations now exist:
///      - `WindingNumber` -- the generalised winding number (`sum of the triangles' solid angles / 4 pi`),
///        `|w| > 0.5` == inside. It is the OFFLINE ORACLE: `O(triangles)` per voxel, and it cannot be
///        flipped by a single badly wound triangle, cannot be fooled by a hole, and never needs a ray to
///        escape. This is the pre-Wave-2 behaviour, kept verbatim so a byte-identity regression is a
///        one-flag flip (`FMeshSdfInput::SignMethod`).
///      - `Hemisphere98` -- UE's fast path, ported from `Engine/Source/Developer/MeshUtilities/Private/
///        MeshDistanceFieldUtilities.cpp:369-383` (the 98-direction stratified hemisphere set) and
///        `:279-283` (the backface vote: `Hit > 0 && HitBack > .25f * NumDirections` == inside).
///
/// ### What is new (and why each piece exists)
///
///   - **A triangle BLAS built through Maho's OWN `SpatialAccel`** (zero Embree, zero third-party,
///     zero `.lib`): `GetSpatialAccel()` is an anonymous registry probe, so `VoxelSDF.dll` still imports
///     nothing but `MahoCore` + CRT + `KERNEL32`, and a process WITHOUT the plugin falls back to the flat
///     scan (`FMeshTriangleGeometry::HasBlas() == false`) instead of failing to load.
///   - **A monotone-shrinking-radius point query.** The traversal carries the BEST squared distance it
///     has found so far and prunes any child box whose own lower-bound distance is not strictly better.
///     The radius therefore only ever SHRINKS, which is exactly UE's `rtcPointQuery` callback discipline
///     (`MeshDistanceFieldUtilities.cpp:192-209`: the callback overwrites `query->radius` with the newly
///     found `sqrt(ClosestDistanceSq)`), and it is what turns "96 % of the triangles are on the wrong
///     side of the mesh" into a handful of box tests.
///   - **A narrow band (VX-09)** `MaxDistance = voxelDiag * BandSizeInVoxels` (ported from
///     `MeshDistanceFieldUtilities.cpp:446-449`). Two consequences, and both matter:
///       * every voxel farther than the band writes the byte `255` ("no data") and needs NO sign work at
///         all -- which is where the bulk of the speedup comes from, because only a shell of voxels
///         around the surface ever traces a ray;
///       * the signal-to-noise of the 8-bit encoding improves by roughly `maxExtent / voxelDiag`.
///   - **A per-brick PARALLEL bake through the HOST's `FTaskSystem`** (never a private thread pool: hard
///     red line). Each tile fills a THREAD-PRIVATE `8^3` block and copies it back in ascending
///     `(z, y, x)` order into a disjoint destination range, so the parallel result is byte-identical to
///     the sequential one BY CONSTRUCTION -- there is no ordering argument to get wrong, and no shared
///     mutable scratch to race on.
///   - **A conservative `2x2x2` box-MIN mip chain** (VX-09), built AFTER the parallel join in level order
///     because it is the one genuinely sequential stage (level N reads all of level N-1). A byte-level
///     min IS a distance-level min because `Decode` is monotone increasing, so the coarse level is exact
///     and never over-estimates -- the property `FMeshSdfAsset::SampleMipChainLocalDistance` relies on.
///
/// ### Determinism (CI red line)
///
/// Nothing here is randomised, hashed or address-dependent: the voxels of one tile are visited in a
/// fixed `z -> y -> x` order, the triangles of one query in leaf-band order, the sign vote over a FROZEN
/// direction table, and the tiles are merged in ascending tile index. Two bakes of the same mesh with the
/// same config are therefore byte-identical with or without a task system.
#pragma once

#include <VoxelSDF/IVoxelSDF.h>

#include <Core/Task/TaskSystem.h>
#include <SpatialAccel/ISpatialAccel.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace Maho::VoxelSdfDetail
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The exact geometry primitives (unchanged from the pre-Wave-2 baker: they are the oracle)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The closest point of triangle `(A, B, C)` to `P` (Voronoi-region projection, exact).
///
/// Degenerate (zero-area) triangles answer their closest vertex, which keeps a sliver from producing a
/// NaN; a mesh with a sliver therefore bakes a slightly conservative field instead of a corrupt one.
[[nodiscard]] inline FVec3 ClosestPointOnTriangle(const FVec3& P, const FVec3& A, const FVec3& B,
	const FVec3& C) noexcept
{
	const FVec3 AB = B - A;
	const FVec3 AC = C - A;
	const FVec3 AP = P - A;

	const float D1 = AB.Dot(AP);
	const float D2 = AC.Dot(AP);
	if (D1 <= 0.0f && D2 <= 0.0f)
	{
		return A; // vertex region A
	}

	const FVec3  BP = P - B;
	const float  D3 = AB.Dot(BP);
	const float  D4 = AC.Dot(BP);
	if (D3 >= 0.0f && D4 <= D3)
	{
		return B; // vertex region B
	}

	const float Vc = D1 * D4 - D3 * D2;
	if (Vc <= 0.0f && D1 >= 0.0f && D3 <= 0.0f)
	{
		const float Denominator = D1 - D3;
		const float V = (std::fabs(Denominator) > 0.0f) ? (D1 / Denominator) : 0.0f;
		return A + AB * V; // edge region AB
	}

	const FVec3 CP = P - C;
	const float D5 = AB.Dot(CP);
	const float D6 = AC.Dot(CP);
	if (D6 >= 0.0f && D5 <= D6)
	{
		return C; // vertex region C
	}

	const float Vb = D5 * D2 - D1 * D6;
	if (Vb <= 0.0f && D2 >= 0.0f && D6 <= 0.0f)
	{
		const float Denominator = D2 - D6;
		const float W = (std::fabs(Denominator) > 0.0f) ? (D2 / Denominator) : 0.0f;
		return A + AC * W; // edge region AC
	}

	const float Va = D3 * D6 - D5 * D4;
	if (Va <= 0.0f && (D4 - D3) >= 0.0f && (D5 - D6) >= 0.0f)
	{
		const float Denominator = (D4 - D3) + (D5 - D6);
		const float W = (std::fabs(Denominator) > 0.0f) ? ((D4 - D3) / Denominator) : 0.0f;
		return B + (C - B) * W; // edge region BC
	}

	const float Denominator = Va + Vb + Vc;
	if (!(std::fabs(Denominator) > 1.0e-20f))
	{
		// A zero-area triangle has no interior; its closest vertex is the best answer available.
		const FVec3 Candidates[3] = { A, B, C };
		FVec3       Best           = A;
		float       BestDistanceSq = std::numeric_limits<float>::max();
		for (const FVec3& Candidate : Candidates)
		{
			const float DistanceSq = (P - Candidate).LengthSq();
			if (DistanceSq < BestDistanceSq)
			{
				BestDistanceSq = DistanceSq;
				Best           = Candidate;
			}
		}
		return Best;
	}

	const float Inverse = 1.0f / Denominator;
	const float V       = Vb * Inverse;
	const float W       = Vc * Inverse;
	return A + AB * V + AC * W; // face region
}

/// @brief The signed solid angle of triangle `(A, B, C)` as seen from `P` (Van Oosterom & Strackee).
[[nodiscard]] inline float TriangleSolidAngle(const FVec3& P, const FVec3& A, const FVec3& B,
	const FVec3& C) noexcept
{
	const FVec3 La = A - P;
	const FVec3 Lb = B - P;
	const FVec3 Lc = C - P;
	const float LengthA = La.Length();
	const float LengthB = Lb.Length();
	const float LengthC = Lc.Length();
	const float Numerator = La.Dot(Lb.Cross(Lc));
	const float Denominator = LengthA * LengthB * LengthC + La.Dot(Lb) * LengthC
		+ Lb.Dot(Lc) * LengthA + Lc.Dot(La) * LengthB;
	if (!(LengthA > 0.0f) || !(LengthB > 0.0f) || !(LengthC > 0.0f))
	{
		return 0.0f;
	}
	return 2.0f * std::atan2(Numerator, Denominator);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The UE 98-direction stratified hemisphere set (VX-06 sign fast path)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many sample directions the sign vote casts (`49` up + `49` mirrored down).
inline constexpr std::uint32_t KHemisphere98DirectionCount = 98u;

/// @brief The backface-vote threshold (`HitBack > 0.25 * NumDirections` == inside).
///
/// Ported from UE 5.6: `Engine/Source/Developer/MeshUtilities/Private/MeshDistanceFieldUtilities.cpp:280`
/// (`if (Hit > 0 && HitBack > .25f * SampleDirections->Num())`).
inline constexpr float KHemisphere98BackfaceRatio = 0.25f;

/// @brief The ray pull-back (`1.e-4f * LocalSpaceTraceDistance`) that catches a triangle the sample sits on.
///
/// Ported from UE 5.6: `MeshDistanceFieldUtilities.cpp:220-223` (without it a box mesh whose vertices lie
/// exactly on the voxel lattice misses every triangle it starts on and reports "outside").
inline constexpr float KHemisphere98PullbackEpsilon = 1.0e-4f;

/// @brief The FROZEN 98 unit sample directions of UE's stratified hemisphere vote.
///
/// Ported from UE 5.6: `Engine/Source/Developer/MeshUtilities/Private/MeshDistanceFieldUtilities.cpp:369-383`
/// (`GenerateStratifiedUniformHemisphereSamples(49, FRandomStream(0), ...)`, twice, the second set mirrored
/// through `Sample.Z *= -1.0f`) resting on `MeshRepresentationCommon.cpp:22-76` (the concentric-disk
/// hemisphere map of P. Shirley & K. Chiu 1997 and the `FRandomStream` LCG `seed = seed * 196314165 +
/// 907633515`).
///
/// Why this is a TABLE and not a call to the generator: the direction set has to be identical across
/// every machine, compiler and CRT, forever, for the bake to be byte-reproducible. `FMath::Cos/Sin/Sqrt`
/// are libm calls whose last bit is not guaranteed to agree between the MSVC and Clang runtimes, so
/// recomputing the set at run time would let a toolchain upgrade change every baked sign (and therefore
/// every `.masset` byte). The table is the generator's float32 output, written with 9 significant digits
/// (an exact round-trip of the `float` value), and it is the ONLY source of truth the bake consults.
/// `ValidateHemisphere98Directions()` re-derives the invariants a regression can assert without
/// re-running the generator.
inline constexpr std::array<FVec3, KHemisphere98DirectionCount> KHemisphere98Directions = { {
	{ -0.76657176f, -0.631389499f, 0.117111504f },
	{ -0.784240425f, -0.402495891f, 0.472190797f },
	{ -0.944984496f, -0.292063057f, 0.147321343f },
	{ -0.947654188f, -0.105035909f, 0.301527917f },
	{ -0.932116091f, 0.31349358f, 0.181332111f },
	{ -0.768545568f, 0.583842397f, 0.261659503f },
	{ -0.585640192f, 0.807289958f, 0.0728595257f },
	{ -0.512366295f, -0.858759403f, 0.00359511375f },
	{ -0.432134509f, -0.618047595f, 0.656716824f },
	{ -0.760907412f, -0.313517958f, 0.568090141f },
	{ -0.82107985f, -0.0862610042f, 0.564257741f },
	{ -0.615361154f, 0.285260618f, 0.734817743f },
	{ -0.666053295f, 0.449344188f, 0.595367789f },
	{ -0.545257807f, 0.740644276f, 0.392606616f },
	{ -0.165346324f, -0.985525191f, 0.0374268293f },
	{ -0.1936398f, -0.656003356f, 0.729495168f },
	{ -0.358715385f, -0.412831753f, 0.837193668f },
	{ -0.544386089f, -0.101921372f, 0.832619905f },
	{ -0.334286034f, 0.251058757f, 0.908417463f },
	{ -0.354893833f, 0.675312102f, 0.646532297f },
	{ -0.177671969f, 0.948280871f, 0.263051629f },
	{ -0.0125536872f, -0.902318835f, 0.430886567f },
	{ -0.130232051f, -0.782721877f, 0.608593464f },
	{ -0.0977386683f, -0.348175675f, 0.932320118f },
	{ 0.142843917f, -0.0643190145f, 0.987653136f },
	{ 0.0930315927f, 0.513702333f, 0.852909744f },
	{ 0.00351625355f, 0.633146644f, 0.77402389f },
	{ -0.0440916345f, 0.995997846f, 0.0777443051f },
	{ 0.232352987f, -0.933086872f, 0.274519444f },
	{ 0.362897277f, -0.772750914f, 0.520731807f },
	{ 0.360474467f, -0.303081691f, 0.882156253f },
	{ 0.287414908f, 0.0486559011f, 0.956569552f },
	{ 0.226696208f, 0.375277787f, 0.898763239f },
	{ 0.370951742f, 0.649387181f, 0.663845658f },
	{ 0.340433031f, 0.893579245f, 0.292611778f },
	{ 0.511937618f, -0.797517598f, 0.319195151f },
	{ 0.715889871f, -0.421402484f, 0.556706071f },
	{ 0.803890347f, -0.231853902f, 0.547726274f },
	{ 0.836026311f, -0.0251879878f, 0.548110962f },
	{ 0.537393808f, 0.403411776f, 0.740585446f },
	{ 0.485787183f, 0.638354778f, 0.59708786f },
	{ 0.417632967f, 0.904692948f, 0.0843400955f },
	{ 0.832367539f, -0.554214716f, 0.00320106745f },
	{ 0.891425133f, -0.425309002f, 0.156440198f },
	{ 0.97664094f, -0.192881361f, 0.0947057009f },
	{ 0.99340415f, 0.0657174066f, 0.0939653516f },
	{ 0.938936412f, 0.288815498f, 0.187039852f },
	{ 0.814348221f, 0.500822842f, 0.293280363f },
	{ 0.716249228f, 0.687629342f, 0.118966341f },
	{ -0.64368552f, -0.667488873f, -0.374335945f },
	{ -0.808903992f, -0.525978982f, -0.262717783f },
	{ -0.842520714f, -0.319411129f, -0.433745623f },
	{ -0.964350402f, -0.04727057f, -0.2603724f },
	{ -0.856693268f, 0.342464983f, -0.385738671f },
	{ -0.85027808f, 0.480233878f, -0.215412736f },
	{ -0.785246015f, 0.612479091f, -0.0908738375f },
	{ -0.562387109f, -0.802592039f, -0.198913872f },
	{ -0.510157347f, -0.638325691f, -0.576437116f },
	{ -0.827712595f, -0.164557934f, -0.536481738f },
	{ -0.762875915f, 0.101174697f, -0.638579726f },
	{ -0.802097738f, 0.212254047f, -0.558200181f },
	{ -0.475569516f, 0.459456325f, -0.750155687f },
	{ -0.486512631f, 0.779850245f, -0.39387691f },
	{ -0.176742211f, -0.9237746f, -0.339709699f },
	{ -0.295753956f, -0.648120344f, -0.701761723f },
	{ -0.316443413f, -0.350341439f, -0.881546617f },
	{ -0.258371353f, 0.0641391575f, -0.963914096f },
	{ -0.326088548f, 0.392956167f, -0.859797478f },
	{ -0.258951247f, 0.578223825f, -0.773693383f },
	{ -0.225484565f, 0.880454957f, -0.417079985f },
	{ 0.0969467983f, -0.957274437f, -0.272446036f },
	{ -0.071789898f, -0.750507355f, -0.656951308f },
	{ -0.106342375f, -0.346736908f, -0.931914568f },
	{ -0.169526234f, 0.0520043075f, -0.984152615f },
	{ 0.123464748f, 0.471775502f, -0.873031735f },
	{ -0.141764536f, 0.695631623f, -0.704272389f },
	{ 0.118145354f, 0.89724648f, -0.425429642f },
	{ 0.268271655f, -0.91048795f, -0.314709425f },
	{ 0.262285918f, -0.572848856f, -0.776563108f },
	{ 0.272591144f, -0.208508894f, -0.939264655f },
	{ 0.304462731f, -0.0757653117f, -0.949506223f },
	{ 0.457428068f, 0.315849304f, -0.831263363f },
	{ 0.395744026f, 0.606904328f, -0.689241469f },
	{ 0.255500078f, 0.931101084f, -0.260327399f },
	{ 0.520795703f, -0.846295834f, -0.112050116f },
	{ 0.562988102f, -0.446026832f, -0.695776105f },
	{ 0.71945107f, -0.228778049f, -0.65578258f },
	{ 0.777659595f, 0.0795122087f, -0.623637199f },
	{ 0.508632958f, 0.28169024f, -0.813598871f },
	{ 0.512566447f, 0.62647593f, -0.587199688f },
	{ 0.529168785f, 0.847523749f, -0.0410363674f },
	{ 0.65885663f, -0.712107897f, -0.24250859f },
	{ 0.80747515f, -0.505089581f, -0.30474323f },
	{ 0.950472534f, -0.232559204f, -0.206199229f },
	{ 0.908138275f, 0.101706639f, -0.406128824f },
	{ 0.968142629f, 0.215522677f, -0.127474725f },
	{ 0.857917666f, 0.457671762f, -0.233482063f },
	{ 0.683908641f, 0.727751315f, -0.0514506102f },
} };

/// @brief The invariants of the frozen table a regression asserts (`true` when every one of them holds).
///
/// A frozen table is only a guarantee if something CHECKS it, so this is the check: every direction is a
/// unit vector to within float noise, the first `49` point into the `+Z` hemisphere and the mirrored `49`
/// into `-Z` (which is what makes the vote cover the full sphere), and no direction is zero-length (a
/// zero direction would make every ray trivially miss and silently bias the vote towards "outside").
[[nodiscard]] inline bool ValidateHemisphere98Directions() noexcept
{
	constexpr std::uint32_t KHalf = KHemisphere98DirectionCount / 2u;
	for (std::uint32_t Index = 0u; Index < KHemisphere98DirectionCount; ++Index)
	{
		const FVec3& Direction = KHemisphere98Directions[Index];
		const float  Length    = Direction.Length();
		if (!(Length > 0.5f) || !(Length < 1.5f))
		{
			return false;
		}
		if (!(std::fabs(Length - 1.0f) < 1.0e-3f))
		{
			return false;
		}
		const bool bUpper = (Index < KHalf);
		if (bUpper != (Direction.Z > 0.0f))
		{
			return false;
		}
	}
	return true;
}

/// @brief Möller–Trumbore, two-sided, in `Direction` units (`T` in `[0, TMax]` on a hit).
///
/// Two-sided on purpose: the sign vote needs the BACK faces (that is the whole vote), so culling front
/// faces would make every ray report a hit and every voxel "inside".
[[nodiscard]] inline bool RayTriangleIntersect(const FVec3& Origin, const FVec3& Direction, float TMax,
	const FVec3& A, const FVec3& B, const FVec3& C, float& OutT) noexcept
{
	const FVec3 Edge1 = B - A;
	const FVec3 Edge2 = C - A;
	const FVec3 P = Direction.Cross(Edge2);
	const float Determinant = Edge1.Dot(P);
	// A degenerate / parallel triangle has no stable intersection: refuse it instead of dividing by ~0.
	if (std::fabs(Determinant) < 1.0e-20f)
	{
		return false;
	}
	const float Inverse = 1.0f / Determinant;
	const FVec3  S     = Origin - A;
	const float  U     = S.Dot(P) * Inverse;
	if (!(U >= 0.0f) || !(U <= 1.0f))
	{
		return false;
	}
	const FVec3 Q = S.Cross(Edge1);
	const float V = Direction.Dot(Q) * Inverse;
	if (!(V >= 0.0f) || !(U + V <= 1.0f))
	{
		return false;
	}
	const float T = Edge2.Dot(Q) * Inverse;
	if (!(T >= 0.0f) || !(T <= TMax))
	{
		return false;
	}
	OutT = T;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The triangle geometry: Maho `SpatialAccel` BLAS + the two queries a bake needs (zero Embree)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Borrowed triangle soup + its optional BLAS, and the queries `Bake` issues against it.
///
/// Lifetime: the spans and the service pointer are BORROWED; the object must not outlive the spans the
/// caller handed to `Build` (the baker builds one per `Bake` call and drops it at the end).
class FMeshTriangleGeometry
{
public:
	/// @brief Builds the triangle AABBs and (when the plugin is installed) the static BLAS.
	///
	/// @return `false` only for an empty / inconsistent soup. A missing `ISpatialAccelService` is NOT a
	///         failure: it selects the flat fallback, which `HasBlas()` reports and which the baker turns
	///         into a `WindingNumber` sign so the degradation is visible on the asset.
	[[nodiscard]] bool Build(std::span<const FVec3> InPositions, std::span<const std::uint32_t> InIndices)
	{
		Positions     = InPositions;
		Indices       = InIndices;
		TriangleCount = InIndices.size() / 3u;
		Service       = nullptr;
		bBlasValid    = false;
		StackFallbackCount.store(0u, std::memory_order_relaxed);
		Bvh.Clear();
		if (TriangleCount == 0u || Positions.empty())
		{
			return false;
		}

		ISpatialAccelService* MaybeService = Maho::GetSpatialAccel();
		if (MaybeService == nullptr)
		{
			return true; // no plugin installed: the flat scan below is the documented fallback
		}

		std::vector<FSpatialAabb> Bounds(TriangleCount);
		for (std::size_t Triangle = 0u; Triangle < TriangleCount; ++Triangle)
		{
			const std::size_t Base = Triangle * 3u;
			const FVec3&      A    = Positions[Indices[Base + 0u]];
			const FVec3&      B    = Positions[Indices[Base + 1u]];
			const FVec3&      C    = Positions[Indices[Base + 2u]];
			FSpatialAabb       Box;
			Box.Min = FVec3{ (std::min)(A.X, (std::min)(B.X, C.X)), (std::min)(A.Y, (std::min)(B.Y, C.Y)),
				(std::min)(A.Z, (std::min)(B.Z, C.Z)) };
			Box.Max = FVec3{ (std::max)(A.X, (std::max)(B.X, C.X)), (std::max)(A.Y, (std::max)(B.Y, C.Y)),
				(std::max)(A.Z, (std::max)(B.Z, C.Z)) };
			Bounds[Triangle] = Box;
		}

		FSpatialBvh Built;
		if (!MaybeService->BuildStaticBvh(Bounds, Built) || !Built.IsValid())
		{
			return true; // a build refusal degrades exactly like a missing plugin (never a hard failure)
		}
		Bvh        = std::move(Built);
		Service    = MaybeService;
		bBlasValid = true;
		return true;
	}

	/// @brief `true` when a `SpatialAccel` BLAS is resident and the queries below use it.
	[[nodiscard]] bool HasBlas() const noexcept { return bBlasValid; }

	/// @brief Installs a CALLER-BUILT tree instead of probing the service (the one seam a test uses).
	///
	/// Two legitimate reasons this exists, and neither weakens the production path:
	///   - a caller that already owns a `FSpatialBvh` (a loaded BLAS, a tree it built for another purpose)
	///     should not pay for a rebuild;
	///   - the acceptance harness can grade the POINT-QUERY TRAVERSAL against a tree it constructed itself,
	///     without a live `SpatialAccel.dll` -- which is the only way to prove the pruning logic in a unit
	///     test, and is exactly the "the code the test grades is the code the build runs" discipline.
	///
	/// The tree must satisfy the `SpatialAccel` contract (`FSpatialBvh::IsValid()`, inlined child AABBs,
	/// leaf bands indexing `PrimIndices`). `Service` stays `nullptr`, so RAY queries use the flat scan --
	/// the POINT query needs no device and no service, it walks the node array directly.
	/// @return `false` (leaving the object's previous state cleared) for an invalid tree.
	[[nodiscard]] bool AdoptTree(std::span<const FVec3> InPositions,
		std::span<const std::uint32_t> InIndices, FSpatialBvh&& InBvh)
	{
		Positions     = InPositions;
		Indices       = InIndices;
		TriangleCount = InIndices.size() / 3u;
		Service       = nullptr;
		bBlasValid    = false;
		StackFallbackCount.store(0u, std::memory_order_relaxed);
		Bvh = std::move(InBvh);
		if (TriangleCount == 0u || Positions.empty() || !Bvh.IsValid()
			|| Bvh.PrimIndices.size() < TriangleCount)
		{
			Bvh.Clear();
			return false;
		}
		bBlasValid = true;
		return true;
	}

	/// @brief How many point queries had to fall back to the flat scan (a stack / band anomaly).
	[[nodiscard]] std::uint32_t GetStackFallbackCount() const noexcept
	{
		return StackFallbackCount.load(std::memory_order_relaxed);
	}

	/// @brief Triangle count of the borrowed soup.
	[[nodiscard]] std::size_t GetTriangleCount() const noexcept { return TriangleCount; }

	/// @brief The squared distance from `Point` to the nearest triangle, SATURATED at `MaxRadiusSq`.
	///
	/// The saturation is not an approximation of the answer: it is the narrow band's definition, and it is
	/// byte-exact because `QuantizeVoxelSdfDistance` clamps everything at `>= MaxDistance` to `255` anyway.
	/// It is also what makes the search cheap -- the traversal starts with `BestSq = MaxRadiusSq` and the
	/// pruning radius only ever shrinks from there (UE's `rtcPointQuery` callback discipline).
	[[nodiscard]] float NearestDistanceSq(const FVec3& Point, float MaxRadiusSq) const
	{
		float BestSq = MaxRadiusSq;
		if (!bBlasValid)
		{
			FlatScanNearest(Point, BestSq);
			return BestSq;
		}

		// `KSpatialMaxGpuDepth + 4` slots: the service's builders guarantee `MaxDepth <= 60`, and a DFS
		// keeps at most `depth + 1` pending siblings. An overflow (only a foreign tree can produce one)
		// is NOT tolerated silently: the query is re-answered by the flat scan below.
		constexpr std::uint32_t KStackCapacity = KSpatialMaxGpuDepth + 4u;
		std::uint32_t           Stack[KStackCapacity];
		std::uint32_t           StackSize = 0u;
		bool                    bOverflow = false;
		Stack[StackSize++]                = 0u;

		while (StackSize > 0u)
		{
			const std::uint32_t NodeIndex = Stack[--StackSize];
			if (static_cast<std::size_t>(NodeIndex) >= Bvh.Nodes.size())
			{
				continue;
			}
			const FSpatialBvhNode& Node = Bvh.Nodes[NodeIndex];

			float         ChildEntry[2] = { -1.0f, -1.0f };
			std::uint32_t ChildNode[2]  = { KSpatialInvalidIndex, KSpatialInvalidIndex };
			for (std::uint32_t Side = 0u; Side < 2u; ++Side)
			{
				const FVec3&       BoxMin = (Side == 0u) ? Node.LeftMin : Node.RightMin;
				const FVec3&       BoxMax = (Side == 0u) ? Node.LeftMax : Node.RightMax;
				const std::uint32_t Child = (Side == 0u) ? Node.LeftChild : Node.RightChild;
				const std::uint32_t Count = (Side == 0u) ? (Node.LeafCounts & 0xFFFFu)
														 : (Node.LeafCounts >> 16u);
				if (Child == KSpatialInvalidIndex)
				{
					continue;
				}
				// A box whose own lower bound is not strictly better than the best so far cannot contain a
				// better primitive: this ONE comparison is the whole pruning mechanism.
				const float EntrySq = PointAabbDistanceSq(Point, BoxMin, BoxMax);
				if (!(EntrySq < BestSq))
				{
					continue;
				}
				if (Count > 0u)
				{
					for (std::uint32_t Slot = 0u; Slot < Count; ++Slot)
					{
						const std::size_t PrimSlot = static_cast<std::size_t>(Child) + Slot;
						if (PrimSlot >= Bvh.PrimIndices.size())
						{
							bOverflow = true; // malformed band: never trust it as "no hit"
							break;
						}
						const std::uint32_t Triangle = Bvh.PrimIndices[PrimSlot];
						if (static_cast<std::size_t>(Triangle) >= TriangleCount)
						{
							continue;
						}
						const std::size_t Base = static_cast<std::size_t>(Triangle) * 3u;
						const FVec3       Closest = ClosestPointOnTriangle(Point, Positions[Indices[Base + 0u]],
                            Positions[Indices[Base + 1u]], Positions[Indices[Base + 2u]]);
						const float DistanceSq = (Point - Closest).LengthSq();
						if (DistanceSq < BestSq)
						{
							BestSq = DistanceSq;
						}
					}
					continue;
				}
				ChildEntry[Side] = EntrySq;
				ChildNode[Side]  = Child;
			}

			// Near-first: push the FARTHER child so the NEARER one is popped first (UE 5.6
			// `Chaos/AABBTree.h:3158-3170`, the same discipline `ISpatialAccelService::QueryRayEx` uses).
			if (ChildEntry[0] >= 0.0f && ChildEntry[1] >= 0.0f)
			{
				const bool          bLeftNear = (ChildEntry[0] <= ChildEntry[1]);
				const std::uint32_t FarNode   = bLeftNear ? ChildNode[1] : ChildNode[0];
				const std::uint32_t NearNode  = bLeftNear ? ChildNode[0] : ChildNode[1];
				if (StackSize + 2u > KStackCapacity)
				{
					bOverflow = true;
					continue;
				}
				Stack[StackSize++] = FarNode;
				Stack[StackSize++] = NearNode;
			}
			else if (ChildEntry[0] >= 0.0f)
			{
				if (StackSize + 1u > KStackCapacity)
				{
					bOverflow = true;
					continue;
				}
				Stack[StackSize++] = ChildNode[0];
			}
			else if (ChildEntry[1] >= 0.0f)
			{
				if (StackSize + 1u > KStackCapacity)
				{
					bOverflow = true;
					continue;
				}
				Stack[StackSize++] = ChildNode[1];
			}
		}

		if (bOverflow)
		{
			// Zero silent failure: re-answer the query the slow but exact way instead of returning a value
			// that may have skipped a subtree. The counter is the observability the regression asserts on.
			// ATOMIC because `NearestDistanceSq` is deliberately safe to call from many bake tasks at once
			// (it touches nothing but `const` state and this one relaxed counter).
			StackFallbackCount.fetch_add(1u, std::memory_order_relaxed);
			FlatScanNearest(Point, BestSq);
		}
		return BestSq;
	}

	/// @brief UE's 98-direction stratified hemisphere backface vote: `true` == inside.
	///
	/// Ported from UE 5.6: `Engine/Source/Developer/MeshUtilities/Private/MeshDistanceFieldUtilities.cpp`
	/// `:217-283` (the loop, the pull-back, the `Dot(Direction, HitNormal) > 0` backface test and the
	/// `Hit > 0 && HitBack > .25f * NumDirections` verdict).
	///
	/// ### The band limit, stated instead of discovered later
	///
	/// Every ray is capped at `TraceDistance`, exactly like UE's `LocalSpaceTraceDistance`
	/// (= `MaxDistanceForEncoding / LocalToVolumeScale`, i.e. the narrow band). For a point INSIDE the
	/// mesh, a ray has to travel to the far side before it can register a backface, so a point deeper
	/// than roughly `TraceDistance / 2` inside sees EVERY ray expire and is answered `outside`. UE behaves
	/// the same way and it is not a defect there either: with a band-encoded field such a voxel carries
	/// the "no data" byte `255` (`+MaxDistance`), which is indistinguishable from "far outside", and a
	/// consumer is expected to treat `255` as no data rather than as a real "air at distance Max" sample.
	/// The exact winding number -- which has no such limit -- remains available as `SignMethod`.
	///
	/// @param Point         The world-space sample position.
	/// @param TraceDistance The longest ray (`LocalSpaceTraceDistance` in UE == this bake's band radius).
	[[nodiscard]] bool IsInsideByHemisphere98(const FVec3& Point, float TraceDistance) const
	{
		const float   Pullback = KHemisphere98PullbackEpsilon * ((TraceDistance > 0.0f) ? TraceDistance : 0.0f);
		std::uint32_t Hit      = 0u;
		std::uint32_t HitBack  = 0u;
		for (std::uint32_t DirectionIndex = 0u; DirectionIndex < KHemisphere98DirectionCount; ++DirectionIndex)
		{
			const FVec3& Direction = KHemisphere98Directions[DirectionIndex];
			const FVec3  Origin    = Point - Direction * Pullback;
			std::uint32_t Triangle  = KSpatialInvalidIndex;
			float         Distance  = 0.0f;
			if (!RaycastNearest(Origin, Direction, TraceDistance, Triangle, Distance))
			{
				continue;
			}
			++Hit;
			const std::size_t Base   = static_cast<std::size_t>(Triangle) * 3u;
			const FVec3&      A      = Positions[Indices[Base + 0u]];
			const FVec3&      B      = Positions[Indices[Base + 1u]];
			const FVec3&      C      = Positions[Indices[Base + 2u]];
			// The un-normalised geometric normal is enough: only the SIGN of the dot product matters, which
			// is exactly what UE's `FVector::DotProduct(UnitRayDirection, HitNormal) > 0` asks.
			const FVec3 Normal = (B - A).Cross(C - A);
			if (Normal.Dot(Direction) > 0.0f)
			{
				++HitBack;
			}
		}
		return Hit > 0u
			&& static_cast<float>(HitBack) > KHemisphere98BackfaceRatio * static_cast<float>(
				   KHemisphere98DirectionCount);
	}

	/// @brief The generalised winding number at `Point` (`+1` strictly inside a closed oriented surface).
	///
	/// The OFFLINE ORACLE: no acceleration, every triangle, `O(triangles)` per call. Kept byte-for-byte
	/// identical to the pre-Wave-2 implementation so `SignMethod == WindingNumber` reproduces it exactly.
	[[nodiscard]] float ComputeWindingNumber(const FVec3& Point) const
	{
		constexpr float KFourPi = 4.0f * KPi;
		float           SolidAngleSum = 0.0f;
		for (std::size_t Triangle = 0u; Triangle < TriangleCount; ++Triangle)
		{
			const std::size_t Base = Triangle * 3u;
			SolidAngleSum += TriangleSolidAngle(Point, Positions[Indices[Base + 0u]],
				Positions[Indices[Base + 1u]], Positions[Indices[Base + 2u]]);
		}
		return SolidAngleSum / KFourPi;
	}

private:
	/// @brief The squared distance from `Point` to the box (`0` inside it): the traversal's lower bound.
	[[nodiscard]] static float PointAabbDistanceSq(const FVec3& Point, const FVec3& Min,
		const FVec3& Max) noexcept
	{
		const float Dx = (Point.X < Min.X) ? (Min.X - Point.X) : ((Point.X > Max.X) ? (Point.X - Max.X) : 0.0f);
		const float Dy = (Point.Y < Min.Y) ? (Min.Y - Point.Y) : ((Point.Y > Max.Y) ? (Point.Y - Max.Y) : 0.0f);
		const float Dz = (Point.Z < Min.Z) ? (Min.Z - Point.Z) : ((Point.Z > Max.Z) ? (Point.Z - Max.Z) : 0.0f);
		return Dx * Dx + Dy * Dy + Dz * Dz;
	}

	/// @brief The exact nearest distance over EVERY triangle (the no-BLAS fallback and the SAFE answer).
	void FlatScanNearest(const FVec3& Point, float& InOutBestSq) const
	{
		for (std::size_t Triangle = 0u; Triangle < TriangleCount; ++Triangle)
		{
			const std::size_t Base = Triangle * 3u;
			const FVec3       Closest = ClosestPointOnTriangle(Point, Positions[Indices[Base + 0u]],
                Positions[Indices[Base + 1u]], Positions[Indices[Base + 2u]]);
			const float DistanceSq = (Point - Closest).LengthSq();
			if (DistanceSq < InOutBestSq)
			{
				InOutBestSq = DistanceSq;
			}
		}
	}

	/// @brief The nearest triangle a ray hits (service query when a BLAS exists, flat scan otherwise).
	[[nodiscard]] bool RaycastNearest(const FVec3& Origin, const FVec3& Direction, float MaxDistance,
		std::uint32_t& OutTriangle, float& OutDistance) const
	{
		OutTriangle = KSpatialInvalidIndex;
		OutDistance = MaxDistance;
		if (bBlasValid && Service != nullptr)
		{
			FSpatialRay Ray;
			Ray.Origin    = Origin;
			Ray.Direction = Direction;
			Ray.TMin      = 0.0f;
			Ray.TMax      = MaxDistance;
			FSpatialHit Hit;
			if (!Service->QueryRay(Bvh, Ray, Hit) || !Hit.bHit
				|| Hit.PrimitiveId >= TriangleCount)
			{
				return false;
			}
			OutTriangle = Hit.PrimitiveId;
			OutDistance = Hit.Distance;
			return true;
		}

		float BestT = MaxDistance;
		for (std::size_t Triangle = 0u; Triangle < TriangleCount; ++Triangle)
		{
			const std::size_t Base = Triangle * 3u;
			float             T    = 0.0f;
			if (!RayTriangleIntersect(Origin, Direction, BestT, Positions[Indices[Base + 0u]],
					Positions[Indices[Base + 1u]], Positions[Indices[Base + 2u]], T))
			{
				continue;
			}
			BestT       = T;
			OutTriangle = static_cast<std::uint32_t>(Triangle);
			OutDistance = T;
		}
		return OutTriangle != KSpatialInvalidIndex;
	}

	std::span<const FVec3>         Positions;
	std::span<const std::uint32_t> Indices;
	std::size_t                    TriangleCount = 0u;
	ISpatialAccelService*          Service       = nullptr;
	FSpatialBvh                    Bvh;
	bool                           bBlasValid = false;

	/// @brief Atomic: the query is `const` and concurrent, so the observability counter must be too.
	mutable std::atomic<std::uint32_t> StackFallbackCount{ 0u };
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The baker: deterministic, narrow-band aware, per-brick parallel, mip-chain producing
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Side of one bake TILE in voxels (`8`: a cache line of work, and the granularity of a task).
inline constexpr std::uint32_t KBakeTileVoxels = 8u;

/// @brief Voxels in one bake tile (`8^3 == 512`).
inline constexpr std::uint32_t KBakeTileTexels = KBakeTileVoxels * KBakeTileVoxels * KBakeTileVoxels;

/// @brief The exact, deterministic, band-aware mesh-to-SDF baker.
class FMeshSdfBaker
{
public:
	/// @brief Bakes `Input` into `OutAsset`; leaves `OutAsset` EMPTY on every failure.
	///
	/// @return `false` for: fewer than one triangle, an out-of-range index, a degenerate AABB, a
	///         non-finite position, or a resolution outside `[2, 512]`.
	[[nodiscard]] static bool Bake(const FMeshSdfInput& Input, FMeshSdfAsset& OutAsset)
	{
		OutAsset = FMeshSdfAsset{};

		const std::size_t VertexCount = Input.Positions.size();
		const std::size_t IndexCount  = Input.Indices.size();
		if (VertexCount < 3u || IndexCount < 3u || (IndexCount % 3u) != 0u)
		{
			return false;
		}
		const std::uint32_t Resolution = (std::max)(2u, (std::min)(Input.Resolution, 512u));

		// ── The AABB, and a hard refusal of a non-finite position (it would poison every voxel) ──
		FVec3 Minimum{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
			std::numeric_limits<float>::max() };
		FVec3 Maximum{ -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(),
			-std::numeric_limits<float>::max() };
		for (const std::uint32_t Index : Input.Indices)
		{
			if (static_cast<std::size_t>(Index) >= VertexCount)
			{
				return false;
			}
		}
		for (const FVec3& Position : Input.Positions)
		{
			if (!(Position.X == Position.X) || !(Position.Y == Position.Y) || !(Position.Z == Position.Z))
			{
				return false;
			}
			Minimum.X = (std::min)(Minimum.X, Position.X);
			Minimum.Y = (std::min)(Minimum.Y, Position.Y);
			Minimum.Z = (std::min)(Minimum.Z, Position.Z);
			Maximum.X = (std::max)(Maximum.X, Position.X);
			Maximum.Y = (std::max)(Maximum.Y, Position.Y);
			Maximum.Z = (std::max)(Maximum.Z, Position.Z);
		}

		const FVec3 MeshExtent{ Maximum.X - Minimum.X, Maximum.Y - Minimum.Y, Maximum.Z - Minimum.Z };
		const float MaxExtent = (std::max)(MeshExtent.X, (std::max)(MeshExtent.Y, MeshExtent.Z));
		if (!(MaxExtent > 0.0f))
		{
			return false;
		}

		// A margin proportional to the largest extent, with an absolute floor so a degenerate input can
		// never collapse the block to zero thickness.
		const float Margin = (std::max)(Input.BoundsMargin, 0.0f) * MaxExtent + 1.0e-4f;
		FVec3       BoundsMin{ Minimum.X - Margin, Minimum.Y - Margin, Minimum.Z - Margin };
		FVec3       BoundsMax{ Maximum.X + Margin, Maximum.Y + Margin, Maximum.Z + Margin };

		// A block with zero thickness on one axis would make `SampleLocalDistance` divide by zero, so
		// every axis is widened to a strictly positive extent.
		const float MinExtent = (std::max)(MaxExtent * 1.0e-4f, 1.0e-5f);
		if (!(BoundsMax.X - BoundsMin.X > MinExtent))
		{
			BoundsMax.X = BoundsMin.X + MinExtent;
		}
		if (!(BoundsMax.Y - BoundsMin.Y > MinExtent))
		{
			BoundsMax.Y = BoundsMin.Y + MinExtent;
		}
		if (!(BoundsMax.Z - BoundsMin.Z > MinExtent))
		{
			BoundsMax.Z = BoundsMin.Z + MinExtent;
		}

		const FVec3 Extent{ BoundsMax.X - BoundsMin.X, BoundsMax.Y - BoundsMin.Y, BoundsMax.Z - BoundsMin.Z };
		const FVec3 Cell{ Extent.X / static_cast<float>(Resolution),
			Extent.Y / static_cast<float>(Resolution), Extent.Z / static_cast<float>(Resolution) };

		// ── The encode range: the ONE place the narrow band changes the numbers (VX-09) ────────────
		//
		// `FullRange` is the pre-Wave-2 rule (`0.5 * max extent`): every voxel is encoded exactly, which
		// is what a byte-identity regression compares against.
		// `NarrowBand` is UE's `MaxDistanceForEncoding = voxelDiag * BandSizeInVoxels`
		// (`MeshDistanceFieldUtilities.cpp:446-449`): the same 8 bits now span a shell around the surface.
		const float FullRange = (std::max)(0.5f * (std::max)(Extent.X, (std::max)(Extent.Y, Extent.Z)), 1.0e-3f);
		std::uint32_t BandSize = (Input.BandSizeInVoxels == 0u) ? KVoxelSdfBandSizeInVoxels
															   : Input.BandSizeInVoxels;
		BandSize = (std::min)((std::max)(BandSize, 1u), 64u);

		float MaxDistance = FullRange;
		bool  bNarrowBand = false;
		if (Input.EncoderType == EVoxelSdfEncoderType::NarrowBand)
		{
			const double VoxelDiagonal = std::sqrt(static_cast<double>(Cell.X) * static_cast<double>(Cell.X)
				+ static_cast<double>(Cell.Y) * static_cast<double>(Cell.Y)
				+ static_cast<double>(Cell.Z) * static_cast<double>(Cell.Z));
			const float  BandDistance =
				static_cast<float>(VoxelDiagonal) * static_cast<float>(BandSize);
			// A block so small that `voxelDiag * Band` reaches half the extent gains NOTHING from the band
			// (the band would cover the whole block) and would only lose the exact `-MaxDistance` interior,
			// so the encoder stays in the legacy mode and SAYS so on the asset. `Resolution >= 14` on a
			// cubic block is the crossover, which is why the default 16 is already on the fast side.
			if (BandDistance > 0.0f && BandDistance < FullRange)
			{
				MaxDistance = (std::max)(BandDistance, 1.0e-3f);
				bNarrowBand = true;
			}
		}

		OutAsset.BoundsMin       = BoundsMin;
		OutAsset.BoundsMax       = BoundsMax;
		OutAsset.MaxDistance     = MaxDistance;
		OutAsset.ResolutionX     = Resolution;
		OutAsset.ResolutionY     = Resolution;
		OutAsset.ResolutionZ     = Resolution;
		OutAsset.EncoderType     = bNarrowBand ? EVoxelSdfEncoderType::NarrowBand
											   : EVoxelSdfEncoderType::FullRange;
		OutAsset.BandSizeInVoxels = bNarrowBand ? BandSize : 0u;

		const std::size_t VoxelCount = static_cast<std::size_t>(Resolution) * Resolution * Resolution;
		OutAsset.Voxels.assign(VoxelCount, std::uint8_t{ 0 });

		// ── The geometry (BLAS when the plugin is installed; the flat scan otherwise) ──────────────
		FMeshTriangleGeometry Geometry;
		if (!Geometry.Build(Input.Positions, Input.Indices))
		{
			OutAsset = FMeshSdfAsset{};
			return false;
		}
		// A `Hemisphere98` vote without a BLAS would be 98 flat scans PER VOXEL, so the baker degrades to
		// the exact winding number and RECORDS the method that actually ran on the asset (zero silent
		// failure: `FMeshSdfAsset::SignMethod` is how a caller -- and the module's log -- sees it).
		const EVoxelSdfSignMethodType UsedSignMethod =
			(Input.SignMethod == EVoxelSdfSignMethodType::Hemisphere98 && !Geometry.HasBlas())
			? EVoxelSdfSignMethodType::WindingNumber
			: Input.SignMethod;
		OutAsset.SignMethod = UsedSignMethod;

		FBakeContext Context;
		Context.Geometry      = &Geometry;
		Context.BoundsMin     = BoundsMin;
		Context.BoundsMax     = BoundsMax;
		Context.Cell          = Cell;
		Context.MaxDistance   = MaxDistance;
		Context.MaxDistanceSq = MaxDistance * MaxDistance;
		Context.bNarrowBand   = bNarrowBand;
		Context.SignMethod    = UsedSignMethod;
		Context.Resolution    = Resolution;

		// ── Phase 1: the voxels, per tile (parallel when the host lends a task system) ─────────────
		const std::uint32_t TilesPerAxis = (Resolution + KBakeTileVoxels - 1u) / KBakeTileVoxels;
		const std::size_t   TileCount =
			static_cast<std::size_t>(TilesPerAxis) * TilesPerAxis * TilesPerAxis;

		std::span<std::uint8_t> Voxels(OutAsset.Voxels);
		bool                    bParallel = false;
		if (Input.TaskSystem != nullptr && Input.TaskSystem->Frame() > 0u && TileCount > 1u)
		{
			FTaskSystem* const Tasks = Input.TaskSystem;
			// `GrainSize == 4` keeps the task count near `#tiles / 4` instead of one task per 512 voxels:
			// large enough to amortise a submission, small enough to load-balance an uneven band.
			const FTaskHandle Handle = Tasks->ParallelFor("VoxelSDF.BakeMeshSdf", TileCount, 4u,
				[&Context, &Voxels, TilesPerAxis](FTaskBuilder& Builder)
				{
					auto Writable = Builder.WriteSpan(Voxels);
					return [Writable, &Context, TilesPerAxis](std::size_t Begin, std::size_t End)
					{
						const std::span<std::uint8_t> Destination = Writable.View();
						for (std::size_t Tile = Begin; Tile < End; ++Tile)
						{
							BakeTileInto(Context, Destination, Tile, TilesPerAxis);
						}
					};
				});
			if (Handle.IsValid())
			{
				Tasks->Wait(Handle);
				bParallel = true;
			}
		}
		if (!bParallel)
		{
			for (std::size_t Tile = 0u; Tile < TileCount; ++Tile)
			{
				BakeTileInto(Context, Voxels, Tile, TilesPerAxis);
			}
		}

		// ── Phase 2: the mip chain (sequential by nature: level N reads all of level N-1) ─────────
		BuildMipChain(OutAsset, Input.MipCount);

		return OutAsset.IsValid();
	}

private:
	/// @brief Everything a tile needs (one value, captured by value into a task).
	struct FBakeContext
	{
		const FMeshTriangleGeometry* Geometry      = nullptr;
		FVec3                        BoundsMin{};
		FVec3                        BoundsMax{};
		FVec3                        Cell{};
		float                        MaxDistance   = 1.0f;
		float                        MaxDistanceSq = 1.0f;
		bool                         bNarrowBand   = false;
		EVoxelSdfSignMethodType      SignMethod    = EVoxelSdfSignMethodType::WindingNumber;
		std::uint32_t                Resolution    = 0u;
	};

	/// @brief One voxel's byte: the band short-circuit, then the distance, then the sign.
	[[nodiscard]] static std::uint8_t BakeVoxelByte(const FBakeContext& Context, const FVec3& Sample)
	{
		const float BestSq = Context.Geometry->NearestDistanceSq(Sample, Context.MaxDistanceSq);
		if (Context.bNarrowBand && !(BestSq < Context.MaxDistanceSq))
		{
			// Beyond the band: UE's "no data" byte, and NO sign work at all. This single early-out is
			// where the VX-06 speedup actually comes from -- only a shell of voxels ever traces a ray.
			// `255` IS `QuantizeVoxelSdfDistance(+MaxDistance, MaxDistance)`, so it is the same byte the
			// encoder would have written, not a magic constant.
			return static_cast<std::uint8_t>(255u);
		}
		const float UnsignedDistance = std::sqrt((std::max)(BestSq, 0.0f));
		bool        bInside          = false;
		if (Context.SignMethod == EVoxelSdfSignMethodType::Hemisphere98)
		{
			bInside = Context.Geometry->IsInsideByHemisphere98(Sample, Context.MaxDistance);
		}
		else
		{
			// `|w| > 0.5` rather than `w > 0.5`: a mesh whose triangles are wound the other way round
			// bakes the same field instead of exactly the inverted one.
			bInside = std::fabs(Context.Geometry->ComputeWindingNumber(Sample)) > 0.5f;
		}
		const float SignedDistance = bInside ? -UnsignedDistance : UnsignedDistance;
		return QuantizeVoxelSdfDistance(SignedDistance, Context.MaxDistance);
	}

	/// @brief Fills ONE tile into a THREAD-PRIVATE block, then merges it in ascending `(z, y, x)` order.
	///
	/// The private block is the determinism mechanism, not an optimisation: the block a tile produces
	/// depends only on `(tile index, mesh, config)`, and the merge writes a destination range no other
	/// tile touches, so the parallel run and the sequential run are byte-identical BY CONSTRUCTION --
	/// there is no "merge order" left to get wrong (the same argument `ClusterDAG.cpp` relies on).
	static void BakeTileInto(const FBakeContext& Context, std::span<std::uint8_t> Voxels,
		std::size_t TileIndex, std::uint32_t TilesPerAxis)
	{
		const std::uint32_t Resolution = Context.Resolution;
		const std::size_t   TileX = TileIndex % TilesPerAxis;
		const std::size_t   TileY = (TileIndex / TilesPerAxis) % TilesPerAxis;
		const std::size_t   TileZ = TileIndex / (static_cast<std::size_t>(TilesPerAxis) * TilesPerAxis);

		const std::uint32_t BeginX = static_cast<std::uint32_t>(TileX * KBakeTileVoxels);
		const std::uint32_t BeginY = static_cast<std::uint32_t>(TileY * KBakeTileVoxels);
		const std::uint32_t BeginZ = static_cast<std::uint32_t>(TileZ * KBakeTileVoxels);
		const std::uint32_t EndX   = (std::min)(BeginX + KBakeTileVoxels, Resolution);
		const std::uint32_t EndY   = (std::min)(BeginY + KBakeTileVoxels, Resolution);
		const std::uint32_t EndZ   = (std::min)(BeginZ + KBakeTileVoxels, Resolution);
		if (BeginX >= EndX || BeginY >= EndY || BeginZ >= EndZ)
		{
			return; // a tile past the grid (only possible when `Resolution` is not a multiple of 8)
		}

		std::array<std::uint8_t, KBakeTileTexels> Block{};
		for (std::uint32_t Z = BeginZ; Z < EndZ; ++Z)
		{
			const float PositionZ = Context.BoundsMin.Z + (static_cast<float>(Z) + 0.5f) * Context.Cell.Z;
			for (std::uint32_t Y = BeginY; Y < EndY; ++Y)
			{
				const float PositionY = Context.BoundsMin.Y + (static_cast<float>(Y) + 0.5f) * Context.Cell.Y;
				for (std::uint32_t X = BeginX; X < EndX; ++X)
				{
					const float PositionX =
						Context.BoundsMin.X + (static_cast<float>(X) + 0.5f) * Context.Cell.X;
					const FVec3 Sample{ PositionX, PositionY, PositionZ };
					const std::uint32_t LocalX = X - BeginX;
					const std::uint32_t LocalY = Y - BeginY;
					const std::uint32_t LocalZ = Z - BeginZ;
					Block[(LocalZ * KBakeTileVoxels + LocalY) * KBakeTileVoxels + LocalX] =
						BakeVoxelByte(Context, Sample);
				}
			}
		}

		for (std::uint32_t Z = BeginZ; Z < EndZ; ++Z)
		{
			for (std::uint32_t Y = BeginY; Y < EndY; ++Y)
			{
				const std::size_t DestinationRow =
					(static_cast<std::size_t>(Z) * Resolution + Y) * Resolution;
				const std::size_t SourceRow =
					(static_cast<std::size_t>(Z - BeginZ) * KBakeTileVoxels + (Y - BeginY)) * KBakeTileVoxels;
				for (std::uint32_t X = BeginX; X < EndX; ++X)
				{
					Voxels[DestinationRow + X] = Block[SourceRow + (X - BeginX)];
				}
			}
		}
	}

	/// @brief The conservative `2x2x2` box downsample (VX-09): the SIGNED form of "box min".
	///
	/// `RequestedMipCount == 0` means AUTO: halve until a level is `1` voxel on some axis, capped at
	/// `KVoxelSdfMaxMipCount`. `1` means "no chain" (the pre-Wave-2 asset shape).
	///
	/// ### Why the box operator is `min` in the air, `max` in the solid, and `0` where they mix
	///
	/// A raw byte `min` over the eight children is the operator the plan spells out, and it is the one
	/// UE's `GlobalDistanceFieldMip` uses -- because UE's GLOBAL distance field is a UNION of occluders,
	/// where `min(a, b)` literally IS the union operator and a deeper `-d` simply means "more inside".
	///
	/// This asset is a SINGLE mesh's SIGNED field, and there a raw min is NOT conservative: over a block
	/// that is entirely inside the mesh, `min` picks the DEEPEST child, so the coarse texel claims to be
	/// FARTHER from the surface than its children are -- the exact opposite of the direction the
	/// early-out may err in. The signed box operator below is the conservative generalization:
	///   - all eight children non-negative (air)  -> `min`  (the child closest to the surface);
	///   - all eight children negative (solid)    -> `max`  (the child closest to the surface);
	///   - a sign change inside the block         -> `0`    (the surface IS in this cell).
	/// In every one of the three cases `|coarse| <= min over the children of |child|`, which is the
	/// property `FMeshSdfAsset::SampleMipChainLocalDistance` relies on: a coarse answer may shorten a
	/// sphere-trace step or a cull distance, never lengthen one past a surface.
	///
	/// The byte ordering makes this cheap and exact: `Decode` is monotonically increasing in the byte, so
	/// "min of the bytes" IS "min of the distances" and the zero crossing is the byte `KVoxelSdfZeroByte`.
	static void BuildMipChain(FMeshSdfAsset& Asset, std::uint32_t RequestedMipCount)
	{
		Asset.MipCount = 1u;
		Asset.MipLevels.clear();
		const std::uint32_t Limit = (RequestedMipCount == 0u)
			? KVoxelSdfMaxMipCount
			: (std::min)(RequestedMipCount, KVoxelSdfMaxMipCount);
		if (Limit <= 1u)
		{
			return;
		}

		std::uint32_t PreviousX = Asset.ResolutionX;
		std::uint32_t PreviousY = Asset.ResolutionY;
		std::uint32_t PreviousZ = Asset.ResolutionZ;
		for (std::uint32_t Level = 1u; Level < Limit; ++Level)
		{
			const std::uint32_t NextX = (PreviousX + 1u) / 2u;
			const std::uint32_t NextY = (PreviousY + 1u) / 2u;
			const std::uint32_t NextZ = (PreviousZ + 1u) / 2u;
			if (NextX == PreviousX && NextY == PreviousY && NextZ == PreviousZ)
			{
				break; // a 1x1x1 level has no halving: stop instead of looping forever
			}
			// Level `1` reads the asset's own `Voxels`; anything deeper reads the level just pushed. The
			// reference is taken BEFORE the push at the bottom of the loop, which is what keeps it valid.
			const std::vector<std::uint8_t>& Source =
				(Level == 1u) ? Asset.Voxels : Asset.MipLevels[Level - 2u].Voxels;

			FMeshSdfMipLevel Mip;
			Mip.ResolutionX = NextX;
			Mip.ResolutionY = NextY;
			Mip.ResolutionZ = NextZ;
			Mip.MaxDistance = Asset.MaxDistance; // shared on purpose (see `FMeshSdfMipLevel`)
			Mip.Voxels.assign(static_cast<std::size_t>(NextX) * NextY * NextZ, std::uint8_t{ 255u });

			for (std::uint32_t Z = 0u; Z < NextZ; ++Z)
			{
				for (std::uint32_t Y = 0u; Y < NextY; ++Y)
				{
					for (std::uint32_t X = 0u; X < NextX; ++X)
					{
						std::uint8_t Minimum = 255u;
						std::uint8_t Maximum = 0u;
						for (std::uint32_t OffsetZ = 0u; OffsetZ < 2u; ++OffsetZ)
						{
							const std::uint32_t SampleZ =
								(std::min)(Z * 2u + OffsetZ, PreviousZ - 1u);
							for (std::uint32_t OffsetY = 0u; OffsetY < 2u; ++OffsetY)
							{
								const std::uint32_t SampleY =
									(std::min)(Y * 2u + OffsetY, PreviousY - 1u);
								for (std::uint32_t OffsetX = 0u; OffsetX < 2u; ++OffsetX)
								{
									const std::uint32_t SampleX =
										(std::min)(X * 2u + OffsetX, PreviousX - 1u);
									const std::size_t SourceIndex =
										(static_cast<std::size_t>(SampleZ) * PreviousY + SampleY) * PreviousX
										+ SampleX;
									const std::uint8_t Byte = Source[SourceIndex];
									Minimum = (std::min)(Minimum, Byte);
									Maximum = (std::max)(Maximum, Byte);
								}
							}
						}
						// The three-way conservative box rule (see the doc block above).
						std::uint8_t Downsampled = KVoxelSdfZeroByte;
						if (Minimum >= KVoxelSdfZeroByte)
						{
							Downsampled = Minimum; // all air: the child closest to the surface
						}
						else if (Maximum < KVoxelSdfZeroByte)
						{
							Downsampled = Maximum; // all solid: the child closest to the surface
						}
						Mip.Voxels[(static_cast<std::size_t>(Z) * NextY + Y) * NextX + X] = Downsampled;
					}
				}
			}

			Asset.MipLevels.push_back(std::move(Mip));
			PreviousX = NextX;
			PreviousY = NextY;
			PreviousZ = NextZ;
		}
		Asset.MipCount = 1u + static_cast<std::uint32_t>(Asset.MipLevels.size());
	}
};

} // namespace Maho::VoxelSdfDetail
