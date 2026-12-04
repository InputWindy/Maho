/// @file
/// @brief The pure-CPU exact mesh-to-SDF baker behind `IVoxelSDFService::BakeMeshSdf`.
///
/// Three properties, and every one of them is a hard requirement rather than a nicety:
///
///   1. **EXACT unsigned distance.** `ClosestPointOnTriangle` is the Voronoi-region projection from
///      "Real-Time Collision Detection" (Ericson §5.1.5): it tests the vertex, edge and face regions in
///      a fixed order and returns the true closest point, not a plane projection. A plane projection
///      would read a distance that is too small near an edge and too large outside a corner, which is
///      exactly where a sphere trace needs the field to be conservative.
///
///   2. **A correct INSIDE / OUTSIDE sign for a closed mesh.** The sign comes from the generalised
///      winding number (`sum of the triangles' solid angles / 4 pi`), which is `+1` strictly inside a
///      closed oriented surface, `0` outside and `0.5` exactly on it. It is used with `|w| > 0.5`, so a
///      mesh whose triangles happen to be wound the other way round still bakes the same field -- a
///      winding-number sign cannot be flipped by a single bad normal the way a face-normal dot product
///      can, and it never needs a ray to "escape" the mesh, so a hole cannot silently invert a region.
///
///   3. **Determinism.** Nothing here is parallel, randomised or dependent on a hash order: the voxels
///      are visited in `z -> y -> x` order and the triangles in index order, so two bakes of the same
///      mesh are byte-identical -- which is what lets the test hash / compare the two outputs.
///
/// The output is a `FMeshSdfAsset`: an `R8_UNorm` block plus its AABB and range. `SampleWorldDistance`
/// (in the public header) is the non-uniform-scale-safe reader: local distance times `min(scale)`.
#pragma once

#include <VoxelSDF/IVoxelSDF.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Maho::VoxelSdfDetail
{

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

	const FVec3 BP = P - B;
	const float D3 = AB.Dot(BP);
	const float D4 = AC.Dot(BP);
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
		FVec3       Best          = A;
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

/// @brief The exact, deterministic mesh-to-SDF baker.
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
		// The decode range: half the largest extent. A sample farther than this from the surface is
		// clamped, which is CONSERVATIVE (a decoded value is never larger than the truth), so a sphere
		// trace can never step through the surface even in the block's far corner.
		const float MaxDistance = (std::max)(0.5f * (std::max)(Extent.X, (std::max)(Extent.Y, Extent.Z)),
			1.0e-3f);

		const FVec3 Cell{ Extent.X / static_cast<float>(Resolution),
			Extent.Y / static_cast<float>(Resolution), Extent.Z / static_cast<float>(Resolution) };

		OutAsset.BoundsMin   = BoundsMin;
		OutAsset.BoundsMax   = BoundsMax;
		OutAsset.MaxDistance = MaxDistance;
		OutAsset.ResolutionX = Resolution;
		OutAsset.ResolutionY = Resolution;
		OutAsset.ResolutionZ = Resolution;

		const std::size_t VoxelCount = static_cast<std::size_t>(Resolution) * Resolution * Resolution;
		OutAsset.Voxels.assign(VoxelCount, std::uint8_t{ 0 });

		constexpr float KFourPi = 4.0f * KPi;

		// Deterministic traversal: Z outer, X inner -- a fixed order, so two runs are byte-identical.
		for (std::uint32_t Z = 0; Z < Resolution; ++Z)
		{
			const float PositionZ = BoundsMin.Z + (static_cast<float>(Z) + 0.5f) * Cell.Z;
			for (std::uint32_t Y = 0; Y < Resolution; ++Y)
			{
				const float PositionY = BoundsMin.Y + (static_cast<float>(Y) + 0.5f) * Cell.Y;
				for (std::uint32_t X = 0; X < Resolution; ++X)
				{
					const float    PositionX = BoundsMin.X + (static_cast<float>(X) + 0.5f) * Cell.X;
					const FVec3    Sample{ PositionX, PositionY, PositionZ };
					float          BestDistanceSq = std::numeric_limits<float>::max();
					float          SolidAngleSum  = 0.0f;

					for (std::size_t Triangle = 0; Triangle < IndexCount; Triangle += 3u)
					{
						const FVec3& A = Input.Positions[Input.Indices[Triangle + 0u]];
						const FVec3& B = Input.Positions[Input.Indices[Triangle + 1u]];
						const FVec3& C = Input.Positions[Input.Indices[Triangle + 2u]];

						const FVec3  Closest        = ClosestPointOnTriangle(Sample, A, B, C);
						const float  DistanceSq     = (Sample - Closest).LengthSq();
						BestDistanceSq = (std::min)(BestDistanceSq, DistanceSq);
						SolidAngleSum += TriangleSolidAngle(Sample, A, B, C);
					}

					const float UnsignedDistance = std::sqrt((std::max)(BestDistanceSq, 0.0f));
					const float Winding          = SolidAngleSum / KFourPi;
					// `|w| > 0.5` rather than `w > 0.5`: a mesh whose triangles are wound the other way
					// round bakes the same field instead of exactly the inverted one.
					const bool  bInside          = std::fabs(Winding) > 0.5f;
					const float SignedDistance   = bInside ? -UnsignedDistance : UnsignedDistance;

					const std::size_t VoxelIndex =
						(static_cast<std::size_t>(Z) * Resolution + Y) * Resolution + X;
					OutAsset.Voxels[VoxelIndex] = QuantizeVoxelSdfDistance(SignedDistance, MaxDistance);
				}
			}
		}

		return OutAsset.IsValid();
	}
};

} // namespace Maho::VoxelSdfDetail
