/// @file
/// @brief ROUND 4 acceptance suite: THE DECAL PROXY'S WINDING, ITS PROJECTION AND ITS CULL PAIR.
///
/// WHY THIS SUITE EXISTS. Round 3 shipped 1 704 decals that compiled, recorded one `Draw(36, 1704)` and
/// painted essentially nothing, and every CPU test it had passed, because all of them graded arithmetic that
/// was correct. The defect was in the PROXY GEOMETRY: five of the cube's six faces were wound inward, so the
/// two faces a floor decal projects with landed with the SAME screen winding and `CullMode::Front` removed
/// them together. Nothing in the engine reported it -- a culled triangle is not an error.
///
/// This suite therefore grades the three statements that together make a decal visible, each one on the
/// SHIPPED artifact rather than on a copy:
///   A. the twelve triangles of `KGPUDrivenDecalProxyCorners` are strictly outward CCW
///      (`dot(cross(v1 - v0, v2 - v0), faceCentre) == +4.0`), AND the source `BuildDecalVertexSource()`
///      really is the GLSL that carries them -- the table is parsed back out of the EMITTED TEXT, so a
///      builder that stopped splicing it in fails here instead of silently compiling a shader with no
///      `Corners` at all;
///   B. `InvertDecalViewProjCpu(ViewProj) * ViewProj == I` on a real Reverse-Z camera, and the fragment
///      stage's depth reconstruction is the EXACT inverse of its projection (`project(reconstruct(u, v, d))`
///      returns `(u, v, d)` again), which is the invariant the whole depth-projected decal rests on;
///   C. under that camera, the pipeline's `CullMode::Front` + `FrontFace::CounterClockwise` pair keeps
///      exactly the box's AWAY-facing faces -- for a floor box and for a vertical wall box alike -- and the
///      kept set covers a non-zero screen area; and with the eye INSIDE the box all twelve faces face away,
///      so the box stays a closed volume around the camera.
///
/// The device-side proof (the in-process two-frame A/B comparison the host now performs during a `--capture-out` run) is the other half of the gate: this suite
/// proves the geometry and the cull SELECT the right faces, and the capture proves they reach the screen.
#pragma once

#include <GPUDriven/DecalProjection.h>
#include <GPUDriven/DecalProxyGeometry.h>

