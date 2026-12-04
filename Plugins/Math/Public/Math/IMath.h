/// @file
/// @brief Minimal self-contained C++20 math library: `FVec2` / `FVec3` / `FVec4` / `FQuat` / `FMat4` /
///        `FTransform`. Zero third-party dependency (no GLM, no DirectXMath, no Vulkan headers).
/// @note Conventions (Vulkan friendly, right-handed, column-major):
///       - World space: right-handed, `+X` right, `+Y` up, `-Z` forward (the camera looks down `-Z`).
///       - Clip space depth: `[0, 1]` (Vulkan NDC, not the OpenGL `[-1, 1]` range).
///       - `FMat4` stores columns contiguously: column `c`, row `r` lives at `M[c * 4 + r]`, so the
///         raw `float[16]` can be memcpy'd straight into a GLSL `mat4`, a push constant block or a UBO
///         with no transpose.
///       - `Perspective` negates `M[1][1]` so the produced matrix matches Vulkan's Y-down NDC.
#pragma once

#include <cmath>
#include <type_traits>

namespace Maho
{

/// @brief π as a `float` (the engine's single precision convention).
inline constexpr float KPi = 3.14159265358979323846f;

/// @brief 2π as a `float`.
inline constexpr float KTwoPi = 6.28318530717958647692f;

/// @brief Degrees -> radians multiplier.
inline constexpr float KDegToRad = KPi / 180.0f;

/// @brief Radians -> degrees multiplier.
inline constexpr float KRadToDeg = 180.0f / KPi;

/// @brief Absolute epsilon used by the `Normalized()` / degeneracy guards.
inline constexpr float KMathEpsilon = 1e-6f;

/// @brief Squared-length epsilon (avoids a `sqrt` when testing a vector for degeneracy).
inline constexpr float KMathEpsilonSq = KMathEpsilon * KMathEpsilon;

/// @brief Two-component float vector.
struct FVec2
{
	float X = 0.0f;
	float Y = 0.0f;

	[[nodiscard]] constexpr FVec2 operator+(const FVec2& Rhs) const noexcept
	{
		return FVec2{ X + Rhs.X, Y + Rhs.Y };
	}

	[[nodiscard]] constexpr FVec2 operator-(const FVec2& Rhs) const noexcept
	{
		return FVec2{ X - Rhs.X, Y - Rhs.Y };
	}

	[[nodiscard]] constexpr FVec2 operator-() const noexcept
	{
		return FVec2{ -X, -Y };
	}

	[[nodiscard]] constexpr FVec2 operator*(float Scalar) const noexcept
	{
		return FVec2{ X * Scalar, Y * Scalar };
	}

	[[nodiscard]] constexpr FVec2 operator/(float Scalar) const noexcept
	{
		return FVec2{ X / Scalar, Y / Scalar };
	}

	constexpr FVec2& operator+=(const FVec2& Rhs) noexcept
	{
		X += Rhs.X;
		Y += Rhs.Y;
		return *this;
	}

	constexpr FVec2& operator-=(const FVec2& Rhs) noexcept
	{
		X -= Rhs.X;
		Y -= Rhs.Y;
		return *this;
	}

	constexpr FVec2& operator*=(float Scalar) noexcept
	{
		X *= Scalar;
		Y *= Scalar;
		return *this;
	}

	constexpr FVec2& operator/=(float Scalar) noexcept
	{
		X /= Scalar;
		Y /= Scalar;
		return *this;
	}

	[[nodiscard]] constexpr float Dot(const FVec2& Rhs) const noexcept
	{
		return X * Rhs.X + Y * Rhs.Y;
	}

	[[nodiscard]] constexpr float LengthSq() const noexcept
	{
		return X * X + Y * Y;
	}

	[[nodiscard]] float Length() const noexcept
	{
		return std::sqrt(LengthSq());
	}

	/// @brief Returns the unit vector, or `{0, 0}` for a (near-)zero vector.
	[[nodiscard]] FVec2 Normalized() const noexcept
	{
		const float Len = Length();
		if (!(Len > KMathEpsilon))
		{
			return FVec2{};
		}
		const float Inv = 1.0f / Len;
		return FVec2{ X * Inv, Y * Inv };
	}
};

/// @brief Three-component float vector.
struct FVec3
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;

