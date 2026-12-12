/// @file
/// @brief `MathGeometryBoundaries` -- the numeric and geometric contracts `Math/IMath.h` promises,
///        including the degenerate inputs every one of them MUST survive.
///
/// Why these cases and not "sample a matrix and compare": each assertion pins a convention that a
/// renderer silently depends on -- Vulkan column-major layout, `Rz * Ry * Rx` Euler order, the
/// RIGHT-handed `-Z` forward view basis, and the reverse-Z `[0, 1]` depth range (`z_ndc == 1` at the
/// near plane, `0` at the far plane). A wrong sign or a transposed matrix does not fail to compile;
/// it produces a picture that is subtly wrong, which is exactly why it has to be asserted.
///
/// The second half is the boundary half: a zero axis, a zero quaternion, a zero scale, a
/// `LookAt` whose eye equals its target, a `LookAt` whose up is parallel to forward, and a
/// `Perspective` with a non-positive near plane / inverted far plane. Every one of them has a
/// documented fallback, and "documented" only stays true if a test fails when it disappears.
#include "TestFramework.h"

#include <Math/IMath.h>

#include <cmath>
#include <cstddef>

namespace
{

using namespace ::Maho;

constexpr float KTolerance = 1.0e-5f;

[[nodiscard]] bool NearlyEqual(float Left, float Right, float Tolerance = KTolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] bool NearlyEqual(const FVec2& Left, const FVec2& Right,
	float Tolerance = KTolerance) noexcept
{
	return NearlyEqual(Left.X, Right.X, Tolerance) && NearlyEqual(Left.Y, Right.Y, Tolerance);
}

[[nodiscard]] bool NearlyEqual(const FVec3& Left, const FVec3& Right,
	float Tolerance = KTolerance) noexcept
{
	return NearlyEqual(Left.X, Right.X, Tolerance) && NearlyEqual(Left.Y, Right.Y, Tolerance)
		&& NearlyEqual(Left.Z, Right.Z, Tolerance);
}

[[nodiscard]] bool IsFinite(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

[[nodiscard]] bool IsFinite(const FMat4& Value) noexcept
{
	for (const float Element : Value.M)
	{
		if (!std::isfinite(Element))
		{
			return false;
		}
	}
	return true;
}

/// @brief True when columns 0..2 are unit length and mutually orthogonal (a rotation basis).
[[nodiscard]] bool IsOrthonormalBasis(const FMat4& Value) noexcept
{
	const FVec3 AxisX{ Value.At(0, 0), Value.At(0, 1), Value.At(0, 2) };
	const FVec3 AxisY{ Value.At(1, 0), Value.At(1, 1), Value.At(1, 2) };
	const FVec3 AxisZ{ Value.At(2, 0), Value.At(2, 1), Value.At(2, 2) };

	if (!NearlyEqual(AxisX.Length(), 1.0f, 1.0e-4f) || !NearlyEqual(AxisY.Length(), 1.0f, 1.0e-4f)
		|| !NearlyEqual(AxisZ.Length(), 1.0f, 1.0e-4f))
	{
		return false;
	}
	return NearlyEqual(AxisX.Dot(AxisY), 0.0f, 1.0e-4f)
		&& NearlyEqual(AxisX.Dot(AxisZ), 0.0f, 1.0e-4f)
		&& NearlyEqual(AxisY.Dot(AxisZ), 0.0f, 1.0e-4f);
}

/// @brief Perspective divide of one view-space point, i.e. the depth the rasteriser would compare.
[[nodiscard]] float ProjectDepth(const FMat4& Projection, float ViewZ) noexcept
{
	const FVec4 Clip = Projection * FVec4(FVec3{ 0.0f, 0.0f, ViewZ }, 1.0f);
	return Clip.Z / Clip.W;
}

/// @brief Transforms all eight corners of an axis-aligned box and returns the enclosing box.
struct FBounds
{
	FVec3 Min{};
	FVec3 Max{};
};

[[nodiscard]] FBounds TransformBounds(const FMat4& Transform, const FVec3& Min, const FVec3& Max) noexcept
{
	FBounds Result{};
	bool    bFirstCorner = true;
	for (int CornerIndex = 0; CornerIndex < 8; ++CornerIndex)
	{
		const FVec3 Corner{
			((CornerIndex & 1) != 0) ? Max.X : Min.X,
			((CornerIndex & 2) != 0) ? Max.Y : Min.Y,
			((CornerIndex & 4) != 0) ? Max.Z : Min.Z };
		const FVec4  Projected = Transform * FVec4(Corner, 1.0f);
		const FVec3  Point{ Projected.X, Projected.Y, Projected.Z };

		if (bFirstCorner)
		{
			Result.Min      = Point;
			Result.Max      = Point;
			bFirstCorner    = false;
			continue;
		}
		Result.Min = FVec3{
			(Point.X < Result.Min.X) ? Point.X : Result.Min.X,
			(Point.Y < Result.Min.Y) ? Point.Y : Result.Min.Y,
			(Point.Z < Result.Min.Z) ? Point.Z : Result.Min.Z };
		Result.Max = FVec3{
			(Point.X > Result.Max.X) ? Point.X : Result.Max.X,
			(Point.Y > Result.Max.Y) ? Point.Y : Result.Max.Y,
			(Point.Z > Result.Max.Z) ? Point.Z : Result.Max.Z };
	}
	return Result;
}

void CheckQuaternionContract(::Maho::Test::FCaseContext& Context)
{
	// A quarter turn about +Z takes +X to +Y (right-handed, counter-clockwise looking down -Z).
	const FQuat QuarterTurn = FQuat::FromAxisAngle(FVec3{ 0.0f, 0.0f, 1.0f }, KPi * 0.5f);
	MAHO_TEST_CHECK(Context,
		NearlyEqual(QuarterTurn.RotateVector(FVec3{ 1.0f, 0.0f, 0.0f }), FVec3{ 0.0f, 1.0f, 0.0f }));

	// The quaternion and its column-major matrix must agree, otherwise CPU and GPU disagree.
	const FVec3 Samples[] = {
		FVec3{ 1.0f, 0.0f, 0.0f },
		FVec3{ 0.0f, 1.0f, 0.0f },
		FVec3{ 0.3f, -0.7f, 0.5f }
	};
	const FMat4 RotationMatrix = QuarterTurn.ToMat4();
	for (const FVec3& Sample : Samples)
	{
		const FVec4 ViaMatrix = RotationMatrix * FVec4(Sample, 0.0f);
		MAHO_TEST_CHECK(Context,
			NearlyEqual(FVec3{ ViaMatrix.X, ViaMatrix.Y, ViaMatrix.Z },
				QuarterTurn.RotateVector(Sample)));
	}

	// `FromEulerXYZ` and `MakeTRS`'s Euler overload must be the SAME rotation (`Rz * Ry * Rx`).
	const FVec3 Euler{ 0.3f, -0.5f, 0.9f };
	const FMat4 FromEuler   = FMat4::MakeTRS(FVec3{}, Euler, FVec3{ 1.0f, 1.0f, 1.0f });
	const FMat4 FromQuat    = FMat4::MakeTRS(FVec3{}, FQuat::FromEulerXYZ(Euler),
		FVec3{ 1.0f, 1.0f, 1.0f });
	for (int Element = 0; Element < 16; ++Element)
	{
		MAHO_TEST_CHECK_MSG(Context, NearlyEqual(FromEuler.M[Element], FromQuat.M[Element], 1.0e-4f),
			"Euler and quaternion TRS paths must produce the same matrix");
	}
}

void CheckViewAndProjectionContract(::Maho::Test::FCaseContext& Context)
{
	const FVec3 Eye{ 3.0f, 4.0f, 5.0f };
	const FVec3 Target{ 3.0f, 4.0f, 0.0f };
	const FVec3 Up{ 0.0f, 1.0f, 0.0f };

	const FMat4 View = FMat4::LookAt(Eye, Target, Up);
	MAHO_TEST_CHECK(Context, IsOrthonormalBasis(View));

	// The eye is the view-space origin, and the target lies on -Z: `-Z` is forward.
	const FVec4 EyeInView = View * FVec4(Eye, 1.0f);
	MAHO_TEST_CHECK(Context,
		NearlyEqual(FVec3{ EyeInView.X, EyeInView.Y, EyeInView.Z }, FVec3{}, 1.0e-4f));

	const FVec4 TargetInView = View * FVec4(Target, 1.0f);
	MAHO_TEST_CHECK(Context, NearlyEqual(TargetInView.Z, -5.0f, 1.0e-4f));
	MAHO_TEST_CHECK(Context, NearlyEqual(TargetInView.X, 0.0f, 1.0e-4f));

	// Vulkan reverse-Z: `z_ndc == 1` at the near plane, `z_ndc == 0` at the far plane, monotonic
	// between them. A pass that consumes this matrix clears depth to 0 and compares `Greater`.
	constexpr float NearZ = 0.1f;
	constexpr float FarZ  = 1000.0f;
	const FMat4     Projection = FMat4::Perspective(60.0f * KDegToRad, 16.0f / 9.0f, NearZ, FarZ);

	MAHO_TEST_CHECK(Context, IsFinite(Projection));
	MAHO_TEST_CHECK(Context, NearlyEqual(ProjectDepth(Projection, -NearZ), 1.0f, 1.0e-4f));
	MAHO_TEST_CHECK(Context, NearlyEqual(ProjectDepth(Projection, -FarZ), 0.0f, 1.0e-4f));

	const float MidDepth  = ProjectDepth(Projection, -10.0f);
	const float DeepDepth = ProjectDepth(Projection, -900.0f);
	MAHO_TEST_CHECK(Context, MidDepth > 0.0f && MidDepth < 1.0f);
	MAHO_TEST_CHECK(Context, DeepDepth > 0.0f && DeepDepth < 1.0f);
	MAHO_TEST_CHECK(Context, MidDepth > DeepDepth);

	// Vulkan's NDC is Y-down: `Perspective` negates `M[1][1]` on purpose.
	MAHO_TEST_CHECK(Context, Projection.At(1, 1) < 0.0f);
	// Column-major, `M[c * 4 + r]`: the focal term lives in column 0 / row 0, not row 0 / column 0.
	MAHO_TEST_CHECK(Context,
		NearlyEqual(Projection.At(0, 0), (1.0f / std::tan(0.5f * 60.0f * KDegToRad))
				/ (16.0f / 9.0f), 1.0e-4f));
}

void CheckBoundsTransformContract(::Maho::Test::FCaseContext& Context)
{
	const FVec3 BoxMin{ -1.0f, -2.0f, -3.0f };
	const FVec3 BoxMax{ 1.0f, 2.0f, 3.0f };
	const FMat4 Transform = FMat4::MakeTRS(FVec3{ 10.0f, 20.0f, 30.0f }, FVec3{},
		FVec3{ 2.0f, 3.0f, 4.0f });

	const FBounds Bounds = TransformBounds(Transform, BoxMin, BoxMax);
	MAHO_TEST_CHECK(Context, NearlyEqual(Bounds.Min, FVec3{ 8.0f, 14.0f, 18.0f }));
	MAHO_TEST_CHECK(Context, NearlyEqual(Bounds.Max, FVec3{ 12.0f, 26.0f, 42.0f }));
	MAHO_TEST_CHECK(Context, Bounds.Min.X <= Bounds.Max.X && Bounds.Min.Y <= Bounds.Max.Y
			&& Bounds.Min.Z <= Bounds.Max.Z);
}

/// @brief Every documented degenerate fallback: the mechanism must stay finite, never NaN.
void CheckDegenerateBoundaries(::Maho::Test::FCaseContext& Context)
{
	// A zero rotation axis yields the identity instead of a NaNs-filled quaternion.
	const FQuat NoAxis = FQuat::FromAxisAngle(FVec3{}, 1.0f);
	MAHO_TEST_CHECK(Context, NearlyEqual(NoAxis.RotateVector(FVec3{ 1.0f, 2.0f, 3.0f }),
								 FVec3{ 1.0f, 2.0f, 3.0f }));
	MAHO_TEST_CHECK(Context, NearlyEqual(NoAxis.W, 1.0f));

	// Normalising a zero (or near-zero) vector yields zero, which the Normalized() guards promise.
	MAHO_TEST_CHECK(Context, NearlyEqual(FVec3{}.Normalized(), FVec3{}));
	MAHO_TEST_CHECK(Context, NearlyEqual(FVec3{ 1.0e-9f, 0.0f, 0.0f }.Normalized(), FVec3{}));
	MAHO_TEST_CHECK(Context, NearlyEqual(FVec2{}.Normalized(), FVec2{}));

	// Normalising a zero quaternion yields the identity (a zero-length quaternion is not a rotation).
	const FQuat ZeroQuat = FQuat{ 0.0f, 0.0f, 0.0f, 0.0f }.Normalized();
	MAHO_TEST_CHECK(Context, NearlyEqual(ZeroQuat.W, 1.0f));
	MAHO_TEST_CHECK(Context, NearlyEqual(FVec3{ ZeroQuat.X, ZeroQuat.Y, ZeroQuat.Z }, FVec3{}));

	// Eye == target: the forward vector degenerates, so the basis falls back to `-Z` and stays valid.
	const FMat4 DegenerateForward = FMat4::LookAt(FVec3{ 1.0f, 2.0f, 3.0f }, FVec3{ 1.0f, 2.0f, 3.0f },
		FVec3{ 0.0f, 1.0f, 0.0f });
	MAHO_TEST_CHECK(Context, IsFinite(DegenerateForward));
	MAHO_TEST_CHECK(Context, IsOrthonormalBasis(DegenerateForward));

	// Up parallel to forward: the side vector degenerates, so a stable orthogonal basis is chosen.
	const FMat4 DegenerateUp
		= FMat4::LookAt(FVec3{}, FVec3{ 0.0f, 0.0f, -1.0f }, FVec3{ 0.0f, 0.0f, -1.0f });
	MAHO_TEST_CHECK(Context, IsFinite(DegenerateUp));
	MAHO_TEST_CHECK(Context, IsOrthonormalBasis(DegenerateUp));

	// Non-positive near plane AND an inverted far plane: both clamp, and reverse-Z still holds.
	const FMat4 Sanitised = FMat4::Perspective(0.0f, 0.0f, -1.0f, -5.0f);
	MAHO_TEST_CHECK(Context, IsFinite(Sanitised));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(ProjectDepth(Sanitised, -0.001f), 1.0f, 1.0e-4f),
		"the near-plane fallback is 0.001 when NearZ <= 0");
	MAHO_TEST_CHECK(Context, NearlyEqual(ProjectDepth(Sanitised, -1.001f), 0.0f, 1.0e-4f));

	// `FarZ == NearZ` would divide by zero; the fallback is `NearZ + 1`.
	const FMat4 CoincidentPlanes = FMat4::Perspective(60.0f * KDegToRad, 1.0f, 0.1f, 0.1f);
	MAHO_TEST_CHECK(Context, IsFinite(CoincidentPlanes));
	MAHO_TEST_CHECK(Context, NearlyEqual(ProjectDepth(CoincidentPlanes, -0.1f), 1.0f, 1.0e-4f));
	MAHO_TEST_CHECK(Context, NearlyEqual(ProjectDepth(CoincidentPlanes, -1.1f), 0.0f, 1.0e-4f));

	// A zero scale collapses the box onto the translation: no NaN, zero extent.
	const FMat4 ZeroScale = FMat4::MakeTRS(FVec3{ 10.0f, 20.0f, 30.0f }, FVec3{}, FVec3{});
	const FBounds Collapsed = TransformBounds(ZeroScale, FVec3{ -1.0f, -1.0f, -1.0f },
		FVec3{ 1.0f, 1.0f, 1.0f });
	MAHO_TEST_CHECK(Context, IsFinite(Collapsed.Min) && IsFinite(Collapsed.Max));
	MAHO_TEST_CHECK(Context, NearlyEqual(Collapsed.Min, FVec3{ 10.0f, 20.0f, 30.0f }));
	MAHO_TEST_CHECK(Context, NearlyEqual(Collapsed.Max, FVec3{ 10.0f, 20.0f, 30.0f }));
}

void RunMathGeometryBoundaries(::Maho::Test::FCaseContext& Context)
{
	CheckQuaternionContract(Context);
	CheckViewAndProjectionContract(Context);
	CheckBoundsTransformContract(Context);
	CheckDegenerateBoundaries(Context);
}

} // namespace

MAHO_TEST_CASE("Math.GeometryBoundaries", RunMathGeometryBoundaries)
