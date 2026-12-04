/// @file
/// @brief The natural / fantasy-world half of `IPCGGeomService` (M4-A): a recursive-branch tree, a
///        faceted rock body (optionally a floating island), a parametric stone arch and a parametric
///        fantasy tower.
///
/// Why these four live in their OWN translation unit:
///   - they share one emission layer (`FNatureBuilder` + the flat-quad / tapered-tube / revolve /
///     icosphere primitives below) which the hard-surface primitives do not need, and
///   - every one of them authors a `Colors` stream with a material-specific meaning, so keeping them
///     together keeps those channel contracts readable side by side.
///
/// The five invariants every generator here upholds (and the sandbox asserts):
///   1. `Mesh.IsValid()` always -- a hostile descriptor degrades to a smaller mesh, never to a broken one;
///   2. finite coordinates, UNIT normals and UNIT orthogonal tangents (`Detail::FinalizeMesh` owns the
///      last two, so no builder derives a tangent by hand);
///   3. every closed sub-part winds OUTWARD, hence a strictly positive total signed volume (each
///      hexahedron is auto-flipped when its corner frame came out mirrored, the tubes are capped and
///      the spheres are oriented once in `BuildIcosphere`);
///   4. world-scale UV0 (`1` unit == `1` metre of surface) so one material tiles identically on a
///      0.3 m twig and on a 9 m tower;
///   5. 100% determinism -- the ONLY randomness is `HashLattice`, so the same `Seed` reproduces the
///      mesh byte for byte and a different `Seed` produces a different one.
#include "PCGGeomInternal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace Maho::PCGGeom
{

namespace
{

using Maho::PCGGeom::Detail::AppendQuad;
using Maho::PCGGeom::Detail::AppendTriangle;
using Maho::PCGGeom::Detail::BuildBasis;
using Maho::PCGGeom::Detail::FinalizeMesh;
using Maho::PCGGeom::Detail::FractalNoise;
using Maho::PCGGeom::Detail::HashLattice;
using Maho::PCGGeom::Detail::SafeUnit;
using Maho::PCGGeom::Detail::ValueNoise;

// ── deterministic scalar helpers ──────────────────────────────────────────────────────────────

/// @brief `Value` clamped into `[0, 1]` (a NaN becomes `0` instead of propagating).
[[nodiscard]] float Saturate01(float Value) noexcept
{
	if (!(Value > 0.0f))
	{
		return 0.0f;
	}
	return (Value < 1.0f) ? Value : 1.0f;
}

/// @brief The Hermite smoothstep, total for a degenerate span (`Edge1 <= Edge0`).
[[nodiscard]] float SmoothStep(float Edge0, float Edge1, float Value) noexcept
{
	const float Span = Edge1 - Edge0;
	float       T    = 0.0f;
	if (Span > 1.0e-6f)
	{
		T = Saturate01((Value - Edge0) / Span);
	}
	else
	{
		T = (Value >= Edge1) ? 1.0f : 0.0f;
	}
	return T * T * (3.0f - 2.0f * T);
}

/// @brief `Value` when it is finite, `Fallback` otherwise.
[[nodiscard]] float FiniteOr(float Value, float Fallback) noexcept
{
	return std::isfinite(Value) ? Value : Fallback;
}

/// @brief `Value` clamped UP to `Minimum` (a NaN falls back to `Minimum`).
[[nodiscard]] float AtLeast(float Value, float Minimum) noexcept
{
	const float Sanitized = std::isfinite(Value) ? Value : Minimum;
	return (Sanitized > Minimum) ? Sanitized : Minimum;
}

/// @brief An integer count clamped into `[Minimum, Maximum]` (never a wrap-around).
[[nodiscard]] std::uint32_t ClampCount(std::uint32_t Value, std::uint32_t Minimum,
	std::uint32_t Maximum) noexcept
{
	return (Value < Minimum) ? Minimum : ((Value > Maximum) ? Maximum : Value);
}

/// @brief A deterministic hash mapped onto `[0, 1)` -- the ONLY randomness these builders use.
[[nodiscard]] float HashUnit(std::uint32_t A, std::uint32_t B, std::uint32_t Seed) noexcept
{
	const std::uint32_t Bits = HashLattice(static_cast<std::int32_t>(A & 0x7FFFFFFFu),
		static_cast<std::int32_t>(B & 0x7FFFFFFFu), 0x2F1B, Seed) & 0x00FFFFFFu;
	return static_cast<float>(Bits) * (1.0f / 16777216.0f);
}

/// @brief A deterministic hash mapped onto `[Minimum, Maximum)`.
[[nodiscard]] float HashRange(std::uint32_t A, std::uint32_t B, std::uint32_t Seed, float Minimum,
	float Maximum) noexcept
{
	return Minimum + (Maximum - Minimum) * HashUnit(A, B, Seed);
}

/// @brief Rodrigues rotation of `Vector` about `UnitAxis` by `Angle` radians.
[[nodiscard]] FVec3 RotateAbout(const FVec3& Vector, const FVec3& UnitAxis, float Angle) noexcept
{
	const float CosA  = std::cos(Angle);
	const float SinA  = std::sin(Angle);
	const FVec3 Cross = UnitAxis.Cross(Vector);
	const float Dot   = UnitAxis.Dot(Vector);
	return Vector * CosA + Cross * SinA + UnitAxis * (Dot * (1.0f - CosA));
}

/// @brief A unit vector pointing away from `Axis` in the plane perpendicular to it.
[[nodiscard]] FVec3 Perpendicular(const FVec3& Axis, float Angle) noexcept
{
	FVec3 BasisU{};
	FVec3 BasisV{};
	BuildBasis(Axis, BasisU, BasisV);
	return SafeUnit(BasisU * std::cos(Angle) + BasisV * std::sin(Angle), BasisU);
}

// ── the emission layer ───────────────────────────────────────────────────────────────────────

/// @brief The per-vertex authoring record every nature builder fills in while it emits geometry.
///
/// Splitting the MODEL (where a vertex is) from the COLOUR (what the shading path needs) is what lets
/// the canopy AO be measured against the finished crown volume instead of against a per-branch guess.
struct FNatureVertexTag
{
	float Phase    = 0.0f; ///< -> `G`: leaf-tip flutter phase (one deterministic value per cluster)
	float Material = 0.0f; ///< -> `A`: `0` = bark / stone, `1` = leaf canopy
	float Weight   = 0.0f; ///< -> `R`: sway weight / moss coverage weight
	float Occlusion = 0.0f;///< -> `B`: canopy ambient occlusion / crack occlusion
};

/// @brief The mesh under construction plus the per-vertex tags the colour pass reads back.
struct FNatureBuilder
{
	FPCGMeshData                  Mesh;
	std::vector<FNatureVertexTag> Tags;

	/// @brief Pre-sizes both parallel arrays (a generator knows its budget before it emits).
	void Reserve(std::size_t Vertices, std::size_t Indices)
	{
		Mesh.Positions.reserve(Vertices);
		Mesh.Normals.reserve(Vertices);
		Mesh.UV0.reserve(Vertices);
		Mesh.Indices.reserve(Indices);
		Tags.reserve(Vertices);
	}

	/// @brief Appends one vertex and returns its index.
	[[nodiscard]] std::uint32_t Vertex(const FVec3& Position, const FVec3& Normal, const FVec2& UV,
		const FNatureVertexTag& Tag)
	{
		const auto Index = static_cast<std::uint32_t>(Mesh.Positions.size());
		Mesh.Positions.push_back(Position);
		Mesh.Normals.push_back(Normal);
		Mesh.UV0.push_back(UV);
		Tags.push_back(Tag);
		return Index;
	}

	void Triangle(std::uint32_t A, std::uint32_t B, std::uint32_t C)
	{
		AppendTriangle(Mesh, A, B, C);
	}

	void Quad(std::uint32_t A, std::uint32_t B, std::uint32_t C, std::uint32_t D)
	{
		AppendQuad(Mesh, A, B, C, D);
	}
};

/// @brief Turns the tags into `Mesh.Colors` and lets `Detail::FinalizeMesh` derive the tangent frame.
void FinalizeNature(FNatureBuilder& Builder)
{
	FPCGMeshData& Mesh = Builder.Mesh;
	const std::size_t Count = Mesh.Positions.size();
	Mesh.Colors.assign(Count, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f });
	if (Builder.Tags.size() == Count)
	{
		for (std::size_t Vertex = 0; Vertex < Count; ++Vertex)
		{
			const FNatureVertexTag& Tag = Builder.Tags[Vertex];
			Mesh.Colors[Vertex] = FVec4{ Saturate01(Tag.Weight), Saturate01(Tag.Phase),
				Saturate01(Tag.Occlusion), Saturate01(Tag.Material) };
		}
	}
	Builder.Tags.clear();
	Builder.Tags.shrink_to_fit();
	FinalizeMesh(Mesh);
}

/// @brief Appends one FLAT-shaded quad: its own normal, its own world-scale UV frame, one colour.
///
/// The normal is the Newell sum of the two triangle normals, so a slightly non-planar quad (a cone
/// frustum cell, a window reveal) still yields a sane, unit, outward normal.
void AppendFlatQuad(FNatureBuilder& Builder, const FVec3& P0, const FVec3& P1, const FVec3& P2,
	const FVec3& P3, const FNatureVertexTag& Tag)
{
	const FVec3 Edge01 = P1 - P0;
	const FVec3 Edge02 = P2 - P0;
	const FVec3 Edge03 = P3 - P0;
	const FVec3 Normal = SafeUnit(Edge01.Cross(Edge02) + Edge02.Cross(Edge03));

	// A world-scale UV frame: the quad's first edge, Gram-Schmidt'd against the normal.
	FVec3 Tangent = SafeUnit(Edge01 - Normal * Normal.Dot(Edge01),
		SafeUnit(Normal.Cross(FVec3{ 0.0f, 1.0f, 0.0f }), FVec3{ 1.0f, 0.0f, 0.0f }));
	const FVec3 Bitangent = Normal.Cross(Tangent);

	const std::uint32_t I0 = Builder.Vertex(P0, Normal, FVec2{ P0.Dot(Tangent), P0.Dot(Bitangent) }, Tag);
	const std::uint32_t I1 = Builder.Vertex(P1, Normal, FVec2{ P1.Dot(Tangent), P1.Dot(Bitangent) }, Tag);
	const std::uint32_t I2 = Builder.Vertex(P2, Normal, FVec2{ P2.Dot(Tangent), P2.Dot(Bitangent) }, Tag);
	const std::uint32_t I3 = Builder.Vertex(P3, Normal, FVec2{ P3.Dot(Tangent), P3.Dot(Bitangent) }, Tag);
	Builder.Quad(I0, I1, I2, I3);
}

/// @brief The six faces of a hexahedron, as index quads into a `C[8]` corner array.
///
/// The corner layout is the standard one: `C[0..3]` is the `-W` ring and `C[4..7]` the `+W` ring, with
/// both rings traversed `(-U,-V) -> (+U,-V) -> (+U,+V) -> (-U,+V)`.
constexpr std::uint32_t KHexFaces[6][4] = {
	{ 0u, 3u, 2u, 1u }, // -W
	{ 4u, 5u, 6u, 7u }, // +W
	{ 0u, 1u, 5u, 4u }, // -V
	{ 3u, 7u, 6u, 2u }, // +V
	{ 0u, 4u, 7u, 3u }, // -U
	{ 1u, 2u, 6u, 5u }, // +U
};

/// @brief Appends one closed, FLAT-shaded hexahedron, auto-flipping it when its frame is mirrored.
///
/// The signed volume of the six faces is evaluated first: a caller that assembled its corners in a
/// left-handed frame (the mirrored half of a pointed arch, a wall reveal seen from the other side) gets
/// the SAME solid, just wound outward, instead of an inside-out block that would subtract volume.
void AppendHexahedron(FNatureBuilder& Builder, const std::array<FVec3, 8>& Corner,
	const FNatureVertexTag& Tag)
{
	float Volume = 0.0f;
	for (const auto& Face : KHexFaces)
	{
		const FVec3& A = Corner[Face[0]];
		const FVec3& B = Corner[Face[1]];
		const FVec3& C = Corner[Face[2]];
		const FVec3& D = Corner[Face[3]];
		Volume += A.Dot(B.Cross(C)) + A.Dot(C.Cross(D));
	}
	const bool bFlip = Volume < 0.0f;
	for (const auto& Face : KHexFaces)
	{
		if (bFlip)
		{
			AppendFlatQuad(Builder, Corner[Face[3]], Corner[Face[2]], Corner[Face[1]], Corner[Face[0]],
				Tag);
		}
		else
		{
			AppendFlatQuad(Builder, Corner[Face[0]], Corner[Face[1]], Corner[Face[2]], Corner[Face[3]],
				Tag);
		}
	}
}

/// @brief Appends one FLAT-shaded triangle (three vertices, one face normal, one world-scale UV frame).
///
/// Used where a quad would be degenerate: the closed-soup path (rock spikes) emits triangles only, and a
/// duplicated corner would otherwise leave a zero-area face in the index buffer.
void AppendFlatTriangle(FNatureBuilder& Builder, const FVec3& P0, const FVec3& P1, const FVec3& P2,
	const FNatureVertexTag& Tag)
{
	const FVec3 Normal = SafeUnit((P1 - P0).Cross(P2 - P0));
	FVec3 Tangent = SafeUnit(P1 - P0, SafeUnit(Normal.Cross(FVec3{ 0.0f, 1.0f, 0.0f }),
		FVec3{ 1.0f, 0.0f, 0.0f }));
	Tangent = SafeUnit(Tangent - Normal * Normal.Dot(Tangent), Tangent);
	const FVec3 Bitangent = Normal.Cross(Tangent);

	const std::uint32_t I0 = Builder.Vertex(P0, Normal, FVec2{ P0.Dot(Tangent), P0.Dot(Bitangent) }, Tag);
	const std::uint32_t I1 = Builder.Vertex(P1, Normal, FVec2{ P1.Dot(Tangent), P1.Dot(Bitangent) }, Tag);
	const std::uint32_t I2 = Builder.Vertex(P2, Normal, FVec2{ P2.Dot(Tangent), P2.Dot(Bitangent) }, Tag);
	Builder.Triangle(I0, I1, I2);
}

/// @brief Appends a WEATHERED block: a box whose two `W` ends are chamfered by `Bevel` metres.
///
/// The chamfer is built as three stacked closed hexahedra (an inset slab, the full slab, an inset slab)
/// rather than as a 26-face bevelled box: the interfaces are interior, so their divergence cancels
/// exactly and the union keeps a strictly positive volume while a 3 cm chamfer still reads on the rim.
void AppendChamferedBlock(FNatureBuilder& Builder, const FVec3& Center, const FVec3& AxisU,
	const FVec3& AxisV, const FVec3& AxisW, float HalfU, float HalfV, float HalfW, float Bevel,
	const FNatureVertexTag& Tag)
{
	const float Limit = 0.45f * std::min({ HalfU, HalfV, HalfW });
	const float Chamfer = std::clamp(FiniteOr(Bevel, 0.0f), 0.0f, std::max(Limit, 0.0f));

	// A zero chamfer is the plain block: emitting the three slabs anyway would leave two zero-thickness
	// (degenerate) rings in the index buffer, so the unbevelled case stays one hexahedron.
	if (!(Chamfer > 1.0e-5f))
	{
		std::array<FVec3, 8> Corner{};
		const auto At = [&](float SignU, float SignV, float Offset) -> FVec3
		{
			return Center + AxisU * (SignU * HalfU) + AxisV * (SignV * HalfV) + AxisW * Offset;
		};
		Corner[0] = At(-1.0f, -1.0f, -HalfW);
		Corner[1] = At(1.0f, -1.0f, -HalfW);
		Corner[2] = At(1.0f, 1.0f, -HalfW);
		Corner[3] = At(-1.0f, 1.0f, -HalfW);
		Corner[4] = At(-1.0f, -1.0f, HalfW);
		Corner[5] = At(1.0f, -1.0f, HalfW);
		Corner[6] = At(1.0f, 1.0f, HalfW);
		Corner[7] = At(-1.0f, 1.0f, HalfW);
		AppendHexahedron(Builder, Corner, Tag);
		return;
	}

	// Three W stops: the two inset ends and the two full-size shoulders.
	const float W[4] = { -HalfW, -HalfW + Chamfer, HalfW - Chamfer, HalfW };
	const float U[4] = { HalfU - Chamfer, HalfU, HalfU, HalfU - Chamfer };
	const float V[4] = { HalfV - Chamfer, HalfV, HalfV, HalfV - Chamfer };

	for (int Slab = 0; Slab < 3; ++Slab)
	{
		const float LowU  = U[Slab];
		const float LowV  = V[Slab];
		const float HighU = U[Slab + 1];
		const float HighV = V[Slab + 1];

		std::array<FVec3, 8> Corner{};
		// A frustum slab: the low ring uses `LowU/LowV`, the high ring `HighU/HighV`.
		const auto CornerAt = [&](float SignU, float SignV, float Offset, float ExtentU,
			float ExtentV) -> FVec3
		{
			return Center + AxisU * (SignU * ExtentU) + AxisV * (SignV * ExtentV) + AxisW * Offset;
		};
		Corner[0] = CornerAt(-1.0f, -1.0f, W[Slab], LowU, LowV);
		Corner[1] = CornerAt(1.0f, -1.0f, W[Slab], LowU, LowV);
		Corner[2] = CornerAt(1.0f, 1.0f, W[Slab], LowU, LowV);
		Corner[3] = CornerAt(-1.0f, 1.0f, W[Slab], LowU, LowV);
		Corner[4] = CornerAt(-1.0f, -1.0f, W[Slab + 1], HighU, HighV);
		Corner[5] = CornerAt(1.0f, -1.0f, W[Slab + 1], HighU, HighV);
		Corner[6] = CornerAt(1.0f, 1.0f, W[Slab + 1], HighU, HighV);
		Corner[7] = CornerAt(-1.0f, 1.0f, W[Slab + 1], HighU, HighV);
		AppendHexahedron(Builder, Corner, Tag);
	}
}

// ── tapered tube sweeps (bark, branches, spires) ──────────────────────────────────────────────

/// @brief Everything one tube sweep needs besides its spine and its per-ring radius.
struct FTubeStyle
{
	std::uint32_t RadialSegments = 8;
	float         TwistRad       = 0.0f; ///< Total spiral from the first ring to the last.
	float         BarkNoise      = 0.0f; ///< Radial displacement amplitude (fraction of the radius).
	std::uint32_t Seed           = 0;
	float         BaseFlare      = 0.0f; ///< Extra radius at the base (fraction of the radius).
	std::uint32_t FlareLobes     = 0;    ///< Buttress-root lobes around the base ring.
	float         FlareFalloff   = 0.30f;///< Normalized height below which the flare applies.
	bool          bCapStart      = true;
	bool          bCapEnd        = true;
};

/// @brief Sweeps a capped tube along `Spine` with a rotation-minimizing (parallel transport) frame.
///
/// The spine must hold at least two points and `Radii` must be exactly as long as `Spine`. The frame is
/// carried by the minimal rotation between consecutive tangents, so the bark never corkscrews through a
/// bend, and the UV0 is (arc length around the ring, arc length along the spine) in METRES.
void AppendTube(FNatureBuilder& Builder, std::span<const FVec3> Spine, std::span<const float> Radii,
	const FTubeStyle& Style, const FNatureVertexTag& Tag)
{
	const std::size_t Rings = Spine.size();
	if (Rings < 2u || Radii.size() != Rings)
	{
		return;
	}
	const std::uint32_t Segments = ClampCount(Style.RadialSegments, 3u, 32u);

	// 1) Arc length along the spine (the V coordinate, and the flare / twist parameter).
	std::vector<float> Arc(Rings, 0.0f);
	for (std::size_t Ring = 1; Ring < Rings; ++Ring)
	{
		Arc[Ring] = Arc[Ring - 1] + (Spine[Ring] - Spine[Ring - 1]).Length();
	}
	const float TotalArc = std::max(Arc[Rings - 1], 1.0e-4f);

	// 2) Tangents, then the parallel-transport frame.
	std::vector<FVec3> Tangent(Rings);
	Tangent[0] = SafeUnit(Spine[1] - Spine[0]);
	Tangent[Rings - 1] = SafeUnit(Spine[Rings - 1] - Spine[Rings - 2], Tangent[0]);
	for (std::size_t Ring = 1; Ring + 1 < Rings; ++Ring)
	{
		Tangent[Ring] = SafeUnit(Spine[Ring + 1] - Spine[Ring - 1], Tangent[Ring - 1]);
	}

	std::vector<FVec3> Normal(Rings);
	std::vector<FVec3> Binormal(Rings);
	BuildBasis(Tangent[0], Normal[0], Binormal[0]);
	for (std::size_t Ring = 1; Ring < Rings; ++Ring)
	{
		const FVec3 Previous = Tangent[Ring - 1];
		const FVec3 Current  = Tangent[Ring];
		const FVec3 Axis     = Previous.Cross(Current);
		const float Sine     = Axis.Length();
		FVec3       Carried  = Normal[Ring - 1];
		if (Sine > 1.0e-6f)
		{
			Carried = RotateAbout(Carried, Axis / Sine, std::atan2(Sine, Previous.Dot(Current)));
		}
		Normal[Ring] = SafeUnit(Carried - Current * Current.Dot(Carried),
			Perpendicular(Current, 0.0f));
		Binormal[Ring] = Current.Cross(Normal[Ring]);
	}

	// 3) The ring vertices.
	float AverageRadius = 0.0f;
	for (const float Radius : Radii)
	{
		AverageRadius += Radius;
	}
	AverageRadius /= static_cast<float>(Rings);
	const float Circumference = KTwoPi * std::max(AverageRadius, 1.0e-4f);
	const FVec3  SeedOffset{ HashRange(0u, 0u, Style.Seed, -40.0f, 40.0f),
		HashRange(0u, 1u, Style.Seed, -40.0f, 40.0f), HashRange(0u, 2u, Style.Seed, -40.0f, 40.0f) };

	std::vector<std::uint32_t> RingIndex(Rings * Segments, 0u);
	for (std::size_t Ring = 0; Ring < Rings; ++Ring)
	{
		const float T = Arc[Ring] / TotalArc;

		float Flare = 0.0f;
		if (Style.BaseFlare > 0.0f && Style.FlareLobes > 0u && T < Style.FlareFalloff)
		{
			const float Falloff = 1.0f - (T / Style.FlareFalloff);
			Flare = Style.BaseFlare * Falloff * Falloff * Falloff;
		}

		for (std::uint32_t Segment = 0; Segment < Segments; ++Segment)
		{
			const float Angle = KTwoPi * (static_cast<float>(Segment) / static_cast<float>(Segments))
				+ Style.TwistRad * T;
			const FVec3 Radial = SafeUnit(Normal[Ring] * std::cos(Angle)
				+ Binormal[Ring] * std::sin(Angle), Normal[Ring]);

			float Radius = Radii[Ring];
			if (Flare > 0.0f)
			{
				const float Lobes = 1.0f + 0.35f
					* std::cos(static_cast<float>(Style.FlareLobes) * Angle);
				Radius *= 1.0f + Flare * Lobes;
			}
			if (Style.BarkNoise > 0.0f)
			{
				const FVec3 Sample{ std::cos(Angle) * 2.3f + SeedOffset.X, std::sin(Angle) * 2.3f
						+ SeedOffset.Y, T * 3.1f + SeedOffset.Z };
				Radius *= 1.0f + Style.BarkNoise * FractalNoise(Sample, Style.Seed, 2);
			}
			Radius = std::max(Radius, 1.0e-4f);

			const std::uint32_t Index = Builder.Vertex(Spine[Ring] + Radial * Radius, Radial,
				FVec2{ (static_cast<float>(Segment) / static_cast<float>(Segments)) * Circumference,
					Arc[Ring] }, Tag);
			RingIndex[Ring * Segments + Segment] = Index;
		}
	}

	// 4) The side quads: (ring i, segment k) -> (k + 1) -> (ring i + 1, k + 1) -> (ring i + 1, k).
	for (std::size_t Ring = 0; Ring + 1 < Rings; ++Ring)
	{
		for (std::uint32_t Segment = 0; Segment < Segments; ++Segment)
		{
			const std::uint32_t Next = (Segment + 1u) % Segments;
			Builder.Quad(RingIndex[Ring * Segments + Segment],
				RingIndex[Ring * Segments + Next],
				RingIndex[(Ring + 1) * Segments + Next],
				RingIndex[(Ring + 1) * Segments + Segment]);
		}
	}

	// 5) The two caps (a fan with the spine tangent as its normal; the ring normals stay radial, so the
	//    rim is a HARD edge, exactly what a cut branch wants).
	const auto AppendCap = [&](std::size_t Ring, const FVec3& CapNormal, bool bReverse)
	{
		FVec3 CapU{};
		FVec3 CapV{};
		BuildBasis(CapNormal, CapU, CapV);
		const FVec3 Center = Spine[Ring];
		const std::uint32_t CenterIndex = Builder.Vertex(Center, CapNormal, FVec2{ 0.0f, 0.0f }, Tag);
		for (std::uint32_t Segment = 0; Segment < Segments; ++Segment)
		{
			const std::uint32_t Current  = RingIndex[Ring * Segments + Segment];
			const std::uint32_t Next     = RingIndex[Ring * Segments + (Segment + 1u) % Segments];
			if (bReverse)
			{
				Builder.Triangle(CenterIndex, Next, Current);
			}
			else
			{
				Builder.Triangle(CenterIndex, Current, Next);
			}
		}
	};

	if (Style.bCapStart)
	{
		AppendCap(0, -Tangent[0], true);
	}
	if (Style.bCapEnd)
	{
		AppendCap(Rings - 1, Tangent[Rings - 1], false);
	}
}

// ── bodies of revolution (plinths, tower drums, spires) ──────────────────────────────────────

/// @brief Revolves a `(radius, height)` profile around `+Y` as FLAT-shaded bands.
///
/// The profile is traversed counter-clockwise in the `(radius, height)` plane -- out along the bottom,
/// up the outside, back in along the top -- which is what makes every band wind OUTWARD and the closed
/// solid's signed volume positive. A profile whose first and last point both have radius `0` is closed.
/// @param LobeCount Radial scallops around the circumference (`0` = a smooth cone; clamped to
///        `Segments / 4` so each scallop is resolved by at least four quads).
/// @param LobeDepth Scallop depth as a fraction of the local radius.
void AppendRevolve(FNatureBuilder& Builder, std::span<const FVec2> Profile, std::uint32_t Segments,
	std::uint32_t LobeCount, float LobeDepth, const FNatureVertexTag& Tag)
{
	const std::size_t Stops = Profile.size();
	if (Stops < 2u)
	{
		return;
	}
	const std::uint32_t Radial = ClampCount(Segments, 3u, 64u);
	const std::uint32_t Lobes  = (LobeDepth > 0.0f) ? std::min(LobeCount, Radial / 4u) : 0u;

	for (std::size_t Stop = 0; Stop + 1 < Stops; ++Stop)
	{
		const FVec2& Low  = Profile[Stop];
		const FVec2& High = Profile[Stop + 1];
		if (Low.X == High.X && Low.Y == High.Y)
		{
			continue; // a repeated profile stop would emit a zero-area band
		}

		for (std::uint32_t Segment = 0; Segment < Radial; ++Segment)
		{
			const float Angle0 = KTwoPi * (static_cast<float>(Segment) / static_cast<float>(Radial));
			const float Angle1 = KTwoPi * (static_cast<float>(Segment + 1u) / static_cast<float>(Radial));

			const auto Surface = [&](const FVec2& StopPoint, float Angle) -> FVec3
			{
				float Scale = 1.0f;
				if (Lobes > 0u)
				{
					Scale += LobeDepth * std::cos(static_cast<float>(Lobes) * Angle);
				}
				const float Radius = StopPoint.X * Scale;
				return FVec3{ std::cos(Angle) * Radius, StopPoint.Y, std::sin(Angle) * Radius };
			};

			// (low @ angle0, high @ angle0, high @ angle1, low @ angle1) winds outward (see the header).
			AppendFlatQuad(Builder, Surface(Low, Angle0), Surface(High, Angle0), Surface(High, Angle1),
				Surface(Low, Angle1), Tag);
		}
	}
}

// ── the deterministic icosphere (rock bodies, leaf clusters) ─────────────────────────────────

/// @brief A closed, outward-wound triangle sphere: unit directions plus a 3-per-triangle index list.
struct FIndexedSphere
{
	std::vector<FVec3>         Vertices;
	std::vector<std::uint32_t> Indices;
};

/// @brief The subdivided icosahedron (`0..3` => 12 / 42 / 162 / 642 vertices).
///
/// The midpoints are deduplicated through an ordered cache, so the result is a manifold with SHARED
/// vertices -- the property that makes the rock's smooth normals (and its closed volume) correct.
[[nodiscard]] FIndexedSphere BuildIcosphere(std::uint32_t Subdivisions)
{
	const float Golden = (1.0f + std::sqrt(5.0f)) * 0.5f;
	FIndexedSphere Sphere;
	Sphere.Vertices = { { -1.0f, Golden, 0.0f }, { 1.0f, Golden, 0.0f }, { -1.0f, -Golden, 0.0f },
		{ 1.0f, -Golden, 0.0f }, { 0.0f, -1.0f, Golden }, { 0.0f, 1.0f, Golden },
		{ 0.0f, -1.0f, -Golden }, { 0.0f, 1.0f, -Golden }, { Golden, 0.0f, -1.0f },
		{ Golden, 0.0f, 1.0f }, { -Golden, 0.0f, -1.0f }, { -Golden, 0.0f, 1.0f } };
	for (FVec3& Vertex : Sphere.Vertices)
	{
		Vertex = SafeUnit(Vertex, FVec3{ 0.0f, 1.0f, 0.0f });
	}
	Sphere.Indices = { 0u, 11u, 5u, 0u, 5u, 1u, 0u, 1u, 7u, 0u, 7u, 10u, 0u, 10u, 11u, 1u, 5u, 9u,
		5u, 11u, 4u, 11u, 10u, 2u, 10u, 7u, 6u, 7u, 1u, 8u, 3u, 9u, 4u, 3u, 4u, 2u, 3u, 2u, 6u, 3u,
		6u, 8u, 3u, 8u, 9u, 4u, 9u, 5u, 2u, 4u, 11u, 6u, 2u, 10u, 8u, 6u, 7u, 9u, 8u, 1u };

	const std::uint32_t Levels = ClampCount(Subdivisions, 0u, 3u);
	for (std::uint32_t Level = 0; Level < Levels; ++Level)
	{
		std::vector<std::pair<std::uint64_t, std::uint32_t>> Cache;
		Cache.reserve(Sphere.Indices.size());
		const auto Midpoint = [&Sphere, &Cache](std::uint32_t A, std::uint32_t B) -> std::uint32_t
		{
			const std::uint32_t Low  = (A < B) ? A : B;
			const std::uint32_t High = (A < B) ? B : A;
			const std::uint64_t Key  = (static_cast<std::uint64_t>(Low) << 32)
				| static_cast<std::uint64_t>(High);
			for (const std::pair<std::uint64_t, std::uint32_t>& Entry : Cache)
			{
				if (Entry.first == Key)
				{
					return Entry.second;
				}
			}
			const FVec3 Mid = SafeUnit((Sphere.Vertices[Low] + Sphere.Vertices[High]) * 0.5f,
				Sphere.Vertices[Low]);
			const auto Index = static_cast<std::uint32_t>(Sphere.Vertices.size());
			Sphere.Vertices.push_back(Mid);
			Cache.emplace_back(Key, Index);
			return Index;
		};

		std::vector<std::uint32_t> Next;
		Next.reserve(Sphere.Indices.size() * 4u);
		for (std::size_t Triangle = 0; Triangle + 2 < Sphere.Indices.size(); Triangle += 3)
		{
			const std::uint32_t A = Sphere.Indices[Triangle + 0];
			const std::uint32_t B = Sphere.Indices[Triangle + 1];
			const std::uint32_t C = Sphere.Indices[Triangle + 2];
			const std::uint32_t AB = Midpoint(A, B);
			const std::uint32_t BC = Midpoint(B, C);
			const std::uint32_t CA = Midpoint(C, A);
			const std::uint32_t Subdivided[12] = { A, AB, CA, B, BC, AB, C, CA, BC, AB, BC, CA };
			Next.insert(Next.end(), Subdivided, Subdivided + 12);
		}
		Sphere.Indices = std::move(Next);
	}
	return Sphere;
}

/// @brief Appends a closed triangle soup as FLAT-shaded faces, auto-flipping it when the volume is `<= 0`.
void AppendClosedSoup(FNatureBuilder& Builder, const std::vector<FVec3>& Points,
	const std::vector<std::uint32_t>& Triangles, const FNatureVertexTag& Tag)
{
	float Volume = 0.0f;
	for (std::size_t Index = 0; Index + 2 < Triangles.size(); Index += 3)
	{
		const FVec3& A = Points[Triangles[Index + 0]];
		const FVec3& B = Points[Triangles[Index + 1]];
		const FVec3& C = Points[Triangles[Index + 2]];
		Volume += A.Dot(B.Cross(C));
	}
	const bool bFlip = Volume < 0.0f;
	for (std::size_t Index = 0; Index + 2 < Triangles.size(); Index += 3)
	{
		const FVec3& A = Points[Triangles[Index + 0]];
		const FVec3& B = Points[Triangles[Index + 1]];
		const FVec3& C = Points[Triangles[Index + 2]];
		if (bFlip)
		{
			AppendFlatTriangle(Builder, A, C, B, Tag);
		}
		else
		{
			AppendFlatTriangle(Builder, A, B, C, Tag);
		}
	}
}

/// @brief The area-weighted smooth normals of a closed triangle soup, GUARANTEED to point outward.
///
/// The signed volume of the soup decides the global sign: the divergence theorem says
/// `sum(A . (B x C)) / 6` is the enclosed volume for an OUTWARD-wound closed mesh, so a negative value means
/// the whole soup is wound inside-out. Flipping every accumulated normal then restores an outward field in
/// ONE place, for every caller (the tree's leaf blobs, the rock body, and anything added later), instead of
/// depending on each generator getting its sphere's winding right -- the bug where a tree's crown is lit from
/// behind because its normals point into the trunk.
///
/// A non-closed soup (volume ~ 0) keeps its normals untouched: there is no inside, so there is nothing to be
/// inside-out about.
[[nodiscard]] std::vector<FVec3> ComputeSoupNormals(const std::vector<FVec3>& Points,
	const std::vector<std::uint32_t>& Triangles)
{
	std::vector<FVec3> Normals(Points.size(), FVec3{});
	float Volume = 0.0f;
	for (std::size_t Index = 0; Index + 2 < Triangles.size(); Index += 3)
	{
		const std::uint32_t I0 = Triangles[Index + 0];
		const std::uint32_t I1 = Triangles[Index + 1];
		const std::uint32_t I2 = Triangles[Index + 2];
		if (static_cast<std::size_t>(I0) >= Points.size() || static_cast<std::size_t>(I1) >= Points.size()
			|| static_cast<std::size_t>(I2) >= Points.size())
		{
			continue;
		}
		const FVec3 FaceNormal = (Points[I1] - Points[I0]).Cross(Points[I2] - Points[I0]);
		Normals[I0] += FaceNormal;
		Normals[I1] += FaceNormal;
		Normals[I2] += FaceNormal;
		Volume += Points[I0].Dot(Points[I1].Cross(Points[I2]));
	}

	const float Sign = (Volume < 0.0f) ? -1.0f : 1.0f;
	for (FVec3& Normal : Normals)
	{
		Normal = SafeUnit(Normal * Sign);
	}
	return Normals;
}

/// @brief Appends a closed triangle soup with SHARED vertices and smooth normals plus caller-made UVs.
void AppendIndexedSurface(FNatureBuilder& Builder, const std::vector<FVec3>& Points,
	const std::vector<FVec3>& Normals, const std::vector<FVec2>& UVs,
	const std::vector<std::uint32_t>& Triangles, const FNatureVertexTag& Tag)
{
	const auto Base = static_cast<std::uint32_t>(Builder.Mesh.Positions.size());
	for (std::size_t Vertex = 0; Vertex < Points.size(); ++Vertex)
	{
		(void)Builder.Vertex(Points[Vertex], Normals[Vertex], UVs[Vertex], Tag);
	}
	for (std::size_t Index = 0; Index + 2 < Triangles.size(); Index += 3)
	{
		Builder.Triangle(Base + Triangles[Index + 0], Base + Triangles[Index + 1],
			Base + Triangles[Index + 2]);
	}
}

// ── the vertex-colour channels ───────────────────────────────────────────────────────────────

/// @brief A 3D Worley `F2 - F1` crease field in `[0, 1]` (`0` on a cell boundary, `1` deep inside).
///
/// The rock's crack occlusion, the cobble gap and the tower's mortar all want the same "how close is
/// the nearest cell wall" signal, so it is one deterministic function instead of three.
[[nodiscard]] float WorleyCrease(const FVec3& Position, float Frequency, std::uint32_t Seed) noexcept
{
	const FVec3 Scaled = Position * Frequency;
	const FVec3 Base{ std::floor(Scaled.X), std::floor(Scaled.Y), std::floor(Scaled.Z) };
	float       Nearest      = 1.0e9f;
	float       SecondNearest = 1.0e9f;
	for (int OffsetZ = -1; OffsetZ <= 1; ++OffsetZ)
	{
		for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
		{
			for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
			{
				const FVec3 Cell{ Base.X + static_cast<float>(OffsetX), Base.Y + static_cast<float>(OffsetY),
					Base.Z + static_cast<float>(OffsetZ) };
				// Signed cell coordinates folded into three well-defined unsigned lattice keys (the only
				// conversion is int32 -> uint32, which is the modulo-2^32 mapping the hash wants).
				const auto CellX = static_cast<std::uint32_t>(static_cast<std::int32_t>(Cell.X))
					* 73856093u;
				const auto CellY = static_cast<std::uint32_t>(static_cast<std::int32_t>(Cell.Y))
					* 19349663u;
				const auto CellZ = static_cast<std::uint32_t>(static_cast<std::int32_t>(Cell.Z))
					* 83492791u;
				const FVec3 Feature{ Cell.X + HashUnit(CellX, CellZ, Seed),
					Cell.Y + HashUnit(CellY, CellX, Seed), Cell.Z + HashUnit(CellZ, CellY, Seed) };
				const FVec3 Delta = Feature - Scaled;
				const float DistanceSq = Delta.LengthSq();
				if (DistanceSq < Nearest)
				{
					SecondNearest = Nearest;
					Nearest       = DistanceSq;
				}
				else if (DistanceSq < SecondNearest)
				{
					SecondNearest = DistanceSq;
				}
			}
		}
	}
	const float Gap = std::sqrt(SecondNearest) - std::sqrt(Nearest);
	return Saturate01(Gap * 3.5f);
}

/// @brief The mottled stone tint a weathered block carries in `R/G/B` (and `A = 1`).
[[nodiscard]] FNatureVertexTag WeatheringTag(const FVec3& Position, std::uint32_t Seed, float Strength)
{
	const float Strength01 = Saturate01(Strength);
	const float Coarse = FractalNoise(Position * 1.7f, Seed, 3);
	const float Medium = FractalNoise(Position * 6.3f, Seed ^ 0x51ED270Bu, 2);
	const float Stain  = Saturate01(FractalNoise(Position * 0.9f + FVec3{ 3.0f, 0.0f, 7.0f }, Seed
		^ 0x2F1B3C4Du, 2) * 0.5f + 0.5f);

	FNatureVertexTag Tag;
	Tag.Material = 0.0f;
	Tag.Phase    = 0.0f;
	Tag.Weight   = std::clamp(1.0f + Coarse * 0.22f * Strength01, 0.0f, 1.0f);
	Tag.Occlusion = std::clamp(1.0f - (Saturate01(Medium * 0.5f + 0.5f) * 0.35f
		+ Stain * 0.25f) * Strength01, 0.0f, 1.0f);
	return Tag;
}

} // namespace