	[[nodiscard]] constexpr FVec3 operator+(const FVec3& Rhs) const noexcept
	{
		return FVec3{ X + Rhs.X, Y + Rhs.Y, Z + Rhs.Z };
	}

	[[nodiscard]] constexpr FVec3 operator-(const FVec3& Rhs) const noexcept
	{
		return FVec3{ X - Rhs.X, Y - Rhs.Y, Z - Rhs.Z };
	}

	[[nodiscard]] constexpr FVec3 operator-() const noexcept
	{
		return FVec3{ -X, -Y, -Z };
	}

	[[nodiscard]] constexpr FVec3 operator*(float Scalar) const noexcept
	{
		return FVec3{ X * Scalar, Y * Scalar, Z * Scalar };
	}

	[[nodiscard]] constexpr FVec3 operator/(float Scalar) const noexcept
	{
		return FVec3{ X / Scalar, Y / Scalar, Z / Scalar };
	}

	constexpr FVec3& operator+=(const FVec3& Rhs) noexcept
	{
		X += Rhs.X;
		Y += Rhs.Y;
		Z += Rhs.Z;
		return *this;
	}

	constexpr FVec3& operator-=(const FVec3& Rhs) noexcept
	{
		X -= Rhs.X;
		Y -= Rhs.Y;
		Z -= Rhs.Z;
		return *this;
	}

	constexpr FVec3& operator*=(float Scalar) noexcept
	{
		X *= Scalar;
		Y *= Scalar;
		Z *= Scalar;
		return *this;
	}

	constexpr FVec3& operator/=(float Scalar) noexcept
	{
		X /= Scalar;
		Y /= Scalar;
		Z /= Scalar;
		return *this;
	}

	[[nodiscard]] constexpr float Dot(const FVec3& Rhs) const noexcept
	{
		return X * Rhs.X + Y * Rhs.Y + Z * Rhs.Z;
	}

	[[nodiscard]] constexpr FVec3 Cross(const FVec3& Rhs) const noexcept
	{
		return FVec3{
			Y * Rhs.Z - Z * Rhs.Y,
			Z * Rhs.X - X * Rhs.Z,
			X * Rhs.Y - Y * Rhs.X };
	}

	[[nodiscard]] constexpr float LengthSq() const noexcept
	{
		return X * X + Y * Y + Z * Z;
	}

	[[nodiscard]] float Length() const noexcept
	{
		return std::sqrt(LengthSq());
	}

	/// @brief Returns the unit vector, or `{0, 0, 0}` for a (near-)zero vector.
	[[nodiscard]] FVec3 Normalized() const noexcept
	{
		const float Len = Length();
		if (!(Len > KMathEpsilon))
		{
			return FVec3{};
		}
		const float Inv = 1.0f / Len;
		return FVec3{ X * Inv, Y * Inv, Z * Inv };
	}
};

/// @brief Four-component float vector (homogeneous position, RGBA colour, ...).
struct FVec4
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;
	float W = 1.0f;

	constexpr FVec4() noexcept = default;

	constexpr FVec4(float InX, float InY, float InZ, float InW) noexcept
		: X(InX)
		, Y(InY)
		, Z(InZ)
		, W(InW)
	{
	}

	/// @brief Promotes a 3-component vector, defaulting `W` to `1` (a point, not a direction).
	constexpr FVec4(const FVec3& V, float InW = 1.0f) noexcept
		: X(V.X)
		, Y(V.Y)
		, Z(V.Z)
		, W(InW)
	{
	}

	[[nodiscard]] constexpr FVec3 XYZ() const noexcept
	{
		return FVec3{ X, Y, Z };
	}

	[[nodiscard]] constexpr FVec4 operator+(const FVec4& Rhs) const noexcept
	{
		return FVec4{ X + Rhs.X, Y + Rhs.Y, Z + Rhs.Z, W + Rhs.W };
	}

	[[nodiscard]] constexpr FVec4 operator-(const FVec4& Rhs) const noexcept
	{
		return FVec4{ X - Rhs.X, Y - Rhs.Y, Z - Rhs.Z, W - Rhs.W };
	}

	[[nodiscard]] constexpr FVec4 operator*(float Scalar) const noexcept
	{
		return FVec4{ X * Scalar, Y * Scalar, Z * Scalar, W * Scalar };
	}

	[[nodiscard]] constexpr float Dot(const FVec4& Rhs) const noexcept
	{
		return X * Rhs.X + Y * Rhs.Y + Z * Rhs.Z + W * Rhs.W;
	}
};

