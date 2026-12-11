/// @file
/// @brief The fixed-point software rasteriser + VisBuffer64 + HW/SW raster split of the GPU-driven path
///        (W3-4: NM-10 / NM-16), as a pure-CPU reference with the exact arithmetic the compute kernel runs.
///
/// WHAT THIS REPLACES
///   Maho had exactly ONE rasterisation path: hardware, one draw per visible cluster (`GPUDriven.VisBuffer`
///   draws an IDENTITY index buffer so a vertex pull can rebuild the triangle). A cluster whose triangles
///   project to less than a pixel still pays a full primitive setup and a full 2x2 quad, which is the reason
///   the far-field cost curve never flattens. UE splits the stream instead (`NaniteClusterCulling.usf:313-338`):
///   a cluster whose `ProjectedEdgeScale` is below `EdgeLength * LODScaleHW` goes to the SOFTWARE bucket, where
///   one `SetupTriangle` + one scanline loop covers the whole cluster.
///
/// THE TWO HALVES, AND WHY BOTH LIVE HERE
///   * `FRasterTriSetup` / `SetupTriangleCpu` is the fixed-point `SetupTriangle` port
///     (`Engine/Shaders/Private/Nanite/NaniteRasterizer.ush:5-130`): 8.8 / 8.16 subpixel edge functions, the
///     one-expression Top-Left fill rule, the analytic barycentric gradients and the depth plane. Its
///     arithmetic is LOSSLESS in binary32 for the same reason UE's is: the subpixel scale is a power of two
///     (256), so the divisions are exponent shifts and the CPU twin can be compared bit-for-bit with the GPU.
///   * `PackVisBuffer64` / `UnpackVisBuffer64` is the 64-bit visibility record: `(floatBitsToUint(Depth) << 32)
///     | VisId32`, resolved with an ATOMIC MAX. Reverse-Z means a LARGER depth is NEARER, so `atomicMax` keeps
///     the nearest fragment without a depth buffer or a read-modify-write of two words -- the same trick as
///     UE's `NANITE_VISBUFFER_FORMAT64` (there it is a 64-bit atomic, here it is the storage-buffer twin).
///
/// PORTED FROM UE 5.6 (read-only; never modified)
///   - `NaniteRasterizer.ush:5-130` (`FRasterTri`, `SetupTriangle`), `:132-300` (Rect / Scanline strategies).
///   - `NaniteClusterCulling.usf:313-338` (`SmallEnoughToDraw`, the HW/SW decision).
#pragma once

#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>

namespace Maho
{

/// @brief Subpixel samples per pixel of the fixed-point rasteriser (UE's `NANITE_SUBPIXEL_SAMPLES`).
///
/// 256 is a POWER OF TWO on purpose: every `/ 256` and `* 256` in the setup is a lossless exponent change, so
/// the fixed-point edge constants are exact in binary32 and the CPU twin below is bit-comparable.
inline constexpr std::int32_t KGPUDrivenSubpixelSamples = 256;

/// @brief The largest triangle edge (in subpixel units) the `Rect` strategy rasterises before clamping.
///
/// UE limits `MaxPixel` to `MinPixel + 63` (`NaniteRasterizer.ush:73`) because the strategy assumes the
/// triangle is small; the clamp is what keeps a degenerate huge triangle from stalling one workgroup.
inline constexpr std::int32_t KGPUDrivenMaxRasterPixels = 64;

/// @brief Second word of the VisBuffer64: which draw the pixel came from (`0` = empty / sky).
struct FGPUDrivenVisId
{
	/// @brief The instance slot (`0` means "no geometry"; a real instance is stored as `InstanceId + 1`).
	std::uint32_t InstanceId = 0;

	/// @brief The triangle index inside the cluster (`0 .. IndexCount/3`).
	std::uint32_t TriangleId = 0;