// ═════════════════════════════════════════════════════════════════════════════════════════════
// MakeTree
// ═════════════════════════════════════════════════════════════════════════════════════════════

namespace
{

/// @brief One pending branch of the recursive grower (a value, so the work list is a plain vector).
struct FBranchTask
{
	FVec3         Start{};
	FVec3         Direction{};
	float         Length = 1.0f;
	float         Radius = 0.1f;
	std::uint32_t Level  = 0;
	std::uint32_t Id     = 0;
};

/// @brief One leaf-bearing tip of the deepest branch generation.
struct FCanopyTip
{
	FVec3 Position{};
	float Phase = 0.0f;
};

} // namespace

FPCGMeshData FPCGGeomService::MakeTree(const FPCGTreeDesc& Desc) const
{
	const std::uint32_t Seed = Desc.Seed;
	const float Height       = std::clamp(FiniteOr(Desc.Height, 7.0f), 0.5f, 80.0f);
	const float TrunkRadius  = std::clamp(FiniteOr(Desc.TrunkRadius, 0.32f), 0.01f, Height * 0.3f);
	const std::uint32_t Rings = ClampCount(Desc.TrunkRings, 2u, 64u);
	const std::uint32_t Segments = ClampCount(Desc.RadialSegments, 3u, 32u);
	const std::uint32_t Levels = ClampCount(Desc.BranchLevels, 0u, 4u);
	const std::uint32_t PerLevel = ClampCount(Desc.BranchesPerLevel, 0u, 6u);
	const float LengthScale = std::clamp(FiniteOr(Desc.BranchLengthScale, 0.62f), 0.25f, 0.9f);
	const float RadiusScale = std::clamp(FiniteOr(Desc.BranchRadiusScale, 0.56f), 0.2f, 0.9f);
	const float BranchAngle = std::clamp(FiniteOr(Desc.BranchAngleDeg, 42.0f), 5.0f, 85.0f) * KDegToRad;
	const float Gravity     = std::clamp(FiniteOr(Desc.GravityBend, 0.28f), 0.0f, 1.5f);
	const float Twist       = std::clamp(FiniteOr(Desc.TwistStrength, 0.16f), -3.0f, 3.0f);
	const float BarkNoise   = std::clamp(FiniteOr(Desc.BarkRoughness, 0.06f), 0.0f, 0.45f);
	const std::uint32_t ClusterCount = ClampCount(Desc.LeafClusters, 0u, 192u);
	const float ClusterRadius = std::clamp(FiniteOr(Desc.LeafClusterRadius, 0.85f), 0.02f, Height);
	const float Coverage      = std::clamp(FiniteOr(Desc.LeafCoverage, 1.0f), 0.0f, 1.0f);
	const float CrownSpread   = std::clamp(FiniteOr(Desc.CrownSpread, 0.55f), 0.05f, 2.0f);
	const float RootFlare     = std::clamp(FiniteOr(Desc.RootFlare, 0.65f), 0.0f, 2.0f);
	const std::uint32_t RootLobes = ClampCount(Desc.RootLobes, 0u, 12u);

	FNatureBuilder Builder;
	Builder.Reserve(static_cast<std::size_t>(Rings) * Segments * 3u + ClusterCount * 120u,
		static_cast<std::size_t>(Rings) * Segments * 6u + ClusterCount * 240u);

	const FNatureVertexTag BarkTag{};
	const FNatureVertexTag LeafTag{ 0.0f, 1.0f, 0.0f, 0.0f };

	// ── 1) The trunk: a leaning, wobbling, Root-Flare spine that tapers toward the crown ───────
	const float LeanAngle = HashRange(0u, 11u, Seed, 0.0f, KTwoPi);
	const FVec3 LeanDirection{ std::cos(LeanAngle), 0.0f, std::sin(LeanAngle) };

	std::vector<FVec3> TrunkSpine(Rings);
	std::vector<float> TrunkRadii(Rings);
	for (std::uint32_t Ring = 0; Ring < Rings; ++Ring)
	{
		const float T = (Rings > 1u) ? (static_cast<float>(Ring) / static_cast<float>(Rings - 1u)) : 0.0f;
		const float Lean = Height * 0.06f * T * T;
		FVec3 Point = LeanDirection * Lean + FVec3{ 0.0f, Height * T, 0.0f };
		if (T > 0.0f)
		{
			const float Wobble = FractalNoise(FVec3{ T * 2.6f, 0.73f, 0.37f }, Seed ^ 0x9E3779B9u, 2);
			const float Amplitude = Height * 0.035f * T * T;
			Point.X += LeanDirection.X * Amplitude * Wobble;
			Point.Z += LeanDirection.Z * Amplitude * Wobble;
		}
		TrunkSpine[Ring] = Point;
		TrunkRadii[Ring] = TrunkRadius * (1.0f - 0.52f * T * T);
	}

	FTubeStyle TrunkStyle;
	TrunkStyle.RadialSegments = Segments;
	TrunkStyle.TwistRad       = Twist;
	TrunkStyle.BarkNoise      = BarkNoise;
	TrunkStyle.Seed           = Seed;
	TrunkStyle.BaseFlare      = RootFlare;
	TrunkStyle.FlareLobes     = RootLobes;
	TrunkStyle.FlareFalloff   = 0.32f;
	TrunkStyle.bCapStart      = true;
	TrunkStyle.bCapEnd        = true;
	AppendTube(Builder, TrunkSpine, TrunkRadii, TrunkStyle, BarkTag);

	// ── 2) The recursive grower: children fork at the tip of their parent ──────────────────────
	std::vector<FBranchTask> Work;
	std::vector<FCanopyTip>  Tips;
	std::uint32_t NextBranchId = 1u;

	if (Levels > 0u && PerLevel > 0u)
	{
		// The FIRST generation leaves the trunk along its upper half, so the tree reads as a crown
		// sitting on a real trunk instead of as a bundle of sticks from one point.
		for (std::uint32_t Child = 0; Child < PerLevel; ++Child)
		{
			const float Slot = (static_cast<float>(Child) + HashUnit(Child, 3u, Seed) * 0.85f)
				/ static_cast<float>(PerLevel);
			const float Along = 0.44f + 0.54f * Saturate01(Slot);
			const auto  Ring = static_cast<std::uint32_t>(Along * static_cast<float>(Rings - 1u));
			const std::uint32_t NextRing = std::min(Rings - 1u, Ring + 1u);

			const FVec3 Axis = SafeUnit(TrunkSpine[NextRing] - TrunkSpine[Ring], FVec3{ 0.0f, 1.0f, 0.0f });
			const float Phi = KTwoPi * (static_cast<float>(Child) / static_cast<float>(PerLevel))
				+ static_cast<float>(Child) * 2.39996323f + HashRange(Child, 5u, Seed, -0.45f, 0.45f);
			const FVec3 Outward = SafeUnit(Perpendicular(Axis, Phi), FVec3{ 1.0f, 0.0f, 0.0f });
			const FVec3 Direction = SafeUnit(Axis * std::cos(BranchAngle) + Outward * std::sin(BranchAngle),
				Axis);

			FBranchTask Task;
			Task.Start     = TrunkSpine[Ring];
			Task.Direction = Direction;
			Task.Length    = Height * 0.34f * (0.8f + 0.45f * HashUnit(Child, 7u, Seed));
			Task.Radius    = std::max(TrunkRadii[Ring] * 0.48f, TrunkRadius * 0.12f);
			Task.Level     = 1u;
			Task.Id        = NextBranchId++;
			Work.push_back(Task);
		}
	}
	else
	{
		FCanopyTip Tip;
		Tip.Position = TrunkSpine[Rings - 1u];
		Tip.Phase    = HashUnit(0u, 1u, Seed);
		Tips.push_back(Tip);
	}

	while (!Work.empty())
	{
		const FBranchTask Task = Work.back();
		Work.pop_back();

		const std::uint32_t Steps = 5u - std::min<std::uint32_t>(Task.Level, 3u);
		std::vector<FVec3> Spine(Steps + 1u);
		std::vector<float> Radii(Steps + 1u);

		FVec3 Position  = Task.Start;
		FVec3 Direction = Task.Direction;
		for (std::uint32_t Step = 0; Step <= Steps; ++Step)
		{
			const float T = static_cast<float>(Step) / static_cast<float>(Steps);
			Spine[Step] = Position;
			Radii[Step] = std::max(Task.Radius * (1.0f - 0.58f * T), 1.0e-3f);

			if (Step == Steps)
			{
				break;
			}
			// Gravity droop plus a deterministic side wobble: a branch that is perfectly straight reads
			// as a stick, and one that only droops reads as a willow.
			const float Jitter = HashRange(Task.Id, Step, Seed, -0.55f, 0.55f);
			const FVec3 Side = SafeUnit(Direction.Cross(FVec3{ 0.0f, 1.0f, 0.0f }),
				FVec3{ 1.0f, 0.0f, 0.0f });
			Direction = SafeUnit(Direction + FVec3{ 0.0f, -1.0f, 0.0f } * (Gravity * 0.55f
					/ static_cast<float>(Steps)) + Side * (Jitter * 0.12f / static_cast<float>(Steps)),
				Task.Direction);
			Position += Direction * (Task.Length / static_cast<float>(Steps));
		}

		FTubeStyle BranchStyle;
		BranchStyle.RadialSegments = Segments > 4u ? std::max(4u, Segments - Task.Level * 2u) : Segments;
		BranchStyle.TwistRad       = Twist * 0.5f;
		BranchStyle.BarkNoise      = BarkNoise * 1.35f;
		BranchStyle.Seed           = Seed + Task.Id * 977u;
		BranchStyle.bCapStart      = true; // capped INSIDE the parent, so every tube is a closed solid
		BranchStyle.bCapEnd        = true;
		AppendTube(Builder, Spine, Radii, BranchStyle, BarkTag);

		if (Task.Level < Levels && PerLevel > 0u)
		{
			const FVec3 TipPosition = Spine[Steps];
			const FVec3 TipDirection = SafeUnit(Spine[Steps] - Spine[Steps - 1u], Task.Direction);
			for (std::uint32_t ChildIndex = 0; ChildIndex < PerLevel; ++ChildIndex)
			{
				const float Phi = KTwoPi * (static_cast<float>(ChildIndex) / static_cast<float>(PerLevel))
					+ static_cast<float>(ChildIndex) * 2.39996323f
					+ HashRange(Task.Id, ChildIndex, Seed, -0.5f, 0.5f);
				const FVec3 Outward = SafeUnit(Perpendicular(TipDirection, Phi), FVec3{ 1.0f, 0.0f, 0.0f });
				const float ChildAngle = BranchAngle * 0.85f;
				FVec3 ChildDirection = SafeUnit(TipDirection * std::cos(ChildAngle)
					+ Outward * std::sin(ChildAngle), TipDirection);
				if (Desc.bRoundedCrown)
				{
					// Push the tips UP as well as OUT: the crown closes into a dome instead of a bush.
					ChildDirection = SafeUnit(ChildDirection
						+ (Outward - FVec3{ 0.0f, Outward.Y, 0.0f }) * (CrownSpread * 0.35f)
						+ FVec3{ 0.0f, 0.18f, 0.0f }, TipDirection);
				}

				FBranchTask Spawned;
				Spawned.Start     = TipPosition;
				Spawned.Direction = ChildDirection;
				Spawned.Length    = Task.Length * LengthScale
					* (0.82f + 0.36f * HashUnit(Task.Id, ChildIndex, Seed));
				Spawned.Radius    = std::max(Task.Radius * RadiusScale, 1.5e-3f);
				Spawned.Level     = Task.Level + 1u;
				Spawned.Id        = NextBranchId++;
				Work.push_back(Spawned);
			}
		}
		else
		{
			FCanopyTip Tip;
			Tip.Position = Spine[Steps];
			Tip.Phase    = HashUnit(Task.Id, 21u, Seed);
			Tips.push_back(Tip);
		}
	}

	// ── 3) The volumetric canopy: leaf clusters, not cards ────────────────────────────────────
	const std::size_t EmittedClusters = (Tips.empty() || ClusterCount == 0u)
		? 0u
		: static_cast<std::size_t>(static_cast<float>(ClusterCount) * Coverage + 0.5f);
	if (EmittedClusters > 0u)
	{
		const FIndexedSphere Blob = BuildIcosphere(1u);
		for (std::size_t Cluster = 0; Cluster < EmittedClusters; ++Cluster)
		{
			// Spread the clusters EVENLY over the whole tip list instead of taking the first N tips:
			// the tips arrive in grow order, so a prefix would leave half the crown bare.
			const std::size_t TipIndex = (Cluster * Tips.size()) / EmittedClusters;
			const FCanopyTip& Tip = Tips[std::min(TipIndex, Tips.size() - 1u)];
			const float Phase = HashUnit(static_cast<std::uint32_t>(Cluster), 31u, Seed);
			const float Scale = ClusterRadius * (0.62f + 0.55f
				* HashUnit(static_cast<std::uint32_t>(Cluster), 37u, Seed));
			const FVec3 Offset{ HashRange(static_cast<std::uint32_t>(Cluster), 41u, Seed, -0.7f, 0.7f),
				HashRange(static_cast<std::uint32_t>(Cluster), 43u, Seed, -0.35f, 0.55f),
				HashRange(static_cast<std::uint32_t>(Cluster), 47u, Seed, -0.7f, 0.7f) };
			const FVec3 Center = Tip.Position + Offset * (ClusterRadius * 0.75f);
			const FVec3 Stretch{ 1.0f, 0.74f, 1.0f };

			std::vector<FVec3> Points(Blob.Vertices.size());
			std::vector<FVec2> UVs(Blob.Vertices.size());
			for (std::size_t Vertex = 0; Vertex < Blob.Vertices.size(); ++Vertex)
			{
				const FVec3& Direction = Blob.Vertices[Vertex];
				const float Ripple = FractalNoise(Direction * 2.4f + FVec3{ Phase * 17.0f, 0.0f, 0.0f },
					Seed + static_cast<std::uint32_t>(Cluster) * 131u, 2);
				const FVec3 Scaled{ Direction.X * Stretch.X, Direction.Y * Stretch.Y,
					Direction.Z * Stretch.Z };
				Points[Vertex] = Center + Scaled * (Scale * (1.0f + 0.17f * Ripple));
				UVs[Vertex] = FVec2{
					(std::atan2(Direction.Z, Direction.X) / KTwoPi + 0.5f) * (KTwoPi * Scale),
					(Direction.Y * 0.5f + 0.5f) * (2.0f * Scale) };
			}

			FNatureVertexTag ClusterTag = LeafTag;
			ClusterTag.Phase = Phase;
			const std::vector<FVec3> Normals = ComputeSoupNormals(Points, Blob.Indices);
			AppendIndexedSurface(Builder, Points, Normals, UVs, Blob.Indices, ClusterTag);
		}
	}

	// ── 4) The colour channels: sway weight / flutter phase / canopy AO / material split ───────
	const float CrownRadius = std::max(Height * CrownSpread, ClusterRadius * 1.5f);
	const FVec3 CrownCenter{ TrunkSpine[Rings - 1u].X, Height * 0.70f, TrunkSpine[Rings - 1u].Z };
	FPCGMeshData& Mesh = Builder.Mesh;
	for (std::size_t Vertex = 0; Vertex < Mesh.Positions.size() && Vertex < Builder.Tags.size();
		++Vertex)
	{
		const FVec3& Position = Mesh.Positions[Vertex];
		const float Horizontal = std::sqrt(Position.X * Position.X + Position.Z * Position.Z);
		const float Reach = Saturate01(Horizontal / std::max(CrownRadius, 1.0e-3f));

		FNatureVertexTag& Tag = Builder.Tags[Vertex];
		if (Tag.Material > 0.5f)
		{
			// Leaves: sway grows with the horizontal reach, AO darkens deep inside the crown volume.
			Tag.Weight = Saturate01(0.42f + 0.58f * Reach);
			const float Depth = (Position - CrownCenter).Length() / std::max(CrownRadius * 1.25f, 1.0e-3f);
			Tag.Occlusion = 0.30f + 0.70f * SmoothStep(0.12f, 1.0f, Depth);
		}
		else
		{
			// Bark: sway grows up the tree AND away from the axis, AO darkens toward the root flare.
			const float Height01 = Saturate01(Position.Y / std::max(Height, 1.0e-3f));
			Tag.Weight = Saturate01(0.10f + 0.62f * Height01 + 0.28f * Reach);
			Tag.Occlusion = 0.62f + 0.38f * SmoothStep(0.0f, 0.45f, Height01);
		}
	}

	FinalizeNature(Builder);
	return std::move(Builder.Mesh);
}