struct FMat4;

/// @brief Unit quaternion (`X, Y, Z` vector part + `W` scalar part), right-handed rotation.
struct FQuat
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;
	float W = 1.0f;

	[[nodiscard]] static constexpr FQuat Identity() noexcept
	{
		return FQuat{};
	}

	/// @brief Builds a rotation of `AngleRad` around `Axis` (the axis is normalized internally).
	[[nodiscard]] static FQuat FromAxisAngle(FVec3 Axis, float AngleRad) noexcept
	{
		const FVec3 Unit = Axis.Normalized();
		if (!(Unit.LengthSq() > KMathEpsilonSq))
		{
			return FQuat{};
		}
		const float Half = 0.5f * AngleRad;
		const float SinHalf = std::sin(Half);
		const float CosHalf = std::cos(Half);
		return FQuat{ Unit.X * SinHalf, Unit.Y * SinHalf, Unit.Z * SinHalf, CosHalf };
	}

	/// @brief Builds the quaternion equivalent of `FMat4::MakeTRS(RotationEuler)` (`Rz * Ry * Rx`).
	[[nodiscard]] static FQuat FromEulerXYZ(FVec3 EulerRad) noexcept
	{
		const FQuat Qx = FromAxisAngle(FVec3{ 1.0f, 0.0f, 0.0f }, EulerRad.X);
		const FQuat Qy = FromAxisAngle(FVec3{ 0.0f, 1.0f, 0.0f }, EulerRad.Y);
		const FQuat Qz = FromAxisAngle(FVec3{ 0.0f, 0.0f, 1.0f }, EulerRad.Z);
		return (Qz * Qy) * Qx;
	}

	/// @brief Returns the unit quaternion, or the identity for a (near-)zero quaternion.
	[[nodiscard]] FQuat Normalized() const noexcept
	{
		const float Len = std::sqrt(X * X + Y * Y + Z * Z + W * W);
		if (!(Len > KMathEpsilon))
		{
			return FQuat{};
		}
		const float Inv = 1.0f / Len;
		return FQuat{ X * Inv, Y * Inv, Z * Inv, W * Inv };
	}

	/// @brief Hamilton product: `(*this) * Rhs` applies `Rhs` first, then `*this`.
	[[nodiscard]] constexpr FQuat operator*(const FQuat& Rhs) const noexcept
	{
		return FQuat{
			W * Rhs.X + X * Rhs.W + Y * Rhs.Z - Z * Rhs.Y,
			W * Rhs.Y - X * Rhs.Z + Y * Rhs.W + Z * Rhs.X,
			W * Rhs.Z + X * Rhs.Y - Y * Rhs.X + Z * Rhs.W,
			W * Rhs.W - X * Rhs.X - Y * Rhs.Y - Z * Rhs.Z };
	}

	/// @brief Rotates `V` by this quaternion (`V' = Q * V * Q^-1`), assuming a unit quaternion.
	[[nodiscard]] FVec3 RotateVector(FVec3 V) const noexcept
	{
		const FVec3 U{ X, Y, Z };
		const FVec3 T = U.Cross(V) * 2.0f;
		return V + T * W + U.Cross(T);
	}

	/// @brief Converts to a column-major rotation matrix (defined after `FMat4`).
	[[nodiscard]] FMat4 ToMat4() const noexcept;
};

/// @brief 4x4 float matrix stored column-major (column `c`, row `r` at `M[c * 4 + r]`).
struct FMat4
{
	float M[16] = {
		1.0f, 0.0f, 0.0f, 0.0f,
		0.0f, 1.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f };

	[[nodiscard]] static constexpr FMat4 Identity() noexcept
	{
		return FMat4{};
	}

	/// @brief Mutable element access (`Col` / `Row` are convention-ordered, `M` is column-major).
	[[nodiscard]] constexpr float& At(int Col, int Row) noexcept
	{
		return M[Col * 4 + Row];
	}

	/// @brief Read-only element access.
	[[nodiscard]] constexpr float At(int Col, int Row) const noexcept
	{
		return M[Col * 4 + Row];
	}