	[[nodiscard]] constexpr bool IsEmpty() const noexcept { return InstanceId == 0u; }
};

/// @brief Packs the 64-bit visibility record: `(DepthBits << 32) | VisId32`.
///
/// `Depth` is the REVERSE-Z clip depth (`1` = near, `0` = far), so the packed word is monotone in nearness and
/// an `atomicMax` resolves the pixel. `VisId32` follows UE's packing (`NaniteCullRaster.cpp`: a 32-bit id that
/// the shading pass turns into `(range, triangle)`); here it is kept opaque and produced by
/// `PackVisId32` so a consumer never invents its own bit split.
[[nodiscard]] inline std::uint64_t PackVisBuffer64(float ReverseZDepth, std::uint32_t VisId32) noexcept
{
	const float Clamped = (std::min)((std::max)(ReverseZDepth, 0.0f), 1.0f);
	union
	{
		float         AsFloat;
		std::uint32_t AsBits;
	} Punner{ Clamped };
	return (static_cast<std::uint64_t>(Punner.AsBits) << 32) | static_cast<std::uint64_t>(VisId32);
}

/// @brief The depth half of `PackVisBuffer64` (`1` = near, `0` = far).
[[nodiscard]] inline float UnpackVisBuffer64Depth(std::uint64_t Packed) noexcept
{
	union
	{
		std::uint32_t AsBits;
		float         AsFloat;
	} Punner{ static_cast<std::uint32_t>(Packed >> 32) };
	return Punner.AsFloat;
}

/// @brief The visibility half of `PackVisBuffer64`.
[[nodiscard]] inline std::uint32_t UnpackVisBuffer64VisId(std::uint64_t Packed) noexcept
{
	return static_cast<std::uint32_t>(Packed & 0xFFFFFFFFull);
}

/// @brief Packs `(InstanceId, TriangleId)` into the 32-bit visibility id.
///
/// Layout: low 20 bits = triangle id, high 12 bits = instance id (`+1`, so `0` stays "empty"). A cluster has at
/// most `KNanoMeshMaxClusterTriangles` triangles, and the instance cap is `2^18`, which does NOT fit in 12
/// bits -- a scene beyond 4095 instances must therefore use the `MeshId`-relative form the module publishes in
/// `FGPUDrivenVisInstanceMap` (the module logs and drops the id rather than truncating it silently).
inline constexpr std::uint32_t KGPUDrivenVisTriangleBits = 20u;
inline constexpr std::uint32_t KGPUDrivenVisInstanceBits = 12u;
inline constexpr std::uint32_t KGPUDrivenVisMaxInstances = (1u << KGPUDrivenVisInstanceBits) - 1u;
inline constexpr std::uint32_t KGPUDrivenVisMaxTriangles = (1u << KGPUDrivenVisTriangleBits) - 1u;

[[nodiscard]] inline std::uint32_t PackVisId32(std::uint32_t InstanceId, std::uint32_t TriangleId) noexcept
{
	if (InstanceId >= KGPUDrivenVisMaxInstances || TriangleId >= KGPUDrivenVisMaxTriangles)
	{
		return 0u; // an unrepresentable id is EMPTY, never a truncated one that shades another object
	}
	return ((InstanceId + 1u) << KGPUDrivenVisTriangleBits) | TriangleId;
}

/// @brief Unpacks the 32-bit visibility id (`InstanceId` is `~0u` for an empty pixel).
[[nodiscard]] inline FGPUDrivenVisId UnpackVisId32(std::uint32_t VisId32) noexcept
{
	FGPUDrivenVisId Id{};
	const std::uint32_t Instance = VisId32 >> KGPUDrivenVisTriangleBits;
	if (Instance == 0u)
	{
		Id.InstanceId = 0u;
		Id.TriangleId = 0u;
		return Id;
	}
	Id.InstanceId = Instance - 1u;
	Id.TriangleId = VisId32 & KGPUDrivenVisMaxTriangles;
	return Id;
}

/// @brief The fixed-point setup of one triangle (`FRasterTri`, `NaniteRasterizer.ush:5-26`).
///
/// `Edge01 = V0 - V1`, `Edge12 = V1 - V2`, `Edge20 = V2 - V0` are in SUBPIXEL units (4.8 fixed point relative
/// to the pixel grid). `C0/C1/C2` are the half-edge constants at the pixel centre, already divided by
/// `SubpixelSamples` and nudged by the Top-Left rule.
struct FRasterTriSetup
{
	std::int32_t MinPixelX = 0;
	std::int32_t MinPixelY = 0;
	std::int32_t MaxPixelX = -1;
	std::int32_t MaxPixelY = -1;

	FVec2 Edge01{};
	FVec2 Edge12{};
	FVec2 Edge20{};

	float C0 = 0.0f;
	float C1 = 0.0f;
	float C2 = 0.0f;

	/// @brief Multiply `(C0, C1, C2)` by this to get the normalized barycentrics (sum == 1).
	float BaryScale = 1.0f;

	/// @brief `x` = depth at the barycentric origin, `yz` = the `b1` / `b2` depth gradients.
	FVec3 DepthPlane{};