// ═════════════════════════════════════════════════════════════════════════════════════════════
// MakeRock
// ═════════════════════════════════════════════════════════════════════════════════════════════

FPCGMeshData FPCGGeomService::MakeRock(const FPCGRockDesc& Desc) const
{
	const std::uint32_t Seed  = Desc.Seed;
	const float Radius        = std::clamp(FiniteOr(Desc.Radius, 1.0f), 0.02f, 200.0f);
	const float HeightScale   = std::clamp(FiniteOr(Desc.HeightScale, 1.0f), 0.15f, 4.0f);
	const std::uint32_t Subdivisions = ClampCount(Desc.Subdivisions, 0u, 3u);
	const float Amplitude     = std::clamp(FiniteOr(Desc.NoiseAmplitude, 0.22f), 0.0f, 0.8f);
	const float Frequency     = std::clamp(FiniteOr(Desc.NoiseFrequency, 2.2f), 0.05f, 16.0f);
	const std::int32_t Octaves = std::clamp(Desc.NoiseOctaves, 1, 6);
	const float FacetStrength = std::clamp(FiniteOr(Desc.FacetStrength, 0.45f), 0.0f, 1.0f);
	const std::uint32_t FacetPlanes = ClampCount(Desc.FacetPlanes, 0u, 64u);
	const std::uint32_t TerraceSteps = ClampCount(Desc.TerraceSteps, 0u, 64u);
	const float TerraceStrength = std::clamp(FiniteOr(Desc.TerraceStrength, 0.55f), 0.0f, 1.0f);
	const bool  bFloating      = Desc.bFloatingIsland;
	const float PlateauHeight  = std::clamp(FiniteOr(Desc.PlateauHeight, 0.42f), 0.05f, 1.5f);
	const std::uint32_t Spikes = ClampCount(Desc.HangingSpikes, 0u, 16u);
	const float SpikeDepth     = std::clamp(FiniteOr(Desc.SpikeDepth, 1.35f), 0.1f, 4.0f);

	FNatureBuilder Builder;
	const FIndexedSphere Sphere = BuildIcosphere(Subdivisions);
	Builder.Reserve(Sphere.Vertices.size() + static_cast<std::size_t>(Spikes) * 260u,
		Sphere.Indices.size() * 3u + static_cast<std::size_t>(Spikes) * 240u);

	// ── 1) Multi-octave displacement of the unit directions ────────────────────────────────────
	const FVec3 NoiseOffset{ HashRange(0u, 1u, Seed, -60.0f, 60.0f),
		HashRange(0u, 2u, Seed, -60.0f, 60.0f), HashRange(0u, 3u, Seed, -60.0f, 60.0f) };
	std::vector<FVec3> Points(Sphere.Vertices.size());
	for (std::size_t Vertex = 0; Vertex < Sphere.Vertices.size(); ++Vertex)
	{
		const FVec3& Direction = Sphere.Vertices[Vertex];
		const float Noise = FractalNoise(Direction * Frequency + NoiseOffset, Seed, Octaves);
		const float Scale = Radius * (1.0f + Amplitude * Noise);
		Points[Vertex] = FVec3{ Direction.X * Scale, Direction.Y * Scale * HeightScale,
			Direction.Z * Scale };
	}

	// ── 2) The Voronoi / half-space faceting: the stylised "chiselled rock" silhouette ─────────
	if (FacetStrength > 0.0f && FacetPlanes > 0u)
	{
		std::vector<FVec3> PlaneNormal(FacetPlanes);
		std::vector<float> PlaneDistance(FacetPlanes);
		for (std::uint32_t Plane = 0; Plane < FacetPlanes; ++Plane)
		{
			const float Z   = HashRange(Plane, 1u, Seed ^ 0x51ED270Bu, -1.0f, 1.0f);
			const float Phi = HashRange(Plane, 2u, Seed ^ 0x51ED270Bu, 0.0f, KTwoPi);
			const float Ring = std::sqrt(std::max(0.0f, 1.0f - Z * Z));
			PlaneNormal[Plane] = FVec3{ Ring * std::cos(Phi), Z, Ring * std::sin(Phi) };
			PlaneDistance[Plane] = Radius * HeightScale
				* HashRange(Plane, 3u, Seed ^ 0x51ED270Bu, 0.62f, 1.02f);
		}
		for (FVec3& Point : Points)
		{
			for (std::uint32_t Plane = 0; Plane < FacetPlanes; ++Plane)
			{
				const float Outside = PlaneNormal[Plane].Dot(Point) - PlaneDistance[Plane];
				if (Outside > 0.0f)
				{
					Point -= PlaneNormal[Plane] * (Outside * FacetStrength);
				}
			}
		}
	}

	// ── 3) Sediment terracing: horizontal strata quantized into steps ──────────────────────────
	if (TerraceSteps > 0u && TerraceStrength > 0.0f)
	{
		const float Span = 2.0f * Radius * HeightScale;
		const float Step = Span / static_cast<float>(TerraceSteps);
		if (Step > 1.0e-5f)
		{
			for (FVec3& Point : Points)
			{
				const float Quantized = std::round(Point.Y / Step) * Step;
				Point.Y += (Quantized - Point.Y) * TerraceStrength;
			}
		}
	}

	// ── 4) The floating island: a soft-clamped mesa plus inverted hanging rock spikes ───────────
	if (bFloating)
	{
		// `Plateau * tanh(y / Plateau)` is strictly monotonic, so it flattens the summit into a mesa
		// without ever inverting a triangle (which a hard `min(y, top)` clamp would).
		const float Plateau = Radius * PlateauHeight;
		for (FVec3& Point : Points)
		{
			if (Point.Y > 0.0f)
			{
				Point.Y = Plateau * std::tanh(Point.Y / std::max(Plateau, 1.0e-3f));
			}
		}
	}

	// ── 5) UV0 + smooth normals + emission ────────────────────────────────────────────────────
	std::vector<FVec3> Normals = ComputeSoupNormals(Points, Sphere.Indices);
	std::vector<FVec2> UVs(Points.size());
	for (std::size_t Vertex = 0; Vertex < Points.size(); ++Vertex)
	{
		const FVec3& Direction = Sphere.Vertices[Vertex];
		// Spherical UVs in METRES: one tile wraps the boulder's circumference once.
		UVs[Vertex] = FVec2{ std::atan2(Direction.Z, Direction.X) * Radius,
			Direction.Y * Radius * HeightScale };
	}

	FNatureVertexTag RockTag;
	RockTag.Material  = 0.0f;
	RockTag.Weight    = 0.0f;
	RockTag.Occlusion = 0.0f;
	AppendIndexedSurface(Builder, Points, Normals, UVs, Sphere.Indices, RockTag);

	const std::size_t BodyVertices = Builder.Mesh.Positions.size();

	// ── 6) The hanging spikes (a floating island is a mesa with a torn underside) ──────────────
	if (bFloating && Spikes > 0u)
	{
		for (std::uint32_t Spike = 0; Spike < Spikes; ++Spike)
		{
			const float Angle = KTwoPi * (static_cast<float>(Spike) / static_cast<float>(Spikes))
				+ HashRange(Spike, 61u, Seed, -0.45f, 0.45f);
			const float Ring = Radius * HashRange(Spike, 63u, Seed, 0.10f, 0.55f);
			const FVec3 Base{ std::cos(Angle) * Ring, -Radius * HeightScale * 0.55f,
				std::sin(Angle) * Ring };
			const float TipLength = Radius * SpikeDepth * HashRange(Spike, 67u, Seed, 0.45f, 1.0f);
			const float BaseRadius = Radius * HashRange(Spike, 71u, Seed, 0.14f, 0.30f);

			const std::uint32_t SpikeSegments = 7u;
			FVec3 AxisU{};
			FVec3 AxisV{};
			BuildBasis(FVec3{ 0.0f, -1.0f, 0.0f }, AxisU, AxisV);

			// A closed cone: a base ring, an apex and a base disk -- a flat-shaded soup that
			// `AppendClosedSoup` orients by volume, so it is outward regardless of the frame.
			std::vector<FVec3> ConePoints;
			std::vector<std::uint32_t> ConeTriangles;
			ConePoints.reserve(SpikeSegments + 1u);
			const FVec3 Tip = Base + FVec3{ 0.0f, -TipLength, 0.0f };
			for (std::uint32_t Segment = 0; Segment < SpikeSegments; ++Segment)
			{
				const float SegmentAngle = KTwoPi * (static_cast<float>(Segment)
					/ static_cast<float>(SpikeSegments));
				const float Wobble = 1.0f + 0.18f
					* ValueNoise(FVec3{ std::cos(SegmentAngle), std::sin(SegmentAngle),
						static_cast<float>(Spike) } * 1.7f, Seed);
				ConePoints.push_back(Base + (AxisU * std::cos(SegmentAngle)
					+ AxisV * std::sin(SegmentAngle)) * (BaseRadius * Wobble));
			}
			const auto ApexIndex = static_cast<std::uint32_t>(ConePoints.size());
			ConePoints.push_back(Tip);
			const auto BaseCenterIndex = static_cast<std::uint32_t>(ConePoints.size());
			ConePoints.push_back(Base);

			for (std::uint32_t Segment = 0; Segment < SpikeSegments; ++Segment)
			{
				const std::uint32_t Next = (Segment + 1u) % SpikeSegments;
				ConeTriangles.push_back(Segment);
				ConeTriangles.push_back(Next);
				ConeTriangles.push_back(ApexIndex);
			}
			for (std::uint32_t Segment = 0; Segment < SpikeSegments; ++Segment)
			{
				const std::uint32_t Next = (Segment + 1u) % SpikeSegments;
				ConeTriangles.push_back(BaseCenterIndex);
				ConeTriangles.push_back(Next);
				ConeTriangles.push_back(Segment);
			}
			AppendClosedSoup(Builder, ConePoints, ConeTriangles, RockTag);
		}
	}

	// ── 7) The colour channels: moss coverage on the up-facing skin, crack AO in the creases ───
	FPCGMeshData& Mesh = Builder.Mesh;
	for (std::size_t Vertex = 0; Vertex < Mesh.Positions.size() && Vertex < Builder.Tags.size();
		++Vertex)
	{
		const FVec3& Position = Mesh.Positions[Vertex];
		const FVec3& Normal   = Mesh.Normals[Vertex];
		const float Up        = Saturate01(Normal.Y);
		const float Crease    = WorleyCrease(Position, 2.6f / std::max(Radius, 0.05f), Seed ^ 0xA5A5u);
		const float Moss     = bFloating ? SmoothStep(0.12f, 0.72f, Up) : SmoothStep(0.34f, 0.92f, Up);

		FNatureVertexTag& Tag = Builder.Tags[Vertex];
		Tag.Material  = 0.0f;
		Tag.Phase     = 0.0f;
		Tag.Weight    = Saturate01(Moss * (Vertex < BodyVertices ? 1.0f : 0.25f));
		Tag.Occlusion = 0.30f + 0.70f * Crease;
	}

	FinalizeNature(Builder);
	return std::move(Builder.Mesh);
}