	[[nodiscard]] FMat4 operator*(const FMat4& Rhs) const noexcept
	{
		FMat4 Result{};
		for (int Col = 0; Col < 4; ++Col)
		{
			for (int Row = 0; Row < 4; ++Row)
			{
				float Sum = 0.0f;
				for (int K = 0; K < 4; ++K)
				{
					Sum += At(K, Row) * Rhs.At(Col, K);
				}
				Result.At(Col, Row) = Sum;
			}
		}
		return Result;
	}

	[[nodiscard]] FVec4 operator*(const FVec4& V) const noexcept
	{
		return FVec4{
			At(0, 0) * V.X + At(1, 0) * V.Y + At(2, 0) * V.Z + At(3, 0) * V.W,
			At(0, 1) * V.X + At(1, 1) * V.Y + At(2, 1) * V.Z + At(3, 1) * V.W,
			At(0, 2) * V.X + At(1, 2) * V.Y + At(2, 2) * V.Z + At(3, 2) * V.W,
			At(0, 3) * V.X + At(1, 3) * V.Y + At(2, 3) * V.Z + At(3, 3) * V.W };
	}

	[[nodiscard]] static FMat4 Translation(FVec3 T) noexcept
	{
		FMat4 Result{};
		Result.At(3, 0) = T.X;
		Result.At(3, 1) = T.Y;
		Result.At(3, 2) = T.Z;
		return Result;
	}

	[[nodiscard]] static FMat4 Scale(FVec3 S) noexcept
	{
		FMat4 Result{};
		Result.At(0, 0) = S.X;
		Result.At(1, 1) = S.Y;
		Result.At(2, 2) = S.Z;
		return Result;
	}

	[[nodiscard]] static FMat4 RotationX(float Rad) noexcept
	{
		const float C = std::cos(Rad);
		const float S = std::sin(Rad);
		FMat4 Result{};
		Result.At(1, 1) = C;
		Result.At(1, 2) = S;
		Result.At(2, 1) = -S;
		Result.At(2, 2) = C;
		return Result;
	}

	[[nodiscard]] static FMat4 RotationY(float Rad) noexcept
	{
		const float C = std::cos(Rad);
		const float S = std::sin(Rad);
		FMat4 Result{};
		Result.At(0, 0) = C;
		Result.At(0, 2) = -S;
		Result.At(2, 0) = S;
		Result.At(2, 2) = C;
		return Result;
	}

	[[nodiscard]] static FMat4 RotationZ(float Rad) noexcept
	{
		const float C = std::cos(Rad);
		const float S = std::sin(Rad);
		FMat4 Result{};
		Result.At(0, 0) = C;
		Result.At(0, 1) = S;
		Result.At(1, 0) = -S;
		Result.At(1, 1) = C;
		return Result;
	}

	/// @brief `T * Rz * Ry * Rx * S` (matches `FTransform::ToMatrix()`).
	[[nodiscard]] static FMat4 MakeTRS(FVec3 Position, FVec3 EulerRad, FVec3 InScale) noexcept;

	/// @brief `T * R * S`, where `R` is the matrix form of `Rotation` (matches the Euler overload).
	[[nodiscard]] static FMat4 MakeTRS(FVec3 Position, FQuat Rotation, FVec3 InScale) noexcept;

	/// @brief Builds `T * Rotation * S` by scaling the rotation's basis columns.
	[[nodiscard]] static FMat4 ComposeTRS(FVec3 Position, const FMat4& Rotation, FVec3 InScale) noexcept;

	/// @brief Right-handed view matrix (`-Z` forward), translation stored in column 3.
	[[nodiscard]] static FMat4 LookAt(FVec3 Eye, FVec3 Target, FVec3 Up) noexcept
	{
		FVec3 Forward = (Target - Eye).Normalized();
		if (!(Forward.LengthSq() > KMathEpsilonSq))
		{
			Forward = FVec3{ 0.0f, 0.0f, -1.0f };
		}

		FVec3 Side = Forward.Cross(Up);
		if (!(Side.LengthSq() > KMathEpsilonSq))
		{
			// Degenerate Up (parallel to Forward): pick any stable orthogonal basis.
			Side = Forward.Cross(FVec3{ 1.0f, 0.0f, 0.0f });
			if (!(Side.LengthSq() > KMathEpsilonSq))
			{
				Side = Forward.Cross(FVec3{ 0.0f, 0.0f, 1.0f });
			}
		}
		Side = Side.Normalized();
		const FVec3 UpCorrected = Side.Cross(Forward);

		FMat4 Result{};
		Result.At(0, 0) = Side.X;
		Result.At(0, 1) = UpCorrected.X;
		Result.At(0, 2) = -Forward.X;
		Result.At(1, 0) = Side.Y;
		Result.At(1, 1) = UpCorrected.Y;
		Result.At(1, 2) = -Forward.Y;
		Result.At(2, 0) = Side.Z;
		Result.At(2, 1) = UpCorrected.Z;
		Result.At(2, 2) = -Forward.Z;
		Result.At(3, 0) = -Side.Dot(Eye);
		Result.At(3, 1) = -UpCorrected.Dot(Eye);
		Result.At(3, 2) = Forward.Dot(Eye);
		Result.At(3, 3) = 1.0f;
		return Result;
	}

