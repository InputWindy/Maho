/// @file
/// @brief The pure-CPU mesh-card projector and static G-Buffer rasterizer (no RHI, no device).
/// @note PRIVATE: `<SurfaceCache/ISurfaceCache.h>` exposes the value types and the
///       `ISurfaceCacheService::BuildMeshCards` / `CaptureCardGBuffer` entry points; this header is the
///       implementation the anonymous module calls. Nothing here crosses a DLL boundary.
///
/// WHAT CHANGED IN WAVE 2 / W2-2 (SC-08 / SC-11), AND WHY IT IS OPT-IN
///   1. **SC-11 voxel clustering** (`FMeshCardBuilder::Build`, `bMultiCardPerDirection == true`).
///      Ported from UE 5.6 `MeshCardRepresentationUtilities.cpp:578-666` (`InitClusteringParams`,
///      `FClusteringParams` quadruple thresholds) and `:787-802, 896-918` (`BuildSurfelClusters` +
///      the near-plane slice loop). It is what lets ONE direction carry SEVERAL cards, so an L-shaped or
///      otherwise concave asset stops bridging its own notch with a single flat rectangle (the classic
///      Lumen light leak). It is OFF by default because the pre-SC-11 contract is "one card per
///      direction, in direction order", which every existing caller and regression indexes by.
///   2. **SC-08 capture encoding** (`FMeshCardBuilder::Rasterize`, `Desc.Encoding`). Ported from
///      `LumenCardBasePass.ush:138-152`: barycentric SMOOTH normals (always, it is strictly better than
///      the old flat facet normal), `sqrt(albedo)` pre-encoding, a 2-channel normal whose `w` is
///      `bValid`, a 16-bit depth with the `1.0` far sentinel, plus `Opacity` and `Emissive` layers.
///      `ESurfaceCacheCaptureEncodingType::Legacy` (the default) reproduces the pre-SC-08 buffer byte
///      for byte, which is what keeps the W0 capture assertions and the existing atlas formats intact.
///
/// DETERMINISM (task plan §0.5): every loop here is single-threaded, every container is iterated in
/// index order, every sort uses `std::stable_sort` with an explicit total order, and no `double` is
/// mixed with `float` in a way that depends on evaluation order. Two builds of the same mesh are
/// byte-identical, which is what the `memcmp` regression asserts.
#pragma once

#include <SurfaceCache/ISurfaceCache.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// SC-11: the ported clustering constants (UE 5.6 MeshCardRepresentationUtilities.cpp:578-666)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief UE's `TargetVoxelSize` (`10` in ITS units, centimetres) expressed in Maho's metres.
inline constexpr float KCardTargetVoxelSize = 0.1f;

/// @brief UE's `MaxVoxels` (`64`): the voxel volume is capped at `64^3` cells per direction.
inline constexpr std::uint32_t KCardMaxVoxels = 64u;

/// @brief UE's `MinClusterCoverage` (`15`), in voxel-area units.
inline constexpr float KCardMinClusterCoverage = 15.0f;

/// @brief UE's `MinDensity / 3` with `r.MeshCardRepresentation.MinDensity = 0.2` -> `0.0666...`.
inline constexpr float KCardMinDensityPerCluster = 0.2f / 3.0f;

/// @brief UE's `r.MeshCardRepresentation.NormalTreshold` (`0.25`): the facing test a surfel must pass.
inline constexpr float KCardNormalThreshold = 0.25f;

/// @brief Samples taken per voxel cell when a triangle is voxelized (`2 x 2`; UE traces 32 rays).
inline constexpr std::uint32_t KCardSamplesPerVoxelCell = 2u;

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