// ═════════════════════════════════════════════════════════════════════════════════════════════
// MakeFantasyArch
// ═════════════════════════════════════════════════════════════════════════════════════════════

namespace
{

/// @brief One sample of an arch intrados: the point on the curve and its outward radial direction.
struct FArchSample
{
	FVec3 Point{};
	FVec3 Outward{};
};

/// @brief Samples the intrados at `S` in `[0, 1]` (0 = right springing, 1 = left springing).
///
/// The semicircular arch is the single half circle; the pointed Gothic arch is the equilateral pair of
/// arcs struck from the two springing points (centres on the springing line, radius == `Span`).
[[nodiscard]] FArchSample SampleArch(EPCGArchType Type, float Span, float SpringHeight, float S) noexcept
{
	const float Clamped = Saturate01(S);
	if (Type == EPCGArchType::PointedGothic)
	{
		const float HalfSpan = Span * 0.5f;
		const float ArcRadius = Span;
		float CenterX = 0.0f;
		float Theta   = 0.0f;
		if (Clamped <= 0.5f)
		{
			CenterX = HalfSpan;
			Theta   = KPi - (KPi / 3.0f) * (Clamped / 0.5f);
		}
		else
		{
			CenterX = -HalfSpan;
			Theta   = (KPi / 3.0f) * (1.0f - (Clamped - 0.5f) / 0.5f);
		}
		const FVec3 Outward{ std::cos(Theta), std::sin(Theta), 0.0f };
		FArchSample Sample;
		Sample.Point   = FVec3{ CenterX, SpringHeight, 0.0f } + Outward * ArcRadius;
		Sample.Outward = Outward;
		return Sample;
	}

	const float ArcRadius = Span * 0.5f;
	const float Theta = KPi * Clamped;
	const FVec3 Outward{ std::cos(Theta), std::sin(Theta), 0.0f };
	FArchSample Sample;
	Sample.Point   = FVec3{ 0.0f, SpringHeight, 0.0f } + Outward * ArcRadius;
	Sample.Outward = Outward;
	return Sample;
}

} // namespace