// The PRIVATE header of `GPUDriven.dll`, included on purpose (the same boundary `Round3R1` keeps): the point
// of block A is to grade the GLSL the pass really compiles, and a copy of it would grade the copy. It is
// header-only (`constexpr std::string_view` + `std::string` assembly), so nothing is linked and no plugin
// symbol is imported.
#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenShaders.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace MahoSandboxRound4
{

using Maho::FMat4;
using Maho::FVec2;
using Maho::FVec3;

/// @brief GLSL-style `1 / tan(fovY / 2)` camera, built EXACTLY like the engine's own matrix helpers.
///
/// The two helpers are called, not re-stated, because `FMat4::LookAt` / `FMat4::Perspective` live
/// in `Math/IMath.h`, which the suite already links -- so they are called, not restated:
/// see `MakeCamera` below. Keeping the construction in one function is what lets the camera's SIGN
/// (`P[1][1] < 0`) be asserted as a property rather than assumed.
struct FCamera
{
	FMat4 ViewProj;
	FVec3 Eye;
};

/// @brief The engine's camera: `FMat4::Perspective * FMat4::LookAt`, i.e. the SAME pair `FGPUDrivenViewState`
///        publishes and the decal pass consumes.
[[nodiscard]] inline FCamera MakeCamera(const FVec3& Eye, const FVec3& Target, float FovYRadians,
	float Aspect, float NearZ, float FarZ) noexcept
{
	FCamera Camera;
	const FMat4 View = FMat4::LookAt(Eye, Target, FVec3{ 0.0f, 1.0f, 0.0f });
	const FMat4 Projection = FMat4::Perspective(FovYRadians, Aspect, NearZ, FarZ);
	Camera.ViewProj = Projection * View;
	Camera.Eye      = Eye;
	return Camera;
}

/// @brief The twelve triangles' world-space vertices for one decal box (`T * R * S` applied to the corners).
[[nodiscard]] inline FVec3 BoxCorner(const FMat4& LocalToWorld, std::uint32_t Triangle,
	std::uint32_t Index) noexcept
{
	const FVec3& Local = Maho::DecalProxyCorner(Triangle, Index);
	const float  W = LocalToWorld.At(0, 3) * Local.X + LocalToWorld.At(1, 3) * Local.Y
		+ LocalToWorld.At(2, 3) * Local.Z + LocalToWorld.At(3, 3);
	return FVec3{
		(LocalToWorld.At(0, 0) * Local.X + LocalToWorld.At(1, 0) * Local.Y + LocalToWorld.At(2, 0) * Local.Z
			+ LocalToWorld.At(3, 0)) / W,
		(LocalToWorld.At(0, 1) * Local.X + LocalToWorld.At(1, 1) * Local.Y + LocalToWorld.At(2, 1) * Local.Z
			+ LocalToWorld.At(3, 1)) / W,
		(LocalToWorld.At(0, 2) * Local.X + LocalToWorld.At(1, 2) * Local.Y + LocalToWorld.At(2, 2) * Local.Z
			+ LocalToWorld.At(3, 2)) / W };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// A: the shipped winding, and the emitted GLSL that carries it
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many times `Needle` occurs in `Haystack` (a plain count; no regex, no allocation).
[[nodiscard]] inline std::uint32_t CountOccurrences(std::string_view Haystack, std::string_view Needle) noexcept
{
	std::uint32_t Count = 0u;
	std::size_t   At    = 0u;
	while (true)
	{
		At = Haystack.find(Needle, At);
		if (At == std::string_view::npos)
		{
			return Count;
		}
		++Count;
		At += Needle.size();
	}
}

/// @brief Parses `vec3(x, y, z)` triples out of an emitted corner table, in source order.
///
/// The parser is deliberately dumb -- it only accepts the exact `vec3(<float>, <float>, <float>)` shape the
/// builder emits -- because its job is to grade the TEXT, not to be lenient about it: anything the builder
/// stops emitting shows up as a short count, and anything it emits differently shows up as a failed parse.
[[nodiscard]] inline bool ParseEmittedCorners(std::string_view Source, std::vector<FVec3>& Out) noexcept
{
	Out.clear();
	const std::string_view Marker = "const vec3 Corners[36] = vec3[36](";
	const std::size_t Begin = Source.find(Marker);
	if (Begin == std::string_view::npos)
	{
		return false;
	}
	std::size_t At = Begin + Marker.size();
	while (Out.size() < 36u)
	{
		At = Source.find("vec3(", At);
		if (At == std::string_view::npos)
		{
			return false;
		}
		At += 5u;
		FVec3 Corner{};
		float* Values[3] = { &Corner.X, &Corner.Y, &Corner.Z };
		for (int Component = 0; Component < 3; ++Component)
		{
			while (At < Source.size() && (Source[At] == ' ' || Source[At] == ','))
			{
				++At;
			}
			bool  bNegative = false;
			if (At < Source.size() && (Source[At] == '-' || Source[At] == '+'))
			{
				bNegative = (Source[At] == '-');
				++At;
			}
			float Value = 0.0f;
			bool  bAny  = false;
			while (At < Source.size() && Source[At] >= '0' && Source[At] <= '9')
			{
				Value = Value * 10.0f + static_cast<float>(Source[At] - '0');
				++At;
				bAny = true;
			}
			if (At < Source.size() && Source[At] == '.')
			{
				++At;
				float Scale = 0.1f;
				while (At < Source.size() && Source[At] >= '0' && Source[At] <= '9')
				{
					Value += static_cast<float>(Source[At] - '0') * Scale;
					Scale *= 0.1f;
					++At;
					bAny = true;
				}
			}
			if (!bAny)
			{
				return false;
			}
			*Values[Component] = bNegative ? -Value : Value;
		}
		Out.push_back(Corner);
	}
	return Out.size() == 36u;
}

/// @brief Runs block A.
inline void TestDecalProxyWinding()
{
	// (1) THE SHIPPED CPU TABLE: every triangle strictly outward CCW.
	for (std::uint32_t Triangle = 0u; Triangle < Maho::KGPUDrivenDecalProxyTriangleCount; ++Triangle)
	{
		const float Area = Maho::DecalProxyOutwardArea(Triangle);
		Expect(std::fabs(Area - 4.0f) < 1.0e-5f,
			(std::string("R4 decal: HARD: proxy triangle ") + std::to_string(Triangle)
				+ " is wound OUTWARD CCW (dot(cross(v1-v0, v2-v0), faceCentre) == +4.0, got "
				+ std::to_string(Area) + ") -- an inward triangle is what made CullMode::Front drop the very "
				"faces a floor decal projects with").c_str());
	}

	// (2) Six faces x two triangles, each axis represented once with `+1` and once with `-1`: a table that
	//     duplicated a face would pass (1) and still leave the box open.
	{
		int Positive[3] = { 0, 0, 0 };
		int Negative[3] = { 0, 0, 0 };
		for (std::uint32_t Triangle = 0u; Triangle < Maho::KGPUDrivenDecalProxyTriangleCount; ++Triangle)
		{
			const FVec3 Centre = Maho::DecalProxyFaceCentre(Triangle);
			const int   Axis   = (Centre.X != 0.0f) ? 0 : ((Centre.Y != 0.0f) ? 1 : 2);
			const float Sign   = (Axis == 0) ? Centre.X : ((Axis == 1) ? Centre.Y : Centre.Z);
			(Sign > 0.0f ? Positive[Axis] : Negative[Axis])++;
		}
		bool bClosed = true;
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			bClosed = bClosed && Positive[Axis] == 2 && Negative[Axis] == 2;
		}
		Expect(bClosed,
			"R4 decal: HARD: the proxy is a CLOSED cube -- each of the six faces is exactly two triangles "
			"(+X/-X/+Y/-Y/+Z/-Z all present), so no axis of the box is missing");
	}

	// (3) THE EMITTED GLSL. The pass compiles `BuildDecalVertexSource()`, so this is the text that matters:
	//     the placeholder must be gone, the table must be there, and the twelve triangles read out of the
	//     SOURCE must be outward CCW too (a builder that spliced a stale or transposed table fails here).
	const std::string Source = Maho::GPUDriven::Detail::BuildDecalVertexSource();
	Expect(Source.find("DECAL_PROXY_CORNERS_GLSL") == std::string::npos,
		"R4 decal: HARD: `BuildDecalVertexSource` spliced the corner table in (the "
		"`DECAL_PROXY_CORNERS_GLSL` placeholder is gone)");
	Expect(CountOccurrences(Source, "const vec3 Corners[36] = vec3[36](") == 1u,
		"R4 decal: HARD: the vertex source declares `Corners[36]` exactly once");

	std::vector<FVec3> Emitted;
	Expect(ParseEmittedCorners(Source, Emitted) && Emitted.size() == 36u,
		"R4 decal: HARD: all 36 emitted corners parse back out of the vertex SOURCE");

	if (Emitted.size() == 36u)
	{
		bool  bMatchesTable = true;
		float WorstOutward  = 0.0f;
		for (std::uint32_t Triangle = 0u; Triangle < Maho::KGPUDrivenDecalProxyTriangleCount; ++Triangle)
		{
			for (std::uint32_t Index = 0u; Index < 3u; ++Index)
			{
				const FVec3& Table   = Maho::DecalProxyCorner(Triangle, Index);
				const FVec3& InText  = Emitted[Triangle * 3u + Index];
				bMatchesTable = bMatchesTable
					&& std::fabs(Table.X - InText.X) < 1.0e-6f
					&& std::fabs(Table.Y - InText.Y) < 1.0e-6f
					&& std::fabs(Table.Z - InText.Z) < 1.0e-6f;
			}
			const FVec3& A = Emitted[Triangle * 3u + 0u];
			const FVec3& B = Emitted[Triangle * 3u + 1u];
			const FVec3& C = Emitted[Triangle * 3u + 2u];
			const FVec3  Cross = (B - A).Cross(C - A);
			const FVec3  Centre = Maho::DecalProxyFaceCentre(Triangle);
			WorstOutward = (std::fabs(Cross.Dot(Centre) - 4.0f) > std::fabs(WorstOutward))
				? (Cross.Dot(Centre) - 4.0f)
				: WorstOutward;
		}
		Expect(bMatchesTable,
			"R4 decal: HARD: the EMITTED corner text is the shipped `KGPUDrivenDecalProxyCorners` table, "
			"corner for corner (the GLSL is generated from the array the test grades, so they cannot drift)");
		Expect(std::fabs(WorstOutward) < 1.0e-5f,
			"R4 decal: HARD: the twelve triangles read out of the EMITTED GLSL are outward CCW too (the "
			"source `glslang` receives carries the corrected winding, not just the C++ array)");
	}

	std::printf("[R4] decal proxy: 12 triangles outward CCW (+4.0), closed cube, emitted GLSL verified\n");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// B: the inverse, the depth reconstruction, and the framebuffer mapping
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs block B.
inline void TestDecalViewProjInverse()
{
	constexpr float KWidth  = 1280.0f;
	constexpr float KHeight = 720.0f;
	// The two cameras the pass really sees: a floor decal from standing height, and a vertical wall plate
	// from a few metres back. Both are in a converted factory's metre-scale world.
	FCamera Cameras[2] = {
		MakeCamera(FVec3{ 12.0f, 2.0f, 40.0f }, FVec3{ -6.0f, 1.5f, 20.0f },
			Maho::KPi / 3.0f, KWidth / KHeight, 0.1f, 20000.0f),
		MakeCamera(FVec3{ 27.01f, 2.87f, 47.0f }, FVec3{ 27.01f, 2.87f, 51.55f },
			Maho::KPi / 3.0f, KWidth / KHeight, 0.1f, 20000.0f),
	};

	// The sign the whole `FrontFace` / `CullMode` pairing rests on, asked of the matrix itself.
	Expect(Cameras[0].ViewProj.At(1, 1) < 0.0f,
		"R4 decal: HARD: `FMat4::Perspective` (Vulkan Reverse-Z) writes `At(1, 1) < 0`, which is what makes "
		"an outward-CCW camera-facing triangle land CCW in the framebuffer and therefore FRONT");

	for (const FCamera& Camera : Cameras)
	{
		const FMat4 Inverse = Maho::InvertDecalViewProjCpu(Camera.ViewProj);
		const FMat4 Product = Inverse * Camera.ViewProj;
		float       Worst   = 0.0f;
		for (int Col = 0; Col < 4; ++Col)
		{
			for (int Row = 0; Row < 4; ++Row)
			{
				const float Expected = (Col == Row) ? 1.0f : 0.0f;
				Worst = (std::max)(Worst, std::fabs(Product.At(Col, Row) - Expected));
			}
		}
		Expect(Worst < 1.0e-4f,
			(std::string("R4 decal: HARD: `InvertDecalViewProjCpu(ViewProj) * ViewProj == I` (worst element "
						  "error ") + std::to_string(Worst) + ")").c_str());

		// THE RECONSTRUCTION INVARIANT: `project(reconstruct(u, v, depth)) == (u, v, depth)`.
		//
		// This is the statement the fragment stage actually needs -- it reads a depth out of
		// `Scene3DDepth`, rebuilds the world position, maps it into the box and samples the decal there. If
		// the inverse belonged to a DIFFERENT matrix (an un-inverted row-major copy, a stale frame's
		// `ViewProj`) the product above could still be near-identity by luck of a symmetric camera but the
		// round trip ends somewhere else; asserting the round trip is what pins the PAIR.
		const float DepthSamples[5] = { 0.9999f, 0.95f, 0.5f, 0.05f, 0.001f };
		const float UvSamples[3][2] = { { 0.5f, 0.5f }, { 0.05f, 0.95f }, { 0.95f, 0.05f } };
		float       WorstUv    = 0.0f;
		float       WorstDepth = 0.0f;
		for (const float Depth : DepthSamples)
		{
			for (const auto& Uv : UvSamples)
			{
				const FVec3 World = Maho::DecalReconstructWorldPosition(Inverse, Uv[0], Uv[1], Depth);
				float       X = 0.0f;
				float       Y = 0.0f;
				if (!Maho::DecalProjectToFramebuffer(Camera.ViewProj, World, KWidth, KHeight, X, Y))
				{
					WorstUv = 1.0f;
					continue;
				}
				WorstUv    = (std::max)(WorstUv, std::fabs(X / KWidth - Uv[0]));
				WorstUv    = (std::max)(WorstUv, std::fabs(Y / KHeight - Uv[1]));
				// The depth comes back out of the same projection.
				const float ZClip = Camera.ViewProj.At(0, 2) * World.X + Camera.ViewProj.At(1, 2) * World.Y
					+ Camera.ViewProj.At(2, 2) * World.Z + Camera.ViewProj.At(3, 2);
				const float WClip = Camera.ViewProj.At(0, 3) * World.X + Camera.ViewProj.At(1, 3) * World.Y
					+ Camera.ViewProj.At(2, 3) * World.Z + Camera.ViewProj.At(3, 3);
				WorstDepth = (std::max)(WorstDepth, std::fabs(ZClip / WClip - Depth));
			}
		}
		Expect(WorstUv < 1.0e-4f && WorstDepth < 1.0e-4f,
			(std::string("R4 decal: HARD: the depth reconstruction is the exact inverse of the projection "
						 "(`project(reconstruct(u, v, d)) == (u, v, d)`; worst uv error ")
				+ std::to_string(WorstUv) + ", worst depth error " + std::to_string(WorstDepth) + ")")
				.c_str());
	}

	// A degenerate matrix falls back to `Identity` instead of reconstructing NaNs.
	{
		FMat4 Singular{};
		for (int Index = 0; Index < 16; ++Index)
		{
			Singular.M[Index] = 0.0f;
		}
		const FMat4 Inverse = Maho::InvertDecalViewProjCpu(Singular);
		Expect(Inverse.At(0, 0) == 1.0f && Inverse.At(1, 1) == 1.0f && Inverse.At(2, 2) == 1.0f
				&& Inverse.At(3, 3) == 1.0f,
			"R4 decal: a singular `ViewProj` inverts to `Identity` (the pass reconstructs nothing rather than "
			"drawing a decal at a NaN world position)");
	}

	std::printf("[R4] decal viewproj: inv(VP)*VP == I on both cameras, depth round trip exact\n");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// C: the cull pair, on a floor box and on a vertical wall box
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One decal box's screen-space audit under one camera.
struct FCullAudit
{
	std::uint32_t Triangles      = 0u;
	std::uint32_t Kept           = 0u;
	std::uint32_t KeptAndAway    = 0u;
	std::uint32_t Culled         = 0u;
	std::uint32_t Clipped        = 0u;
	double        KeptPixelArea  = 0.0;
	bool          bFacingMatchesArea = true;
};

[[nodiscard]] inline FCullAudit AuditDecalBox(const FCamera& Camera, const FMat4& LocalToWorld,
	float Width, float Height) noexcept
{
	FCullAudit Audit;
	for (std::uint32_t Triangle = 0u; Triangle < Maho::KGPUDrivenDecalProxyTriangleCount; ++Triangle)
	{
		++Audit.Triangles;
		const FVec3 A = BoxCorner(LocalToWorld, Triangle, 0u);
		const FVec3 B = BoxCorner(LocalToWorld, Triangle, 1u);
		const FVec3 C = BoxCorner(LocalToWorld, Triangle, 2u);
		const FVec3 Centre{ (A.X + B.X + C.X) / 3.0f, (A.Y + B.Y + C.Y) / 3.0f, (A.Z + B.Z + C.Z) / 3.0f };
		const FVec3 Normal = (B - A).Cross(C - A);
		// "Does this triangle face the camera": the outward normal points back at the eye.
		const bool bFacesCamera = Normal.Dot(Camera.Eye - Centre) > 0.0f;

		float X0 = 0.0f;
		float Y0 = 0.0f;
		float X1 = 0.0f;
		float Y1 = 0.0f;
		float X2 = 0.0f;
		float Y2 = 0.0f;
		if (!Maho::DecalProjectToFramebuffer(Camera.ViewProj, A, Width, Height, X0, Y0)
			|| !Maho::DecalProjectToFramebuffer(Camera.ViewProj, B, Width, Height, X1, Y1)
			|| !Maho::DecalProjectToFramebuffer(Camera.ViewProj, C, Width, Height, X2, Y2))
		{
			// Behind the eye: the hardware clips it before any cull test, so it says nothing about the pair.
			++Audit.Clipped;
			continue;
		}
		const float Area = Maho::DecalFramebufferArea(X0, Y0, X1, Y1, X2, Y2);
		// `FrontFace = CounterClockwise` on a Y-down framebuffer: the measured relation is
		// "faces the camera  =>  negative area  =>  FRONT  =>  removed by `CullMode::Front`".
		const bool bClassifiedFront = Area < 0.0f;
		Audit.bFacingMatchesArea = Audit.bFacingMatchesArea && (bClassifiedFront == bFacesCamera);
		if (bClassifiedFront)
		{
			++Audit.Culled;
			continue;
		}
		++Audit.Kept;
		Audit.KeptAndAway += bFacesCamera ? 0u : 1u;
		Audit.KeptPixelArea += static_cast<double>(std::fabs(Area));
	}
	return Audit;
}

/// @brief Runs block C.
inline void TestDecalBackFaceCoverage()
{
	constexpr float KWidth  = 1280.0f;
	constexpr float KHeight = 720.0f;

	// ── A FLOOR decal, seen from standing height: the case that painted nothing before this round ──────
	{
		const FMat4 LocalToWorld = FMat4::MakeTRS(FVec3{ 0.0f, 0.02f, 0.0f }, FVec3{ -1.571f, 0.0f, 0.0f },
			FVec3{ 2.56f, 2.56f, 0.08f });
		const FCamera Camera = MakeCamera(FVec3{ 0.0f, 2.2f, 3.4f }, FVec3{ 0.0f, 0.0f, 0.0f },
			Maho::KPi / 3.0f, KWidth / KHeight, 0.1f, 20000.0f);
		const FCullAudit Audit = AuditDecalBox(Camera, LocalToWorld, KWidth, KHeight);
		std::printf("[R4] floor decal cull: triangles=%u kept=%u keptAway=%u culled=%u clipped=%u area=%.0f px\n",
			Audit.Triangles, Audit.Kept, Audit.KeptAndAway, Audit.Culled, Audit.Clipped, Audit.KeptPixelArea);
		Expect(Audit.bFacingMatchesArea,
			"R4 decal: HARD: `FrontFace = CounterClockwise` + Y-down framebuffer classifies exactly the "
			"camera-FACING triangles as front (area < 0) -- the measured relation the CullMode pair rests on");
		Expect(Audit.Kept == Audit.KeptAndAway,
			"R4 decal: HARD: `CullMode::Front` keeps exactly the AWAY-facing triangles of a floor decal box "
			"(every kept triangle faces away from the eye, so the pass draws the FAR side and never the near "
			"one -- one composite per pixel, no double blend)");
		Expect(Audit.Kept >= 2u && Audit.KeptPixelArea > 500.0,
			(std::string("R4 decal: HARD: the floor decal box keeps a NON-ZERO projected footprint (kept "
						  "triangles=") + std::to_string(Audit.Kept) + ", pixel area="
				+ std::to_string(Audit.KeptPixelArea)
				+ ") -- with five of six faces wound inward these two faces were removed TOGETHER and the "
				  "footprint was zero").c_str());
	}

	// ── A VERTICAL WALL / COLUMN plate: `rot = [0, 0, -1.571]`, the right-hand column's warning sign ────
	{
		const FMat4 LocalToWorld = FMat4::MakeTRS(FVec3{ 27.01f, 2.87f, 51.55f }, FVec3{ 0.0f, 0.0f, -1.571f },
			FVec3{ 0.186f, 0.186f, 0.045f });
		const FCamera Camera = MakeCamera(FVec3{ 27.01f, 2.87f, 47.5f }, FVec3{ 27.01f, 2.87f, 51.55f },
			Maho::KPi / 3.0f, KWidth / KHeight, 0.1f, 20000.0f);
		const FCullAudit Audit = AuditDecalBox(Camera, LocalToWorld, KWidth, KHeight);
		std::printf("[R4] wall decal cull: triangles=%u kept=%u keptAway=%u culled=%u clipped=%u area=%.0f px\n",
			Audit.Triangles, Audit.Kept, Audit.KeptAndAway, Audit.Culled, Audit.Clipped, Audit.KeptPixelArea);
		Expect(Audit.bFacingMatchesArea,
			"R4 decal: HARD: the same classification holds for a VERTICAL wall plate (no axis of the box is "
			"special-cased by the winding)");
		Expect(Audit.Kept == Audit.KeptAndAway && Audit.Kept >= 2u,
			"R4 decal: HARD: `CullMode::Front` keeps exactly the away-facing triangles of a vertical wall box");
		Expect(Audit.KeptPixelArea > 100.0,
			(std::string("R4 decal: HARD: the wall plate keeps a NON-ZERO projected footprint (pixel area=")
				+ std::to_string(Audit.KeptPixelArea) + ")").c_str());
	}

	// ── The eye INSIDE the box: every face must face away, so all twelve are kept and the box still bounds
	//    the camera. This is the property that makes `CullMode::Front` (rather than `Back`) the correct
	//    choice, and it is exactly what a floor decal under the player's feet relies on.
	{
		const FMat4 LocalToWorld = FMat4::MakeTRS(FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ -1.571f, 0.0f, 0.0f },
			FVec3{ 2.56f, 2.56f, 1.5f });
		const FVec3 Eye{ 0.1f, 0.2f, 0.05f };
		std::uint32_t FacingCamera = 0u;
		for (std::uint32_t Triangle = 0u; Triangle < Maho::KGPUDrivenDecalProxyTriangleCount; ++Triangle)
		{
			const FVec3 A = BoxCorner(LocalToWorld, Triangle, 0u);
			const FVec3 B = BoxCorner(LocalToWorld, Triangle, 1u);
			const FVec3 C = BoxCorner(LocalToWorld, Triangle, 2u);
			const FVec3 Centre{ (A.X + B.X + C.X) / 3.0f, (A.Y + B.Y + C.Y) / 3.0f,
				(A.Z + B.Z + C.Z) / 3.0f };
			if ((B - A).Cross(C - A).Dot(Eye - Centre) > 0.0f)
			{
				++FacingCamera;
			}
		}
		Expect(FacingCamera == 0u,
			"R4 decal: HARD: with the camera INSIDE the box none of the twelve triangles faces it, so "
			"`CullMode::Front` keeps all of them and a decal stays visible under the player's feet");
	}

	std::printf("[R4] decal cull: floor + wall keep exactly the away-facing faces, interior stays closed\n");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// D: THE UV AXES -- UE 5.6's `.zyx` swizzle (DeferredDecal.usf:157-163)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs block D: the decal UV is `(LocalPos.y, LocalPos.x)`, NOT `(LocalPos.x, -LocalPos.y)`.
///
/// THE DEFECT THIS GRADES. The pre-fix fragment stage derived `U = LocalPos.x` and
/// `V = 0.5 - LocalPos.y` from UE's OLDER `float2(0.5, -0.5) * yz` convention. UE 5.6 swizzles
/// `DecalVector.zyx`, i.e. `U` comes from UE-local `Z` and `V` from UE-local `Y`; after the converter's
/// `(x, y, z) -> (y, z, -x)` permutation that is Maho-local `Y` for `U` and Maho-local `X` for `V`.
/// Both axes were wrong -- a 90-degree ROLL plus a V flip -- which is why every wall sign on the
/// right-hand column pointed sideways while the floor markings (whose box is rotated -90 about X, so the
/// two conventions coincide) looked fine.
///
/// The block is asserted at THREE levels, because each one alone can pass a broken build:
///   * the CPU twin (`Maho::DecalLocalUvCpu`) against hand-computed end points of the box;
///   * the WORLD/SCREEN direction of the two axes, on the real right-hand column transform
///     (`rotationEuler = [0, 0, -90 deg]`) -- `U` must grow to the RIGHT and `V` DOWNWARD;
///   * the SHIPPED GLSL text, so the shader that compiles is the expression the twin encodes.
inline void TestDecalUvAxes()
{
	constexpr float KWidth  = 1280.0f;
	constexpr float KHeight = 720.0f;
	// The right-hand column's warning plate: a vertical box, `rotationEuler = [0, 0, -90 deg]`
	// (UE `[0, 0, +90 deg]` through the converter's permutation), `DecalSize = 5.12 x 5.12 x 2.56`.
	const FVec3 HalfExtent{ 2.56f, 2.56f, 1.28f };
	const FMat4 LocalToWorld =
		FMat4::MakeTRS(FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, -0.5f * Maho::KPi }, FVec3{ 1.0f, 1.0f, 1.0f });

	// (1) THE BOX BASIS: Maho-local `+Y` -> world `+X`, Maho-local `+X` -> world `-Y`.
	//     `FMat4` is column-major, so `At(column, row)` and column 1 is the image of local `+Y`.
	const FVec3 UAxis{ LocalToWorld.At(1, 0), LocalToWorld.At(1, 1), LocalToWorld.At(1, 2) };
	const FVec3 VAxis{ LocalToWorld.At(0, 0), LocalToWorld.At(0, 1), LocalToWorld.At(0, 2) };
	Expect(std::fabs(UAxis.X - 1.0f) < 1.0e-5f && std::fabs(UAxis.Y) < 1.0e-5f
			&& std::fabs(UAxis.Z) < 1.0e-5f,
		"R4 decal UV: HARD: for `rot = [0, 0, -90 deg]` the decal's U axis (Maho-local +Y) points at world "
		"+X -- U runs 0 -> 1 to the viewer's RIGHT for a camera in front of the plate");
	Expect(std::fabs(VAxis.Y + 1.0f) < 1.0e-5f && std::fabs(VAxis.X) < 1.0e-5f
			&& std::fabs(VAxis.Z) < 1.0e-5f,
		"R4 decal UV: HARD: for `rot = [0, 0, -90 deg]` the decal's V axis (Maho-local +X) points at world "
		"-Y -- V runs 0 -> 1 DOWNWARD, i.e. the image is upright, not upside down");

	// (2) THE CPU TWIN at the four edge mid-points of the projection plane.
	{
		const FVec2 Left   = Maho::DecalLocalUvCpu(FVec3{ 0.0f, -HalfExtent.Y, 0.0f }, HalfExtent);
		const FVec2 Right  = Maho::DecalLocalUvCpu(FVec3{ 0.0f, HalfExtent.Y, 0.0f }, HalfExtent);
		const FVec2 Top    = Maho::DecalLocalUvCpu(FVec3{ -HalfExtent.X, 0.0f, 0.0f }, HalfExtent);
		const FVec2 Bottom = Maho::DecalLocalUvCpu(FVec3{ HalfExtent.X, 0.0f, 0.0f }, HalfExtent);
		const FVec2 Centre = Maho::DecalLocalUvCpu(FVec3{ 0.0f, 0.0f, 0.0f }, HalfExtent);
		Expect(std::fabs(Left.X) < 1.0e-6f && std::fabs(Right.X - 1.0f) < 1.0e-6f,
			(std::string("R4 decal UV: HARD: `u = 0.5 + LocalPos.y / (2 * HalfExtent.y)` -- U is 0 at "
						  "-Y and 1 at +Y (got ")
				+ std::to_string(Left.X) + " .. " + std::to_string(Right.X) + ")").c_str());
		Expect(std::fabs(Top.Y) < 1.0e-6f && std::fabs(Bottom.Y - 1.0f) < 1.0e-6f,
			(std::string("R4 decal UV: HARD: `v = 0.5 + LocalPos.x / (2 * HalfExtent.x)` -- V is 0 at "
						  "-X (the image TOP) and 1 at +X (the image BOTTOM), with NO V flip (got ")
				+ std::to_string(Top.Y) + " .. " + std::to_string(Bottom.Y) + ")").c_str());
		Expect(std::fabs(Centre.X - 0.5f) < 1.0e-6f && std::fabs(Centre.Y - 0.5f) < 1.0e-6f,
			"R4 decal UV: the box centre samples the centre of the atlas cell (0.5, 0.5)");

		// (3) THE SCREEN-SPACE STATEMENT: with a camera in FRONT of the plate (looking along world -Z),
		//     the U end point lands to the RIGHT and the V end point BELOW the centre. This is what "the
		//     sign is upright" means to a player, and it is the statement the pre-fix stage violated (the
		//     two axes were swapped, so the triangle pointed along the column).
		const FCamera Camera = MakeCamera(FVec3{ 0.0f, 0.0f, 8.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
			Maho::KPi / 3.0f, KWidth / KHeight, 0.1f, 20000.0f);
		const FVec3 WorldRight = FVec3{ UAxis.X * HalfExtent.Y, UAxis.Y * HalfExtent.Y,
			UAxis.Z * HalfExtent.Y };
		const FVec3 WorldDown = FVec3{ VAxis.X * HalfExtent.X, VAxis.Y * HalfExtent.X,
			VAxis.Z * HalfExtent.X };
		float CentreX = 0.0f;
		float CentreY = 0.0f;
		float RightX  = 0.0f;
		float RightY  = 0.0f;
		float DownX   = 0.0f;
		float DownY   = 0.0f;
		const bool bProjected = Maho::DecalProjectToFramebuffer(Camera.ViewProj, FVec3{},
								   KWidth, KHeight, CentreX, CentreY)
			&& Maho::DecalProjectToFramebuffer(Camera.ViewProj, WorldRight, KWidth, KHeight, RightX, RightY)
			&& Maho::DecalProjectToFramebuffer(Camera.ViewProj, WorldDown, KWidth, KHeight, DownX, DownY);
		Expect(bProjected, "R4 decal UV: the three UV end points project in front of the camera");
		Expect(bProjected && RightX > CentreX + 1.0f,
			(std::string("R4 decal UV: HARD: the U = 1 end lands to the RIGHT of the box centre on screen "
						  "(x ") + std::to_string(RightX) + " vs " + std::to_string(CentreX)
				+ ") -- no mirror, no roll").c_str());
		Expect(bProjected && DownY > CentreY + 1.0f,
			(std::string("R4 decal UV: HARD: the V = 1 end lands BELOW the box centre on screen (y ")
				+ std::to_string(DownY) + " vs " + std::to_string(CentreY)
				+ ") -- the sign is not upside down").c_str());
	}

	// (4) THE SHIPPED GLSL. The literal is the source the pass compiles, so it must carry the `.zy`
	//     expression and must NOT carry the old `0.5 - LocalPos.y` one.
	{
		const std::string Source = Maho::GPUDriven::Detail::BuildDecalFragmentSource(false, false);
		Expect(Source.find("LocalPos.y / (2.0 * HalfExtent.y) + 0.5") != std::string::npos,
			"R4 decal UV: HARD: the fragment stage's U is `LocalPos.y / (2 * HalfExtent.y) + 0.5` "
			"(UE 5.6 `DecalVector.zyx`)");
		Expect(Source.find("LocalPos.x / (2.0 * HalfExtent.x) + 0.5") != std::string::npos,
			"R4 decal UV: HARD: the fragment stage's V is `LocalPos.x / (2 * HalfExtent.x) + 0.5`");
		Expect(Source.find("0.5 - LocalPos.y") == std::string::npos
				&& Source.find("0.5 + LocalPos.x / (2.0 * HalfExtent.x)") == std::string::npos,
			"R4 decal UV: HARD: the OLD `(LocalPos.x, 0.5 - LocalPos.y)` expression is GONE from the "
			"compiled source (it is the 90-degree roll this round fixes)");
	}

	std::printf("[R4] decal UV: UE 5.6 `.zyx` swizzle -- U=+Y(right), V=+X(down), GLSL verified\n");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The entry point
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the whole Round 4 decal-visibility suite (CPU only: no device, no plugin install).
inline void RunRound4DecalVisibilityTests()
{
	TestDecalProxyWinding();
	TestDecalViewProjInverse();
	TestDecalBackFaceCoverage();
	TestDecalUvAxes();
	std::printf("[R4] decal visibility suite done (winding / projection / cull pair / UV axes)\n");
}

} // namespace MahoSandboxRound4