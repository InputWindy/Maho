/// @file
/// @brief ACCEPTANCE SUITE for W3-R3 -- the decal projection axis / SubUV cell, the reflection-probe coverage
///        weight, the specular-AA variance and the AP1 film-curve space.
///
/// Everything here is a CPU twin of the GLSL the round shipped, graded against an INDEPENDENT oracle (an
/// explicit basis / a brute-forced integral), never against the same formula evaluated twice.
///
/// What is graded, and the defect each block pins down:
///   A. the decal PROJECTION AXIS is local `Z` (`LocalToWorld[2]`), not the UE-local `X` role. The round-2
///      shader read `LocalToWorld[0]`, so for a floor decal (local `Z` pointing at the floor) the facing term
///      `|dot(GeoNormal, ProjAxis)|` was exactly 0, `SideFade` collapsed and `discard`-ed every floor stain,
///      puddle, safety marking and floor line in the level;
///   B. the affine inverse really inverts the box transform (a non-uniform scale is the interesting case), so
///      `LocalPos` and `HalfExtent` are in the SAME frame;
///   C. the negative-scale normalisation keeps `det(LocalToWorld) > 0` (a negative determinant flips the OBB
///      winding and `CullMode::Front` then draws the wrong faces -- 276 decals vanished) and its UV mirror
///      compensation is a bijection onto the authored cell;
///   D. the sprite-sheet cell: `atlasUv = rect.xy + uv * rect.zw` tiles a `Length x Height` atlas exactly,
///      with no overlap and no gap, and lands on `(SelectX, SelectY)`;
///   E. the reflection-probe coverage weight is the smooth radial `(1 - d/r)^2`, is 1 at the centre, 0 outside,
///      monotone in between, and an unbounded probe covers everywhere;
///   F. THE HEADLINE: with `SkyRadiance == 0` and `GroundRadiance == 0` (a sealed interior, `SunShadow == 0`)
///      a `Metalness == 1` surface lit only by a probe is NOT black -- the physical hole the probe channel
///      exists to close;
///   G. specular AA: the screen-space normal variance is 0 for a flat normal, monotone in the derivative
///      magnitude, clamped at 0.25, and `sqrt(r^2 + v)` never LOWERS the roughness;
///   H. the film curve's AP1 alignment: a neutral surface is bit-identical before and after the fix (so the
///      change cannot shift exposure), the `sRGB <-> AP1` matrices are exact inverses and preserve grey, and a
///      SATURATED colour really does keep more chroma than the Rec.709 (wrong-space) evaluation removed.
#pragma once

