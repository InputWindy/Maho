/// @file
/// @brief The DECAL pass's projection math, as pure CPU functions: the exact inverse of the camera's
///        `ViewProj`, the Reverse-Z world-position reconstruction the fragment stage performs, and the
///        framebuffer-space orientation test the `CullMode` / `FrontFace` pair is built on.
///
/// WHY THESE ARE PUBLIC AND HEADER-ONLY. Each of the three is a place where a sign error is INVISIBLE: a
/// wrong inverse reconstructs a world position somewhere else (the decal lands on a different wall, or
/// nowhere), a wrong orientation rule culls the very faces the pass needs (every decal disappears with no
/// error), and neither produces a validation message. A GPU-only implementation of them can therefore be
/// wrong for as long as nobody looks at a reference frame. As header-only CPU twins they are gradeable
/// before a device exists, and `GPUDrivenModule.cpp` calls THIS inverse instead of carrying a copy, so the
/// function a test asserts is the function the pass ships.
///
/// Everything here is `Math` + `<cstdint>` / `<cmath>` only: no RHI type, no service, no `.lib`.
#pragma once

#include <Math/IMath.h>

#include <cmath>
#include <cstdint>

namespace Maho
{

/// @brief `inverse(Matrix)` in `double` accumulation, returned as the column-major `FMat4` the shaders take.
///
/// The classic adjugate / cofactor expansion, computed from `double` copies of the 16 floats: a Reverse-Z
/// projection's third row is `1e-4`-sized next to a `1.0` in the same matrix, and a float-precision inverse
/// of it loses the near plane. The pivot test is RELATIVE to the matrix's own scale (not an absolute
/// epsilon), so a large-world `ViewProj` with a huge translation column still inverts, and a genuinely
/// degenerate matrix still falls back to `Identity` instead of producing NaNs that would poison every
/// reconstructed world position in the frame.
///
/// Returns `Identity` for a singular input: the decal pass then reconstructs nothing rather than drawing
/// garbage, which is the same contract as the `abs(WorldH.w) > 1e-9` guard in the fragment stage.
[[nodiscard]] inline FMat4 InvertDecalViewProjCpu(const FMat4& Matrix) noexcept
{
	const double A[16] = {
		Matrix.At(0, 0), Matrix.At(0, 1), Matrix.At(0, 2), Matrix.At(0, 3),
		Matrix.At(1, 0), Matrix.At(1, 1), Matrix.At(1, 2), Matrix.At(1, 3),
		Matrix.At(2, 0), Matrix.At(2, 1), Matrix.At(2, 2), Matrix.At(2, 3),
		Matrix.At(3, 0), Matrix.At(3, 1), Matrix.At(3, 2), Matrix.At(3, 3) };

	double C[16];
	C[0]  =  (A[5] * (A[10] * A[15] - A[14] * A[11]) - A[9] * (A[6] * A[15] - A[14] * A[7])
			+ A[13] * (A[6] * A[11] - A[10] * A[7]));
	C[1]  = -(A[1] * (A[10] * A[15] - A[14] * A[11]) - A[9] * (A[2] * A[15] - A[14] * A[3])
			+ A[13] * (A[2] * A[11] - A[10] * A[3]));
	C[2]  =  (A[1] * (A[6] * A[15] - A[14] * A[7]) - A[5] * (A[2] * A[15] - A[14] * A[3])
			+ A[13] * (A[2] * A[7] - A[6] * A[3]));
	C[3]  = -(A[1] * (A[6] * A[11] - A[10] * A[7]) - A[5] * (A[2] * A[11] - A[10] * A[3])
			+ A[9] * (A[2] * A[7] - A[6] * A[3]));
	C[4]  = -(A[4] * (A[10] * A[15] - A[14] * A[11]) - A[8] * (A[6] * A[15] - A[14] * A[7])
			+ A[12] * (A[6] * A[11] - A[10] * A[7]));
	C[5]  =  (A[0] * (A[10] * A[15] - A[14] * A[11]) - A[8] * (A[2] * A[15] - A[14] * A[3])
			+ A[12] * (A[2] * A[11] - A[10] * A[3]));
	C[6]  = -(A[0] * (A[6] * A[15] - A[14] * A[7]) - A[4] * (A[2] * A[15] - A[14] * A[3])
			+ A[12] * (A[2] * A[7] - A[6] * A[3]));
	C[7]  =  (A[0] * (A[6] * A[11] - A[10] * A[7]) - A[4] * (A[2] * A[11] - A[10] * A[3])
			+ A[8] * (A[2] * A[7] - A[6] * A[3]));
	C[8]  =  (A[4] * (A[9] * A[15] - A[13] * A[11]) - A[8] * (A[5] * A[15] - A[13] * A[7])
			+ A[12] * (A[5] * A[11] - A[9] * A[7]));
	C[9]  = -(A[0] * (A[9] * A[15] - A[13] * A[11]) - A[8] * (A[1] * A[15] - A[13] * A[3])
			+ A[12] * (A[1] * A[11] - A[9] * A[3]));
	C[10] =  (A[0] * (A[5] * A[15] - A[13] * A[7]) - A[4] * (A[1] * A[15] - A[13] * A[3])
			+ A[12] * (A[1] * A[7] - A[5] * A[3]));
	C[11] = -(A[0] * (A[5] * A[11] - A[9] * A[7]) - A[4] * (A[1] * A[11] - A[9] * A[3])
			+ A[8] * (A[1] * A[7] - A[5] * A[3]));
	C[12] = -(A[4] * (A[9] * A[14] - A[13] * A[10]) - A[8] * (A[5] * A[14] - A[13] * A[6])
			+ A[12] * (A[5] * A[10] - A[9] * A[6]));
	C[13] =  (A[0] * (A[9] * A[14] - A[13] * A[10]) - A[8] * (A[1] * A[14] - A[13] * A[2])
			+ A[12] * (A[1] * A[10] - A[9] * A[2]));
	C[14] = -(A[0] * (A[5] * A[14] - A[13] * A[6]) - A[4] * (A[1] * A[14] - A[13] * A[2])
			+ A[12] * (A[1] * A[6] - A[5] * A[2]));
	C[15] =  (A[0] * (A[5] * A[10] - A[9] * A[6]) - A[4] * (A[1] * A[10] - A[9] * A[2])
			+ A[8] * (A[1] * A[6] - A[5] * A[2]));

	const double Determinant = A[0] * C[0] + A[1] * C[4] + A[2] * C[8] + A[3] * C[12];
	double       Scale       = 0.0;
	for (int Index = 0; Index < 16; ++Index)
	{
		Scale = (std::max)(Scale, std::fabs(A[Index]));
	}
	if (!(std::fabs(Determinant) > 1.0e-12 * (std::max)(Scale * Scale * Scale, 1.0e-30)))
	{
		return FMat4::Identity();
	}
	const double Inverse = 1.0 / Determinant;
	FMat4        Result{};
	for (int Col = 0; Col < 4; ++Col)
	{
		for (int Row = 0; Row < 4; ++Row)
		{
			// `C` above is already the ADJUGATE in column-major order (the classic `gluInvertMatrix`
			// arrangement), so the scaled matrix is the inverse with no further transpose.
			Result.At(Col, Row) = static_cast<float>(C[Col * 4 + Row] * Inverse);
		}
	}
	return Result;
}

/// @brief The world position the decal fragment stage reconstructs, mirrored in `double`.
///
/// The GLSL is `WorldH = InvViewProj * vec4(Uv * 2 - 1, RawDepth, 1)` then `WorldH.xyz / WorldH.w`, with
/// `Uv = gl_FragCoord.xy / Extent` -- i.e. `Uv` is TOP-LEFT origin because the framebuffer's Y grows down
/// (`At(1, 1) < 0` and a positive-height viewport, see `FMat4::Perspective`). Both the `Uv * 2 - 1`
/// mapping and that origin convention are reproduced here so the twin cannot disagree with the shader about
/// which screen corner is which.
///
/// @param UvX      `gl_FragCoord.x / Width`  (`0` at the LEFT edge).
/// @param UvY      `gl_FragCoord.y / Height` (`0` at the TOP edge, Vulkan's framebuffer Y).
/// @param RawDepth The sample of the Reverse-Z `D32_SFloat` depth (`1` = near, `0` = far).
[[nodiscard]] inline FVec3 DecalReconstructWorldPosition(const FMat4& InvViewProj, double UvX, double UvY,
	double RawDepth) noexcept
{
	const double NdcX = UvX * 2.0 - 1.0;
	const double NdcY = UvY * 2.0 - 1.0;
	const double X = static_cast<double>(InvViewProj.At(0, 0)) * NdcX
		+ static_cast<double>(InvViewProj.At(1, 0)) * NdcY
		+ static_cast<double>(InvViewProj.At(2, 0)) * RawDepth
		+ static_cast<double>(InvViewProj.At(3, 0));
	const double Y = static_cast<double>(InvViewProj.At(0, 1)) * NdcX
		+ static_cast<double>(InvViewProj.At(1, 1)) * NdcY
		+ static_cast<double>(InvViewProj.At(2, 1)) * RawDepth
		+ static_cast<double>(InvViewProj.At(3, 1));
	const double Z = static_cast<double>(InvViewProj.At(0, 2)) * NdcX
		+ static_cast<double>(InvViewProj.At(1, 2)) * NdcY
		+ static_cast<double>(InvViewProj.At(2, 2)) * RawDepth
		+ static_cast<double>(InvViewProj.At(3, 2));
	const double W = static_cast<double>(InvViewProj.At(0, 3)) * NdcX
		+ static_cast<double>(InvViewProj.At(1, 3)) * NdcY
		+ static_cast<double>(InvViewProj.At(2, 3)) * RawDepth
		+ static_cast<double>(InvViewProj.At(3, 3));
	if (!(std::fabs(W) > 1.0e-12))
	{
		return FVec3{};
	}
	return FVec3{ static_cast<float>(X / W), static_cast<float>(Y / W), static_cast<float>(Z / W) };
}

/// @brief Projects a world point into FRAMEBUFFER coordinates (`0..Width` x `0..Height`, Y DOWN).
///
/// Returns `false` for a point on or behind the near plane (`w <= 0`), which is exactly where the hardware
/// would clip the triangle anyway. The mapping is the one `SetViewport(0, 0, W, H)` with `H > 0` performs:
/// `x = (ndc.x * 0.5 + 0.5) * W` and `y = (ndc.y * 0.5 + 0.5) * H`, with Vulkan's Y-down NDC, so NDC `-1`
/// is the TOP edge.
[[nodiscard]] inline bool DecalProjectToFramebuffer(const FMat4& ViewProj, const FVec3& World,
	float Width, float Height, float& OutX, float& OutY) noexcept
{
	const double X = static_cast<double>(ViewProj.At(0, 0)) * World.X
		+ static_cast<double>(ViewProj.At(1, 0)) * World.Y
		+ static_cast<double>(ViewProj.At(2, 0)) * World.Z
		+ static_cast<double>(ViewProj.At(3, 0));
	const double Y = static_cast<double>(ViewProj.At(0, 1)) * World.X
		+ static_cast<double>(ViewProj.At(1, 1)) * World.Y
		+ static_cast<double>(ViewProj.At(2, 1)) * World.Z
		+ static_cast<double>(ViewProj.At(3, 1));
	const double W = static_cast<double>(ViewProj.At(0, 3)) * World.X
		+ static_cast<double>(ViewProj.At(1, 3)) * World.Y
		+ static_cast<double>(ViewProj.At(2, 3)) * World.Z
		+ static_cast<double>(ViewProj.At(3, 3));
	if (!(W > 1.0e-12))
	{
		return false;
	}
	OutX = static_cast<float>((X / W * 0.5 + 0.5) * static_cast<double>(Width));
	OutY = static_cast<float>((Y / W * 0.5 + 0.5) * static_cast<double>(Height));
	return true;
}

/// @brief The SIGNED area of a triangle in framebuffer coordinates (`0.5 * sum of cross products`).
///
/// The sign is the whole `FrontFace` question, and it is a property of the FRAMEBUFFER space, not of world
/// space: Vulkan decides facing from the signed area of the vertices as they land in the framebuffer, whose
/// Y grows DOWN here. Measured on this engine's own matrices (see `Samples/Sandbox`'s decal block), the
/// relation for `FrontFace = CounterClockwise` is
///
///     a triangle that geometrically FACES the camera  =>  area < 0  =>  classified FRONT  =>  culled by
///                                                                          `CullMode::Front`
///     a triangle that faces AWAY from the camera      =>  area > 0  =>  classified BACK   =>  kept
///
/// which is exactly the pairing the decal pass wants (it draws the box's far side), and it is the same
/// convention the RHI's inverted-hull outline pass relies on.
[[nodiscard]] inline float DecalFramebufferArea(float X0, float Y0, float X1, float Y1, float X2, float Y2) noexcept
{
	return 0.5f * ((X0 * Y1 - X1 * Y0) + (X1 * Y2 - X2 * Y1) + (X2 * Y0 - X0 * Y2));
}

/// @brief The decal's LOCAL position -> its raw atlas UV, exactly as UE 5.6 computes it.
///
/// `Engine/Shaders/Private/DeferredDecal.usf:157-163`:
/// ```
/// float3 DecalVector = OSPosition * 0.5f + 0.5f;
/// float3 SwizzlePos  = DecalVector.zyx;      // so the plane is (UE-local Z, UE-local Y)
/// float2 DecalUVs    = SwizzlePos.xy;        // U = UE-local Z, V = UE-local Y
/// ```
/// With the converter's permutation `positionToMaho(ue) = (ue.y, ue.z, -ue.x)` applied to the rotation AND
/// to `DecalSize`, `LocalUE.z == LocalMaho.y` and `LocalUE.y == LocalMaho.x`, so in the Maho frame the two
/// components are:
///
///     u = 0.5 + LocalPos.y / (2 * HalfExtent.y)
///     v = 0.5 + LocalPos.x / (2 * HalfExtent.x)
///
/// This is the CPU TWIN of the fragment stage's `const vec2 DecalUv = ...`; `Samples/Sandbox` grades it and
/// asserts the shipped GLSL carries the same expression, so a shader that silently reverts to the old
/// `U = LocalPos.x` / `V = 0.5 - LocalPos.y` convention (the 90-degree roll on every wall sign) fails.
///
/// @param LocalPos    A point in the decal box's own frame (metres; `z` = the projection axis).
/// @param HalfExtent  The box's own half extents (`x`/`y` = the projection plane, `z` = depth).
/// @return `{u, v}` in `[0, 1]` inside the authored box (`0,0` = the image's top-left).
[[nodiscard]] inline FVec2 DecalLocalUvCpu(const FVec3& LocalPos, const FVec3& HalfExtent) noexcept
{
	// The same floor the fragment stage applies (`max(HalfExtent, 1e-5)`): a zero extent must not divide
	// by zero and produce an infinity that propagates into the atlas sample.
	const float Hx = (HalfExtent.X > 1.0e-5f) ? HalfExtent.X : 1.0e-5f;
	const float Hy = (HalfExtent.Y > 1.0e-5f) ? HalfExtent.Y : 1.0e-5f;
	return FVec2{ LocalPos.Y / (2.0f * Hy) + 0.5f, LocalPos.X / (2.0f * Hx) + 0.5f };
}

} // namespace Maho