/// @brief SC-02: the card's resolution PAIR, from its area plus the ported aspect bias.
///
/// The isotropic level still comes from `SelectCardResolution` (so `ResolutionX == ResolutionY ==
/// SelectCardResolution(area)` for every square card, which is the pre-SC-02 behaviour to the byte), and
/// `ComputeCardAspectBiasedResolution` then moves texels from the short axis to the long one. The
/// `MaxResolution` ceiling is honoured on BOTH axes.
[[nodiscard]] inline FSurfaceCardResolution SelectCardResolutions(float ProjectedArea, float HalfU,
	float HalfV, std::uint32_t MaxResolution) noexcept
{
	const std::uint32_t Isotropic = SelectCardResolution(ProjectedArea, MaxResolution);
	const std::uint32_t Level = SurfaceCardFloorLog2(Isotropic);
	FSurfaceCardResolution Resolution = ComputeCardAspectBiasedResolution(Level, HalfU, HalfV);

	const std::uint32_t CeilingLevel = SurfaceCardFloorLog2(ClampResolutionCeiling(MaxResolution));
	Resolution.ResLevelX = (std::min)(Resolution.ResLevelX, CeilingLevel);
	Resolution.ResLevelY = (std::min)(Resolution.ResLevelY, CeilingLevel);
	return Resolution;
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

/// @brief One projected triangle of the current direction (what both paths consume).
struct FCardProjectedTriangle
{
	FVec3         P0{}, P1{}, P2{};
	float         U[3] = { 0.0f, 0.0f, 0.0f };
	float         V[3] = { 0.0f, 0.0f, 0.0f };
	float         W[3] = { 0.0f, 0.0f, 0.0f };
	FVec3         N[3]{};
	float         FacingWeight = 0.0f; ///< `|dot(triangle normal, AxisZ)|` (or the signed dot)
	std::uint32_t SourceTriangle = 0;
};

/// @brief Turns a validated projection into one card (the ONE place a `FMeshCardDesc` is composed).
[[nodiscard]] inline FMeshCardDesc MakeCardDesc(const FCardProjection& Projection, float HalfU, float HalfV,
	float HalfW, float CentreU, float CentreV, float CentreW, ESurfaceCardDirection Direction,
	std::uint32_t MaxResolution) noexcept
{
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
	const FSurfaceCardResolution Resolution = SelectCardResolutions(Card.ProjectedArea, HalfU, HalfV,
		MaxResolution);
	Card.ResolutionX = Resolution.GetResolutionX();
	Card.ResolutionY = Resolution.GetResolutionY();
	return Card;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// SC-11: the surfel / voxel cluster types (UE `FSurfel`, `FAxisAlignedDirectionBasis`, `FSurfelCluster`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief UE's `FClusteringParams`: the triple threshold plus the shape of one direction's voxel volume.
struct FCardClusteringParams
{
	float         VoxelSize = KCardTargetVoxelSize;
	std::uint32_t SizeU = 1u;
	std::uint32_t SizeV = 1u;
	std::uint32_t SizeW = 1u;
	float         MinU = 0.0f; ///< the volume's origin, in the card basis
	float         MinV = 0.0f;
	float         MinW = 0.0f;
	float         MaxU = 0.0f;
	float         MaxV = 0.0f;
	float         MaxW = 0.0f;
	float         MinClusterCoverage = KCardMinClusterCoverage;
	float         MinOuterClusterCoverage = KCardMinClusterCoverage;
	float         MinDensityPerCluster = KCardMinDensityPerCluster;
};

/// @brief One surface element of a direction's voxel volume (UE `FSurfel`).
///
/// `MinRayZ` is UE's "the first surface along this (u,v) column starts at this depth bucket", which is
/// what the near-plane cluster rule tests. Because this implementation derives the surfels ANALYTICALLY
/// (a triangle is voxelized into the `(u,v)` grid instead of being ray traced), `MinRayZ` is simply the
/// smallest bucket that column has a hit in -- the same quantity, without an acceleration structure.
struct FCardSurfel
{
	std::uint32_t CellU  = 0;
	std::uint32_t CellV  = 0;
	std::uint32_t CellW  = 0;
	std::uint32_t MinRayZ = 0;
	float         Coverage = 0.0f;         ///< covered voxel area of this element (in cell units)
	float         WeightedCoverage = 0.0f; ///< `Coverage * (Visibility + 1)` (UE's weighting)
	float         Visibility = 0.0f;       ///< the facing weight, in `[0, 1]`
	float         DepthMin = 0.0f;         ///< the element's smallest card-local `w`
	float         DepthMax = 0.0f;         ///< and its largest
};

/// @brief One voxel cluster == one candidate card (UE `FSurfelCluster`).
struct FCardCluster
{
	std::uint32_t MinU = 0;
	std::uint32_t MaxU = 0;
	std::uint32_t MinV = 0;
	std::uint32_t MaxV = 0;
	std::uint32_t NearPlane = 0;
	float         Coverage = 0.0f;
	float         WeightedCoverage = 0.0f;
	float         DepthMin = 0.0f;
	float         DepthMax = 0.0f;
	/// @brief How many surface elements this cluster absorbed (the card's `TriangleCount`).
	std::uint32_t ElementCount = 0;
	std::uint32_t Direction = 0;
	/// @brief The direction's voxel volume, copied so the cluster can place its own card.
	FCardClusteringParams Params{};
	/// @brief The surfels this cluster consumed (what `CommitCluster` marks assigned).
	std::vector<std::uint32_t> SurfelIndices;
	bool          bValid = false;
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
	///
	/// With `Desc.bMultiCardPerDirection` the ported SC-11 clustering runs instead (see the file header).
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
		if (!Desc.bMultiCardPerDirection)
		{
			return BuildOnePerDirection(Desc, bHasTriangles, BoundsMin, BoundsMax, MaxResolution,
				OutCards);
		}
		return BuildClustered(Desc, BoundsMin, BoundsMax, MaxResolution, OutCards);
	}

	/// @brief Rasterizes a card's facing triangles into its static G-Buffer (deterministic).
	///
	/// The winning surface per texel is the FRONT-MOST one (the largest card-local depth), which is what
	/// the depth atlas means and what the shader's anti-leak gate compares against. Ties are broken by
	/// triangle order, so two captures of the same mesh are byte-identical.
	///
	/// The NORMAL is a barycentric interpolation of the vertex normals (SC-08: a curved surface used to be
	/// captured as a faceted one); everything the `Legacy` encoding writes is otherwise unchanged.
	[[nodiscard]] static bool Rasterize(const FMeshCardGBufferDesc& Desc, FMeshCardGBuffer& OutGBuffer)
	{
		OutGBuffer = FMeshCardGBuffer{};
		if (!Desc.Card.IsValid() || Desc.Positions.empty() || Desc.Indices.size() < 3u
			|| (Desc.Indices.size() % 3u) != 0u)
		{
			return false;
		}

		const bool bEncoded = (Desc.Encoding == ESurfaceCacheCaptureEncodingType::SqrtAlbedo);
		const std::uint32_t Width  = Desc.Card.ResolutionX;
		const std::uint32_t Height = Desc.Card.ResolutionY;
		const std::size_t   Pixels = static_cast<std::size_t>(Width) * Height;
		OutGBuffer.Width    = Width;
		OutGBuffer.Height   = Height;
		OutGBuffer.Encoding = Desc.Encoding;
		OutGBuffer.Albedo.assign(Pixels * 4u, std::uint8_t{ 0 });
		OutGBuffer.Normal.assign(Pixels * 4u, std::uint8_t{ 0 });
		OutGBuffer.Depth.assign(Pixels, std::uint8_t{ 0 });
		if (bEncoded)
		{
			// SC-08: the 16-bit depth starts at the FAR sentinel (`1.0`), so an uncovered texel is
			// unambiguously "no surface" instead of "the innermost surface" (the pre-SC-08 meaning of `0`).
			OutGBuffer.Depth16.assign(Pixels, EncodeSurfaceCardHalf(KSurfaceCardEmptyDepth));
			OutGBuffer.Opacity.assign(Pixels, std::uint8_t{ 0 });
			OutGBuffer.Emissive.assign(Pixels * 4u, std::uint8_t{ 0 });
		}

		const FVec3 Normal = Desc.Card.GetNormal();
		const FVec3 AxisX  = SafeNormalize(Desc.Card.AxisX, FVec3{ 1.0f, 0.0f, 0.0f });
		const FVec3 AxisY  = SafeNormalize(Desc.Card.AxisY, FVec3{ 0.0f, 1.0f, 0.0f });
		const float HalfU  = (std::max)(Desc.Card.LocalExtent.X, KCardMinHalfExtent);
		const float HalfV  = (std::max)(Desc.Card.LocalExtent.Y, KCardMinHalfExtent);
		const float HalfW  = (std::max)(Desc.Card.LocalExtent.Z, KCardMinHalfExtent);

		// The `sqrt` pre-encoding is applied ONCE here so the per-fragment loop only ever copies bytes.
		const float AlbedoLinear[3] = { Desc.BaseColor.X, Desc.BaseColor.Y, Desc.BaseColor.Z };
		const std::uint8_t AlbedoBytes[4] = {
			QuantizeUnorm8(bEncoded ? EncodeSurfaceCardSqrtAlbedo(AlbedoLinear[0]) : AlbedoLinear[0]),
			QuantizeUnorm8(bEncoded ? EncodeSurfaceCardSqrtAlbedo(AlbedoLinear[1]) : AlbedoLinear[1]),
			QuantizeUnorm8(bEncoded ? EncodeSurfaceCardSqrtAlbedo(AlbedoLinear[2]) : AlbedoLinear[2]),
			QuantizeUnorm8(bEncoded ? (std::max)(0.0f, (std::min)(Desc.Opacity, 1.0f)) : 1.0f) };
		const std::uint8_t OpacityByte = QuantizeUnorm8((std::max)(0.0f, (std::min)(Desc.Opacity, 1.0f)));
		const std::uint8_t EmissiveBytes[4] = { QuantizeUnorm8(Desc.Emissive.X),
			QuantizeUnorm8(Desc.Emissive.Y), QuantizeUnorm8(Desc.Emissive.Z), 255u };

		const bool bSmoothNormals = !Desc.Normals.empty() && Desc.Normals.size() == Desc.Positions.size();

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
			if (bSmoothNormals)
			{
				TriangleNormal = SafeNormalize(Desc.Normals[I0] + Desc.Normals[I1] + Desc.Normals[I2],
					TriangleNormal);
			}
			const float Facing = TriangleNormal.Dot(Normal);
			if (!Desc.bTwoSided && !(Facing > 1.0e-4f))
			{
				continue; // a back-facing triangle is not part of a one-sided card
			}
			if (Desc.bTwoSided && !(std::fabs(Facing) > 1.0e-4f))
			{
				continue; // edge-on to this card either way: it covers nothing
			}

			// Project the three vertices into pixel space; the pixel centre convention is (+0.5, +0.5).
			float PixelX[3] = { 0.0f, 0.0f, 0.0f };
			float PixelY[3] = { 0.0f, 0.0f, 0.0f };
			float Depth01[3] = { 0.0f, 0.0f, 0.0f };
			FVec3 VertexNormal[3] = { TriangleNormal, TriangleNormal, TriangleNormal };
			const FVec3* Vertices[3] = { &P0, &P1, &P2 };
			const std::uint32_t VertexIndex[3] = { I0, I1, I2 };
			for (std::uint32_t Corner = 0; Corner < 3u; ++Corner)
			{
				const FVec3 Offset = *Vertices[Corner] - Desc.Card.LocalCenter;
				const float U      = Offset.Dot(AxisX) / HalfU;
				const float V      = Offset.Dot(AxisY) / HalfV;
				const float W      = Offset.Dot(Normal) / HalfW;
				PixelX[Corner]  = (U * 0.5f + 0.5f) * static_cast<float>(Width);
				PixelY[Corner]  = (V * 0.5f + 0.5f) * static_cast<float>(Height);
				Depth01[Corner] = (std::max)(0.0f, (std::min)(W * 0.5f + 0.5f, 1.0f));
				if (bSmoothNormals)
				{
					VertexNormal[Corner] = SafeNormalize(Desc.Normals[VertexIndex[Corner]],
						TriangleNormal);
				}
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
					// SC-08: the smooth (barycentric) normal, normalized, then encoded per the layout.
					const FVec3 Worldless = SafeNormalize(
						VertexNormal[0] * Weight0 + VertexNormal[1] * Weight1 + VertexNormal[2] * Weight2,
						TriangleNormal);
					std::uint8_t NormalBytes[4] = { 0u, 0u, 0u, 255u };
					if (bEncoded)
					{
						// Two channels + `w = bValid` (UE `LumenCardBasePass.ush:149`).
						NormalBytes[0] = QuantizeUnorm8(Worldless.X * 0.5f + 0.5f);
						NormalBytes[1] = QuantizeUnorm8(Worldless.Y * 0.5f + 0.5f);
						NormalBytes[2] = 0u;
						NormalBytes[3] = 255u;
					}
					else
					{
						NormalBytes[0] = QuantizeUnorm8(Worldless.X * 0.5f + 0.5f);
						NormalBytes[1] = QuantizeUnorm8(Worldless.Y * 0.5f + 0.5f);
						NormalBytes[2] = QuantizeUnorm8(Worldless.Z * 0.5f + 0.5f);
						NormalBytes[3] = 255u;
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
					if (bEncoded)
					{
						// A real depth is clamped one binary16 step BELOW the sentinel, so `1.0` can only
						// ever mean "empty" (see `KSurfaceCardMaxRealDepth`).
						const float RealDepth = (std::min)(Depth, KSurfaceCardMaxRealDepth);
						OutGBuffer.Depth16[Texel]  = EncodeSurfaceCardHalf(RealDepth);
						OutGBuffer.Opacity[Texel]  = OpacityByte;
						OutGBuffer.Emissive[Texel * 4u + 0u] = EmissiveBytes[0];
						OutGBuffer.Emissive[Texel * 4u + 1u] = EmissiveBytes[1];
						OutGBuffer.Emissive[Texel * 4u + 2u] = EmissiveBytes[2];
						OutGBuffer.Emissive[Texel * 4u + 3u] = EmissiveBytes[3];
					}
				}
			}
		}
		return OutGBuffer.IsValid();
	}

private:
	/// @brief The pre-SC-11 projector: exactly one card per facing direction (byte-identical to W0).
	[[nodiscard]] static bool BuildOnePerDirection(const FMeshCardBuildDesc& Desc, bool bHasTriangles,
		const FVec3& BoundsMin, const FVec3& BoundsMax, std::uint32_t MaxResolution,
		std::vector<FMeshCardDesc>& OutCards)
	{
		const float MinFacingArea = (Desc.MinFacingArea > 0.0f) ? Desc.MinFacingArea : 0.0f;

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
					float FacingWeight = TriangleNormal.Dot(Normal);
					if (!Desc.bTwoSided && !(FacingWeight > 1.0e-4f))
					{
						continue; // this triangle looks away from the card
					}
					if (Desc.bTwoSided)
					{
						FacingWeight = std::fabs(FacingWeight);
						if (!(FacingWeight > 1.0e-4f))
						{
							continue; // edge-on either way
						}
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

			OutCards.push_back(MakeCardDesc(Projection, HalfU, HalfV, HalfW, CentreU, CentreV, CentreW,
				Direction, MaxResolution));
		}
		return !OutCards.empty();
	}

	/// @brief SC-11: the ported voxel-clustering projector (several cards per direction).
	[[nodiscard]] static bool BuildClustered(const FMeshCardBuildDesc& Desc, const FVec3& BoundsMin,
		const FVec3& BoundsMax, std::uint32_t MaxResolution, std::vector<FMeshCardDesc>& OutCards)
	{
		const std::uint32_t MaxCards = (Desc.MaxCards == 0u) ? KSurfaceCacheMaxCards
			: (std::min)(Desc.MaxCards, KSurfaceCacheMaxCards);
		const float MinFacingArea = (Desc.MinFacingArea > 0.0f) ? Desc.MinFacingArea : 0.0f;
		const std::size_t TriangleCount = Desc.Indices.size() / 3u;
		const bool bHasNormals = !Desc.Normals.empty() && Desc.Normals.size() == Desc.Positions.size();

		std::vector<FCardCluster> Clusters;
		Clusters.reserve(KSurfaceCardDirectionCount * 4u);

		for (std::uint32_t Facing = 0; Facing < KSurfaceCardDirectionCount; ++Facing)
		{
			const ESurfaceCardDirection Direction = static_cast<ESurfaceCardDirection>(Facing);
			FVec3 AxisX{ 1.0f, 0.0f, 0.0f };
			FVec3 AxisY{ 0.0f, 1.0f, 0.0f };
			FVec3 Normal{ 0.0f, 0.0f, 1.0f };
			GetCardDirectionBasis(Direction, AxisX, AxisY, Normal);

			// ── 1) Gather the triangles this direction can see (the same facing test as the legacy path).
			std::vector<FCardProjectedTriangle> Triangles;
			Triangles.reserve(TriangleCount);
			float MinW = 0.0f;
			float MaxW = 0.0f;
			float FacingArea = 0.0f;
			bool  bAnyW = false;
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
				if (bHasNormals)
				{
					TriangleNormal = SafeNormalize(Desc.Normals[I0] + Desc.Normals[I1] + Desc.Normals[I2],
						TriangleNormal);
				}
				float FacingDot = TriangleNormal.Dot(Normal);
				if (!Desc.bTwoSided && !(FacingDot > 1.0e-4f))
				{
					continue;
				}
				if (Desc.bTwoSided)
				{
					FacingDot = std::fabs(FacingDot);
					if (!(FacingDot > 1.0e-4f))
					{
						continue;
					}
				}
				FacingArea += FacingDot * TwiceArea * 0.5f;

				FCardProjectedTriangle Projected;
				Projected.P0 = P0;
				Projected.P1 = P1;
				Projected.P2 = P2;
				Projected.FacingWeight = FacingDot;
				Projected.SourceTriangle = static_cast<std::uint32_t>(Triangle);
				const FVec3* Vertices[3] = { &P0, &P1, &P2 };
				const std::uint32_t Indices[3] = { I0, I1, I2 };
				for (std::uint32_t Corner = 0; Corner < 3u; ++Corner)
				{
					Projected.U[Corner] = Vertices[Corner]->Dot(AxisX);
					Projected.V[Corner] = Vertices[Corner]->Dot(AxisY);
					Projected.W[Corner] = Vertices[Corner]->Dot(Normal);
					Projected.N[Corner] = bHasNormals
						? SafeNormalize(Desc.Normals[Indices[Corner]], TriangleNormal)
						: TriangleNormal;
					if (!bAnyW)
					{
						MinW = MaxW = Projected.W[Corner];
						bAnyW = true;
					}
					else
					{
						MinW = (std::min)(MinW, Projected.W[Corner]);
						MaxW = (std::max)(MaxW, Projected.W[Corner]);
					}
				}
				Triangles.push_back(Projected);
			}
			if (Triangles.empty() || !(FacingArea > MinFacingArea) || !bAnyW)
			{
				continue;
			}

			// ── 2) The voxel volume (UE `InitClusteringParams`): one cell grid in the card's own basis.
			FCardClusteringParams Clustering;
			BuildClusteringParams(BoundsMin, BoundsMax, AxisX, AxisY, Normal, MinW, MaxW, Clustering);

			std::vector<FCardSurfel> Surfels;
			VoxelizeDirection(Triangles, Clustering, Surfels);
			if (Surfels.empty())
			{
				continue;
			}

			// ── 3) The near-plane slice loop (UE `BuildSurfelClusters` / `BuildCluster`).
			//
			// Pass 0 first -- the whole front shell, judged by the OUTER coverage threshold -- and then the
			// recessed slices (`NearPlane = 1 .. SizeW - 1`) one at a time, each time taking the HEAVIEST
			// remaining slice. That is UE's loop verbatim, and it is what terminates: every commit marks
			// surfels assigned, so the next round can only find a strictly smaller set.
			std::vector<std::uint8_t> Assigned(Surfels.size(), std::uint8_t{ 0 });
			FCardCluster Outer;
			BuildCluster(Facing, 0u, Surfels, Assigned, Clustering, Outer);
			if (Outer.bValid)
			{
				CommitCluster(std::move(Outer), Assigned, Clusters);
			}
			while (Clusters.size() < MaxCards)
			{
				FCardCluster Best;
				for (std::uint32_t NearPlane = 1u; NearPlane < Clustering.SizeW; ++NearPlane)
				{
					FCardCluster Candidate;
					BuildCluster(Facing, NearPlane, Surfels, Assigned, Clustering, Candidate);
					if (Candidate.bValid
						&& (!Best.bValid || Candidate.WeightedCoverage > Best.WeightedCoverage))
					{
						Best = std::move(Candidate);
					}
				}
				if (!Best.bValid)
				{
					break;
				}
				CommitCluster(std::move(Best), Assigned, Clusters);
			}
		}

		if (Clusters.empty())
		{
			return false;
		}

		// ── 4) `LimitClusters`: drop the least important clusters until the budget is met.
		//    A deterministic total order (`WeightedCoverage` desc, then direction, then index) is what
		//    makes the truncation reproducible instead of "whichever `sort` produced".
		if (Clusters.size() > MaxCards)
		{
			std::stable_sort(Clusters.begin(), Clusters.end(),
				[](const FCardCluster& Lhs, const FCardCluster& Rhs)
				{
					if (Lhs.WeightedCoverage != Rhs.WeightedCoverage)
					{
						return Lhs.WeightedCoverage > Rhs.WeightedCoverage;
					}
					if (Lhs.Direction != Rhs.Direction)
					{
						return Lhs.Direction < Rhs.Direction;
					}
					return Lhs.NearPlane < Rhs.NearPlane;
				});
			Clusters.resize(MaxCards);
		}

		// ── 5) Emit the cards in a stable direction order so `Direction` is still the group key.
		std::stable_sort(Clusters.begin(), Clusters.end(),
			[](const FCardCluster& Lhs, const FCardCluster& Rhs)
			{
				if (Lhs.Direction != Rhs.Direction)
				{
					return Lhs.Direction < Rhs.Direction;
				}
				if (Lhs.NearPlane != Rhs.NearPlane)
				{
					return Lhs.NearPlane < Rhs.NearPlane;
				}
				return Lhs.WeightedCoverage > Rhs.WeightedCoverage;
			});

		for (const FCardCluster& Cluster : Clusters)
		{
			const ESurfaceCardDirection Direction = static_cast<ESurfaceCardDirection>(Cluster.Direction);
			FCardProjection Projection;
			GetCardDirectionBasis(Direction, Projection.AxisX, Projection.AxisY, Projection.Normal);

			// The (u, v) box comes from the CLUSTER's voxel bounds expanded to CELL EDGES; the (w) slab
			// comes from the cluster's OWN surfels, so two same-direction cards at different depths get
			// their own (thin) depth range and the anti-leak gate can tell them apart -- which is exactly
			// what makes several same-direction cards usable at all.
			const FCardClusteringParams& Params = Cluster.Params;
			const float U0 = Params.MinU + static_cast<float>(Cluster.MinU) * Params.VoxelSize;
			const float U1 = Params.MinU + static_cast<float>(Cluster.MaxU + 1u) * Params.VoxelSize;
			const float V0 = Params.MinV + static_cast<float>(Cluster.MinV) * Params.VoxelSize;
			const float V1 = Params.MinV + static_cast<float>(Cluster.MaxV + 1u) * Params.VoxelSize;

			const float HalfU = (std::max)((U1 - U0) * 0.5f, KCardMinHalfExtent);
			const float HalfV = (std::max)((V1 - V0) * 0.5f, KCardMinHalfExtent);
			const float ThicknessFloor =
				(std::max)(1.0e-5f, KCardThicknessFraction * (std::max)(HalfU, HalfV));
			const float HalfW = (std::max)((Cluster.DepthMax - Cluster.DepthMin) * 0.5f, ThicknessFloor);
			const float CentreU = (U0 + U1) * 0.5f;
			const float CentreV = (V0 + V1) * 0.5f;
			const float CentreW = (Cluster.DepthMin + Cluster.DepthMax) * 0.5f;

			Projection.FacingArea  = Cluster.WeightedCoverage;
			Projection.TriangleCount = Cluster.ElementCount;
			OutCards.push_back(MakeCardDesc(Projection, HalfU, HalfV, HalfW, CentreU, CentreV, CentreW,
				Direction, MaxResolution));
		}
		return !OutCards.empty();
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// SC-11: the voxel volume, the surfel voxelizer and the near-plane cluster loop
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief One accumulated surface element of one `(u, v)` cell at one depth bucket.
	struct FCardCellHit
	{
		std::uint32_t CellW = 0;
		std::uint32_t Samples = 0;   ///< samples of the cell that landed on this bucket
		float         FacingSum = 0.0f; ///< sum of the samples' facing weights (`|dot|`)
		float         DepthMin = 0.0f;  ///< the samples' smallest card-local `w`
		float         DepthMax = 0.0f;  ///< and their largest
		std::uint32_t SourceTriangle = 0;
	};

	/// @brief UE's `InitClusteringParams`: ONE voxel size for the mesh, then a per-direction volume.
	///
	/// Ported from UE 5.6 `MeshCardRepresentationUtilities.cpp:578-600`:
	///
	///   `MaxSizeInVoxels = clamp(MaxBounds / TargetVoxelSize + 0.5, 1, MaxVoxels)`
	///   `VoxelSize      = max(TargetVoxelSize, MaxBounds / MaxSizeInVoxels)`
	///   `SizeInVoxels_i = clamp(round(Bounds_i / VoxelSize), 1, MaxVoxels)`
	///
	/// `TargetVoxelSize` is `10` in UE's centimetres, i.e. `0.1 m` here. The volume is CENTRED on the
	/// projected bounds, so a cell boundary may sit slightly outside the mesh -- UE does the same, and it
	/// is what keeps the cell grid a pure function of the bounds (hence deterministic).
	static void BuildClusteringParams(const FVec3& BoundsMin, const FVec3& BoundsMax, const FVec3& AxisX,
		const FVec3& AxisY, const FVec3& AxisZ, float MinW, float MaxW, FCardClusteringParams& Out)
	{
		const FVec3 Extent = BoundsMax - BoundsMin;
		const float MaxExtent = (std::max)({ Extent.X, Extent.Y, Extent.Z });
		const float MaxSizeInVoxels = (std::max)(1.0f, (std::min)(
			MaxExtent / KCardTargetVoxelSize + 0.5f, static_cast<float>(KCardMaxVoxels)));
		const float VoxelSize = (std::max)(KCardTargetVoxelSize, MaxExtent / MaxSizeInVoxels);

		Out = FCardClusteringParams{};
		Out.VoxelSize = VoxelSize;

		// The card basis is orthonormal, so the projected bounds are the volume's own bounds; the volume is
		// then snapped to whole cells and re-centred, exactly like UE's `VoxelBoundsCenter/Extent`.
		const float MinUProj = (std::min)(BoundsMin.Dot(AxisX), BoundsMax.Dot(AxisX));
		const float MaxUProj = (std::max)(BoundsMin.Dot(AxisX), BoundsMax.Dot(AxisX));
		const float MinVProj = (std::min)(BoundsMin.Dot(AxisY), BoundsMax.Dot(AxisY));
		const float MaxVProj = (std::max)(BoundsMin.Dot(AxisY), BoundsMax.Dot(AxisY));

		const float ProjectedU = MaxUProj - MinUProj;
		const float ProjectedV = MaxVProj - MinVProj;
		const float ProjectedW = (std::max)(MaxW - MinW, KCardTargetVoxelSize);

		Out.SizeU = (std::uint32_t)(std::max)(1.0f, (std::min)(
			std::floor(ProjectedU / VoxelSize + 0.5f), static_cast<float>(KCardMaxVoxels)));
		Out.SizeV = (std::uint32_t)(std::max)(1.0f, (std::min)(
			std::floor(ProjectedV / VoxelSize + 0.5f), static_cast<float>(KCardMaxVoxels)));
		Out.SizeW = (std::uint32_t)(std::max)(1.0f, (std::min)(
			std::floor(ProjectedW / VoxelSize + 0.5f), static_cast<float>(KCardMaxVoxels)));

		const float CentreU = (MinUProj + MaxUProj) * 0.5f;
		const float CentreV = (MinVProj + MaxVProj) * 0.5f;
		const float CentreW = (MinW + MaxW) * 0.5f;
		Out.MinU = CentreU - static_cast<float>(Out.SizeU) * VoxelSize * 0.5f;
		Out.MinV = CentreV - static_cast<float>(Out.SizeV) * VoxelSize * 0.5f;
		Out.MinW = CentreW - static_cast<float>(Out.SizeW) * VoxelSize * 0.5f;
		Out.MaxU = Out.MinU + static_cast<float>(Out.SizeU) * VoxelSize;
		Out.MaxV = Out.MinV + static_cast<float>(Out.SizeV) * VoxelSize;
		Out.MaxW = Out.MinW + static_cast<float>(Out.SizeW) * VoxelSize;

		// UE `InitClusteringParams:658-662`: `MinOuterClusterCoverage = min(15, 0.5 * AverageFaceArea)`.
		const float SizeUf = static_cast<float>(Out.SizeU);
		const float SizeVf = static_cast<float>(Out.SizeV);
		const float SizeWf = static_cast<float>(Out.SizeW);
		const float AverageFaceArea = 2.0f
			* (SizeUf * SizeVf + SizeUf * SizeWf + SizeVf * SizeWf) / 6.0f;
		Out.MinClusterCoverage = KCardMinClusterCoverage;
		Out.MinOuterClusterCoverage = (std::min)(KCardMinClusterCoverage, 0.5f * AverageFaceArea);
		Out.MinDensityPerCluster = KCardMinDensityPerCluster;

		// The basis is only read for its documented contract; the volume itself is expressed in the SAME
		// (u, v, w) coordinates the projections already use.
		(void)AxisZ;
	}

	/// @brief Voxelizes the direction's triangles into surfels (UE `GenerateSurfelsForDirection`).
	///
	/// UE traces 32 jittered rays per `(x, y)` column and records the z of every hit; this implementation
	/// RASTERIZES the (already front-facing) triangles into the same `(u, v, w)` grid with a fixed
	/// `KCardSamplesPerVoxelCell^2` sample pattern. The product is the same `FSurfel` structure --
	/// `(Coord, MinRayZ, Coverage, WeightedCoverage)` -- derived analytically instead of by ray casting,
	/// which needs no acceleration structure and is exactly reproducible.
	static void VoxelizeDirection(const std::vector<FCardProjectedTriangle>& Triangles,
		const FCardClusteringParams& Clustering, std::vector<FCardSurfel>& OutSurfels)
	{
		OutSurfels.clear();
		const std::uint32_t SizeU = Clustering.SizeU;
		const std::uint32_t SizeV = Clustering.SizeV;
		const std::uint32_t SizeW = Clustering.SizeW;
		if (SizeU == 0u || SizeV == 0u || SizeW == 0u)
		{
			return;
		}
		const float VoxelSize = Clustering.VoxelSize;
		const float InvVoxel  = (VoxelSize > 0.0f) ? (1.0f / VoxelSize) : 0.0f;
		const std::uint32_t SamplesPerSide = (KCardSamplesPerVoxelCell == 0u)
			? 1u
			: KCardSamplesPerVoxelCell;
		const float TotalSamples = static_cast<float>(SamplesPerSide * SamplesPerSide);

		std::vector<std::vector<FCardCellHit>> Cells(static_cast<std::size_t>(SizeU) * SizeV);
		for (const FCardProjectedTriangle& Triangle : Triangles)
		{
			const float MinU = (std::min)({ Triangle.U[0], Triangle.U[1], Triangle.U[2] });
			const float MaxU = (std::max)({ Triangle.U[0], Triangle.U[1], Triangle.U[2] });
			const float MinV = (std::min)({ Triangle.V[0], Triangle.V[1], Triangle.V[2] });
			const float MaxV = (std::max)({ Triangle.V[0], Triangle.V[1], Triangle.V[2] });

			const std::int32_t StartU = (std::max)(0, static_cast<std::int32_t>(
				std::floor((MinU - Clustering.MinU) * InvVoxel)));
			const std::int32_t EndU = (std::min)(static_cast<std::int32_t>(SizeU) - 1,
				static_cast<std::int32_t>(std::floor((MaxU - Clustering.MinU) * InvVoxel)));
			const std::int32_t StartV = (std::max)(0, static_cast<std::int32_t>(
				std::floor((MinV - Clustering.MinV) * InvVoxel)));
			const std::int32_t EndV = (std::min)(static_cast<std::int32_t>(SizeV) - 1,
				static_cast<std::int32_t>(std::floor((MaxV - Clustering.MinV) * InvVoxel)));
			if (StartU > EndU || StartV > EndV)
			{
				continue;
			}

			// The triangle's (u, v) area, for the barycentric inside test.
			const float EdgeArea = (Triangle.U[1] - Triangle.U[0]) * (Triangle.V[2] - Triangle.V[0])
				- (Triangle.U[2] - Triangle.U[0]) * (Triangle.V[1] - Triangle.V[0]);
			if (std::fabs(EdgeArea) < 1.0e-12f)
			{
				continue; // edge-on in (u, v): no cell is covered
			}
			const float InvEdgeArea = 1.0f / EdgeArea;

			for (std::int32_t CellV = StartV; CellV <= EndV; ++CellV)
			{
				for (std::int32_t CellU = StartU; CellU <= EndU; ++CellU)
				{
					const std::size_t CellIndex = static_cast<std::size_t>(CellV) * SizeU
						+ static_cast<std::size_t>(CellU);
					for (std::uint32_t SampleV = 0; SampleV < SamplesPerSide; ++SampleV)
					{
						for (std::uint32_t SampleU = 0; SampleU < SamplesPerSide; ++SampleU)
						{
							// The sample pattern is a fixed `(i + 0.5) / N` grid: no jitter, no RNG, so two
							// builds of the same mesh produce the same surfels.
							const float LocalU = (static_cast<float>(SampleU) + 0.5f)
								/ static_cast<float>(SamplesPerSide);
							const float LocalV = (static_cast<float>(SampleV) + 0.5f)
								/ static_cast<float>(SamplesPerSide);
							const float SampleUWorld = Clustering.MinU
								+ (static_cast<float>(CellU) + LocalU) * VoxelSize;
							const float SampleVWorld = Clustering.MinV
								+ (static_cast<float>(CellV) + LocalV) * VoxelSize;

							const float Weight1 = ((SampleUWorld - Triangle.U[0])
													  * (Triangle.V[2] - Triangle.V[0])
												  - (Triangle.U[2] - Triangle.U[0])
													  * (SampleVWorld - Triangle.V[0]))
								* InvEdgeArea;
							const float Weight2 = ((Triangle.U[1] - Triangle.U[0])
													  * (SampleVWorld - Triangle.V[0])
												  - (SampleUWorld - Triangle.U[0])
													  * (Triangle.V[1] - Triangle.V[0]))
								* InvEdgeArea;
							const float Weight0 = 1.0f - Weight1 - Weight2;
							if (Weight0 < -1.0e-4f || Weight1 < -1.0e-4f || Weight2 < -1.0e-4f)
							{
								continue;
							}
							const float SampleW = Weight0 * Triangle.W[0] + Weight1 * Triangle.W[1]
								+ Weight2 * Triangle.W[2];
							// The z bucket grows AWAY from the viewer (UE's cluster basis maps local +z onto
							// `-ZAxis`), so the front-most surface lands in bucket 0.
							const float FloatBucket = (Clustering.MaxW - SampleW) * InvVoxel;
							const std::int32_t Bucket = (std::int32_t)(std::max)(0.0f, (std::min)(
								std::floor(FloatBucket), static_cast<float>(SizeW) - 1.0f));

							std::vector<FCardCellHit>& Hits = Cells[CellIndex];
							FCardCellHit* Target = nullptr;
							for (FCardCellHit& Hit : Hits)
							{
								if (Hit.CellW == static_cast<std::uint32_t>(Bucket))
								{
									Target = &Hit;
									break;
								}
							}
							if (Target == nullptr)
							{
								Hits.push_back(FCardCellHit{});
								Target = &Hits.back();
								Target->CellW = static_cast<std::uint32_t>(Bucket);
								Target->DepthMin = SampleW;
								Target->DepthMax = SampleW;
								Target->SourceTriangle = Triangle.SourceTriangle;
							}
							++Target->Samples;
							Target->FacingSum += (std::max)(0.0f, (std::min)(Triangle.FacingWeight, 1.0f));
							Target->DepthMin = (std::min)(Target->DepthMin, SampleW);
							Target->DepthMax = (std::max)(Target->DepthMax, SampleW);
						}
					}
				}
			}
		}

		// One surfel per `(cell, bucket)` hit, in a deterministic (cell, bucket) order.
		for (std::uint32_t CellV = 0; CellV < SizeV; ++CellV)
		{
			for (std::uint32_t CellU = 0; CellU < SizeU; ++CellU)
			{
				std::vector<FCardCellHit>& Hits =
					Cells[static_cast<std::size_t>(CellV) * SizeU + CellU];
				if (Hits.empty())
				{
					continue;
				}
				std::stable_sort(Hits.begin(), Hits.end(),
					[](const FCardCellHit& Lhs, const FCardCellHit& Rhs)
					{
						return Lhs.CellW < Rhs.CellW;
					});
				const std::uint32_t FrontZ = Hits.front().CellW;
				for (const FCardCellHit& Hit : Hits)
				{
					FCardSurfel Surfel;
					Surfel.CellU = CellU;
					Surfel.CellV = CellV;
					Surfel.CellW = Hit.CellW;
					Surfel.MinRayZ = FrontZ;
					Surfel.Coverage = static_cast<float>(Hit.Samples) / TotalSamples;
					const float MeanFacing = (Hit.Samples != 0u)
						? (Hit.FacingSum / static_cast<float>(Hit.Samples))
						: 0.0f;
					Surfel.Visibility = (std::max)(0.0f, (std::min)(MeanFacing, 1.0f));
					// UE weights the coverage by visibility (`WeightedCoverage = Coverage * (Visibility+1)`),
					// so a grazing surface contributes half of a facing one.
					Surfel.WeightedCoverage = Surfel.Coverage * (Surfel.Visibility + 1.0f);
					Surfel.DepthMin = Hit.DepthMin;
					Surfel.DepthMax = Hit.DepthMax;
					OutSurfels.push_back(Surfel);
				}
			}
		}
	}

	/// @brief One near-plane cluster (UE `BuildCluster` + `FSurfelCluster::AddSurfel`).
	///
	/// The rule is UE's, verbatim (`MeshCardRepresentationUtilities.cpp:232-240`):
	///
	///   `Surfel.CellW >= NearPlane && Surfel.MinRayZ <= NearPlane`
	///
	/// i.e. "the surface extends past this depth plane and its column is not occluded before it". At
	/// `NearPlane == 0` that is the whole front shell; at `NearPlane = k` it is the surfaces that only
	/// become visible once the front `k` cells are cut away -- exactly the concave step that needs its own
	/// card.
	static void BuildCluster(std::uint32_t Direction, std::uint32_t NearPlane,
		const std::vector<FCardSurfel>& Surfels, const std::vector<std::uint8_t>& Assigned,
		const FCardClusteringParams& Clustering, FCardCluster& Out)
	{
		Out = FCardCluster{};
		Out.Direction = Direction;
		Out.NearPlane = NearPlane;
		Out.Params    = Clustering;
		bool bAny = false;
		for (std::uint32_t Index = 0; Index < static_cast<std::uint32_t>(Surfels.size()); ++Index)
		{
			if (Assigned[Index] != 0u)
			{
				continue;
			}
			const FCardSurfel& Surfel = Surfels[Index];
			if (!(Surfel.CellW >= NearPlane && Surfel.MinRayZ <= NearPlane))
			{
				continue;
			}
			if (!bAny)
			{
				Out.MinU = Out.MaxU = Surfel.CellU;
				Out.MinV = Out.MaxV = Surfel.CellV;
				Out.DepthMin = Surfel.DepthMin;
				Out.DepthMax = Surfel.DepthMax;
				bAny = true;
			}
			Out.MinU = (std::min)(Out.MinU, Surfel.CellU);
			Out.MaxU = (std::max)(Out.MaxU, Surfel.CellU);
			Out.MinV = (std::min)(Out.MinV, Surfel.CellV);
			Out.MaxV = (std::max)(Out.MaxV, Surfel.CellV);
			Out.DepthMin = (std::min)(Out.DepthMin, Surfel.DepthMin);
			Out.DepthMax = (std::max)(Out.DepthMax, Surfel.DepthMax);
			Out.Coverage += Surfel.Coverage;
			Out.WeightedCoverage += Surfel.WeightedCoverage;
			++Out.ElementCount;
			Out.SurfelIndices.push_back(Index);
		}
		if (!bAny)
		{
			return;
		}
		// UE `FSurfelCluster::IsValid` (`:214-218`): the coverage threshold depends on whether this is the
		// OUTER cluster, and the density must clear `MinDensity / 3` on top of it.
		const float FaceArea = static_cast<float>((Out.MaxU - Out.MinU + 1u) * (Out.MaxV - Out.MinV + 1u));
		const float Density = (FaceArea > 0.0f) ? (Out.Coverage / FaceArea) : 0.0f;
		const float MinCoverage = (NearPlane == 0u) ? Clustering.MinOuterClusterCoverage
			: Clustering.MinClusterCoverage;
		Out.bValid = (Out.WeightedCoverage >= MinCoverage) && (Density > Clustering.MinDensityPerCluster);
	}

	/// @brief Marks a cluster's surfels assigned and appends it (UE `CommitCluster`).
	static void CommitCluster(FCardCluster&& Cluster, std::vector<std::uint8_t>& Assigned,
		std::vector<FCardCluster>& Clusters)
	{
		for (const std::uint32_t Index : Cluster.SurfelIndices)
		{
			if (Index < Assigned.size())
			{
				Assigned[Index] = 1u;
			}
		}
		Clusters.push_back(std::move(Cluster));
	}
};

} // namespace Maho::SurfaceCacheDetail
