/// @file
/// @brief ACCEPTANCE SUITE for W2A.7 -- the cull's "view-space centre / screen rectangle" math.
///
/// Contract of this header (identical to every other `Wave*Tests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave2ACullProjectionTests()` once, near the end of `main()`.
///   2. The ORACLE is independent. `ComputeViewSpaceCenter` (`GPUDriven/SphereProjection.h`, the CPU copy the
///      shader mirrors) is compared against a view-space coordinate computed from an EXPLICIT camera basis
///      (`Side = Forward x Up`, `Up = Side x Forward`) with three dot products -- never against the matrix
///      under test. `FMat4::LookAt` builds the matrix that the CPU function consumes, and step B proves the
///      matrix and the explicit basis agree, so a defect in either one cannot cancel itself.
///   3. The GLSL twin is graded by RE-EVALUATING ITS TEXT in C++ with GLSL's index semantics
///      (`uViewProj[c][r]` == `FMat4::At(c, r)`, because `FMat4` stores column `c` at `M[c*4 + r]`, i.e.
///      exactly `mat4[c][r]`). Same operand order, same operations: bit equality is the assertion.
///   4. No `#pragma warning`, no helper that swallows a failure.
///
/// ## The defect this suite pins down (the "culling frustum rotated 90 degrees" report)
///
/// `ViewProj = Projection * View`, so ROW `R` of the merged matrix is `P_RR * (basis row R)` (`View`'s rows
/// are the unit basis `(Side, Up, -Forward)`). The old CPU / GLSL pair recovered the X focal term from the
/// **(0,0) ELEMENT**, which is `P00 * Side.x`: the projection's focal length only when the camera's right
/// axis happens to be world `+X` (yaw 0). Every other heading scales the recovered `x_view` by `1 / Side.x`
/// (at yaw 90 degrees `Side.x == 0`, i.e. a division by zero and "the horizontal constraint becomes a vertical
/// one"), and the two halves read TRANSPOSED elements (`At(2,0)` vs `uViewProj[0][2]`) so they did not even
/// agree with each other. The row NORM is the heading-independent answer and is what both halves now use.
///
/// What is graded (each numbered block below):
///   A. `ComputeViewSpaceCenter` vs the independent basis: 12 yaws x 4 sample points x 3 components, < 1e-3;
///   B. `FMat4::LookAt` and that basis describe the same view (so block A's oracle is the engine's own view);
///   C. CPU and the GLSL text (re-evaluated with GLSL indices) are BIT-equal;
///   D. the NDC rectangle CONTAINS every projected point of the sphere and is TIGHT (no more than a sampling
///      tolerance larger than the brute-forced silhouette bound);
///   E. the near-plane-clipped rectangle contains every visible point of a sphere that crosses the near plane,
///      and is finite (no NaN / +-inf from the `A*B == 0` tangent degeneracy);
///   F. the orthographic branch: the same centre recovery and a rectangle that contains the brute-forced
///      footprint of a rotated ortho view (the merged ortho matrix has no translation term to add back);
///   G. `Rect.Depth` equals the exact `Clip.z / Clip.w` of the sphere's NEAREST point.
#pragma once