	/// @brief Vulkan-style right-handed **Reverse-Z** perspective projection.
	///
	/// `z_ndc == 1.0` at `NearZ` and `z_ndc == 0.0` at `FarZ` (Vulkan's `z in [0, 1]` clip range, Y
	/// flipped for its Y-down NDC). Reverse-Z puts the floating-point precision where a perspective
	/// projection needs it — next to the near plane — which is what keeps a kilometre-scale world free
	/// of z-fighting without a logarithmic depth buffer.
	///
	/// A pass that consumes this matrix must clear depth to `0.0` and compare with `Greater` /
	/// `GreaterOrEqual` (near == larger). A pass that keeps a STANDARD `[0, 1]` orthographic projection
	/// (e.g. a shadow map) must keep clearing to `1.0` and comparing with `Less`.
	///
	/// @param FovYRadians Vertical field of view in radians.
	/// @param Aspect      Width / height of the RENDER TARGET (never stored on the game camera).
	/// @param NearZ       Near clip plane distance (`> 0`; defensive fallback to `0.001`).
	/// @param FarZ        Far clip plane distance (`> NearZ`; defensive fallback to `NearZ + 1`).
	[[nodiscard]] static FMat4 Perspective(float FovYRadians, float Aspect, float NearZ, float FarZ) noexcept
	{
		const float SafeAspect = (Aspect > 0.0f) ? Aspect : 1.0f;
		const float SafeNear = (NearZ > 0.0f) ? NearZ : 0.001f;
		const float SafeFar = (FarZ > SafeNear) ? FarZ : (SafeNear + 1.0f);

		float SafeFov = FovYRadians;
		if (!(SafeFov > 0.01f))
		{
			SafeFov = 0.01f;
		}
		else if (!(SafeFov < (KPi - 0.01f)))
		{
			SafeFov = KPi - 0.01f;
		}

		const float Focal = 1.0f / std::tan(0.5f * SafeFov);

		// Reverse-Z (near -> 1.0, far -> 0.0, Vulkan Y-down):
		//   z_clip = A * z_view + B with A = Near / (Far - Near), B = Far * Near / (Far - Near);
		//   z_view = -Near => z_clip / w = 1.0;   z_view = -Far => z_clip / w = 0.0.
		FMat4 Result{};
		Result.At(0, 0) = Focal / SafeAspect;
		Result.At(1, 1) = -Focal; // Vulkan NDC is Y-down.
		Result.At(2, 2) = SafeNear / (SafeFar - SafeNear);
		Result.At(2, 3) = -1.0f;
		Result.At(3, 2) = (SafeFar * SafeNear) / (SafeFar - SafeNear);
		Result.At(3, 3) = 0.0f;
		return Result;
	}