FPCGMeshData FPCGGeomService::MakeFantasyArch(const FPCGArchDesc& Desc) const
{
	const std::uint32_t Seed = Desc.Seed;
	const float Span         = std::clamp(FiniteOr(Desc.Span, 3.0f), 0.2f, 60.0f);
	const float SpringHeight = std::clamp(FiniteOr(Desc.SpringHeight, 2.4f), 0.15f, 80.0f);
	const float Depth        = std::clamp(FiniteOr(Desc.Depth, 0.7f), 0.05f, 20.0f);
	const float RingThickness = std::clamp(FiniteOr(Desc.RingThickness, 0.55f), 0.05f, Span);
	const std::uint32_t RawVoussoirs = ClampCount(Desc.VoussoirCount, 3u, 48u);
	const std::uint32_t Voussoirs = (RawVoussoirs % 2u == 0u) ? (RawVoussoirs + 1u) : RawVoussoirs;
	const float KeystoneScale = std::clamp(FiniteOr(Desc.KeystoneScale, 1.25f), 0.6f, 3.0f);
	const float PierWidth     = std::clamp(FiniteOr(Desc.PierWidth, 0.78f), 0.08f, Span * 2.0f);
	const float PlinthHeight  = std::clamp(FiniteOr(Desc.PlinthHeight, 0.45f), 0.0f, SpringHeight);
	const float CapitalHeight = std::clamp(FiniteOr(Desc.CapitalHeight, 0.32f), 0.0f, SpringHeight);
	const float Bevel         = std::clamp(FiniteOr(Desc.BevelSize, 0.03f), 0.0f, 0.25f);
	const float Weathering    = std::clamp(FiniteOr(Desc.Weathering, 1.0f), 0.0f, 4.0f);

	FNatureBuilder Builder;
	Builder.Reserve(4096u, 8192u);

	const FNatureVertexTag Tag{};
	const float HalfSpan = Span * 0.5f;

	// ── 1) The two piers (plinth + shaft + capital), each a weathered block stack ─────────────
	for (int Side = 0; Side < 2; ++Side)
	{
		const float Sign = (Side == 0) ? 1.0f : -1.0f;
		const float InnerX = Sign * HalfSpan;
		const float CenterX = InnerX + Sign * (PierWidth * 0.5f);

		// The shaft: from the plinth to the springing line.
		AppendChamferedBlock(Builder, FVec3{ CenterX, (PlinthHeight + SpringHeight) * 0.5f, 0.0f },
			FVec3{ 1.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 1.0f }, FVec3{ 0.0f, 1.0f, 0.0f },
			PierWidth * 0.5f, Depth * 0.5f, std::max((SpringHeight - PlinthHeight) * 0.5f, 0.02f),
			Bevel, Tag);

		if (PlinthHeight > 0.01f)
		{
			AppendChamferedBlock(Builder, FVec3{ CenterX, PlinthHeight * 0.5f, 0.0f },
				FVec3{ 1.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 1.0f }, FVec3{ 0.0f, 1.0f, 0.0f },
				PierWidth * 0.66f, Depth * 0.62f, PlinthHeight * 0.5f, Bevel, Tag);
		}
		if (CapitalHeight > 0.01f)
		{
			AppendChamferedBlock(Builder,
				FVec3{ CenterX, SpringHeight - CapitalHeight * 0.5f, 0.0f },
				FVec3{ 1.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 1.0f }, FVec3{ 0.0f, 1.0f, 0.0f },
				PierWidth * 0.60f, Depth * 0.58f, CapitalHeight * 0.5f, Bevel, Tag);
		}
	}

	// ── 2) The voussoirs: wedge stones swept along the intrados, with a proud key at the crown ─
	//
	// Each stone is a WEDGE, not a box: its inner face follows the intrados and its outer face the
	// extrados, so the ring really is a ring of cut stones. The `BevelSize` chamfer is applied to the
	// intrados / extrados edges of the two exposed faces (the ones a viewer sees), by stacking three
	// closed slabs whose radial extent is INSET at the two Z ends -- exactly the weathered look a ruin
	// portal needs, and it keeps every slab a closed, positive-volume solid.
	const std::uint32_t KeyIndex = Voussoirs / 2u;
	const float Chamfer = std::clamp(Bevel, 0.0f, 0.30f * std::min(RingThickness, Depth));
	for (std::uint32_t Stone = 0; Stone < Voussoirs; ++Stone)
	{
		const float S0 = static_cast<float>(Stone) / static_cast<float>(Voussoirs);
		const float S1 = static_cast<float>(Stone + 1u) / static_cast<float>(Voussoirs);
		const FArchSample Low  = SampleArch(Desc.ArchType, Span, SpringHeight, S0);
		const FArchSample High = SampleArch(Desc.ArchType, Span, SpringHeight, S1);

		// The keystone is the stone at the crown: it is radially deeper and stands proud of the ring,
		// which is what makes a ruin portal read as "an arch" instead of "a curved wall".
		const bool bKeystone = (Stone == KeyIndex);
		const float Thickness = RingThickness * (bKeystone ? KeystoneScale : 1.0f);
		const float HalfDepth = Depth * 0.5f * (bKeystone ? 1.08f : 1.0f);
		const float ZStops[4] = { -HalfDepth, -HalfDepth + Chamfer, HalfDepth - Chamfer, HalfDepth };

		const auto EmitSlab = [&](float ZLow, float ZHigh, float InsetLow, float InsetHigh)
		{
			const auto Cross = [&](const FArchSample& Sample, float Inset, float Z) -> std::pair<FVec3, FVec3>
			{
				const FVec3 Inner = Sample.Point + Sample.Outward * Inset + FVec3{ 0.0f, 0.0f, Z };
				const FVec3 Outer = Sample.Point + Sample.Outward * (Thickness - Inset)
					+ FVec3{ 0.0f, 0.0f, Z };
				return { Inner, Outer };
			};
			const std::pair<FVec3, FVec3> LowInner  = Cross(Low, InsetLow, ZLow);
			const std::pair<FVec3, FVec3> HighInner = Cross(High, InsetLow, ZLow);
			const std::pair<FVec3, FVec3> LowOuter  = Cross(Low, InsetHigh, ZHigh);
			const std::pair<FVec3, FVec3> HighOuter = Cross(High, InsetHigh, ZHigh);

			std::array<FVec3, 8> Corner{};
			Corner[0] = LowInner.first;
			Corner[1] = LowInner.second;
			Corner[2] = HighInner.second;
			Corner[3] = HighInner.first;
			Corner[4] = LowOuter.first;
			Corner[5] = LowOuter.second;
			Corner[6] = HighOuter.second;
			Corner[7] = HighOuter.first;
			AppendHexahedron(Builder, Corner, Tag);
		};

		if (Chamfer > 1.0e-5f)
		{
			EmitSlab(ZStops[0], ZStops[1], Chamfer, 0.0f);
			EmitSlab(ZStops[1], ZStops[2], 0.0f, 0.0f);
			EmitSlab(ZStops[2], ZStops[3], 0.0f, Chamfer);
		}
		else
		{
			EmitSlab(-HalfDepth, HalfDepth, 0.0f, 0.0f);
		}
	}

	// ── 3) The weather-beaten vertex colour ───────────────────────────────────────────────────
	FPCGMeshData& Mesh = Builder.Mesh;
	for (std::size_t Vertex = 0; Vertex < Mesh.Positions.size() && Vertex < Builder.Tags.size();
		++Vertex)
	{
		Builder.Tags[Vertex] = WeatheringTag(Mesh.Positions[Vertex], Seed, Weathering);
	}

	FinalizeNature(Builder);
	return std::move(Builder.Mesh);
}