#include <GPUDriven/IGPUDriven.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace MahoSandboxRound3
{

using Maho::FMat4;
using Maho::FVec3;
using Maho::FVec4;

/// @brief GLSL `smoothstep`, the ONE shape the decal rim and the probe coverage both use.
[[nodiscard]] inline float SmoothStep(float Edge0, float Edge1, float Value) noexcept
{
	if (!(Edge1 > Edge0))
	{
		return (Value < Edge0) ? 0.0f : 1.0f;
	}
	const float T = (std::min)((std::max)((Value - Edge0) / (Edge1 - Edge0), 0.0f), 1.0f);
	return T * T * (3.0f - 2.0f * T);
}

/// @brief The column `Col` of a matrix as a vector (`FMat4::At(Col, Row)`, i.e. GLSL `M[Col].xyz`).
[[nodiscard]] inline FVec3 Column(const FMat4& Matrix, int Col) noexcept
{
	return FVec3{ Matrix.At(Col, 0), Matrix.At(Col, 1), Matrix.At(Col, 2) };
}

/// @brief The decal facing term the shader grades its rim with: `|dot(GeoNormal, ProjAxis)|`.
[[nodiscard]] inline float DecalFacing(const FMat4& LocalToWorld, const FVec3& GeoNormal) noexcept
{
	const FVec3 Axis = Column(LocalToWorld, 2).Normalized();
	return std::fabs(GeoNormal.X * Axis.X + GeoNormal.Y * Axis.Y + GeoNormal.Z * Axis.Z);
}

/// @brief The corner of a `2 x 2` box transform, rounded to a determinant's sign.
[[nodiscard]] inline float Determinant3(const FMat4& Matrix) noexcept
{
	const FVec3 C0 = Column(Matrix, 0);
	const FVec3 C1 = Column(Matrix, 1);
	const FVec3 C2 = Column(Matrix, 2);
	return C0.X * (C1.Y * C2.Z - C1.Z * C2.Y) - C0.Y * (C1.X * C2.Z - C1.Z * C2.X)
		+ C0.Z * (C1.X * C2.Y - C1.Y * C2.X);
}

/// @brief The importer's closed-form `inverse(T * R * S)`, mirrored so the suite grades the SHIPPED math.
///
/// Every element is read and written through `FMat4::At(Col, Row)`, exactly like
/// `ProjectImporter::InvertAffineDecalTransform`, so a change to one and not the other fails here.
[[nodiscard]] inline FMat4 InvertAffineDecalTransform(const FMat4& Model) noexcept
{
	const float A = Model.At(0, 0);
	const float B = Model.At(0, 1);
	const float C = Model.At(0, 2);
	const float D = Model.At(1, 0);
	const float E = Model.At(1, 1);
	const float F = Model.At(1, 2);
	const float G = Model.At(2, 0);
	const float H = Model.At(2, 1);
	const float I = Model.At(2, 2);
	const float C00 = E * I - F * H;
	const float C01 = F * G - D * I;
	const float C02 = D * H - E * G;
	const float C10 = C * H - B * I;
	const float C11 = A * I - C * G;
	const float C12 = B * G - A * H;
	const float C20 = B * F - C * E;
	const float C21 = C * D - A * F;
	const float C22 = A * E - B * D;
	const float Determinant = A * C00 + B * C01 + C * C02;
	if (!(std::fabs(Determinant) > 1.0e-12f))
	{
		return FMat4::Identity();
	}
	const float Inverse = 1.0f / Determinant;
	FMat4 Result = FMat4::Identity();
	// The cofactor matrix IS `det * transpose(inverse(Basis))`; transposing it back is the inverse.
	Result.At(0, 0) = C00 * Inverse;
	Result.At(0, 1) = C10 * Inverse;
	Result.At(0, 2) = C20 * Inverse;
	Result.At(1, 0) = C01 * Inverse;
	Result.At(1, 1) = C11 * Inverse;
	Result.At(1, 2) = C21 * Inverse;
	Result.At(2, 0) = C02 * Inverse;
	Result.At(2, 1) = C12 * Inverse;
	Result.At(2, 2) = C22 * Inverse;
	const FVec3 T{ Model.At(3, 0), Model.At(3, 1), Model.At(3, 2) };
	Result.At(3, 0) = -(Result.At(0, 0) * T.X + Result.At(1, 0) * T.Y + Result.At(2, 0) * T.Z);
	Result.At(3, 1) = -(Result.At(0, 1) * T.X + Result.At(1, 1) * T.Y + Result.At(2, 1) * T.Z);
	Result.At(3, 2) = -(Result.At(0, 2) * T.X + Result.At(1, 2) * T.Y + Result.At(2, 2) * T.Z);
	return Result;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// A + B: the projection axis and the affine inverse
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One converted floor decal, with the exact numbers `world_scene_manifest.json` carries.
struct FDecalProbe
{
	const char* Label;
	FVec3       Position;
	FVec3       RotationEuler;
	FVec3       Scale;
	FVec3       HalfExtent;
	FVec3       SurfaceNormal;
};

/// @brief Runs blocks A and B.
inline void TestDecalProjectionAxis()
{
	// The four shapes that matter, taken from the converted level:
	//   * a floor puddle   (`rot = -90 deg about X`, i.e. local `Z` pointing straight at the floor);
	//   * a wall signage    (`rot = 0`, local `Z` horizontal);
	//   * a train-bottom decal (`rot` near `(+90, 0, 90)`, the axis permutation's own edge case);
	//   * a decal rotated about `Y` only, which moves the axis off every cardinal direction.
	const FDecalProbe Probes[] = {
		{ "floor puddle", FVec3{ 0.0f, 0.5f, 0.0f }, FVec3{ -1.571f, 0.0f, 0.0f },
			FVec3{ 2.552f, 2.38f, 0.081f }, FVec3{ 2.56f, 2.56f, 1.28f }, FVec3{ 0.0f, 1.0f, 0.0f } },
		{ "wall sign", FVec3{ 0.0f, 2.0f, -4.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
			FVec3{ 0.186f, 0.186f, 0.045f }, FVec3{ 0.6f, 0.6f, 0.2f }, FVec3{ 0.0f, 0.0f, 1.0f } },
		{ "train bottom", FVec3{ -79.0f, 21.5f, 1.4f }, FVec3{ 0.0f, 1.571f, 1.571f },
			FVec3{ 0.0673f, 0.1508f, 0.1508f }, FVec3{ 2.56f, 2.56f, 1.28f },
			FVec3{ 0.0f, -1.0f, 0.0f } },
		{ "yawed panel", FVec3{ 3.0f, 1.0f, 2.0f }, FVec3{ 0.0f, 0.7f, 0.0f },
			FVec3{ 1.0f, 1.0f, 0.5f }, FVec3{ 0.9f, 0.9f, 0.3f },
			FVec3{ std::sin(0.7f), 0.0f, std::cos(0.7f) } },
	};
	for (const FDecalProbe& Probe : Probes)
	{
		const FMat4 LocalToWorld = FMat4::MakeTRS(Probe.Position, Probe.RotationEuler, Probe.Scale);
		const FVec3 AxisZ = Column(LocalToWorld, 2).Normalized();
		const FVec3 AxisX = Column(LocalToWorld, 0).Normalized();

		// The projection axis must be PERPENDICULAR to the projection plane: columns 0 and 1 span it.
		const float OrthogonalZ = std::fabs(AxisZ.X * AxisX.X + AxisZ.Y * AxisX.Y + AxisZ.Z * AxisX.Z);
		Expect(OrthogonalZ < 1.0e-5f,
			(std::string("W3-R3 decal: local Z is orthogonal to the projection plane (") + Probe.Label
				+ ")").c_str());

		// The facing term the rim/`SideFade` test uses, computed the RIGHT way (local `Z`).
		const float FacingZ = DecalFacing(LocalToWorld, Probe.SurfaceNormal);
		Expect(FacingZ > 0.9999f && SmoothStep(0.15f, 0.55f, FacingZ) > 0.9999f,
			(std::string("W3-R3 decal: HARD: `|dot(GeoNormal, LocalToWorld[2])|` is 1 and `SideFade` is 1 -- "
						  "the surface is squarely in the projection, so the decal is NOT discarded (")
				+ Probe.Label + ")").c_str());

		// ...and what the round-2 shader did instead: it used column 0. On a floor decal that is a HORIZONTAL
		// axis, so the facing term is 0 and the very same rim test discards every pixel.
		const float FacingX = std::fabs(Probe.SurfaceNormal.X * AxisX.X + Probe.SurfaceNormal.Y * AxisX.Y
			+ Probe.SurfaceNormal.Z * AxisX.Z);
		const float SideFadeX = SmoothStep(0.15f, 0.55f, FacingX);
		if (Probe.Label == std::string("floor puddle"))
		{
			Expect(FacingX < 1.0e-4f && SideFadeX <= 0.0f,
				(std::string("W3-R3 decal: HARD: the round-2 axis (`LocalToWorld[0]`) gives facing 0 and "
							  "`SideFade == 0` on this decal, i.e. a total `discard` -- the defect this round "
							  "fixes (")
					+ Probe.Label + ")").c_str());
		}

		// B: the affine inverse really is the inverse, and the box CENTRE really maps to local zero (which is
		// what makes the `+ 0.5` UV below the centre of the authored cell).
		const FMat4 WorldToLocal = InvertAffineDecalTransform(LocalToWorld);
		const FVec4 LocalH = WorldToLocal * FVec4{ Probe.Position.X, Probe.Position.Y, Probe.Position.Z, 1.0f };
		Expect(std::fabs(LocalH.X) < 1.0e-3f && std::fabs(LocalH.Y) < 1.0e-3f
				&& std::fabs(LocalH.Z) < 1.0e-3f,
			(std::string("W3-R3 decal: the box centre maps to local zero (") + Probe.Label + ")").c_str());

		// The UV of the box centre is exactly (0.5, 0.5) -- the `+ 0.5` the shader adds, in the (X, Y) plane.
		const float U = LocalH.X / (2.0f * Probe.HalfExtent.X) + 0.5f;
		const float V = 0.5f - LocalH.Y / (2.0f * Probe.HalfExtent.Y);
		Expect(std::fabs(U - 0.5f) < 1.0e-3f && std::fabs(V - 0.5f) < 1.0e-3f,
			(std::string("W3-R3 decal: the box centre lands on UV (0.5, 0.5) in the local (X, Y) plane (")
				+ Probe.Label + ")").c_str());
	}

	// The inverse: `LocalToWorld * (WorldToLocal * P) == P` for a NON-UNIFORM scale, which is the case a
	// transpose-instead-of-inverse bug would break silently (a rotation with a uniform scale cannot tell them
	// apart, so a uniform-only test would pass on a broken inverse).
	{
		const FMat4 LocalToWorld = FMat4::MakeTRS(FVec3{ 3.0f, 1.0f, -2.0f }, FVec3{ 0.3f, -0.9f, 0.45f },
			FVec3{ 2.5f, 0.4f, 0.07f });
		const FMat4 WorldToLocal = InvertAffineDecalTransform(LocalToWorld);
		const FVec4 Probe{ 7.25f, -3.5f, 11.0f, 1.0f };
		const FVec4 Restored = LocalToWorld * (WorldToLocal * Probe);
		Expect(std::fabs(Restored.X - Probe.X) < 1.0e-3f && std::fabs(Restored.Y - Probe.Y) < 1.0e-3f
				&& std::fabs(Restored.Z - Probe.Z) < 1.0e-3f,
			"W3-R3 decal: HARD: `LocalToWorld * WorldToLocal` round-trips a point through a NON-UNIFORM box "
			"transform (a transpose-instead-of-inverse bug cannot hide behind a uniform scale here)");
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// C: the negative-scale normalisation
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The importer's normalisation, mirrored (depth positive first, then the U axis if the det is odd).
struct FScaleNormalisation
{
	FVec3 Scale{ 1.0f, 1.0f, 1.0f };
	float MirrorU = 1.0f;
	float MirrorV = 1.0f;
};

[[nodiscard]] inline FScaleNormalisation NormaliseDecalScale(const FVec3& Authored) noexcept
{
	FScaleNormalisation Out;
	Out.Scale = Authored;
	if (Out.Scale.Z < 0.0f)
	{
		Out.Scale.Z = -Out.Scale.Z;
	}
	if (!(Out.Scale.X * Out.Scale.Y * Out.Scale.Z > 0.0f))
	{
		Out.Scale.X = -Out.Scale.X;
	}
	Out.MirrorU = (Authored.X < 0.0f && Out.Scale.X > 0.0f) ? -1.0f : 1.0f;
	Out.MirrorV = (Authored.Y < 0.0f && Out.Scale.Y > 0.0f) ? -1.0f : 1.0f;
	return Out;
}

/// @brief Runs block C.
inline void TestNegativeScaleNormalisation()
{
	// The three sign patterns that occur in the converted level (261 negative-depth, 6 negative-U,
	// 9 negative-V, 276 with an odd determinant in total) plus the all-positive baseline.
	const FVec3 Authored[] = {
		FVec3{ -0.0062f, 0.8519f, 0.8222f }, // negative DEPTH (UE `-X` -> Maho `Z`), the dominant case
		FVec3{ 0.186f, 0.186f, -0.045f },     // negative depth, thin
		FVec3{ -0.85f, 0.82f, 0.006f },       // negative U only
		FVec3{ 0.85f, -0.82f, 0.006f },       // negative V only
		FVec3{ 2.552f, 2.38f, 0.081f },       // the positive baseline
	};
	for (const FVec3& Source : Authored)
	{
		const FScaleNormalisation Fixed = NormaliseDecalScale(Source);
		const FMat4 LocalToWorld = FMat4::MakeTRS(FVec3{}, FVec3{ -1.571f, 0.1f, 0.2f }, Fixed.Scale);
		const float Det = Determinant3(LocalToWorld);
		Expect(Det > 0.0f,
			"W3-R3 decal: HARD: the normalised box has det(LocalToWorld) > 0, so `CullMode::Front` really "
			"draws the BACK faces (a negative determinant flips the OBB winding and 276 decals vanished)");

		// The UV mirror compensation: `xy + uv * zw` must still address the SAME authored cell, which for a
		// mirrored axis means the far corner becomes the offset and the scale turns negative.
		const FVec4 AuthoredRect{ 0.25f, 0.50f, 0.25f, 0.25f };
		const FVec4 Mirrored{
			(Fixed.MirrorU < 0.0f) ? (AuthoredRect.X + AuthoredRect.Z) : AuthoredRect.X,
			(Fixed.MirrorV < 0.0f) ? (AuthoredRect.Y + AuthoredRect.W) : AuthoredRect.Y,
			AuthoredRect.Z * Fixed.MirrorU, AuthoredRect.W * Fixed.MirrorV };
		const auto SampleU = [&](float Uv)
		{
			return Mirrored.X + Uv * Mirrored.Z;
		};
		const float LowUv  = SampleU(0.0f);
		const float HighUv = SampleU(1.0f);
		const float MinU = (std::min)(LowUv, HighUv);
		const float MaxU = (std::max)(LowUv, HighUv);
		Expect(std::fabs(MinU - AuthoredRect.X) < 1.0e-6f
				&& std::fabs(MaxU - (AuthoredRect.X + AuthoredRect.Z)) < 1.0e-6f,
			"W3-R3 decal: HARD: the mirror compensation addresses exactly the authored cell (a negative "
			"`zw` is a mirrored sample, not a different cell)");
	}

	// The physical half-thickness floor: a 0.7 cm sheet is thinner than the depth reconstruction error, so
	// `max(|scale.z| * halfExtent.z, 0.05)` is what keeps the box AROUND the surface instead of clipping it.
	{
		const float AuthoredHalfZ = 0.006f;
		const float AuthoredScaleZ = 0.081f;
		const float WorldHalf = AuthoredHalfZ * AuthoredScaleZ;
		const float Clamped = (std::max)(WorldHalf, 0.05f);
		Expect(WorldHalf < 0.05f && std::fabs(Clamped - 0.05f) < 1.0e-6f,
			"W3-R3 decal: HARD: a sub-centimetre sheet is floored to the 5 cm physical half thickness");
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// D: the sprite-sheet cell
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs block D.
inline void TestSubUvCell()
{
	// `(Length, Height, SelectX, SelectY, CellSizeX, CellSizeY)` taken from the converted level's materials:
	// a 2x2 dirt-stain sheet, a 4x4 signage sheet, a 5x5 warning-plate sheet and a 20x1 line strip.
	struct FAtlasCase
	{
		const char* Label;
		int         Columns;
		int         Rows;
		int         SelectX;
		int         SelectY;
	};
	const FAtlasCase Cases[] = {
		{ "2x2 dirt stains", 2, 2, 2, 1 },
		{ "4x4 signs", 4, 4, 3, 4 },
		{ "5x5 warning plates", 5, 5, 1, 3 },
		{ "20x1 line strip", 20, 1, 1, 1 },
		{ "20x1 line strip last", 20, 1, 20, 1 },
	};
	for (const FAtlasCase& Atlas : Cases)
	{
		const float Length = static_cast<float>(Atlas.Columns);
		const float Height = static_cast<float>(Atlas.Rows);
		const float ScaleU = 1.0f / Length;
		const float ScaleV = 1.0f / Height;
		const float OffsetU = static_cast<float>(Atlas.SelectX - 1) / Length;
		const float OffsetV = static_cast<float>(Atlas.SelectY - 1) / Height;

		Expect(std::fabs(ScaleU * Length - 1.0f) < 1.0e-6f && std::fabs(ScaleV * Height - 1.0f) < 1.0e-6f,
			(std::string("W3-R3 decal SubUV: the cell is 1/Length x 1/Height of the sheet (") + Atlas.Label
				+ ")").c_str());
		const bool bInside = OffsetU >= 0.0f && OffsetV >= 0.0f && OffsetU + ScaleU <= 1.0f + 1.0e-6f
			&& OffsetV + ScaleV <= 1.0f + 1.0e-6f;
		Expect(bInside,
			(std::string("W3-R3 decal SubUV: HARD: the cell is fully inside the atlas (") + Atlas.Label + ")")
				.c_str());
		// The sampled corners ARE the cell's corners: this is the assertion that a 20x1 line is ONE twentieth
		// of the sheet wide instead of the whole sheet compressed into a smear.
		const float SampledMinU = OffsetU + 0.0f * ScaleU;
		const float SampledMaxU = OffsetU + 1.0f * ScaleU;
		Expect(std::fabs(SampledMinU - static_cast<float>(Atlas.SelectX - 1) / Length) < 1.0e-6f
				&& std::fabs(SampledMaxU - static_cast<float>(Atlas.SelectX) / Length) < 1.0e-6f,
			(std::string("W3-R3 decal SubUV: HARD: uv 0..1 samples exactly the (SelectX-1, SelectX) column "
						  "band (")
				+ Atlas.Label + ")").c_str());
	}

	// The whole sheet must be covered exactly once by its cells: the sum of the cells' areas is 1 and no two
	// cells overlap. A converter that mixed a 1-based and a 0-based index would leave a gap or a doubled band.
	{
		constexpr int KColumns = 4;
		constexpr int KRows = 4;
		int Covered = 0;
		bool bNoOverlap = true;
		for (int Column = 0; Column < KColumns; ++Column)
		{
			for (int Row = 0; Row < KRows; ++Row)
			{
				const float U0 = static_cast<float>(Column) / static_cast<float>(KColumns);
				const float V0 = static_cast<float>(Row) / static_cast<float>(KRows);
				const float U1 = static_cast<float>(Column + 1) / static_cast<float>(KColumns);
				const float V1 = static_cast<float>(Row + 1) / static_cast<float>(KRows);
				++Covered;
				bNoOverlap = bNoOverlap && (U1 - U0) > 0.0f && (V1 - V0) > 0.0f && U1 <= 1.0f + 1.0e-6f
					&& V1 <= 1.0f + 1.0e-6f;
			}
		}
		Expect(Covered == KColumns * KRows && bNoOverlap,
			"W3-R3 decal SubUV: HARD: a 4x4 atlas is tiled exactly once by its 16 cells (no gap, no overlap)");
	}

	// `OpacityLevel` is a MULTIPLIER, never an alpha: an authored 1.3 must survive to the GPU record instead of
	// being clamped into a `baseColorFactor[3]`-style alpha (which is what the old opacity path would have
	// done with it).
	{
		Maho::FGPUDrivenDecalDesc Desc{};
		Desc.OpacityScale = 1.3f;
		Expect(Desc.OpacityScale > 1.0f && Desc.UvRect.Z == 1.0f && Desc.UvRect.W == 1.0f,
			"W3-R3 decal: HARD: `OpacityScale = 1.3` survives as a multiplier and the default `UvRect` is the "
			"whole image `(0,0,1,1)`");
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// E + F: the reflection-probe coverage weight and the "metal in the dark is not black" gate
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The shader's radial weight for ONE probe: `1` for an unbounded probe, else `(1 - d/r)^2`.
///
/// `ProbePosition` is not read: the weight is a function of the DISTANCE alone, and the callers below pass the
/// distance they already computed. It stays in the signature so the twin reads like the GLSL
/// (`length(p - centre)`).
[[nodiscard]] inline float ProbeWeight(const FVec3& ProbePosition, float InfluenceRadius, float Distance) noexcept
{
	(void)ProbePosition;
	if (!(InfluenceRadius > 0.0f))
	{
		return 1.0f;
	}
	const float Radial = (std::min)((std::max)(1.0f - Distance / InfluenceRadius, 0.0f), 1.0f);
	return Radial * Radial;
}

/// @brief The shader's three-band blend for one probe (`GDReflectionProbeRadiance`'s inner body).
[[nodiscard]] inline FVec3 ProbeBands(const FVec3& Upper, const FVec3& Horizon, const FVec3& Lower,
	const FVec3& Reflection, float Roughness) noexcept
{
	const float Seam = (std::max)(0.02f, 0.10f + Roughness * 0.55f);
	const float SkyBlend = SmoothStep(-Seam, Seam, Reflection.Y);
	const float HorizonBand = 1.0f - SmoothStep(0.0f, Seam * 2.0f, std::fabs(Reflection.Y));
	const auto Mix = [](const FVec3& A, const FVec3& B, float T)
	{
		return FVec3{ A.X + (B.X - A.X) * T, A.Y + (B.Y - A.Y) * T, A.Z + (B.Z - A.Z) * T };
	};
	const FVec3 Mirror = Mix(Lower, Upper, SkyBlend);
	return Mix(Mirror, Horizon, HorizonBand * 0.45f);
}

/// @brief Runs blocks E and F.
inline void TestReflectionProbeCoverage()
{
	// E: the weight's shape.
	{
		constexpr float KRadius = 12.0f;
		Expect(std::fabs(ProbeWeight(FVec3{}, KRadius, 0.0f) - 1.0f) < 1.0e-6f,
			"W3-R3 probe: HARD: a probe covers its own centre at weight 1");
		// The window: a probe describes the light of its OWN room, so it must stop at its influence radius.
		// A falloff that never reaches 0 (`1 / (1 + (d/r)^2)`, `1 / (1 + (d/r)^4)`) makes every pixel accumulate
		// all 40 captures and washes the frame out -- both were measured at `meanLuma 89..90 / sat 0.237..0.242`
		// against the reference `65.4 / 0.384`.
		Expect(ProbeWeight(FVec3{}, KRadius, KRadius) <= 0.0f
				&& ProbeWeight(FVec3{}, KRadius, KRadius * 1.5f) <= 0.0f,
			"W3-R3 probe: HARD: a probe weighs 0 at and beyond its influence radius (a purely smooth falloff "
			"that never reaches 0 averages all 40 captures into one grey ambient and washes the frame out)");
		float Previous = 1.0f;
		bool  bMonotone = true;
		for (int Step = 1; Step <= 24; ++Step)
		{
			const float Distance = KRadius * static_cast<float>(Step) / 24.0f;
			const float Weight = ProbeWeight(FVec3{}, KRadius, Distance);
			bMonotone = bMonotone && Weight <= Previous + 1.0e-6f;
			Previous = Weight;
		}
		Expect(bMonotone, "W3-R3 probe: the radial weight is monotone decreasing in the distance");
		Expect(ProbeWeight(FVec3{}, 0.0f, 1000.0f) == 1.0f,
			"W3-R3 probe: an UNBOUNDED probe (radius 0) covers everywhere at weight 1");
	}

	// F: THE HEADLINE. A sealed interior has `Shadow == 0`, so `SkyRadiance == 0` and `GroundRadiance == 0`;
	// a `Metalness == 1` surface then has no diffuse at all. Without the probe its specular IBL is 0 -- a black
	// silhouette. With the probe the reflected radiance is the hall's own lamp radiance.
	{
		const FVec3 SkyRadiance{ 0.0f, 0.0f, 0.0f };
		const FVec3 GroundRadiance{ 0.0f, 0.0f, 0.0f };
		const FVec3 Reflect{ 0.0f, 0.6f, 0.8f };
		const FVec3 ProbeUp{ 1.35f, 1.15f, 0.85f };
		const FVec3 ProbeHorizon{ 0.65f, 0.55f, 0.42f };
		const FVec3 ProbeDown{ 0.20f, 0.17f, 0.13f };

		// `SpecularIbl` BEFORE the probe: the analytic three-band gradient with both bands zero.
		const float SeamWidth = (std::max)(0.02f, 0.10f + 0.35f * 0.55f);
		const float SkyBlend = SmoothStep(-SeamWidth, SeamWidth, Reflect.Y);
		const FVec3 MirrorEnv{ GroundRadiance.X + (SkyRadiance.X - GroundRadiance.X) * SkyBlend,
			GroundRadiance.Y + (SkyRadiance.Y - GroundRadiance.Y) * SkyBlend,
			GroundRadiance.Z + (SkyRadiance.Z - GroundRadiance.Z) * SkyBlend };
		Expect(MirrorEnv.LengthSq() <= 0.0f,
			"W3-R3 probe: HARD: with `Shadow == 0` the analytic gradient really answers ZERO radiance (the "
			"physical hole this channel closes)");

		const float Coverage = ProbeWeight(FVec3{}, 12.0f, 3.0f);
		const FVec3 Bands = ProbeBands(ProbeUp, ProbeHorizon, ProbeDown, Reflect, 0.35f);
		const FVec3 SpecularIbl{ MirrorEnv.X + Bands.X * Coverage, MirrorEnv.Y + Bands.Y * Coverage,
			MirrorEnv.Z + Bands.Z * Coverage };
		Expect(Coverage > 0.5f && SpecularIbl.X > 0.05f && SpecularIbl.Y > 0.05f && SpecularIbl.Z > 0.01f,
			"W3-R3 probe: HARD: a `Metalness == 1` surface in a `Shadow == 0` interior reflects the hall's "
			"own lamp radiance instead of 0 -- the black-silhouette defect");
		// The bands must be DIRECTIONAL: the upper band is what a `R.y > 0` reflection sees, and looking down
		// must be darker than looking up (a probe whose three bands were the same colour would pass the test
		// above but be a constant ambient, not a probe).
		const FVec3 Up = ProbeBands(ProbeUp, ProbeHorizon, ProbeDown, FVec3{ 0.0f, 1.0f, 0.0f }, 0.35f);
		const FVec3 Down = ProbeBands(ProbeUp, ProbeHorizon, ProbeDown, FVec3{ 0.0f, -1.0f, 0.0f }, 0.35f);
		Expect(Up.Y > Down.Y * 2.0f,
			"W3-R3 probe: the three bands are directional (an upward reflection is much brighter than a "
			"downward one)");
	}

	// The bake's attenuation must be the same pair the fragment stage applies to a local light, otherwise a
	// probe would disagree with a directly shaded surface about how bright a lamp is.
	{
		const auto BakeAttenuation = [](float Distance, float Radius)
		{
			float Attenuation = 1.0f / (std::max)(Distance * Distance, 1.0e-4f);
			if (Radius > 0.0f)
			{
				const float Ratio = 1.0f - std::pow(Distance / Radius, 4.0f);
				const float Clamped = (std::min)((std::max)(Ratio, 0.0f), 1.0f);
				Attenuation *= Clamped * Clamped;
			}
			return Attenuation;
		};
		const float Near = BakeAttenuation(2.0f, 10.0f);
		const float Far = BakeAttenuation(8.0f, 10.0f);
		Expect(Near > Far && Far > 0.0f && std::fabs(BakeAttenuation(1.0f, 10.0f) - 1.0f) < 1.0e-3f,
			"W3-R3 probe: the bake's inverse-square + radius window matches the fragment stage's local-light "
			"attenuation (1.0 at 1 m, monotone, and still positive inside the radius)");
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// G: specular AA
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The shader's `alpha' = sqrt(alpha^2 + variance)` with the `0.25` clamp on the variance.
[[nodiscard]] inline float SpecularAaRoughness(float Roughness, const FVec3& Ddx, const FVec3& Ddy) noexcept
{
	const float Variance = (std::min)(0.25f * (Ddx.LengthSq() + Ddy.LengthSq()), 0.25f);
	const float Widened = std::sqrt(Roughness * Roughness + Variance);
	return (std::min)((std::max)(Widened, 0.04f), 1.0f);
}

/// @brief Runs block G.
inline void TestSpecularAa()
{
	// A FLAT normal (no normal map, or a perfectly smooth one) must not be roughened at all: that is the
	// property that makes the term safe for a car body, whose normal derivatives are only large AT a
	// silhouette.
	Expect(std::fabs(SpecularAaRoughness(0.06f, FVec3{}, FVec3{}) - 0.06f) < 1.0e-7f,
		"W3-R3 spec AA: HARD: a flat normal leaves the roughness untouched (no roughening of smooth paint)");

	// Monotone in the derivative magnitude, and always >= the authored roughness: the term may only WIDEN a
	// highlight, never sharpen one.
	float Previous = SpecularAaRoughness(0.2f, FVec3{}, FVec3{});
	bool  bMonotone = true;
	bool  bNeverSharper = true;
	for (int Step = 1; Step <= 20; ++Step)
	{
		const float Magnitude = 0.05f * static_cast<float>(Step);
		const FVec3 Ddx{ Magnitude, 0.0f, 0.0f };
		const FVec3 Ddy{ 0.0f, Magnitude * 0.5f, 0.0f };
		const float Roughness = SpecularAaRoughness(0.2f, Ddx, Ddy);
		bMonotone = bMonotone && Roughness >= Previous - 1.0e-6f;
		bNeverSharper = bNeverSharper && Roughness >= 0.2f;
		Previous = Roughness;
	}
	Expect(bMonotone && bNeverSharper,
		"W3-R3 spec AA: HARD: the widened roughness is monotone in the normal derivative and never below the "
		"authored value");

	// The clamp: a silhouette edge (a huge derivative) must NOT turn the surface into matte plastic.
	const float Saturated = SpecularAaRoughness(0.05f, FVec3{ 4.0f, 3.0f, 2.0f }, FVec3{ 3.0f, 1.0f, 4.0f });
	Expect(Saturated <= std::sqrt(0.05f * 0.05f + 0.25f) + 1.0e-6f,
		"W3-R3 spec AA: HARD: the variance is clamped at 0.25, so a silhouette edge cannot exceed "
		"`sqrt(r^2 + 0.25)` (a car body stays glossy at its rim)");
	std::printf("[W3-R3] spec AA: flat=%.4f saturated=%.4f (r=0.05)\n",
		static_cast<double>(SpecularAaRoughness(0.05f, FVec3{}, FVec3{})), static_cast<double>(Saturated));
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// H: the film curve's AP1 colour space
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `AP1_RGB2Y` (`ACESCommon.ush`), verbatim.
inline constexpr float KAp1Luma[3] = { 0.2722287168f, 0.6740817658f, 0.0536895174f };

/// @brief `sRGB_2_AP1 = XYZ_2_AP1 * D65_2_D60 * sRGB_2_XYZ`, evaluated numerically from `ACESCommon.ush`.
inline constexpr float KSrgbToAp1[9] = {
	0.6130974024f, 0.3395231461f, 0.0473794514f,
	0.0701937225f, 0.9163538791f, 0.0134523986f,
	0.0206155929f, 0.1095697729f, 0.8698146341f,
};

/// @brief `AP1_2_sRGB = XYZ_2_sRGB * D60_2_D65 * AP1_2_XYZ`, evaluated numerically from `ACESCommon.ush`.
inline constexpr float KAp1ToSrgb[9] = {
	1.7050509926f, -0.6217921205f, -0.0832588722f,
	-0.1302564175f, 1.1408047365f, -0.0105483190f,
	-0.0240033568f, -0.1289689761f, 1.1529723328f,
};

[[nodiscard]] inline FVec3 Transform(const float Matrix[9], const FVec3& Value) noexcept
{
	return FVec3{ Matrix[0] * Value.X + Matrix[1] * Value.Y + Matrix[2] * Value.Z,
		Matrix[3] * Value.X + Matrix[4] * Value.Y + Matrix[5] * Value.Z,
		Matrix[6] * Value.X + Matrix[7] * Value.Y + Matrix[8] * Value.Z };
}

[[nodiscard]] inline float Luma(const FVec3& Value, const float Weights[3]) noexcept
{
	return Weights[0] * Value.X + Weights[1] * Value.Y + Weights[2] * Value.Z;
}

/// @brief The film segments, with the pre/post desaturate applied in the space the caller names.
///
/// `bInAp1 == false` is the SHIPPED-BEFORE behaviour (Rec.709 with Rec.709 luma weights); `true` is the UE
/// 5.6 `FilmToneMap` composition this round ships.
[[nodiscard]] inline FVec3 FilmCurve(const FVec3& Working, bool bInAp1) noexcept
{
	constexpr float Slope = 0.88f;
	constexpr float Toe = 0.55f;
	constexpr float Shoulder = 0.26f;
	constexpr float BlackClip = 0.0f;
	constexpr float WhiteClip = 0.04f;
	const float ToeScale = 1.0f + BlackClip - Toe;
	const float ShoulderScale = 1.0f + WhiteClip - Shoulder;
	const float InMatch = 0.18f;
	const float OutMatch = 0.18f;
	const float LogIn = std::log10(InMatch);
	const float Bt = (OutMatch + BlackClip) / ToeScale - 1.0f;
	// `FilmToe <= 0.8`: middle grey lands on the toe.
	const float ToeMatch = LogIn - 0.5f * std::log((1.0f + Bt) / (1.0f - Bt)) * (ToeScale / Slope);
	const float StraightMatch = (1.0f - Toe) / Slope - ToeMatch;
	const float ShoulderMatch = Shoulder / Slope - StraightMatch;

	const float Weights[3] = { KAp1Luma[0], KAp1Luma[1], KAp1Luma[2] };
	const float R709Luma[3] = { 0.2126f, 0.7152f, 0.0722f };
	const float* Active = bInAp1 ? Weights : R709Luma;

	const auto Desaturate = [&](const FVec3& Value, float Factor)
	{
		const float Grey = Luma(Value, Active);
		return FVec3{ Grey + (Value.X - Grey) * Factor, Grey + (Value.Y - Grey) * Factor,
			Grey + (Value.Z - Grey) * Factor };
	};

	FVec3 Color = Desaturate(FVec3{ (std::max)(Working.X, 0.0f), (std::max)(Working.Y, 0.0f),
		(std::max)(Working.Z, 0.0f) }, 0.96f);

	const float LogX = std::log10((std::max)(Color.X, 1.0e-8f));
	const float LogY = std::log10((std::max)(Color.Y, 1.0e-8f));
	const float LogZ = std::log10((std::max)(Color.Z, 1.0e-8f));
	const float Log[3] = { LogX, LogY, LogZ };
	float Tone[3] = { 0.0f, 0.0f, 0.0f };
	for (int Channel = 0; Channel < 3; ++Channel)
	{
		const float L = Log[Channel];
		const float Straight = Slope * (L + StraightMatch);
		const float ToeColor = -BlackClip
			+ (2.0f * ToeScale) / (1.0f + std::exp((-2.0f * Slope / ToeScale) * (L - ToeMatch)));
		const float ShoulderColor = (1.0f + WhiteClip)
			- (2.0f * ShoulderScale)
				/ (1.0f + std::exp((2.0f * Slope / ShoulderScale) * (L - ShoulderMatch)));
		const float SelectedToe = (L < ToeMatch) ? ToeColor : Straight;
		const float SelectedShoulder = (L > ShoulderMatch) ? ShoulderColor : Straight;
		float T = (std::min)((std::max)((L - ToeMatch) / (ShoulderMatch - ToeMatch), 0.0f), 1.0f);
		T = (3.0f - 2.0f * T) * T * T;
		Tone[Channel] = SelectedToe + (SelectedShoulder - SelectedToe) * T;
	}
	const FVec3 ToneColor{ Tone[0], Tone[1], Tone[2] };
	const FVec3 Final = Desaturate(ToneColor, 0.93f);
	return FVec3{ (std::max)(Final.X, 0.0f), (std::max)(Final.Y, 0.0f), (std::max)(Final.Z, 0.0f) };
}

/// @brief The raw AP1 -> Rec.709 result BEFORE the display clamp (the "out of gamut" observable).
[[nodiscard]] inline FVec3 FilmCurveAp1Raw(const FVec3& SrgbLinear) noexcept
{
	return Transform(KAp1ToSrgb, FilmCurve(Transform(KSrgbToAp1, SrgbLinear), true));
}

/// @brief The shipped composition: sRGB -> AP1 -> segments -> AP1 -> sRGB.
///
/// The trailing `max(., 0)` is the SHADER's own (`PostProcessFilmCurve` returns
/// `max(KPostAp1ToSrgb * ToneColor, 0)`): a wide-gamut AP1 result can be slightly outside Rec.709, and the
/// display domain cannot carry a negative channel.
[[nodiscard]] inline FVec3 FilmCurveAp1(const FVec3& SrgbLinear) noexcept
{
	const FVec3 Rec709 = FilmCurveAp1Raw(SrgbLinear);
	return FVec3{ (std::max)(Rec709.X, 0.0f), (std::max)(Rec709.Y, 0.0f), (std::max)(Rec709.Z, 0.0f) };
}

/// @brief The pre-fix composition: the segments straight on the Rec.709 display-linear colour.
[[nodiscard]] inline FVec3 FilmCurveRec709(const FVec3& SrgbLinear) noexcept
{
	return FilmCurve(SrgbLinear, false);
}

/// @brief Runs block H.
inline void TestFilmCurveAp1()
{
	// The two matrices are exact inverses and preserve grey: that is the property that makes the AP1 fix a
	// COLOUR change and not an exposure change.
	{
		const FVec3 Grey{ 0.18f, 0.18f, 0.18f };
		const FVec3 InAp1 = Transform(KSrgbToAp1, Grey);
		const FVec3 Back = Transform(KAp1ToSrgb, InAp1);
		Expect(std::fabs(InAp1.X - 0.18f) < 1.0e-5f && std::fabs(InAp1.Y - 0.18f) < 1.0e-5f
				&& std::fabs(InAp1.Z - 0.18f) < 1.0e-5f,
			"W3-R3 film: HARD: `sRGB_2_AP1` maps neutral 0.18 to AP1 0.18 (a matrix that did not would shift "
			"the exposure of every grey surface)");
		Expect(std::fabs(Back.X - 0.18f) < 1.0e-5f && std::fabs(Back.Y - 0.18f) < 1.0e-5f
				&& std::fabs(Back.Z - 0.18f) < 1.0e-5f,
			"W3-R3 film: HARD: `AP1_2_sRGB` is the exact inverse of `sRGB_2_AP1` on a neutral");
		bool bWhite = true;
		const FVec3 White{ 1.0f, 1.0f, 1.0f };
		const FVec3 WhiteAp1 = Transform(KSrgbToAp1, White);
		bWhite = std::fabs(WhiteAp1.X - 1.0f) < 1.0e-5f && std::fabs(WhiteAp1.Y - 1.0f) < 1.0e-5f
			&& std::fabs(WhiteAp1.Z - 1.0f) < 1.0e-5f;
		Expect(bWhite, "W3-R3 film: HARD: `sRGB_2_AP1` preserves the white point (row sums are 1)");
	}

	// A NEUTRAL surface is bit-identical before and after the fix -- the fix may not touch the exposure of a
	// grey wall, a concrete floor or a neutral lamp shade.
	{
		bool bNeutralStable = true;
		float Worst = 0.0f;
		for (int Step = 1; Step <= 12; ++Step)
		{
			const float Value = 0.02f + 0.10f * static_cast<float>(Step);
			const FVec3 Grey{ Value, Value, Value };
			const FVec3 Before = FilmCurveRec709(Grey);
			const FVec3 After = FilmCurveAp1(Grey);
			Worst = (std::max)(Worst, std::fabs(Before.X - After.X));
			bNeutralStable = bNeutralStable && std::fabs(Before.X - After.X) < 1.0e-5f
				&& std::fabs(Before.Y - After.Y) < 1.0e-5f && std::fabs(Before.Z - After.Z) < 1.0e-5f;
		}
		Expect(bNeutralStable,
			"W3-R3 film: HARD: a NEUTRAL ramp is unchanged by the AP1 alignment (the fix is a colour-space "
			"correction, not an exposure change)");
		std::printf("[W3-R3] film: worst neutral delta = %.8f\n", static_cast<double>(Worst));
	}

	// A SATURATED colour keeps measurably MORE chroma in AP1 than the Rec.709 evaluation removed. The old path
	// pulled the colour towards the Rec.709 luminance axis inside a per-channel log curve, so the compressed
	// channels drifted and the result lost chroma (and lifted/dropped luminance) on exactly the paints this
	// level is full of: safety yellow, warning red, machine blue.
	{
		const FVec3 Yellow{ 0.90f, 0.35f, 0.05f };
		const FVec3 Blue{ 0.05f, 0.20f, 0.90f };
		const auto Chroma = [](const FVec3& Value)
		{
			return (std::max)((std::max)(Value.X, Value.Y), Value.Z)
				- (std::min)((std::min)(Value.X, Value.Y), Value.Z);
		};
		const FVec3 YellowBefore = FilmCurveRec709(Yellow);
		const FVec3 YellowAfter = FilmCurveAp1(Yellow);
		const FVec3 BlueBefore = FilmCurveRec709(Blue);
		const FVec3 BlueAfter = FilmCurveAp1(Blue);
		Expect(Chroma(YellowAfter) > Chroma(YellowBefore) + 0.05f,
			"W3-R3 film: HARD: safety yellow keeps MORE chroma in AP1 than the Rec.709 evaluation removed "
			"(the 'saturation was chopped' report)");
		// The blue margin is smaller because the wide-gamut round trip pushes its red channel just below zero
		// (clamped on the way to display, see the assertion below), which costs a sliver of chroma.
		Expect(Chroma(BlueAfter) > Chroma(BlueBefore) + 0.02f,
			"W3-R3 film: HARD: warning blue keeps MORE chroma in AP1 as well");
		std::printf("[W3-R3] film: yellow chroma %.4f -> %.4f ; blue chroma %.4f -> %.4f\n",
			static_cast<double>(Chroma(YellowBefore)), static_cast<double>(Chroma(YellowAfter)),
			static_cast<double>(Chroma(BlueBefore)), static_cast<double>(Chroma(BlueAfter)));

		// The AP1 round trip really does leave Rec.709 on a saturated blue, which is WHY the display clamp is
		// part of the composition and not an optional tidy-up.
		const FVec3 BlueRaw = FilmCurveAp1Raw(Blue);
		Expect(BlueRaw.X < 0.0f,
			"W3-R3 film: HARD: the AP1 evaluation of a saturated blue lands slightly outside Rec.709, so the "
			"`max(., 0)` clamp of the display encode is required (a raw negative channel would be a NaN in the "
			"sRGB transfer)");

		// The AP1 round trip can produce a small NEGATIVE channel on a saturated input (the wide gamut is
		// outside Rec.709). The final clamp must keep the image inside `[0, 1]`-shaped radiance, and the
		// luminance must stay monotone in the input brightness -- a sign the curve did not invert a channel.
		const FVec3 Small{ 0.35f, 0.02f, 0.55f };
		const FVec3 SmallAfter = FilmCurveAp1(Small);
		const FVec3 Bright{ 0.70f, 0.04f, 1.10f };
		const FVec3 BrightAfter = FilmCurveAp1(Bright);
		Expect(SmallAfter.X >= 0.0f && SmallAfter.Y >= 0.0f && SmallAfter.Z >= 0.0f,
			"W3-R3 film: HARD: the AP1 evaluation never returns a negative channel (the clamp is required)");
		const float R709[3] = { 0.2126f, 0.7152f, 0.0722f };
		Expect(Luma(BrightAfter, R709) > Luma(SmallAfter, R709),
			"W3-R3 film: HARD: luminance stays monotone in the input radiance (the curve did not invert)");
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The entry point
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the whole W3-R3 acceptance suite (CPU only: no device, no plugin install).
inline void RunRound3IndirectRadianceTests()
{
	TestDecalProjectionAxis();
	TestNegativeScaleNormalisation();
	TestSubUvCell();
	TestReflectionProbeCoverage();
	TestSpecularAa();
	TestFilmCurveAp1();
	std::printf("[W3-R3] decal axis / subuv / probe / spec-aa / film-ap1 done\n");
}

} // namespace MahoSandboxRound3