	/// @brief Perspective `1/w` per vertex.
	FVec3 InvW{};

	/// @brief Analytic barycentric gradients (`d/dx`, `d/dy`) -- what a 2x2 quad shares for derivatives.
	FVec3 BarycentricsDx{};
	FVec3 BarycentricsDy{};

	/// @brief `true` when the triangle covers at least one pixel inside the scissor.
	bool bValid = false;

	/// @brief `true` when the winding is back-facing (`DetXY >= 0`, `NaniteRasterizer.ush:46`).
	bool bBackFace = false;

	/// @brief `true` when the Top-Left fill rule was applied to a back-facing triangle by flipping it.
	bool bFlipped = false;
};

/// @brief `SetupTriangle` (`NaniteRasterizer.ush:28-130`) on the CPU, with identical arithmetic.
///
/// @param Vertices Three vertices in SUBPIXEL space: `xy = pixel * KGPUDrivenSubpixelSamples`, `z` = the
///                 Reverse-Z clip depth, `w` = `1/w` (the perspective divisor). This is exactly what the
///                 compute kernel builds from a projected cluster vertex.
/// @param ScissorMinX/ScissorMinY/ScissorMaxX/ScissorMaxY The INCLUSIVE scissor rectangle (pixels).
/// @param bCullBackFace `true` discards back-facing triangles instead of flipping them (two-sided == false).
[[nodiscard]] inline bool SetupTriangleCpu(const FVec4 (&Vertices)[3], std::int32_t ScissorMinX,
	std::int32_t ScissorMinY, std::int32_t ScissorMaxX, std::int32_t ScissorMaxY, bool bCullBackFace,
	FRasterTriSetup& Out) noexcept
{
	Out = FRasterTriSetup{};
	constexpr float SubpixelSamples = static_cast<float>(KGPUDrivenSubpixelSamples);

	Out.InvW = FVec3{ Vertices[0].W, Vertices[1].W, Vertices[2].W };

	const FVec2 Vert0{ Vertices[0].X, Vertices[0].Y };
	const FVec2 Vert1{ Vertices[1].X, Vertices[1].Y };
	const FVec2 Vert2{ Vertices[2].X, Vertices[2].Y };

	Out.Edge01 = Vert0 - Vert1;
	Out.Edge12 = Vert1 - Vert2;
	Out.Edge20 = Vert2 - Vert0;

	const float DetXY = Out.Edge01.Y * Out.Edge20.X - Out.Edge01.X * Out.Edge20.Y;
	Out.bBackFace = (DetXY >= 0.0f);
	if (bCullBackFace && Out.bBackFace)
	{
		Out.bValid = false;
		return false;
	}
	if (!bCullBackFace && Out.bBackFace)
	{
		Out.Edge01 = Out.Edge01 * -1.0f;
		Out.Edge12 = Out.Edge12 * -1.0f;
		Out.Edge20 = Out.Edge20 * -1.0f;
		Out.bFlipped = true;
	}

	// Bounding rect: round to the NEAREST pixel centre, then clamp to the scissor (UE `:61-77`).
	const float MinX = (std::min)((std::min)(Vert0.X, Vert1.X), Vert2.X);
	const float MinY = (std::min)((std::min)(Vert0.Y, Vert1.Y), Vert2.Y);
	const float MaxX = (std::max)((std::max)(Vert0.X, Vert1.X), Vert2.X);
	const float MaxY = (std::max)((std::max)(Vert0.Y, Vert1.Y), Vert2.Y);

	Out.MinPixelX = static_cast<std::int32_t>(
		std::floor((MinX + SubpixelSamples * 0.5f - 1.0f) / SubpixelSamples));
	Out.MinPixelY = static_cast<std::int32_t>(
		std::floor((MinY + SubpixelSamples * 0.5f - 1.0f) / SubpixelSamples));
	Out.MaxPixelX = static_cast<std::int32_t>(
		std::floor((MaxX - SubpixelSamples * 0.5f - 1.0f) / SubpixelSamples));
	Out.MaxPixelY = static_cast<std::int32_t>(
		std::floor((MaxY - SubpixelSamples * 0.5f - 1.0f) / SubpixelSamples));

	Out.MinPixelX = (std::max)(Out.MinPixelX, ScissorMinX);
	Out.MinPixelY = (std::max)(Out.MinPixelY, ScissorMinY);
	Out.MaxPixelX = (std::min)(Out.MaxPixelX, ScissorMaxX - 1);
	Out.MaxPixelY = (std::min)(Out.MaxPixelY, ScissorMaxY - 1);
	Out.MaxPixelX = (std::min)(Out.MaxPixelX, Out.MinPixelX + KGPUDrivenMaxRasterPixels - 1);
	Out.MaxPixelY = (std::min)(Out.MaxPixelY, Out.MinPixelY + KGPUDrivenMaxRasterPixels - 1);

	if (Out.MinPixelX > Out.MaxPixelX || Out.MinPixelY > Out.MaxPixelY)
	{
		Out.bValid = false;
		return false;
	}

	// Rebase off `MinPixel` with the half-pixel offset, so the edge constants are small numbers (UE `:79-86`).
	const FVec2 Base{ static_cast<float>(Out.MinPixelX) * SubpixelSamples + SubpixelSamples * 0.5f,
		static_cast<float>(Out.MinPixelY) * SubpixelSamples + SubpixelSamples * 0.5f };
	const FVec2 Local0 = Vert0 - Base;
	const FVec2 Local1 = Vert1 - Base;
	const FVec2 Local2 = Vert2 - Base;

	Out.C0 = Out.Edge12.Y * Local1.X - Out.Edge12.X * Local1.Y;
	Out.C1 = Out.Edge20.Y * Local2.X - Out.Edge20.X * Local2.Y;
	Out.C2 = Out.Edge01.Y * Local0.X - Out.Edge01.X * Local0.Y;

	// The barycentric normaliser is taken BEFORE the fill-convention nudge (afterwards the sum may be zero).
	const float CSum = Out.C0 + Out.C1 + Out.C2;
	if (!(std::fabs(CSum) > 1.0e-20f))
	{
		Out.bValid = false;
		return false;
	}
	const float ScaleToUnit = SubpixelSamples / CSum;

	// Top-Left fill rule, ONE expression per edge (UE `:99-101`): a pixel centre exactly on an edge belongs to
	// exactly one of two adjacent triangles, which is what removes the double-shaded / missing-pixel seam.
	Out.C0 -= (std::min)((std::max)(Out.Edge12.Y + (std::min)((std::max)(1.0f - Out.Edge12.X, 0.0f), 1.0f),
		0.0f), 1.0f);
	Out.C1 -= (std::min)((std::max)(Out.Edge20.Y + (std::min)((std::max)(1.0f - Out.Edge20.X, 0.0f), 1.0f),
		0.0f), 1.0f);
	Out.C2 -= (std::min)((std::max)(Out.Edge01.Y + (std::min)((std::max)(1.0f - Out.Edge01.X, 0.0f), 1.0f),
		0.0f), 1.0f);

	Out.C0 *= 1.0f / SubpixelSamples;
	Out.C1 *= 1.0f / SubpixelSamples;
	Out.C2 *= 1.0f / SubpixelSamples;

	Out.BaryScale     = ScaleToUnit;
	Out.BarycentricsDx = FVec3{ -Out.Edge12.Y, -Out.Edge20.Y, -Out.Edge01.Y } * ScaleToUnit;
	Out.BarycentricsDy = FVec3{ Out.Edge12.X, Out.Edge20.X, Out.Edge01.X } * ScaleToUnit;

	Out.DepthPlane = FVec3{ Vertices[0].Z, Vertices[1].Z - Vertices[0].Z, Vertices[2].Z - Vertices[0].Z };
	Out.DepthPlane.Y *= ScaleToUnit;
	Out.DepthPlane.Z *= ScaleToUnit;

	Out.bValid = true;
	return true;
}

/// @brief The Reverse-Z depth of a covered pixel given its two edge constants.
///
/// UE computes it exactly this way (`NaniteRasterizer.usf`): `DepthPlane.x + DepthPlane.y*C1 + DepthPlane.z*C2`,
/// where `C1`/`C2` are the already-scaled edge constants. No divide, no barycentric normalisation.
[[nodiscard]] inline float ComputeRasterDepth(const FRasterTriSetup& Tri, float C1, float C2) noexcept
{
	return Tri.DepthPlane.X + Tri.DepthPlane.Y * C1 + Tri.DepthPlane.Z * C2;
}

/// @brief The normalized barycentrics of a covered pixel (`BaryScale` turns the edge constants into weights).
[[nodiscard]] inline FVec3 ComputeRasterBarycentrics(const FRasterTriSetup& Tri, float C0, float C1,
	float C2) noexcept
{
	return FVec3{ C0, C1, C2 } * Tri.BaryScale;
}

/// @brief The `Rect` scan strategy (`NaniteRasterizer.ush:132-200`): walk rows, test once per row, step.
///
/// The callback receives `(pixelX, pixelY, C0, C1, C2)` and is responsible for its own atomic; the loop is the
/// reference behaviour a test compares the compute kernel against.
template <typename FWritePixel>
inline void RasterizeTriangleRect(const FRasterTriSetup& Tri, FWritePixel&& WritePixel)
{
	if (!Tri.bValid)
	{
		return;
	}
	float CY0 = Tri.C0;
	float CY1 = Tri.C1;
	float CY2 = Tri.C2;

	for (std::int32_t Y = Tri.MinPixelY; Y <= Tri.MaxPixelY; ++Y)
	{
		float CX0 = CY0;
		float CX1 = CY1;
		float CX2 = CY2;
		// One early-out per ROW: when all three edge values are negative no pixel of this row is covered, and
		// the row's leftmost covered pixel is unknown, so the row is skipped as a whole.
		if ((std::min)((std::min)(CX0, CX1), CX2) >= 0.0f)
		{
			WritePixel(Tri.MinPixelX, Y, CX0, CX1, CX2);
		}
		for (std::int32_t X = Tri.MinPixelX; X < Tri.MaxPixelX; ++X)
		{
			CX0 -= Tri.Edge12.Y;
			CX1 -= Tri.Edge20.Y;
			CX2 -= Tri.Edge01.Y;
			if ((std::min)((std::min)(CX0, CX1), CX2) >= 0.0f)
			{
				WritePixel(X + 1, Y, CX0, CX1, CX2);
			}
		}
		CY0 += Tri.Edge12.X;
		CY1 += Tri.Edge20.X;
		CY2 += Tri.Edge01.X;
	}
}

/// @brief `SmallEnoughToDraw`'s HW/SW decision (`NaniteClusterCulling.usf:313-338`): `true` = SOFTWARE.
///
/// `ProjectedEdgeScale` is the MINIMUM projected edge scale of the cluster (`GetProjectedEdgeScales().x`);
/// `EdgeLength` is the cluster's largest edge in OBJECT space. A cluster whose best-case on-screen edge is
/// shorter than `LODScaleHW * EdgeLength` cannot fill a pixel triangle properly, so it pays less in the SW
/// rasteriser. `bForceHw` is the UE `NANITE_RENDER_FLAG_FORCE_HW_RASTER` escape hatch.
[[nodiscard]] inline bool ShouldUseSoftwareRaster(float ProjectedEdgeScale, float EdgeLength,
	float LodScaleHW, bool bForceHw = false) noexcept
{
	if (bForceHw)
	{
		return false;
	}
	return ProjectedEdgeScale < LodScaleHW * std::fabs(EdgeLength);
}

/// @brief The largest edge of one triangle (object space) -- the `EdgeLength` the split compares against.
[[nodiscard]] inline float ComputeTriangleMaxEdgeLength(const FVec3& A, const FVec3& B,
	const FVec3& C) noexcept
{
	const float Ab = (B - A).Length();
	const float Bc = (C - B).Length();
	const float Ca = (A - C).Length();
	return (std::max)((std::max)(Ab, Bc), Ca);
}

/// @brief The largest edge over a cluster's triangle range (object space), or `0` for an empty range.
[[nodiscard]] inline float ComputeClusterMaxEdgeLength(std::span<const FVec3> Positions,
	std::span<const std::uint32_t> Indices) noexcept
{
	if (Indices.size() < 3u || Positions.empty())
	{
		return 0.0f;
	}
	float MaxEdge = 0.0f;
	const std::size_t Triangles = Indices.size() / 3u;
	for (std::size_t Triangle = 0; Triangle < Triangles; ++Triangle)
	{
		const std::uint32_t I0 = Indices[Triangle * 3u + 0u];
		const std::uint32_t I1 = Indices[Triangle * 3u + 1u];
		const std::uint32_t I2 = Indices[Triangle * 3u + 2u];
		if (I0 >= Positions.size() || I1 >= Positions.size() || I2 >= Positions.size())
		{
			continue;
		}
		MaxEdge = (std::max)(MaxEdge, ComputeTriangleMaxEdgeLength(Positions[I0], Positions[I1], Positions[I2]));
	}
	return MaxEdge;
}

} // namespace Maho
