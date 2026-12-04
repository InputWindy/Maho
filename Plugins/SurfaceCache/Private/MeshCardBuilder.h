/// @file
/// @brief The pure-CPU mesh-card projector and static G-Buffer rasterizer (no RHI, no device).
/// @note PRIVATE: `<SurfaceCache/ISurfaceCache.h>` exposes the value types and the
///       `ISurfaceCacheService::BuildMeshCards` / `CaptureCardGBuffer` entry points; this header is the
///       implementation the anonymous module calls. Nothing here crosses a DLL boundary.
#pragma once

#include <SurfaceCache/ISurfaceCache.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::SurfaceCacheDetail
{

/// @brief The buddy atlas leaf ladder a card resolution is chosen from (`16/32/64/128`).
inline constexpr std::uint32_t KCardResolutionLadder[] = { 16u, 32u, 64u, 128u };

/// @brief Smallest half extent a card may carry (keeps a degenerate axis from dividing by zero).
inline constexpr float KCardMinHalfExtent = 1.0e-3f;

/// @brief A card's thickness floor, as a fraction of its larger in-plane extent.
///
/// A perfectly flat card (a single quad, a plane) has zero thickness along its normal. Storing a tiny
/// but NON-ZERO extent keeps `localDepth` well defined: the quad then rasterizes at exactly `0.5` and a
/// query that lands on it also projects to exactly `0.5`, so the depth gate accepts it instead of
/// dividing by zero.
inline constexpr float KCardThicknessFraction = 1.0e-3f;

/// @brief Rounds `Value` UP to the next power of two (`1` -> `1`).
[[nodiscard]] inline std::uint32_t NextPowerOfTwo(std::uint32_t Value) noexcept
{
	std::uint32_t Result = 1u;
	while (Result < Value && Result < (1u << 30))
	{
		Result <<= 1u;
	}
	return Result;
}

/// @brief Clamps a requested resolution ceiling onto the supported buddy ladder.
[[nodiscard]] inline std::uint32_t ClampResolutionCeiling(std::uint32_t Requested) noexcept
{
	std::uint32_t Ceiling = KSurfaceCardMaxResolution;
	while (Ceiling > KSurfaceCardMinResolution && Ceiling > Requested)
	{
		Ceiling >>= 1u;
	}
	return (Ceiling < KSurfaceCardMinResolution) ? KSurfaceCardMinResolution : Ceiling;
}

/// @brief Picks a card edge from its projected area: `sqrt(area) * 64 texels/m`, a power of two.
///
/// This is the whole "resolution by projected area" rule, and it is a pure function of the area so two
/// builds of the same mesh can never disagree. A `2 m x 2 m` face asks for `128`, a `1 m x 1 m` one for
/// `64`, a `0.5 m x 0.5 m` one for `32`, and anything smaller lands on the `16` floor.
[[nodiscard]] inline std::uint32_t SelectCardResolution(float ProjectedArea,
	std::uint32_t MaxResolution) noexcept
{
	const std::uint32_t Ceiling = ClampResolutionCeiling(MaxResolution);
	const float         Area    = (ProjectedArea > 0.0f) ? ProjectedArea : 0.0f;
	const float         Edge    = std::sqrt(Area) * KSurfaceCardTexelsPerUnit;
	std::uint32_t       Wanted  = KSurfaceCardMinResolution;
	while (Wanted < Ceiling && static_cast<float>(Wanted) < Edge)
	{
		Wanted <<= 1u;
	}
	if (Wanted > Ceiling)
	{
		Wanted = Ceiling;
	}
	return (Wanted < KSurfaceCardMinResolution) ? KSurfaceCardMinResolution : Wanted;
}

/// @brief Quantizes `[0, 1]` into the `R8_UNorm` byte a texture stores (`round`, not truncate).
[[nodiscard]] inline std::uint8_t QuantizeUnorm8(float Value) noexcept
{
	float Scaled = Value * 255.0f + 0.5f;
	if (!(Scaled > 0.0f))
	{
		Scaled = 0.0f;
	}
	else if (Scaled > 255.0f)
	{
		Scaled = 255.0f;
	}
	return static_cast<std::uint8_t>(Scaled);
}

/// @brief A unit vector, or `Fallback` when the input is degenerate.
[[nodiscard]] inline FVec3 SafeNormalize(const FVec3& Value, const FVec3& Fallback) noexcept
{
	const FVec3 Unit = Value.Normalized();
	return (Unit.LengthSq() > 0.0f) ? Unit : Fallback;
}

/// @brief Per-direction accumulation of one projection pass.
struct FCardProjection
{
	FVec3         Normal{ 0.0f, 0.0f, 1.0f };
	FVec3         AxisX{ 1.0f, 0.0f, 0.0f };
	FVec3         AxisY{ 0.0f, 1.0f, 0.0f };
	float         MinU = 0.0f;
	float         MaxU = 0.0f;
	float         MinV = 0.0f;
	float         MaxV = 0.0f;
	float         MinW = 0.0f;
	float         MaxW = 0.0f;
	float         FacingArea = 0.0f;
	std::uint32_t TriangleCount = 0;
	bool          bAny = false;

	/// @brief Folds one projected point into the running bounds.
	void AddPoint(float U, float V, float W) noexcept
	{
		if (!bAny)
		{
			MinU = MaxU = U;
			MinV = MaxV = V;
			MinW = MaxW = W;
			bAny = true;
			return;
		}
		MinU = (std::min)(MinU, U);
		MaxU = (std::max)(MaxU, U);
		MinV = (std::min)(MinV, V);
		MaxV = (std::max)(MaxV, V);
		MinW = (std::min)(MinW, W);
		MaxW = (std::max)(MaxW, W);
	}
};

/// @brief The pure-CPU six-face card projector + static G-Buffer rasterizer.
class FMeshCardBuilder
{
public:
	/// @brief Projects a triangle soup (or a bare AABB) into up to six cards.
	///
	/// A direction with no facing triangle is DROPPED: an up-facing plane produces exactly one card,
	/// never five empty ones. The output order is the fixed `ESurfaceCardDirection` order, so a full set
	/// has `OutCards[i].Direction == i`.
	[[nodiscard]] static bool Build(const FMeshCardBuildDesc& Desc,
		std::vector<FMeshCardDesc>& OutCards)
	{
		OutCards.clear();

		const bool bHasTriangles = !Desc.Positions.empty() && Desc.Indices.size() >= 3u
			&& (Desc.Indices.size() % 3u) == 0u;
		if (bHasTriangles)
		{
			// Refuse a hostile index instead of reading out of bounds: the projection is the LAST place a
			// caller expects a crash, and a card set built from a corrupt mesh is worse than no card set.
			for (const std::uint32_t Index : Desc.Indices)
			{
				if (Index >= Desc.Positions.size())
				{
					return false;
				}
			}
		}

		FVec3 BoundsMin = Desc.LocalBoundsMin;
		FVec3 BoundsMax = Desc.LocalBoundsMax;
		if (!bHasTriangles)
		{
			// No triangles: the AABB is the authority. A caller that left the box degenerate but handed
			// over points still gets a usable box, and a caller that handed over NOTHING is refused.
			if (!(BoundsMax.X > BoundsMin.X) || !(BoundsMax.Y > BoundsMin.Y)
				|| !(BoundsMax.Z > BoundsMin.Z))
			{
				if (Desc.Positions.empty())
				{
					return false;
				}
				BoundsMin = Desc.Positions[0];
				BoundsMax = Desc.Positions[0];
				for (const FVec3& Position : Desc.Positions)
				{
					BoundsMin.X = (std::min)(BoundsMin.X, Position.X);
					BoundsMin.Y = (std::min)(BoundsMin.Y, Position.Y);
					BoundsMin.Z = (std::min)(BoundsMin.Z, Position.Z);
					BoundsMax.X = (std::max)(BoundsMax.X, Position.X);
					BoundsMax.Y = (std::max)(BoundsMax.Y, Position.Y);
					BoundsMax.Z = (std::max)(BoundsMax.Z, Position.Z);
				}
				if (!(BoundsMax.X > BoundsMin.X) || !(BoundsMax.Y > BoundsMin.Y)
					|| !(BoundsMax.Z > BoundsMin.Z))
				{
					return false;
				}
			}
		}

		const std::uint32_t MaxResolution = ClampResolutionCeiling(Desc.MaxResolution);
		const float         MinFacingArea = (Desc.MinFacingArea > 0.0f) ? Desc.MinFacingArea : 0.0f;

		for (std::uint32_t Facing = 0; Facing < KSurfaceCardDirectionCount; ++Facing)
		{
			const ESurfaceCardDirection Direction = static_cast<ESurfaceCardDirection>(Facing);
			FCardProjection             Projection;
			GetCardDirectionBasis(Direction, Projection.AxisX, Projection.AxisY, Projection.Normal);
			const FVec3& Normal = Projection.Normal;

			if (bHasTriangles)
			{
				const std::size_t TriangleCount = Desc.Indices.size() / 3u;
				for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
				{
					const FVec3& P0 = Desc.Positions[Desc.Indices[Triangle * 3u + 0u]];
					const FVec3& P1 = Desc.Positions[Desc.Indices[Triangle * 3u + 1u]];
					const FVec3& P2 = Desc.Positions[Desc.Indices[Triangle * 3u + 2u]];
					const FVec3  Edge1 = P1 - P0;
					const FVec3  Edge2 = P2 - P0;
					const FVec3  Cross = Edge1.Cross(Edge2);
					const float  TwiceArea = Cross.Length();
					if (!(TwiceArea > 1.0e-12f))
					{
						continue; // a degenerate triangle faces nowhere
					}
					FVec3 TriangleNormal = Cross / TwiceArea;
					if (!Desc.Normals.empty() && Desc.Normals.size() == Desc.Positions.size())
					{
						// The caller's smooth normals win when they exist: a card set of a curved surface
						// must follow the shading normal, not the facet one.
						const FVec3 Averaged = SafeNormalize(
							Desc.Normals[Desc.Indices[Triangle * 3u + 0u]]
								+ Desc.Normals[Desc.Indices[Triangle * 3u + 1u]]
								+ Desc.Normals[Desc.Indices[Triangle * 3u + 2u]],
							TriangleNormal);
						TriangleNormal = Averaged;
					}
					const float FacingWeight = TriangleNormal.Dot(Normal);
					if (!(FacingWeight > 1.0e-4f))
					{
						continue; // this triangle looks away from the card
					}
					Projection.FacingArea += FacingWeight * TwiceArea * 0.5f;
					++Projection.TriangleCount;
					const FVec3* Vertices[3] = { &P0, &P1, &P2 };
					for (const FVec3* Vertex : Vertices)
					{
						Projection.AddPoint(Vertex->Dot(Projection.AxisX), Vertex->Dot(Projection.AxisY),
							Vertex->Dot(Normal));
					}
				}
				if (!Projection.bAny || !(Projection.FacingArea > MinFacingArea))
				{
					continue; // nothing faces this direction: one card fewer, not one empty card more
				}
			}
			else
			{
				// The AABB fallback: the eight corners ARE the projection, and every direction is real.
				Projection.FacingArea = (BoundsMax.X - BoundsMin.X) * 2.0f
					+ (BoundsMax.Y - BoundsMin.Y) * 2.0f + (BoundsMax.Z - BoundsMin.Z) * 2.0f;
				for (std::uint32_t Corner = 0; Corner < 8u; ++Corner)
				{
					const FVec3 Position{
						((Corner & 1u) != 0u) ? BoundsMax.X : BoundsMin.X,
						((Corner & 2u) != 0u) ? BoundsMax.Y : BoundsMin.Y,
						((Corner & 4u) != 0u) ? BoundsMax.Z : BoundsMin.Z };
					Projection.AddPoint(Position.Dot(Projection.AxisX),
						Position.Dot(Projection.AxisY), Position.Dot(Normal));
				}
				if (!Projection.bAny)
				{
					continue;
				}
			}

			const float HalfU = (std::max)((Projection.MaxU - Projection.MinU) * 0.5f, KCardMinHalfExtent);
			const float HalfV = (std::max)((Projection.MaxV - Projection.MinV) * 0.5f, KCardMinHalfExtent);
			const float ThicknessFloor =
				(std::max)(1.0e-5f, KCardThicknessFraction * (std::max)(HalfU, HalfV));
			const float HalfW = (std::max)((Projection.MaxW - Projection.MinW) * 0.5f, ThicknessFloor);
			const float CentreU = (Projection.MinU + Projection.MaxU) * 0.5f;
			const float CentreV = (Projection.MinV + Projection.MaxV) * 0.5f;
			const float CentreW = (Projection.MinW + Projection.MaxW) * 0.5f;

			FMeshCardDesc Card;
			Card.LocalCenter = Projection.AxisX * CentreU + Projection.AxisY * CentreV
				+ Projection.Normal * CentreW;
			Card.LocalExtent = FVec3{ HalfU, HalfV, HalfW };
			Card.AxisX       = Projection.AxisX;
			Card.AxisY       = Projection.AxisY;
			Card.AxisZ       = Projection.Normal;
			Card.Direction   = Direction;
			Card.ProjectedArea = 4.0f * HalfU * HalfV;
			Card.FacingWeight  = Projection.FacingArea;
			Card.TriangleCount = Projection.TriangleCount;
			const std::uint32_t Resolution = SelectCardResolution(Card.ProjectedArea, MaxResolution);
			Card.ResolutionX = Resolution;
			Card.ResolutionY = Resolution;
			OutCards.push_back(Card);
		}
		return !OutCards.empty();
	}

	/// @brief Rasterizes a card's facing triangles into its static G-Buffer (deterministic).
	///
	/// The winning surface per texel is the FRONT-MOST one (the largest card-local depth), which is what
	/// the depth atlas means and what the shader's anti-leak gate compares against. Ties are broken by
	/// triangle order, so two captures of the same mesh are byte-identical.
	[[nodiscard]] static bool Rasterize(const FMeshCardGBufferDesc& Desc, FMeshCardGBuffer& OutGBuffer)
	{
		OutGBuffer = FMeshCardGBuffer{};
		if (!Desc.Card.IsValid() || Desc.Positions.empty() || Desc.Indices.size() < 3u
			|| (Desc.Indices.size() % 3u) != 0u)
		{
			return false;
		}

		const std::uint32_t Width  = Desc.Card.ResolutionX;
		const std::uint32_t Height = Desc.Card.ResolutionY;
		const std::size_t   Pixels = static_cast<std::size_t>(Width) * Height;
		OutGBuffer.Width  = Width;
		OutGBuffer.Height = Height;
		OutGBuffer.Albedo.assign(Pixels * 4u, std::uint8_t{ 0 });
		OutGBuffer.Normal.assign(Pixels * 4u, std::uint8_t{ 0 });
		OutGBuffer.Depth.assign(Pixels, std::uint8_t{ 0 });

		const FVec3 Normal = Desc.Card.GetNormal();
		const FVec3 AxisX  = SafeNormalize(Desc.Card.AxisX, FVec3{ 1.0f, 0.0f, 0.0f });
		const FVec3 AxisY  = SafeNormalize(Desc.Card.AxisY, FVec3{ 0.0f, 1.0f, 0.0f });
		const float HalfU  = (std::max)(Desc.Card.LocalExtent.X, KCardMinHalfExtent);
		const float HalfV  = (std::max)(Desc.Card.LocalExtent.Y, KCardMinHalfExtent);
		const float HalfW  = (std::max)(Desc.Card.LocalExtent.Z, KCardMinHalfExtent);

		const std::uint8_t AlbedoBytes[4] = { QuantizeUnorm8(Desc.BaseColor.X),
			QuantizeUnorm8(Desc.BaseColor.Y), QuantizeUnorm8(Desc.BaseColor.Z), 255u };

		// Every texel starts "uncovered" (normal.w == 0) and at the lowest possible depth.
		for (std::size_t Texel = 0; Texel < Pixels; ++Texel)
		{
			OutGBuffer.Normal[Texel * 4u + 3u] = 0u;
		}

		const std::size_t TriangleCount = Desc.Indices.size() / 3u;
		for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
		{
			const std::uint32_t I0 = Desc.Indices[Triangle * 3u + 0u];
			const std::uint32_t I1 = Desc.Indices[Triangle * 3u + 1u];
			const std::uint32_t I2 = Desc.Indices[Triangle * 3u + 2u];
			if (I0 >= Desc.Positions.size() || I1 >= Desc.Positions.size()
				|| I2 >= Desc.Positions.size())
			{
				continue;
			}
			const FVec3& P0 = Desc.Positions[I0];
			const FVec3& P1 = Desc.Positions[I1];
			const FVec3& P2 = Desc.Positions[I2];
			const FVec3  Cross = (P1 - P0).Cross(P2 - P0);
			const float  TwiceArea = Cross.Length();
			if (!(TwiceArea > 1.0e-12f))
			{
				continue;
			}
			FVec3 TriangleNormal = Cross / TwiceArea;
			if (!Desc.Normals.empty() && Desc.Normals.size() == Desc.Positions.size())
			{
				TriangleNormal = SafeNormalize(Desc.Normals[I0] + Desc.Normals[I1] + Desc.Normals[I2],
					TriangleNormal);
			}
			if (!(TriangleNormal.Dot(Normal) > 1.0e-4f))
			{
				continue; // a back-facing triangle is not part of this card
			}

			// Project the three vertices into pixel space; the pixel centre convention is (+0.5, +0.5).
			float PixelX[3] = { 0.0f, 0.0f, 0.0f };
			float PixelY[3] = { 0.0f, 0.0f, 0.0f };
			float Depth01[3] = { 0.0f, 0.0f, 0.0f };
			const FVec3* Vertices[3] = { &P0, &P1, &P2 };
			for (std::uint32_t Corner = 0; Corner < 3u; ++Corner)
			{
				const FVec3 Offset = *Vertices[Corner] - Desc.Card.LocalCenter;
				const float U      = Offset.Dot(AxisX) / HalfU;
				const float V      = Offset.Dot(AxisY) / HalfV;
				const float W      = Offset.Dot(Normal) / HalfW;
				PixelX[Corner]  = (U * 0.5f + 0.5f) * static_cast<float>(Width);
				PixelY[Corner]  = (V * 0.5f + 0.5f) * static_cast<float>(Height);
				Depth01[Corner] = (std::max)(0.0f, (std::min)(W * 0.5f + 0.5f, 1.0f));
			}
			const float Area = (PixelX[1] - PixelX[0]) * (PixelY[2] - PixelY[0])
				- (PixelX[2] - PixelX[0]) * (PixelY[1] - PixelY[0]);
			if (std::fabs(Area) < 1.0e-8f)
			{
				continue; // edge-on to this card: it covers no texel
			}
			const float InvArea = 1.0f / Area;

			const float MinPixelX = (std::min)({ PixelX[0], PixelX[1], PixelX[2] });
			const float MaxPixelX = (std::max)({ PixelX[0], PixelX[1], PixelX[2] });
			const float MinPixelY = (std::min)({ PixelY[0], PixelY[1], PixelY[2] });
			const float MaxPixelY = (std::max)({ PixelY[0], PixelY[1], PixelY[2] });

			const std::int32_t StartX = (std::max)(0, static_cast<std::int32_t>(
				std::floor(MinPixelX - 0.5f)));
			const std::int32_t EndX = (std::min)(static_cast<std::int32_t>(Width) - 1,
				static_cast<std::int32_t>(std::floor(MaxPixelX + 0.5f)));
			const std::int32_t StartY = (std::max)(0, static_cast<std::int32_t>(
				std::floor(MinPixelY - 0.5f)));
			const std::int32_t EndY = (std::min)(static_cast<std::int32_t>(Height) - 1,
				static_cast<std::int32_t>(std::floor(MaxPixelY + 0.5f)));

			const std::uint8_t NormalBytes[4] = { QuantizeUnorm8(TriangleNormal.X * 0.5f + 0.5f),
				QuantizeUnorm8(TriangleNormal.Y * 0.5f + 0.5f),
				QuantizeUnorm8(TriangleNormal.Z * 0.5f + 0.5f), 255u };

			for (std::int32_t PixelYIndex = StartY; PixelYIndex <= EndY; ++PixelYIndex)
			{
				for (std::int32_t PixelXIndex = StartX; PixelXIndex <= EndX; ++PixelXIndex)
				{
					const float SampleX = static_cast<float>(PixelXIndex) + 0.5f;
					const float SampleY = static_cast<float>(PixelYIndex) + 0.5f;
					const float Weight0 = ((PixelX[1] - SampleX) * (PixelY[2] - SampleY)
											  - (PixelX[2] - SampleX) * (PixelY[1] - SampleY))
						* InvArea;
					const float Weight1 = ((PixelX[2] - SampleX) * (PixelY[0] - SampleY)
											  - (PixelX[0] - SampleX) * (PixelY[2] - SampleY))
						* InvArea;
					const float Weight2 = 1.0f - Weight0 - Weight1;
					// A half-texel tolerance keeps a shared quad edge from leaving a one-pixel crack
					// while still refusing a texel the triangle truly does not cover.
					if (Weight0 < -1.0e-3f || Weight1 < -1.0e-3f || Weight2 < -1.0e-3f)
					{
						continue;
					}
					const float Depth = Weight0 * Depth01[0] + Weight1 * Depth01[1] + Weight2 * Depth01[2];
					const std::uint8_t DepthByte = QuantizeUnorm8(Depth);
					const std::size_t  Texel =
						static_cast<std::size_t>(PixelYIndex) * Width + static_cast<std::size_t>(PixelXIndex);
					// "Already covered" is the alpha byte, not a non-zero depth: a surface really can sit
					// at card-local depth 0, and dropping it would carve a hole in the card.
					const bool bCovered = OutGBuffer.Normal[Texel * 4u + 3u] != 0u;
					if (bCovered && DepthByte <= OutGBuffer.Depth[Texel])
					{
						continue; // the front-most surface wins (strictly greater replaces)
					}
					OutGBuffer.Depth[Texel]            = DepthByte;
					OutGBuffer.Albedo[Texel * 4u + 0u] = AlbedoBytes[0];
					OutGBuffer.Albedo[Texel * 4u + 1u] = AlbedoBytes[1];
					OutGBuffer.Albedo[Texel * 4u + 2u] = AlbedoBytes[2];
					OutGBuffer.Albedo[Texel * 4u + 3u] = AlbedoBytes[3];
					OutGBuffer.Normal[Texel * 4u + 0u] = NormalBytes[0];
					OutGBuffer.Normal[Texel * 4u + 1u] = NormalBytes[1];
					OutGBuffer.Normal[Texel * 4u + 2u] = NormalBytes[2];
					OutGBuffer.Normal[Texel * 4u + 3u] = NormalBytes[3];
				}
			}
		}
		return OutGBuffer.IsValid();
	}
};

} // namespace Maho::SurfaceCacheDetail