#include <GPUDriven/SphereProjection.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace MahoSandboxWave2A
{

using Maho::FMat4;
using Maho::FVec2;
using Maho::FVec3;
using Maho::FVec4;

/// @brief The yaws the suite sweeps (the report's 8 headings plus the 4 that catch the `Side.x == 0` pole).
inline constexpr float KW2A7YawDegrees[12] = { 0.0f, 15.0f, 30.0f, 35.0f, 45.0f, 60.0f, 75.0f, 90.0f,
	135.0f, 180.0f, 225.0f, 315.0f };

/// @brief One sample point as `(right, ahead, up)` metres in the camera's own frame.
struct FW2A7Sample
{
	float Right = 0.0f;
	float Ahead = 0.0f;
	float Up    = 0.0f;
};

/// @brief The four sample points every heading is graded on (front, right-front, far-right, up-front).
inline constexpr FW2A7Sample KW2A7Samples[4] = { { 0.0f, 40.0f, 0.0f }, { 10.0f, 20.0f, 0.0f },
	{ 20.0f, 10.0f, 0.0f }, { 5.0f, 30.0f, 12.0f } };

/// @brief The report's camera: `(120, 1.7, -60)`, 60 degree vertical FOV, 16:9, reverse-Z.
[[nodiscard]] inline FVec3 W2A7Eye() noexcept
{
	return FVec3{ 120.0f, 1.7f, -60.0f };
}

/// @brief A camera basis built from scratch (the ORACLE's frame, not the matrix's).
struct FW2A7Basis
{
	FVec3 Eye{};
	FVec3 Side{};
	FVec3 Up{};
	FVec3 Forward{};

	/// @brief The true view-space coordinate (`-Z` forward, i.e. what `LookAt` produces).
	[[nodiscard]] FVec3 ToView(const FVec3& World) const noexcept
	{
		const FVec3 Delta = World - Eye;
		return FVec3{ Side.Dot(Delta), Up.Dot(Delta), -Forward.Dot(Delta) };
	}

	/// @brief The point `Right` / `Ahead` / `Up` metres from the eye, in the camera's own frame.
	[[nodiscard]] FVec3 Point(float RightDistance, float AheadDistance, float UpDistance) const noexcept
	{
		return Eye + (Side * RightDistance) + (Forward * AheadDistance) + (FVec3{ 0.0f, 1.0f, 0.0f } * UpDistance) ;
	}
};

/// @brief Builds the basis for a yaw / pitch camera (`yaw 0` looks down `-Z`, the converter's convention).
[[nodiscard]] inline FW2A7Basis W2A7MakeBasis(const FVec3& Eye, float YawRadians, float PitchRadians) noexcept
{
	const float CosPitch = std::cos(PitchRadians);
	const FVec3 Forward{ -std::sin(YawRadians) * CosPitch, std::sin(PitchRadians),
		-std::cos(YawRadians) * CosPitch };
	const FVec3 UpWorld{ 0.0f, 1.0f, 0.0f };
	const FVec3 Side      = Forward.Cross(UpWorld).Normalized();
	const FVec3 UpCorrect = Side.Cross(Forward);
	return FW2A7Basis{ Eye, Side, UpCorrect, Forward };
}

/// @brief `LookAt` of that basis (the engine's own view matrix, which is what the cull consumes).
[[nodiscard]] inline FMat4 W2A7ViewMatrix(const FW2A7Basis& Basis) noexcept
{
	return FMat4::LookAt(Basis.Eye, Basis.Eye + Basis.Forward * 40.0f, FVec3{ 0.0f, 1.0f, 0.0f });
}

/// @brief The merged `ViewProj` of a perspective camera (`Projection * View`, the production order).
[[nodiscard]] inline FMat4 W2A7PerspectiveViewProj(const FW2A7Basis& Basis) noexcept
{
	return FMat4::Perspective(60.0f * Maho::KDegToRad, 16.0f / 9.0f, 0.1f, 1200.0f) * W2A7ViewMatrix(Basis);
}

/// @brief A REVERSE-Z orthographic `Ortho * LookAt` (the CSM / top-down case, `At(3,3) == 1`).
[[nodiscard]] inline FMat4 W2A7OrthoViewProj(const FW2A7Basis& Basis) noexcept
{
	FMat4 Ortho{}; // the identity's `At(3,3)` is already 1, which is the engine's ortho test
	Ortho.At(0, 0) = 1.0f / 40.0f;
	Ortho.At(1, 1) = -1.0f / 22.5f; // Y-down, exactly like `FMat4::Perspective` negates its Y focal
	Ortho.At(2, 2) = 0.25f;
	Ortho.At(3, 2) = 0.5f;
	return Ortho * W2A7ViewMatrix(Basis);
}

/// @brief The GLSL twin of `ComputeViewSpaceCenter`, re-evaluated in C++ with GLSL index semantics.
///
/// `uView.uViewProj[c][r]` maps to `ViewProj.At(c, r)` (`FMat4`'s `M[c*4 + r]` IS a GLSL `mat4`'s `[c][r]`).
/// The operand order below is the shader's, character for character, so the comparison in block C is a BIT
/// comparison and not a tolerance test.
[[nodiscard]] inline FVec3 W2A7GlslViewSpaceCenter(const FMat4& ViewProj, const FVec3& WorldCenter) noexcept
{
	const FVec4 Clip = ViewProj * FVec4{ WorldCenter.X, WorldCenter.Y, WorldCenter.Z, 1.0f };
	// `length(vec3(uViewProj[0][0], uViewProj[1][0], uViewProj[2][0]))` -- the norm of ROW 0 (GLSL `[c][r]`).
	const float P00 = std::sqrt((ViewProj.At(0, 0) * ViewProj.At(0, 0)) + (ViewProj.At(1, 0) * ViewProj.At(1, 0))
		+ (ViewProj.At(2, 0) * ViewProj.At(2, 0)));
	const float P11 = -std::sqrt((ViewProj.At(0, 1) * ViewProj.At(0, 1))
		+ (ViewProj.At(1, 1) * ViewProj.At(1, 1)) + (ViewProj.At(2, 1) * ViewProj.At(2, 1)));
	const float W = Clip.W;
	if (!(std::fabs(W) > 1.0e-20f))
	{
		return FVec3{};
	}
	return FVec3{ (std::fabs(P00) > 1.0e-20f) ? (Clip.X / P00) : 0.0f,
		(std::fabs(P11) > 1.0e-20f) ? (Clip.Y / P11) : 0.0f, W };
}

/// @brief The same re-evaluation for the orthographic branch (`uLod.w & 1u` set).
[[nodiscard]] inline FVec3 W2A7GlslViewSpaceCenterOrtho(const FMat4& ViewProj,
	const FVec3& WorldCenter) noexcept
{
	const FVec4 Clip = ViewProj * FVec4{ WorldCenter.X, WorldCenter.Y, WorldCenter.Z, 1.0f };
	const float P00 = std::sqrt((ViewProj.At(0, 0) * ViewProj.At(0, 0)) + (ViewProj.At(1, 0) * ViewProj.At(1, 0))
		+ (ViewProj.At(2, 0) * ViewProj.At(2, 0)));
	const float P11 = -std::sqrt((ViewProj.At(0, 1) * ViewProj.At(0, 1))
		+ (ViewProj.At(1, 1) * ViewProj.At(1, 1)) + (ViewProj.At(2, 1) * ViewProj.At(2, 1)));
	const float P22 = ViewProj.At(2, 2);
	return FVec3{ (std::fabs(P00) > 1.0e-20f) ? (Clip.X / P00) : 0.0f,
		(std::fabs(P11) > 1.0e-20f) ? (Clip.Y / P11) : 0.0f,
		(std::fabs(P22) > 1.0e-20f) ? ((Clip.Z - ViewProj.At(3, 2)) / P22) : 0.0f };
}

/// @brief The GLSL twin of `GDPreciseScreenRect`'s NDC rectangle, re-evaluated with GLSL index semantics.
[[nodiscard]] inline FVec4 W2A7GlslNdcRect(const FMat4& ViewProj, const FVec3& WorldCenter,
	float Radius) noexcept
{
	const FVec3 ViewCenter = W2A7GlslViewSpaceCenter(ViewProj, WorldCenter);
	const float R    = (std::max)(Radius, 0.0f);
	const float P00  = std::sqrt((ViewProj.At(0, 0) * ViewProj.At(0, 0)) + (ViewProj.At(1, 0) * ViewProj.At(1, 0))
		+ (ViewProj.At(2, 0) * ViewProj.At(2, 0)));
	const float P11  = -std::sqrt((ViewProj.At(0, 1) * ViewProj.At(0, 1))
		+ (ViewProj.At(1, 1) * ViewProj.At(1, 1)) + (ViewProj.At(2, 1) * ViewProj.At(2, 1)));
	const FVec2 Ex = Maho::GPUDrivenSphereDetail::ProjectSphereAxis(ViewCenter.X, ViewCenter.Z, R, P00);
	const FVec2 Ey = Maho::GPUDrivenSphereDetail::ProjectSphereAxis(ViewCenter.Y, ViewCenter.Z, R, P11);
	// The shader's `min` / `max` ordering of the two endpoints (its `P11` is negative, so the raw pair is
	// descending). Same two values, same order as the CPU's `SphereToScreenRect`.
	return FVec4{ (std::min)(Ex.X, Ex.Y), (std::min)(Ey.X, Ey.Y), (std::max)(Ex.X, Ex.Y),
		(std::max)(Ey.X, Ey.Y) };
}

/// @brief A deterministic sweep of the sphere's surface (the brute-force oracle for a rectangle).
///
/// Every point of the sphere's 2D image is the image of a SURFACE point, so a dense sweep brackets the exact
/// silhouette from the inside: the rectangle must contain all of them and may only exceed the swept bound by
/// the sampling error.
template <typename FCallback>
inline void W2A7ForEachSurfacePoint(const FVec3& Center, float Radius, FCallback&& Callback)
{
	constexpr int KThetaSteps = 64;
	constexpr int KPhiSteps   = 32;
	for (int ThetaIndex = 0; ThetaIndex < KThetaSteps; ++ThetaIndex)
	{
		const float Theta = (2.0f * Maho::KPi) * (static_cast<float>(ThetaIndex) + 0.5f)
			/ static_cast<float>(KThetaSteps);
		for (int PhiIndex = 0; PhiIndex < KPhiSteps; ++PhiIndex)
		{
			const float Phi = Maho::KPi * (static_cast<float>(PhiIndex) + 0.5f)
				/ static_cast<float>(KPhiSteps);
			const float SinPhi = std::sin(Phi);
			const FVec3 Offset{ SinPhi * std::cos(Theta), std::cos(Phi), SinPhi * std::sin(Theta) };
			Callback(Center + Offset * Radius);
		}
	}
}

/// @brief `Clip.xy / Clip.w` of a world point, or `false` when it is behind the eye.
[[nodiscard]] inline bool W2A7ProjectToNdc(const FMat4& ViewProj, const FVec3& World, FVec2& OutNdc) noexcept
{
	const FVec4 Clip = ViewProj * FVec4{ World.X, World.Y, World.Z, 1.0f };
	if (!(Clip.W > 1.0e-4f))
	{
		return false;
	}
	OutNdc = FVec2{ Clip.X / Clip.W, Clip.Y / Clip.W };
	return true;
}

// -- A. the view-space centre against the INDEPENDENT basis -------------------------------------------------

void TestW2A7ViewSpaceCenter()
{
	// The report's exact diagnostic: yaw 35, 40 m dead ahead, camera (120, 1.7, -60).
	{
		const FW2A7Basis Basis = W2A7MakeBasis(W2A7Eye(), 35.0f * Maho::KDegToRad, 0.0f);
		const FMat4      ViewProj = W2A7PerspectiveViewProj(Basis);
		const FVec3      World    = Basis.Point(0.0f, 40.0f, 0.0f);
		const FVec3      Truth    = Basis.ToView(World);
		const FVec3      Cpu      = Maho::ComputeViewSpaceCenter(ViewProj, World);
		std::printf("[W2A7] (120,1.7,-60) yaw 35 deg, 40 m ahead: truth=(%.4f, %.4f, %.4f) "
			"cpu=(%.4f, %.4f, %.4f)\n", static_cast<double>(Truth.X), static_cast<double>(Truth.Y),
			static_cast<double>(-Truth.Z), static_cast<double>(Cpu.X), static_cast<double>(Cpu.Y),
			static_cast<double>(Cpu.Z));
		const float Error = (std::max)((std::max)(std::fabs(Cpu.X - Truth.X), std::fabs(Cpu.Y - Truth.Y)),
			std::fabs(Cpu.Z + Truth.Z));
		Expect(Error < 1.0e-3f,
			"W2A.7: 40 m dead ahead is (0, 0, +40) in view space at yaw 35 (the merged ViewProj is NOT "
			"axis-aligned with the world)");
	}

	float WorstError = 0.0f;
	for (const float YawDegrees : KW2A7YawDegrees)
	{
		for (const float PitchDegrees : { 0.0f, 25.0f })
		{
			const FW2A7Basis Basis = W2A7MakeBasis(W2A7Eye(), YawDegrees * Maho::KDegToRad,
				PitchDegrees * Maho::KDegToRad);
			const FMat4      View  = W2A7ViewMatrix(Basis);
			const FMat4      ViewProj = W2A7PerspectiveViewProj(Basis);
			float            Worst = 0.0f;
			for (const FW2A7Sample& Sample : KW2A7Samples)
			{
				const FVec3 World = Basis.Point(Sample.Right, Sample.Ahead, Sample.Up);
				const FVec3 Truth = Basis.ToView(World);
				// B (part 1): the matrix the CPU function consumes really is this basis' `LookAt`.
				const FVec4 Clip = View * FVec4{ World.X, World.Y, World.Z, 1.0f };
				const float MatrixError = (std::max)((std::max)(std::fabs(Clip.X - Truth.X),
					std::fabs(Clip.Y - Truth.Y)), std::fabs(Clip.Z - Truth.Z));
				Expect(MatrixError < 1.0e-3f,
					"W2A.7: FMat4::LookAt reproduces the explicit (Side, Up, -Forward) basis");
				// A: the CPU recovery, component-wise.
				const FVec3 Cpu = Maho::ComputeViewSpaceCenter(ViewProj, World);
				const float Error = (std::max)((std::max)(std::fabs(Cpu.X - Truth.X),
					std::fabs(Cpu.Y - Truth.Y)), std::fabs(Cpu.Z + Truth.Z));
				Worst = (std::max)(Worst, Error);
				if (!(Error < 1.0e-3f))
				{
					std::printf("[W2A7] FAIL yaw=%.0f pitch=%.0f sample=(%.1f,%.1f,%.1f) "
						"truth=(%.4f, %.4f, %.4f) cpu=(%.4f, %.4f, %.4f) err=%.4f\n",
						static_cast<double>(YawDegrees), static_cast<double>(PitchDegrees),
						static_cast<double>(Sample.Right), static_cast<double>(Sample.Ahead),
						static_cast<double>(Sample.Up), static_cast<double>(Truth.X),
						static_cast<double>(Truth.Y), static_cast<double>(-Truth.Z),
						static_cast<double>(Cpu.X), static_cast<double>(Cpu.Y),
						static_cast<double>(Cpu.Z), static_cast<double>(Error));
				}
			}
			std::printf("[W2A7] yaw=%5.1f pitch=%4.1f worst |cpu - truth| = %.6f\n",
				static_cast<double>(YawDegrees), static_cast<double>(PitchDegrees),
				static_cast<double>(Worst));
			Expect(Worst < 1.0e-3f,
				"W2A.7: ComputeViewSpaceCenter matches the independent basis at every yaw / pitch / sample");
			WorstError = (std::max)(WorstError, Worst);
		}
	}
	std::printf("[W2A7] worst |ComputeViewSpaceCenter - basis| over the whole sweep = %.6f\n",
		static_cast<double>(WorstError));
	Expect(WorstError < 1.0e-3f, "W2A.7: the whole 12-yaw x 2-pitch x 4-sample sweep is inside 1e-3");
}

// -- C. CPU vs the GLSL text, BIT for BIT ----------------------------------------------------------------

void TestW2A7CpuGlslParity()
{
	for (const float YawDegrees : KW2A7YawDegrees)
	{
		const FW2A7Basis Basis = W2A7MakeBasis(W2A7Eye(), YawDegrees * Maho::KDegToRad, 0.0f);
		const FMat4      ViewProj = W2A7PerspectiveViewProj(Basis);
		bool bBitIdentical = true;
		for (const FW2A7Sample& Sample : KW2A7Samples)
		{
			const FVec3 World  = Basis.Point(Sample.Right, Sample.Ahead, Sample.Up);
			const FVec3 Cpu    = Maho::ComputeViewSpaceCenter(ViewProj, World);
			const FVec3 Glsl   = W2A7GlslViewSpaceCenter(ViewProj, World);
			bBitIdentical = bBitIdentical && (Cpu.X == Glsl.X) && (Cpu.Y == Glsl.Y) && (Cpu.Z == Glsl.Z);

			const FVec4 CpuRect  = Maho::SphereToScreenRect(ViewProj, Cpu, 2.0f);
			const FVec4 GlslRect = W2A7GlslNdcRect(ViewProj, World, 2.0f);
			bBitIdentical = bBitIdentical && (CpuRect.X == GlslRect.X) && (CpuRect.Y == GlslRect.Y)
				&& (CpuRect.Z == GlslRect.Z) && (CpuRect.W == GlslRect.W);
		}
		Expect(bBitIdentical,
			"W2A.7: the CPU `ComputeViewSpaceCenter` / `SphereToScreenRect` and the GLSL text are BIT-equal "
			"at this yaw");
	}
	// The orthographic branch, both halves.
	{
		const FW2A7Basis Basis    = W2A7MakeBasis(W2A7Eye(), 30.0f * Maho::KDegToRad, 10.0f * Maho::KDegToRad);
		const FMat4      ViewProj = W2A7OrthoViewProj(Basis);
		bool bBitIdentical = true;
		for (const FW2A7Sample& Sample : KW2A7Samples)
		{
			const FVec3 World = Basis.Point(Sample.Right, Sample.Ahead, Sample.Up);
			const FVec3 Cpu   = Maho::ComputeViewSpaceCenter(ViewProj, World);
			const FVec3 Glsl  = W2A7GlslViewSpaceCenterOrtho(ViewProj, World);
			bBitIdentical = bBitIdentical && (Cpu.X == Glsl.X) && (Cpu.Y == Glsl.Y) && (Cpu.Z == Glsl.Z);
		}
		Expect(bBitIdentical, "W2A.7: the orthographic branch of the CPU and GLSL halves is BIT-equal");
	}
}

// -- D. the NDC rectangle: containment + tightness vs the brute-forced silhouette -------------------------

void TestW2A7ScreenRect()
{
	for (const float YawDegrees : KW2A7YawDegrees)
	{
		const FW2A7Basis Basis    = W2A7MakeBasis(W2A7Eye(), YawDegrees * Maho::KDegToRad, 0.0f);
		const FMat4      ViewProj = W2A7PerspectiveViewProj(Basis);
		for (const float Ahead : { 12.0f, 55.0f })
		{
			const FVec3 Center = Basis.Point(3.0f, Ahead, 2.0f);
			const float Radius = 2.5f;
			const FVec3 ViewCenter = Maho::ComputeViewSpaceCenter(ViewProj, Center);
			const FVec4 Rect = Maho::SphereToScreenRect(ViewProj, ViewCenter, Radius);

			float MinX =  1.0e30f;
			float MinY =  1.0e30f;
			float MaxX = -1.0e30f;
			float MaxY = -1.0e30f;
			bool  bAllProjected = true;
			W2A7ForEachSurfacePoint(Center, Radius, [&](const FVec3& SurfacePoint)
			{
				FVec2 Ndc{};
				if (!W2A7ProjectToNdc(ViewProj, SurfacePoint, Ndc))
				{
					bAllProjected = false;
					return;
				}
				MinX = (std::min)(MinX, Ndc.X);
				MinY = (std::min)(MinY, Ndc.Y);
				MaxX = (std::max)(MaxX, Ndc.X);
				MaxY = (std::max)(MaxY, Ndc.Y);
			});
			const bool bFinite = std::isfinite(Rect.X) && std::isfinite(Rect.Y) && std::isfinite(Rect.Z)
				&& std::isfinite(Rect.W) && (Rect.Z >= Rect.X) && (Rect.W >= Rect.Y);
			const bool bContains = bAllProjected && bFinite && (Rect.X <= MinX + 1.0e-4f)
				&& (Rect.Y <= MinY + 1.0e-4f) && (Rect.Z >= MaxX - 1.0e-4f) && (Rect.W >= MaxY - 1.0e-4f);
			// Tightness: the closed form is the tight polyhedral bound, so it may exceed the swept bound only
			// by the sampling step (~2 * Radius * (1 - cos(pi / 64)) / distance, i.e. < 1e-3 in NDC here).
			const float Slack = (std::max)((std::max)(Rect.Z - MaxX, Rect.W - MaxY),
				(std::max)(MinX - Rect.X, MinY - Rect.Y));
			std::printf("[W2A7] yaw=%5.1f ahead=%4.0f rect=[%.4f, %.4f]x[%.4f, %.4f] "
				"brute=[%.4f, %.4f]x[%.4f, %.4f] slack=%.5f\n", static_cast<double>(YawDegrees),
				static_cast<double>(Ahead), static_cast<double>(Rect.X), static_cast<double>(Rect.Z),
				static_cast<double>(Rect.Y), static_cast<double>(Rect.W), static_cast<double>(MinX),
				static_cast<double>(MaxX), static_cast<double>(MinY), static_cast<double>(MaxY),
				static_cast<double>(Slack));
			Expect(bContains, "W2A.7: the NDC rectangle contains every projected point of the sphere");
			Expect(bContains && (Slack < 2.0e-3f),
				"W2A.7: the NDC rectangle is TIGHT (it does not exceed the swept silhouette bound)");
		}
	}
}

// -- E. a sphere that crosses the near plane -------------------------------------------------------------

void TestW2A7NearClipRect()
{
	const FW2A7Basis Basis    = W2A7MakeBasis(W2A7Eye(), 35.0f * Maho::KDegToRad, 0.0f);
	const FMat4      ViewProj = W2A7PerspectiveViewProj(Basis);
	const FVec3      Center   = Basis.Point(1.0f, 1.5f, 0.0f);
	const float      Radius   = 1.6f;
	const float      ZNear    = 0.1f;

	const Maho::FGPUDrivenProjectedRect Rect =
		Maho::ComputeProjectedRect(ViewProj, Center, Radius, 1280u, 720u, ZNear, true);
	Expect(Rect.bCrossesNearPlane, "W2A.7: a 1.6 m sphere 1.5 m in front crosses the 0.1 m near plane");

	const FVec3      ViewCenter = Maho::ComputeViewSpaceCenter(ViewProj, Center);
	const FVec4      Ndc = Maho::SphereToScreenRectNearClip(ViewProj, ViewCenter, Radius, ZNear);
	Expect(std::isfinite(Ndc.X) && std::isfinite(Ndc.Y) && std::isfinite(Ndc.Z) && std::isfinite(Ndc.W)
			&& (Ndc.Z >= Ndc.X) && (Ndc.W >= Ndc.Y),
		"W2A.7: the near-clipped rectangle is finite and ordered (no NaN from the A*B tangent degeneracy)");

	// Containment: every sphere point still IN FRONT of the near plane projects inside the clipped rectangle.
	float MinX =  1.0e30f;
	float MinY =  1.0e30f;
	float MaxX = -1.0e30f;
	float MaxY = -1.0e30f;
	bool  bAnyProjected = false;
	W2A7ForEachSurfacePoint(Center, Radius, [&](const FVec3& SurfacePoint)
	{
		const FVec3 ViewPoint = Basis.ToView(SurfacePoint);
		if (-ViewPoint.Z < ZNear)
		{
			return; // behind the near plane: the clipped rectangle is not required to cover it
		}
		FVec2 PointNdc{};
		if (!W2A7ProjectToNdc(ViewProj, SurfacePoint, PointNdc))
		{
			return;
		}
		bAnyProjected = true;
		MinX = (std::min)(MinX, PointNdc.X);
		MinY = (std::min)(MinY, PointNdc.Y);
		MaxX = (std::max)(MaxX, PointNdc.X);
		MaxY = (std::max)(MaxY, PointNdc.Y);
	});
	Expect(bAnyProjected, "W2A.7: the near-clip fixture really has points in front of the near plane");
	Expect(bAnyProjected && (Ndc.X <= MinX + 1.0e-3f) && (Ndc.Y <= MinY + 1.0e-3f) && (Ndc.Z >= MaxX - 1.0e-3f)
			&& (Ndc.W >= MaxY - 1.0e-3f),
		"W2A.7: the near-clipped rectangle contains every visible point of the sphere");
	Expect(Rect.bOverlapsPixelCenter && (Rect.MaxPixelX >= 0) && (Rect.MaxPixelY >= 0),
		"W2A.7: the near-clipped rectangle covers a real pixel on a 1280x720 target");
}

// -- F. the orthographic branch (a rotated CSM / top-down view) ------------------------------------------

void TestW2A7OrthoRect()
{
	const FW2A7Basis Basis    = W2A7MakeBasis(W2A7Eye(), 30.0f * Maho::KDegToRad, 10.0f * Maho::KDegToRad);
	const FMat4      ViewProj = W2A7OrthoViewProj(Basis);
	for (const FW2A7Sample& Sample : KW2A7Samples)
	{
		const FVec3 World = Basis.Point(Sample.Right, Sample.Ahead, Sample.Up);
		const FVec3 Truth = Basis.ToView(World);
		const FVec3 Cpu   = Maho::ComputeViewSpaceCenter(ViewProj, World);
		// `x_view` / `y_view` only: a merged ORTHO matrix cannot expose the view's translation along the light
		// direction (the projection's own z translation and `Forward . Eye` are not separable), so `z` is not
		// asserted here -- `Rect.Depth` below is what consumes it, and it is exact.
		const float Error = (std::max)(std::fabs(Cpu.X - Truth.X), std::fabs(Cpu.Y - Truth.Y));
		Expect(Error < 1.0e-3f,
			"W2A.7: the orthographic x / y recovery matches the independent basis (no translation to add back)");
	}

	const FVec3 Center = Basis.Point(4.0f, 30.0f, 0.0f);
	const float Radius = 2.0f;
	const FVec3 ViewCenter = Maho::ComputeViewSpaceCenter(ViewProj, Center);
	const FVec4 Rect = Maho::SphereToScreenRectOrtho(ViewProj, ViewCenter, Radius);

	float MinX =  1.0e30f;
	float MinY =  1.0e30f;
	float MaxX = -1.0e30f;
	float MaxY = -1.0e30f;
	W2A7ForEachSurfacePoint(Center, Radius, [&](const FVec3& SurfacePoint)
	{
		FVec2 Ndc{};
		if (!W2A7ProjectToNdc(ViewProj, SurfacePoint, Ndc))
		{
			return;
		}
		MinX = (std::min)(MinX, Ndc.X);
		MinY = (std::min)(MinY, Ndc.Y);
		MaxX = (std::max)(MaxX, Ndc.X);
		MaxY = (std::max)(MaxY, Ndc.Y);
	});
	std::printf("[W2A7] ortho rect=[%.4f, %.4f]x[%.4f, %.4f] brute=[%.4f, %.4f]x[%.4f, %.4f]\n",
		static_cast<double>(Rect.X), static_cast<double>(Rect.Z), static_cast<double>(Rect.Y),
		static_cast<double>(Rect.W), static_cast<double>(MinX), static_cast<double>(MaxX),
		static_cast<double>(MinY), static_cast<double>(MaxY));
	Expect((Rect.X <= MinX + 1.0e-4f) && (Rect.Y <= MinY + 1.0e-4f) && (Rect.Z >= MaxX - 1.0e-4f)
			&& (Rect.W >= MaxY - 1.0e-4f),
		"W2A.7: the orthographic rectangle contains every projected point of the sphere (rotated light view)");
	Expect((Rect.Z - MaxX < 2.0e-3f) && (Rect.W - MaxY < 2.0e-3f),
		"W2A.7: the orthographic rectangle is tight");
}

// -- G. `Rect.Depth` is the exact clip-space depth of the sphere's nearest point ---------------------------

void TestW2A7RectDepth()
{
	const FW2A7Basis Basis    = W2A7MakeBasis(W2A7Eye(), 35.0f * Maho::KDegToRad, 0.0f);
	const FMat4      ViewProj = W2A7PerspectiveViewProj(Basis);
	for (const float Ahead : { 5.0f, 40.0f, 300.0f })
	{
		const FVec3 Center = Basis.Point(0.0f, Ahead, 0.0f);
		const float Radius = 1.5f;
		const Maho::FGPUDrivenProjectedRect Rect =
			Maho::ComputeProjectedRect(ViewProj, Center, Radius, 1920u, 1080u, 0.1f, false);
		// The independent oracle: the sphere's nearest point along the view forward (the centre MINUS `R`
		// times the forward axis), pushed through the matrix.
		const FVec3      Nearest = Center - Basis.Forward * Radius;
		const FVec4      Clip    = ViewProj * FVec4{ Nearest.X, Nearest.Y, Nearest.Z, 1.0f };
		const float      Exact   = Clip.Z / Clip.W;
		std::printf("[W2A7] ahead=%6.1f Rect.Depth=%.6f exact=%.6f\n", static_cast<double>(Ahead),
			static_cast<double>(Rect.Depth), static_cast<double>(Exact));
		Expect(std::fabs(Rect.Depth - Exact) < 2.0e-3f,
			"W2A.7: Rect.Depth is the clip-space depth of the sphere's nearest point");
	}
}

/// @brief Runs the W2A.7 suite (the cull's sphere-projection math).
inline void RunWave2ACullProjectionTests()
{
	TestW2A7ViewSpaceCenter();
	TestW2A7CpuGlslParity();
	TestW2A7ScreenRect();
	TestW2A7NearClipRect();
	TestW2A7OrthoRect();
	TestW2A7RectDepth();
}

} // namespace MahoSandboxWave2A