	/// @brief Reverse-Z perspective with an INFINITE far plane (the industrial large-world default).
	///
	/// `z_ndc == 1.0` at `NearZ` and `z_ndc -> 0.0` as the view depth goes to infinity. It removes the
	/// far-plane term from the denominator entirely, so distant geometry keeps its (admittedly tiny but)
	/// non-zero separation instead of collapsing onto one depth value.
	///
	/// @param FovYRadians Vertical field of view in radians.
	/// @param Aspect      Width / height of the RENDER TARGET.
	/// @param NearZ       Near clip plane distance (`> 0`; defensive fallback to `0.001`).
	[[nodiscard]] static FMat4 PerspectiveInfiniteReverseZ(float FovYRadians, float Aspect,
		float NearZ) noexcept
	{
		const float SafeAspect = (Aspect > 0.0f) ? Aspect : 1.0f;
		const float SafeNear = (NearZ > 0.0f) ? NearZ : 0.001f;

		float SafeFov = FovYRadians;
		if (!(SafeFov > 0.01f))
		{
			SafeFov = 0.01f;
		}
		else if (!(SafeFov < (KPi - 0.01f)))
		{
			SafeFov = KPi - 0.01f;
		}

		const float Focal = 1.0f / std::tan(0.5f * SafeFov);

		// z_view = -NearZ => z_clip / w = 1.0;  z_view -> -inf => z_clip / w -> 0.0.
		FMat4 Result{};
		Result.At(0, 0) = Focal / SafeAspect;
		Result.At(1, 1) = -Focal; // Vulkan NDC is Y-down.
		Result.At(2, 2) = 0.0f;
		Result.At(2, 3) = -1.0f;
		Result.At(3, 2) = SafeNear;
		Result.At(3, 3) = 0.0f;
		return Result;
	}
};

inline FMat4 FMat4::ComposeTRS(FVec3 Position, const FMat4& Rotation, FVec3 InScale) noexcept
{
	FMat4 Result = Rotation;
	for (int Row = 0; Row < 3; ++Row)
	{
		Result.At(0, Row) *= InScale.X;
		Result.At(1, Row) *= InScale.Y;
		Result.At(2, Row) *= InScale.Z;
	}
	Result.At(3, 0) = Position.X;
	Result.At(3, 1) = Position.Y;
	Result.At(3, 2) = Position.Z;
	Result.At(3, 3) = 1.0f;
	return Result;
}

inline FMat4 FMat4::MakeTRS(FVec3 Position, FVec3 EulerRad, FVec3 InScale) noexcept
{
	const FMat4 Rotation = RotationZ(EulerRad.Z) * RotationY(EulerRad.Y) * RotationX(EulerRad.X);
	return ComposeTRS(Position, Rotation, InScale);
}

inline FMat4 FMat4::MakeTRS(FVec3 Position, FQuat Rotation, FVec3 InScale) noexcept
{
	return ComposeTRS(Position, Rotation.ToMat4(), InScale);
}

inline FMat4 FQuat::ToMat4() const noexcept
{
	const float Xx = X * X;
	const float Yy = Y * Y;
	const float Zz = Z * Z;
	const float Xy = X * Y;
	const float Xz = X * Z;
	const float Yz = Y * Z;
	const float Wx = W * X;
	const float Wy = W * Y;
	const float Wz = W * Z;

	FMat4 Result{};
	Result.At(0, 0) = 1.0f - 2.0f * (Yy + Zz);
	Result.At(0, 1) = 2.0f * (Xy + Wz);
	Result.At(0, 2) = 2.0f * (Xz - Wy);
	Result.At(1, 0) = 2.0f * (Xy - Wz);
	Result.At(1, 1) = 1.0f - 2.0f * (Xx + Zz);
	Result.At(1, 2) = 2.0f * (Yz + Wx);
	Result.At(2, 0) = 2.0f * (Xz + Wy);
	Result.At(2, 1) = 2.0f * (Yz - Wx);
	Result.At(2, 2) = 1.0f - 2.0f * (Xx + Yy);
	return Result;
}

/// @brief Position + Euler rotation (radians, XYZ) + scale, convertible to a model matrix.
struct FTransform
{
	FVec3 Position      = { 0.0f, 0.0f, 0.0f };
	FVec3 RotationEuler = { 0.0f, 0.0f, 0.0f };
	FVec3 Scale         = { 1.0f, 1.0f, 1.0f };

	[[nodiscard]] FMat4 ToMatrix() const noexcept
	{
		return FMat4::MakeTRS(Position, RotationEuler, Scale);
	}
};

static_assert(std::is_trivially_copyable_v<FVec2> && std::is_trivially_copyable_v<FVec3>
		&& std::is_trivially_copyable_v<FVec4>,
	"IMath vectors must stay trivially copyable (POD components / memcpy uploads)");
static_assert(std::is_trivially_copyable_v<FQuat> && std::is_trivially_copyable_v<FMat4>
		&& std::is_trivially_copyable_v<FTransform>,
	"IMath math types must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<FVec3> && sizeof(FMat4) == 64,
	"FMat4 must be exactly 16 tightly packed floats (column-major, memcpy-ready)");

} // namespace Maho