// ═════════════════════════════════════════════════════════════════════════════════════════════
// MakeFantasyTower
// ═════════════════════════════════════════════════════════════════════════════════════════════

FPCGMeshData FPCGGeomService::MakeFantasyTower(const FPCGTowerDesc& Desc) const
{
	const std::uint32_t Seed = Desc.Seed;
	const float BaseRadius   = std::clamp(FiniteOr(Desc.BaseRadius, 2.2f), 0.4f, 60.0f);
	const float BodyHeight   = std::clamp(FiniteOr(Desc.BodyHeight, 9.0f), 1.0f, 200.0f);
	const std::uint32_t Segments = ClampCount(Desc.RadialSegments, 6u, 48u);
	const float Wall         = std::clamp(FiniteOr(Desc.WallThickness, 0.45f),
		std::min(0.06f, BaseRadius * 0.2f), BaseRadius * 0.3f);
	const std::uint32_t WindowRows = ClampCount(Desc.WindowRows, 0u, 8u);
	const std::uint32_t WindowsPerRow = ClampCount(Desc.WindowsPerRow, 0u, std::max(1u, Segments / 3u));
	const float RecessDepth  = std::clamp(FiniteOr(Desc.WindowRecessDepth, 0.28f), 0.0f, Wall * 0.9f);
	const float WindowWidth  = std::clamp(FiniteOr(Desc.WindowWidthFraction, 0.42f), 0.12f, 0.9f);
	const float WindowHeight = std::clamp(FiniteOr(Desc.WindowHeightFraction, 0.55f), 0.12f, 0.9f);
	const float Overhang     = std::clamp(FiniteOr(Desc.CorbelOverhang, 0.38f), 0.0f, BaseRadius * 0.8f);
	const float UpperHeight  = std::clamp(FiniteOr(Desc.UpperHeight, 2.2f), 0.2f, 40.0f);
	const float RoofHeight   = std::clamp(FiniteOr(Desc.RoofHeight, 4.2f), 0.3f, 80.0f);
	const std::uint32_t RoofLobes = ClampCount(Desc.RoofTileLobes, 0u, 48u);
	const float RoofLobeDepth = std::clamp(FiniteOr(Desc.RoofTileDepth, 0.07f), 0.0f, 0.4f);
	const std::uint32_t Buttresses = ClampCount(Desc.ButtressCount, 0u, 16u);
	const float ButtressDepth = std::clamp(FiniteOr(Desc.ButtressDepth, 0.22f), 0.0f, BaseRadius * 0.5f);
	const float Bevel        = std::clamp(FiniteOr(Desc.BevelSize, 0.03f), 0.0f, 0.3f);
	const float Weathering   = std::clamp(FiniteOr(Desc.Weathering, 1.0f), 0.0f, 4.0f);

	FNatureBuilder Builder;
	Builder.Reserve(16384u, 32768u);

	const FNatureVertexTag Tag{};

	const float BaseHeight = std::max(0.6f, BodyHeight * 0.10f);
	const float BaseTop    = BaseHeight;
	const float ShaftTop   = BaseTop + BodyHeight;
	const float ShaftTopRadius = BaseRadius * 0.92f;

	/// @brief The shaft's OUTER radius at a world height (a gentle upward taper).
	const auto ShaftRadiusAt = [&](float Y) -> float
	{
		const float T = Saturate01((Y - BaseTop) / std::max(BodyHeight, 1.0e-3f));
		return BaseRadius + (ShaftTopRadius - BaseRadius) * T;
	};

	// ── 1) The stepped stone base (with a real chamfered top rim) ─────────────────────────────
	{
		const float Outer = BaseRadius * 1.18f;
		const float RimInset = std::clamp(Bevel, 0.0f, BaseHeight * 0.30f);
		const std::array<FVec2, 7> Profile = { { { 0.0f, 0.0f }, { Outer, 0.0f },
			{ Outer, BaseHeight * 0.55f }, { BaseRadius * 1.06f, BaseHeight * 0.55f },
			{ BaseRadius * 1.06f, BaseHeight - RimInset },
			{ BaseRadius * 1.06f - RimInset, BaseHeight }, { 0.0f, BaseHeight } } };
		AppendRevolve(Builder, Profile, Segments, 0u, 0.0f, Tag);
	}

	// ── 2) The hollow shaft with REAL recessed window niches ─────────────────────────────────
	{
		// The wall is a thick polygonal shell: an outer skin, an inner skin and the two annular caps.
		// A window removes the outer skin over its cells, stitches FOUR reveal faces around the hole and
		// closes the pocket with a back plate -- so the niche is geometric (real depth, real jamb
		// shadows) instead of a normal-map trick, while the shell stays watertight.
		const std::uint32_t Rows = (WindowRows > 0u) ? (WindowRows * 3u + 2u) : 4u;
		const float RowHeight = BodyHeight / static_cast<float>(Rows);
		const float NicheDepth = std::clamp(RecessDepth, 0.02f, std::max(Wall - 0.01f, 0.02f));

		const auto OuterRadiusAt = ShaftRadiusAt;
		const auto AngleAt = [&](std::uint32_t Column) -> float
		{
			return KTwoPi * (static_cast<float>(Column % Segments) / static_cast<float>(Segments));
		};
		const auto SurfacePoint = [&](std::uint32_t Row, std::uint32_t Column, float Inset) -> FVec3
		{
			const float Y = BaseTop + RowHeight * static_cast<float>(Row);
			const float Radius = std::max(OuterRadiusAt(Y) - Inset, 0.02f);
			const float Angle = AngleAt(Column);
			return FVec3{ std::cos(Angle) * Radius, Y, std::sin(Angle) * Radius };
		};
		const auto OuterPoint = [&](std::uint32_t Row, std::uint32_t Column) -> FVec3
		{
			return SurfacePoint(Row, Column, 0.0f);
		};
		const auto InnerPoint = [&](std::uint32_t Row, std::uint32_t Column) -> FVec3
		{
			return SurfacePoint(Row, Column, Wall);
		};
		const auto DepthPoint = [&](std::uint32_t Row, std::uint32_t Column) -> FVec3
		{
			return SurfacePoint(Row, Column, NicheDepth);
		};

		// Hole layout: every window snaps to the cell grid, so the reveal stitching stays exact.
		std::vector<std::uint8_t> IsHole(static_cast<std::size_t>(Rows) * Segments, 0u);

		/// @brief One cell-aligned window opening (the reveal loop walks it edge by edge).
		struct FWindowOpening
		{
			std::uint32_t RowLow     = 0;
			std::uint32_t RowHigh    = 0;
			std::uint32_t ColumnLow  = 0;
			std::uint32_t ColumnHigh = 0;
		};
		std::vector<FWindowOpening> Openings;

		if (WindowRows > 0u && WindowsPerRow > 0u && Rows >= 5u)
		{
			const std::uint32_t SlotColumns = Segments / WindowsPerRow;
			const std::uint32_t HoleColumns = ClampCount(
				static_cast<std::uint32_t>(std::lround(WindowWidth * static_cast<float>(SlotColumns))),
				1u, std::max(1u, SlotColumns - 1u));
			const std::uint32_t HoleRows = ClampCount(
				static_cast<std::uint32_t>(std::lround(WindowHeight * 3.0f)), 1u, 2u);

			for (std::uint32_t Course = 0; Course < WindowRows; ++Course)
			{
				const std::uint32_t RowLow = 3u * Course + 1u;
				if (RowLow + HoleRows >= Rows)
				{
					break;
				}
				for (std::uint32_t Slot = 0; Slot < WindowsPerRow; ++Slot)
				{
					const std::uint32_t SlotCenter = Slot * SlotColumns + SlotColumns / 2u;
					const std::uint32_t ColumnLow = SlotCenter - HoleColumns / 2u;

					FWindowOpening Opening;
					Opening.RowLow     = RowLow;
					Opening.RowHigh    = RowLow + HoleRows;
					Opening.ColumnLow  = ColumnLow;
					Opening.ColumnHigh = ColumnLow + HoleColumns;
					Openings.push_back(Opening);

					for (std::uint32_t Row = Opening.RowLow; Row < Opening.RowHigh; ++Row)
					{
						for (std::uint32_t Column = Opening.ColumnLow; Column < Opening.ColumnHigh;
							++Column)
						{
							IsHole[static_cast<std::size_t>(Row) * Segments + (Column % Segments)] = 1u;
						}
					}
				}
			}
		}

		const auto IsHoleAt = [&](std::uint32_t Row, std::uint32_t Column) -> bool
		{
			if (Row >= Rows)
			{
				return false; // also catches the `Row - 1` wrap at the floor: out of range is NOT a hole
			}
			return IsHole[static_cast<std::size_t>(Row) * Segments + (Column % Segments)] != 0u;
		};

		for (std::uint32_t Row = 0; Row < Rows; ++Row)
		{
			for (std::uint32_t Column = 0; Column < Segments; ++Column)
			{
				if (!IsHoleAt(Row, Column))
				{
					// Outer skin, wound outward (+radial).
					AppendFlatQuad(Builder, OuterPoint(Row, Column), OuterPoint(Row + 1u, Column),
						OuterPoint(Row + 1u, Column + 1u), OuterPoint(Row, Column + 1u), Tag);
				}
				// Inner skin, wound inward (-radial): the wall has a real thickness everywhere.
				AppendFlatQuad(Builder, InnerPoint(Row, Column), InnerPoint(Row, Column + 1u),
					InnerPoint(Row + 1u, Column + 1u), InnerPoint(Row + 1u, Column), Tag);
			}
		}

		// The reveal faces and the back plate: one reveal per hole BOUNDARY edge, never per cell.
		for (const FWindowOpening& Opening : Openings)
		{
			for (std::uint32_t Row = Opening.RowLow; Row < Opening.RowHigh; ++Row)
			{
				for (std::uint32_t Column = Opening.ColumnLow; Column < Opening.ColumnHigh; ++Column)
				{
					if (!IsHoleAt(Row - 1u, Column))
					{
						// Sill: material below, the opening above -> the normal points +Y.
						AppendFlatQuad(Builder, OuterPoint(Row, Column), DepthPoint(Row, Column),
							DepthPoint(Row, Column + 1u), OuterPoint(Row, Column + 1u), Tag);
					}
					if (!IsHoleAt(Row + 1u, Column))
					{
						// Head: material above -> the normal points -Y.
						AppendFlatQuad(Builder, OuterPoint(Row + 1u, Column),
							OuterPoint(Row + 1u, Column + 1u), DepthPoint(Row + 1u, Column + 1u),
							DepthPoint(Row + 1u, Column), Tag);
					}
					if (!IsHoleAt(Row, Column - 1u))
					{
						// Left jamb: the normal points toward increasing angle (+tangential).
						AppendFlatQuad(Builder, OuterPoint(Row, Column), OuterPoint(Row + 1u, Column),
							DepthPoint(Row + 1u, Column), DepthPoint(Row, Column), Tag);
					}
					if (!IsHoleAt(Row, Column + 1u))
					{
						// Right jamb: the normal points toward decreasing angle.
						AppendFlatQuad(Builder, OuterPoint(Row, Column + 1u),
							DepthPoint(Row, Column + 1u), DepthPoint(Row + 1u, Column + 1u),
							OuterPoint(Row + 1u, Column + 1u), Tag);
					}
					// The back plate closes the pocket at `NicheDepth`, facing the viewer (+radial).
					AppendFlatQuad(Builder, DepthPoint(Row, Column), DepthPoint(Row + 1u, Column),
						DepthPoint(Row + 1u, Column + 1u), DepthPoint(Row, Column + 1u), Tag);
				}
			}
		}

		// The two annular caps that close the shell: the floor ring and the ceiling ring.
		for (std::uint32_t Column = 0; Column < Segments; ++Column)
		{
			AppendFlatQuad(Builder, OuterPoint(0u, Column), OuterPoint(0u, Column + 1u),
				InnerPoint(0u, Column + 1u), InnerPoint(0u, Column), Tag);
			AppendFlatQuad(Builder, OuterPoint(Rows, Column), InnerPoint(Rows, Column),
				InnerPoint(Rows, Column + 1u), OuterPoint(Rows, Column + 1u), Tag);
		}

		// The moulded ARCH HEAD over every opening: a semicircular band of small wedge blocks standing
		// slightly proud of the wall, which is what turns the rectangular reveal into an arched window.
		for (const FWindowOpening& Opening : Openings)
		{
			const float AngleCenter = AngleAt((Opening.ColumnLow + Opening.ColumnHigh) / 2u);
			const float HalfAngle = 0.5f * static_cast<float>(Opening.ColumnHigh - Opening.ColumnLow)
				* (KTwoPi / static_cast<float>(Segments));
			const float YTop = BaseTop + RowHeight * static_cast<float>(Opening.RowHigh);
			const float Radius = OuterRadiusAt(YTop);
			const FVec3 Center{ std::cos(AngleCenter) * Radius, YTop, std::sin(AngleCenter) * Radius };
			const FVec3 Radial{ std::cos(AngleCenter), 0.0f, std::sin(AngleCenter) };
			const FVec3 Tangential{ -std::sin(AngleCenter), 0.0f, std::cos(AngleCenter) };
			const FVec3 Up{ 0.0f, 1.0f, 0.0f };
			const float HalfWidth = std::max(Radius * std::tan(std::min(HalfAngle, 0.7f)), 0.05f);
			const float Band = std::max(Wall * 0.42f, 0.06f);
			const std::uint32_t Blocks = 5u;

			for (std::uint32_t Block = 0; Block < Blocks; ++Block)
			{
				const float Phi0 = KPi * (static_cast<float>(Block) / static_cast<float>(Blocks));
				const float Phi1 = KPi * (static_cast<float>(Block + 1u) / static_cast<float>(Blocks));
				const auto ArcPoint = [&](float Phi) -> FVec3
				{
					return Center + Up * (std::sin(Phi) * HalfWidth)
						+ Tangential * (std::cos(Phi) * HalfWidth);
				};
				const FVec3 Arc0 = ArcPoint(Phi0);
				const FVec3 Arc1 = ArcPoint(Phi1);

				std::array<FVec3, 8> Corner{};
				Corner[0] = Arc0 - Up * (Band * 0.5f);
				Corner[1] = Arc0 + Radial * Band - Up * (Band * 0.5f);
				Corner[2] = Arc1 + Radial * Band - Up * (Band * 0.5f);
				Corner[3] = Arc1 - Up * (Band * 0.5f);
				Corner[4] = Arc0 + Up * (Band * 0.5f);
				Corner[5] = Arc0 + Radial * Band + Up * (Band * 0.5f);
				Corner[6] = Arc1 + Radial * Band + Up * (Band * 0.5f);
				Corner[7] = Arc1 + Up * (Band * 0.5f);
				AppendHexahedron(Builder, Corner, Tag);
			}
		}
	}

	// ── 3) The corbelled overhang + the timber upper storey ───────────────────────────────────
	const float CorbelBase = ShaftTop;
	const float CorbelTop  = CorbelBase + std::max(0.35f, BodyHeight * 0.05f);
	const float CorbelRadius = ShaftTopRadius + Overhang;
	{
		const std::array<FVec2, 5> Profile = { { { 0.0f, CorbelBase }, { ShaftTopRadius * 0.98f, CorbelBase },
			{ CorbelRadius, CorbelTop }, { CorbelRadius, CorbelTop + 0.12f }, { 0.0f, CorbelTop + 0.12f } } };
		AppendRevolve(Builder, Profile, Segments, 0u, 0.0f, Tag);
	}

	const float UpperBase = CorbelTop + 0.12f;
	const float UpperTop  = UpperBase + UpperHeight;
	const float UpperRadius = CorbelRadius * 0.94f;
	{
		const std::array<FVec2, 4> Profile = { { { 0.0f, UpperBase }, { UpperRadius, UpperBase },
			{ UpperRadius * 0.97f, UpperTop }, { 0.0f, UpperTop } } };
		AppendRevolve(Builder, Profile, Segments, 0u, 0.0f, Tag);
	}

	// ── 4) The curved lathe roof with scalloped tiles ─────────────────────────────────────────
	{
		const float EaveRadius = UpperRadius * 1.16f;
		const std::uint32_t Stops = 7u;
		std::vector<FVec2> Profile;
		Profile.reserve(Stops + 2u);
		Profile.push_back(FVec2{ 0.0f, UpperTop });
		Profile.push_back(FVec2{ EaveRadius, UpperTop });
		for (std::uint32_t Stop = 0; Stop <= Stops; ++Stop)
		{
			// A CONCAVE spire: the radius falls away faster than the height, which is what gives a
			// fantasy tower its bell-cast silhouette instead of a plain cone.
			const float T = static_cast<float>(Stop) / static_cast<float>(Stops);
			const float Radius = EaveRadius * std::pow(std::max(0.0f, 1.0f - T), 0.72f);
			Profile.push_back(FVec2{ Radius, UpperTop + RoofHeight * T });
		}
		const std::uint32_t RoofSegments = std::max(Segments, RoofLobes * 4u);
		AppendRevolve(Builder, Profile, RoofSegments, RoofLobes, RoofLobeDepth, Tag);
	}

	// ── 5) The buttresses: tapered fins standing proud of the shaft ───────────────────────────
	if (Buttresses > 0u && ButtressDepth > 0.0f)
	{
		const float Tall = BodyHeight * 0.78f;
		for (std::uint32_t Index = 0; Index < Buttresses; ++Index)
		{
			const float Angle = KTwoPi * (static_cast<float>(Index) / static_cast<float>(Buttresses))
				+ KTwoPi / (2.0f * static_cast<float>(Buttresses));
			const FVec3 Radial{ std::cos(Angle), 0.0f, std::sin(Angle) };
			const FVec3 Tangential{ -std::sin(Angle), 0.0f, std::cos(Angle) };
			const float Y0 = BaseTop;
			const float Y1 = BaseTop + Tall;
			// The fin HUGS the shaft (2 cm into the wall) instead of being buried in it, so it stays a
			// surface detail and never intrudes into the window reveals behind it.
			const float InnerLow  = ShaftRadiusAt(Y0) - 0.02f;
			const float InnerHigh = ShaftRadiusAt(Y1) - 0.02f;
			const float OuterLow  = ShaftRadiusAt(Y0) + ButtressDepth;
			const float OuterHigh = ShaftRadiusAt(Y1) + ButtressDepth * 0.30f;
			const float WidthLow  = KTwoPi * BaseRadius / static_cast<float>(Segments) * 0.95f;
			const float WidthHigh = WidthLow * 0.45f;

			std::array<FVec3, 8> Corner{};
			const auto At = [&](float Radius, float Y, float HalfWidth) -> FVec3
			{
				return Radial * Radius + FVec3{ 0.0f, Y, 0.0f } + Tangential * HalfWidth;
			};
			Corner[0] = At(InnerLow, Y0, -WidthLow);
			Corner[1] = At(OuterLow, Y0, -WidthLow);
			Corner[2] = At(OuterLow, Y0, WidthLow);
			Corner[3] = At(InnerLow, Y0, WidthLow);
			Corner[4] = At(InnerHigh, Y1, -WidthHigh);
			Corner[5] = At(OuterHigh, Y1, -WidthHigh);
			Corner[6] = At(OuterHigh, Y1, WidthHigh);
			Corner[7] = At(InnerHigh, Y1, WidthHigh);
			AppendHexahedron(Builder, Corner, Tag);
		}
	}

	// ── 6) The weathered vertex colour ───────────────────────────────────────────────────────
	FPCGMeshData& Mesh = Builder.Mesh;
	for (std::size_t Vertex = 0; Vertex < Mesh.Positions.size() && Vertex < Builder.Tags.size();
		++Vertex)
	{
		Builder.Tags[Vertex] = WeatheringTag(Mesh.Positions[Vertex], Seed, Weathering);
	}

	FinalizeNature(Builder);
	return std::move(Builder.Mesh);
}

} // namespace Maho::PCGGeom
