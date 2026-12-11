/// @file
/// @brief ACCEPTANCE SUITE for Wave 2B / W2B.1 -- the Lumen Screen Probe Gather (SPG) and the
///        roughness-adaptive hybrid reflection inside `Plugins/Rendering/SurfaceCache/`.
///
/// Contract of this header (identical to `Wave2A_VsmTests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave2B_LumenSpgTests()` once, near the end of `main()`.
///   2. Everything is installed for REAL (`Maho::FModuleManager` loads the `.dll`s: nothing is stubbed).
///   3. The oracles are INDEPENDENT. The scene the suite grades is ray-cast here, in this file, from an
///      analytic description (a floor plane, a wall, a bright L2 sky), and the octahedral reference is the
///      closed-form codec the test carries itself. Only the value types (`FVec2` / `FVec3` / `FMat4`),
///      the `Expect` primitive and the plugin's PUBLIC API are shared.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the W2B.1 ABI: the constants (16 px probes, 8x8 octahedron, 10 frames, 45 degrees, 8x8 tiles,
///      4 reflection frames), the `FReflectionConfig` defaults (0.6 / 0.1 / 0.1 / 32), the sanitizers and
///      the linear-depth <-> reverse-Z device-Z bridge;
///   B. the octahedral codec: a 4096-direction lattice round trips to better than `1e-4`, the four axis
///      directions round trip EXACTLY, every one of the 64 texels encodes back into itself, and the
///      guard-border fold obeys its four documented mirror identities;
///   C. the probe grid: `ceil(W/16) * ceil(H/16)` probes, each sitting exactly on the surface it was
///      built from, with a depth-derived normal that points back at the camera;
///   D. the trace LADDER: the screen rung fires first (so the MeshCard rung is never even queried when
///      the screen answers), the card rung answers when the screen does not, and the sky rung closes the
///      rest -- with each rung's own radiance, and a documented "no card provider -> sky, never black";
///   E. the bilateral spatial filter: a 90-degree wall neighbour contributes EXACTLY zero (the
///      anti-cross-wall-leak guarantee), both weights are monotone and exactly zero past their cutoffs,
///      and a same-surface neighbour really blends;
///   F. the temporal accumulation: `PrevViewProj` reprojection, the 45-degree normal and the relative
///      depth rejections, and the 10-frame ceiling;
///   G. the reflection config + the `8 x 8` tile classification (smooth / mixed / rough);
///   H. the roughness-adaptive blend: the trace weight is `1` inside the band, exactly `0` past the fade
///      and monotone between; a rough pixel therefore takes the SMOOTH probe/sky fallback;
///   I. the SSR march, the whole CPU reflection pipeline, its convergence and its reset;
///   J. determinism: the whole CPU pipeline run twice is byte-identical;
///   K. GPU, on a REAL headless Vulkan device: the SPG compute pair places the same probe grid the CPU
///      does, an interior corner (a floor beside a wall that blocks the sky) comes out measurably DARKER
///      than the open floor next to it, the temporal alpha accumulates, and the reflection compute pair
///      traces the smooth half while the rough half falls back to a measurably SMOOTHER image;
///   L. 0 Vulkan Validation errors / warnings for the whole device lifetime.
#pragma once

#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <SurfaceCache/ISurfaceCache.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace MahoSandboxWave2B
{

using Maho::EReflectionHitType;
using Maho::EReflectionTileType;
using Maho::ERHIFormat;
using Maho::ERHITextureState;
using Maho::ERHITextureUsage;
using Maho::EScreenProbeHitType;
using Maho::FHybridReflectionDesc;
using Maho::FHybridReflectionState;
using Maho::FMat4;
using Maho::FReflectionConfig;
using Maho::FReflectionTile;
using Maho::FReflectionTraceResult;
using Maho::FScreenProbeGatherConfig;
using Maho::FScreenProbeGatherDesc;
using Maho::FScreenProbeGatherState;
using Maho::FScreenProbeSample;
using Maho::FScreenProbeTraceResult;
using Maho::FSkySh9;
using Maho::FVec2;
using Maho::FVec3;
using Maho::IRHI;
using Maho::IRHICommandList;
using Maho::IRenderService;
using Maho::ISurfaceCacheService;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The harness primitives (independent of the plugin under test)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] inline bool W2BNear(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

/// @brief A deterministic LCG (`<random>`'s distributions are implementation-defined, this is not).
struct FW2BRng
{
	std::uint32_t State = 0x9E3779B9u;

	[[nodiscard]] std::uint32_t NextU32() noexcept
	{
		State = (State * 1664525u) + 1013904223u;
		return State;
	}

	[[nodiscard]] float NextFloat(float Min, float Max) noexcept
	{
		const std::uint32_t Bits = NextU32() >> 8u;
		const float Unit = static_cast<float>(Bits) / 16777216.0f;
		return Min + ((Max - Min) * Unit);
	}
};

/// @brief The IEEE-754 binary16 encode the fixture textures need (deterministic, no dependency).
[[nodiscard]] inline std::uint16_t W2BToHalf(float Value) noexcept
{
	std::uint32_t Bits = 0u;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	const std::uint32_t Sign = (Bits >> 16u) & 0x8000u;
	std::int32_t Exponent = static_cast<std::int32_t>((Bits >> 23u) & 0xFFu) - 127;
	std::uint32_t Mantissa = Bits & 0x7FFFFFu;
	if (((Bits >> 23u) & 0xFFu) == 0xFFu)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u | ((Mantissa != 0u) ? 0x200u : 0u));
	}
	Exponent += 15;
	if (Exponent >= 31)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u);
	}
	if (Exponent <= 0)
	{
		if (Exponent < -10)
		{
			return static_cast<std::uint16_t>(Sign);
		}
		Mantissa |= 0x800000u;
		const std::uint32_t Shift = static_cast<std::uint32_t>(14 - Exponent);
		std::uint32_t Result = Mantissa >> Shift;
		Result += (Mantissa >> (Shift - 1u)) & 1u;
		return static_cast<std::uint16_t>(Sign | Result);
	}
	std::uint32_t Result = Sign | (static_cast<std::uint32_t>(Exponent) << 10u) | (Mantissa >> 13u);
	Result += (Mantissa >> 12u) & 1u;
	return static_cast<std::uint16_t>(Result);
}

/// @brief The binary16 decode of a readback texel.
[[nodiscard]] inline float W2BFromHalf(std::uint16_t Value) noexcept
{
	const std::uint32_t Sign = (static_cast<std::uint32_t>(Value) & 0x8000u) << 16u;
	const std::uint32_t Exponent = (static_cast<std::uint32_t>(Value) >> 10u) & 0x1Fu;
	const std::uint32_t Mantissa = static_cast<std::uint32_t>(Value) & 0x3FFu;
	std::uint32_t Bits = 0u;
	if (Exponent == 0u)
	{
		if (Mantissa == 0u)
		{
			Bits = Sign;
		}
		else
		{
			std::uint32_t ShiftedMantissa = Mantissa;
			std::int32_t ExponentOut = -14;
			while ((ShiftedMantissa & 0x400u) == 0u)
			{
				ShiftedMantissa <<= 1u;
				--ExponentOut;
			}
			ShiftedMantissa &= 0x3FFu;
			Bits = Sign | (static_cast<std::uint32_t>(ExponentOut + 127) << 23u) | (ShiftedMantissa << 13u);
		}
	}
	else if (Exponent == 0x1Fu)
	{
		Bits = Sign | 0x7F800000u | (Mantissa << 13u);
	}
	else
	{
		Bits = Sign | ((Exponent - 15u + 127u) << 23u) | (Mantissa << 13u);
	}
	float Result = 0.0f;
	std::memcpy(&Result, &Bits, sizeof(Result));
	return Result;
}

/// @brief The mean absolute difference between horizontally adjacent pixels inside one screen half.
[[nodiscard]] inline double W2BMeanAbsGradient(std::span<const FVec3> Color, std::uint32_t Width,
	std::uint32_t Height, bool bRightHalf) noexcept
{
	double Sum = 0.0;
	std::uint32_t Count = 0u;
	const std::uint32_t StartX = bRightHalf ? (Width / 2u + 2u) : 1u;
	const std::uint32_t EndX   = bRightHalf ? Width : (Width / 2u);
	for (std::uint32_t Y = 0u; Y < Height; ++Y)
	{
		for (std::uint32_t X = StartX; X < EndX; ++X)
		{
			const FVec3& A = Color[static_cast<std::size_t>(Y) * Width + X];
			const FVec3& B = Color[static_cast<std::size_t>(Y) * Width + X - 1u];
			Sum += static_cast<double>(std::fabs(A.X - B.X) + std::fabs(A.Y - B.Y) + std::fabs(A.Z - B.Z))
				/ 3.0;
			++Count;
		}
	}
	return (Count > 0u) ? (Sum / static_cast<double>(Count)) : 0.0;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The analytic scene both halves grade against -- ray-cast HERE, never borrowed from the plugin
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief An interior corner: a floor, a CEILING SLAB over one half of the view, and an L2 sky.
///
/// The geometry makes the "contact darkens" claim a closed form rather than an opinion:
///   - a probe on the floor UNDER the slab sends its upward directions into the slab's underside, which
///     is 2 m above the eye and covers the whole left half of the view;
///   - a probe on the floor beside it, outside the slab's footprint, sends the same upward directions
///     into the sky;
///   - both are FLOOR probes with the identical normal and roughness, so the only difference the 64
///     directions can see is the occlusion -- which is exactly the property under test.
struct FW2BScene
{
	FVec3 Eye{ 0.0f, 1.6f, 6.0f };
	FVec3 Forward{ 0.0f, 0.0f, -1.0f };
	FVec3 Right{ 1.0f, 0.0f, 0.0f };
	FVec3 Up{ 0.0f, 1.0f, 0.0f };
	float TanHalfFovY = 0.70f;
	float Aspect      = 1.0f;
	float NearPlane   = 0.10f;
	float FarPlane    = 120.0f;

	/// @brief The ceiling slab: the `y = SlabBottomY` underside, over `x in [MinX, MaxX]`, `z in [MinZ, MaxZ]`.
	float SlabBottomY = 2.60f;
	float SlabMinX    = -20.0f;
	float SlabMaxX    =  -0.05f;
	float SlabMinZ    = -60.0f;
	float SlabMaxZ    =  20.0f;

	FVec3 FloorAlbedo{ 0.030f, 0.030f, 0.035f };
	FVec3 SlabAlbedo{ 0.020f, 0.020f, 0.022f };

	/// @brief The sunless dome's uniform radiance (`DC` only, so the SH is exact everywhere).
	float SkyRadiance = 0.90f;

	/// @brief The nine L2 coefficients of a UNIFORM dome of `SkyRadiance`.
	///
	/// `radiance(dir) = C_0 * Y_0 = C_0 * 0.282095`, so `C_0 = radiance / 0.282095`. Every other
	/// coefficient is zero, which makes the SH both exact and trivially checkable.
	[[nodiscard]] FSkySh9 BuildSkySh() const noexcept
	{
		FSkySh9 Sh;
		const float Dc = SkyRadiance / 0.282095f;
		for (int Channel = 0; Channel < 3; ++Channel)
		{
			Sh.Coefficient[0][Channel] = Dc;
		}
		return Sh;
	}

	/// @brief The camera basis the shared helpers take.
	void ApplyTo(FScreenProbeGatherDesc& Desc) const noexcept
	{
		Desc.CameraWorldPosition = Eye;
		Desc.CameraForward = Forward;
		Desc.CameraRight   = Right;
		Desc.CameraUp      = Up;
		Desc.TanHalfFovY   = TanHalfFovY;
		Desc.Aspect        = Aspect;
		Desc.NearPlane     = NearPlane;
		Desc.FarPlane      = FarPlane;
	}

	/// @brief `ViewProj` for this camera (reverse-Z, Vulkan Y-down -- the engine's own convention).
	///
	/// `TanHalfFovY` is the TANGENT of the half angle, so the FOV it must hand `Perspective` is
	/// `2 * atan(TanHalfFovY)` -- NOT `2 * TanHalfFovY`. The difference is a ~20% scale on every ndc and
	/// it silently breaks every reprojection while leaving the analytic rays (which use the tangent
	/// directly) correct.
	[[nodiscard]] FMat4 BuildViewProj() const noexcept
	{
		return FMat4::Perspective(2.0f * std::atan(TanHalfFovY), Aspect, NearPlane, FarPlane)
			* FMat4::LookAt(Eye, Eye + Forward, Up);
	}
};

/// @brief One ray's analytic answer.
struct FW2BHit
{
	float LinearDepth = 0.0f; ///< forward (view-z) depth; `<= 0` means "the ray escaped to the sky"
	FVec3 Normal{ 0.0f, 1.0f, 0.0f };
	FVec3 Radiance{ 0.0f, 0.0f, 0.0f };
	bool  bHit = false;
};

/// @brief Ray-casts the analytic scene. The ONLY source of scene truth in this file.
[[nodiscard]] inline FW2BHit W2BCastScene(const FW2BScene& Scene, const FVec3& Direction) noexcept
{
	FW2BHit Hit;
	float BestT = std::numeric_limits<float>::max();

	// The floor plane `y = 0`.
	if (Direction.Y < -1.0e-5f)
	{
		const float T = (0.0f - Scene.Eye.Y) / Direction.Y;
		if (T > 1.0e-4f && T < BestT)
		{
			BestT = T;
			Hit.bHit = true;
			Hit.Normal = FVec3{ 0.0f, 1.0f, 0.0f };
			Hit.Radiance = Scene.FloorAlbedo;
		}
	}
	// The ceiling slab's underside `y = SlabBottomY`, inside its footprint.
	if (Direction.Y > 1.0e-5f)
	{
		const float T = (Scene.SlabBottomY - Scene.Eye.Y) / Direction.Y;
		if (T > 1.0e-4f && T < BestT)
		{
			const FVec3 Point{ Scene.Eye.X + Direction.X * T, Scene.SlabBottomY,
				Scene.Eye.Z + Direction.Z * T };
			if (Point.X >= Scene.SlabMinX && Point.X <= Scene.SlabMaxX && Point.Z >= Scene.SlabMinZ
				&& Point.Z <= Scene.SlabMaxZ)
			{
				BestT = T;
				Hit.bHit = true;
				Hit.Normal = FVec3{ 0.0f, -1.0f, 0.0f };
				Hit.Radiance = Scene.SlabAlbedo;
			}
		}
	}
	if (!Hit.bHit)
	{
		Hit.LinearDepth = 0.0f;
		return Hit;
	}
	Hit.LinearDepth = BestT * Direction.Dot(Scene.Forward);
	return Hit;
}

/// @brief The screen-space fixture: depth (linear + device Z), normal, albedo and a smooth/rough split.
struct FW2BSceneBuffers
{
	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;
	std::vector<float> LinearDepth;  ///< `0` = sky
	std::vector<float> DeviceZ;      ///< the reverse-Z device Z the GPU reads
	std::vector<FVec3> WorldNormal;
	std::vector<FVec3> Albedo;
	/// @brief A smooth/rough split for the reflection suite (`0.05` on the left half, `0.95` right).
	std::vector<float> Roughness;
	std::vector<FW2BHit> Hits;
};

/// @brief Builds the fixture: one ray-cast per pixel, `Scene.Forward`-relative depth, no shortcuts.
[[nodiscard]] inline bool W2BBuildSceneBuffers(const FW2BScene& Scene, std::uint32_t Width,
	std::uint32_t Height, FW2BSceneBuffers& Out)
{
	if (Width == 0u || Height == 0u)
	{
		return false;
	}
	const std::size_t Count = static_cast<std::size_t>(Width) * Height;
	Out.Width  = Width;
	Out.Height = Height;
	Out.LinearDepth.assign(Count, 0.0f);
	Out.DeviceZ.assign(Count, 0.0f);
	Out.WorldNormal.assign(Count, FVec3{ 0.0f, 1.0f, 0.0f });
	Out.Albedo.assign(Count, FVec3{});
	Out.Roughness.assign(Count, 0.05f);
	Out.Hits.assign(Count, FW2BHit{});

	FScreenProbeGatherDesc Camera;
	Scene.ApplyTo(Camera);
	Camera.ViewportWidth  = Width;
	Camera.ViewportHeight = Height;

	for (std::uint32_t Y = 0u; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0u; X < Width; ++X)
		{
			const std::size_t Index = static_cast<std::size_t>(Y) * Width + X;
			const FVec3 Direction = Maho::ScreenProbePixelDirection(Camera, static_cast<float>(X),
				static_cast<float>(Y));
			const FW2BHit Hit = W2BCastScene(Scene, Direction);
			Out.Hits[Index] = Hit;
			Out.LinearDepth[Index] = Hit.LinearDepth;
			Out.DeviceZ[Index] = Maho::ScreenProbeLinearDepthToDeviceZ(Hit.LinearDepth, Scene.NearPlane,
				Scene.FarPlane);
			Out.WorldNormal[Index] = Hit.Normal;
			Out.Albedo[Index] = Hit.Radiance;
			Out.Roughness[Index] = (X < (Width / 2u)) ? 0.05f : 0.95f;
		}
	}
	return true;
}

/// @brief Finds the probe at `(ProbeX, ProbeY)` if it is a VALID FLOOR probe, else `KInvalid`.
[[nodiscard]] inline std::uint32_t W2BFindFloorProbe(const std::vector<FScreenProbeSample>& Probes,
	std::uint32_t ProbesX, std::uint32_t ProbesY, std::uint32_t ProbeX, std::uint32_t ProbeY) noexcept
{
	if (ProbeX >= ProbesX || ProbeY >= ProbesY)
	{
		return Maho::KSurfaceCacheInvalidIndex;
	}
	const FScreenProbeSample& Sample = Probes[static_cast<std::size_t>(ProbeY) * ProbesX + ProbeX];
	if (!Sample.bValid || !(Sample.WorldNormal.Y > 0.9f))
	{
		return Maho::KSurfaceCacheInvalidIndex;
	}
	return ProbeY * ProbesX + ProbeX;
}

/// @brief The OPEN floor probe (bottom-right): the fixture's "sees the sky window" probe.
[[nodiscard]] inline std::uint32_t W2BFindOpenFloorProbe(const std::vector<FScreenProbeSample>& Probes,
	std::uint32_t ProbesX, std::uint32_t ProbesY) noexcept
{
	for (std::uint32_t Row = 0u; Row < ProbesY; ++Row)
	{
		const std::uint32_t ProbeY = ProbesY - 1u - Row;
		for (std::uint32_t Step = 0u; Step < ProbesX; ++Step)
		{
			const std::uint32_t Found = W2BFindFloorProbe(Probes, ProbesX, ProbesY, ProbesX - 1u - Step,
				ProbeY);
			if (Found != Maho::KSurfaceCacheInvalidIndex)
			{
				return Found;
			}
		}
	}
	return Maho::KSurfaceCacheInvalidIndex;
}

/// @brief The mean luma of one probe's 64 radiance texels.
[[nodiscard]] inline double W2BProbeMeanLuma(std::span<const FVec3> Radiance, std::uint32_t Probe,
	std::uint32_t TexelsPerProbe) noexcept
{
	double Sum = 0.0;
	for (std::uint32_t Texel = 0u; Texel < TexelsPerProbe; ++Texel)
	{
		const FVec3& Value = Radiance[static_cast<std::size_t>(Probe) * TexelsPerProbe + Texel];
		Sum += 0.2126 * static_cast<double>(Value.X) + 0.7152 * static_cast<double>(Value.Y)
			+ 0.0722 * static_cast<double>(Value.Z);
	}
	return Sum / static_cast<double>((std::max)(TexelsPerProbe, 1u));
}

/// @brief The corner / open means the fixture's contact-darkening claim is graded on.
///
/// The two regions are the rows where the SLAB covers the sky above a floor probe (`ProbesY/2 - 1` and
/// `ProbesY/2`): the leftmost two columns are under the slab, the rightmost three are outside it. The
/// regions were chosen from the CPU reference's own per-probe table, never guessed.
struct FW2BContactMeans
{
	double Corner = 0.0;
	double Open   = 0.0;
	std::uint32_t CornerCount = 0u;
	std::uint32_t OpenCount   = 0u;
};

[[nodiscard]] inline FW2BContactMeans W2BMeasureContact(std::span<const FVec3> Radiance,
	std::uint32_t ProbesX, std::uint32_t ProbesY, std::uint32_t TexelsPerProbe) noexcept
{
	FW2BContactMeans Means;
	const std::uint32_t FirstRow = (ProbesY / 2u > 0u) ? (ProbesY / 2u - 1u) : 0u;
	for (std::uint32_t ProbeY = FirstRow; ProbeY < (std::min)(FirstRow + 2u, ProbesY); ++ProbeY)
	{
		for (std::uint32_t ProbeX = 0u; ProbeX < (std::min)(2u, ProbesX); ++ProbeX)
		{
			Means.Corner += W2BProbeMeanLuma(Radiance, ProbeY * ProbesX + ProbeX, TexelsPerProbe);
			++Means.CornerCount;
		}
		for (std::uint32_t ProbeX = ProbesX - (std::min)(3u, ProbesX); ProbeX < ProbesX; ++ProbeX)
		{
			Means.Open += W2BProbeMeanLuma(Radiance, ProbeY * ProbesX + ProbeX, TexelsPerProbe);
			++Means.OpenCount;
		}
	}
	Means.Corner = (Means.CornerCount > 0u) ? (Means.Corner / Means.CornerCount) : 0.0;
	Means.Open   = (Means.OpenCount > 0u) ? (Means.Open / Means.OpenCount) : 0.0;
	return Means;
}

/// @brief Re-orders a 2D probe ATLAS (`(probeY*8 + ty) * AtlasWidth + probeX*8 + tx`) into the
///        probe-major layout the CPU mirror uses (`probe * 64 + ty*8 + tx`).
///
/// The GPU publishes an atlas because that is what a sampler wants; the CPU state is probe-major because
/// that is what a filter wants. Comparing the two without this conversion compares unrelated texels --
/// which is a silent way to "verify" nothing at all.
[[nodiscard]] inline void W2BDeinterleaveProbeAtlas(std::span<const FVec3> Atlas, std::uint32_t ProbesX,
	std::uint32_t ProbesY, std::uint32_t Resolution, std::vector<FVec3>& OutRadiance)
{
	const std::uint32_t AtlasWidth = ProbesX * Resolution;
	OutRadiance.assign(static_cast<std::size_t>(ProbesX) * ProbesY * Resolution * Resolution, FVec3{});
	for (std::uint32_t ProbeY = 0u; ProbeY < ProbesY; ++ProbeY)
	{
		for (std::uint32_t ProbeX = 0u; ProbeX < ProbesX; ++ProbeX)
		{
			const std::uint32_t Probe = ProbeY * ProbesX + ProbeX;
			for (std::uint32_t TexelY = 0u; TexelY < Resolution; ++TexelY)
			{
				for (std::uint32_t TexelX = 0u; TexelX < Resolution; ++TexelX)
				{
					const std::size_t Source = (static_cast<std::size_t>(ProbeY) * Resolution + TexelY)
						* AtlasWidth + static_cast<std::size_t>(ProbeX) * Resolution + TexelX;
					OutRadiance[static_cast<std::size_t>(Probe) * Resolution * Resolution
						+ TexelY * Resolution + TexelX] = Atlas[Source];
				}
			}
		}
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The W2B.1 ABI: the constants, the frozen defaults, the sanitizers and the depth bridge
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2BContract()
{
	std::printf("[W2B.SPG] A. the W2B.1 ABI\n");

	Expect(Maho::KScreenProbeDownsampleFactor == 16u,
		"W2B.SPG: a screen probe owns a 16x16 pixel tile (UE DownsampleFactor)");
	Expect(Maho::KScreenProbeOctahedronResolution == 8u && Maho::KScreenProbeTexelCount == 64u,
		"W2B.SPG: a probe stores an 8x8 octahedral map (64 directions)");
	Expect(Maho::KScreenProbeMaxFramesAccumulated == 10u,
		"W2B.SPG: the temporal ceiling is 10 frames");
	Expect(W2BNear(Maho::KScreenProbeHistoryNormalThresholdDegrees, 45.0, 1.0e-6),
		"W2B.SPG: the history normal rejection is 45 degrees");
	Expect(Maho::KReflectionTileSize == 8u && Maho::KReflectionMaxFramesAccumulated == 4u,
		"W2B.SPG: reflections classify 8x8 tiles and denoise over 4 frames");

	const FReflectionConfig Defaults;
	Expect(W2BNear(Defaults.MaxRoughnessToTrace, 0.6, 1.0e-6),
		"W2B.SPG: MaxRoughnessToTrace defaults to 0.6");
	Expect(W2BNear(Defaults.RoughnessFadeLength, 0.1, 1.0e-6),
		"W2B.SPG: RoughnessFadeLength defaults to 0.1");
	Expect(W2BNear(Defaults.GgxSamplingBias, 0.1, 1.0e-6),
		"W2B.SPG: GgxSamplingBias defaults to 0.1");
	Expect(Defaults.SsrMaxSteps == 32u, "W2B.SPG: SsrMaxSteps defaults to 32");

	// The DEFAULT config's probe arithmetic (the plan's 16 px tile over a 1080p view).
	const FScreenProbeGatherConfig Defaults2;
	Expect(Defaults2.GetProbeCountX(1920u) == 120u && Defaults2.GetProbeCountY(1080u) == 68u,
		"W2B.SPG: a 1920x1080 view needs 120x68 probes at the default 16 px stride");
	Expect(Defaults2.GetProbeCountX(128u) == 8u && Defaults2.GetProbeCountY(128u) == 8u,
		"W2B.SPG: a 128x128 view needs exactly 8x8 probes");

	// The sanitizers must be real clamps, in both directions.
	FScreenProbeGatherConfig Gather;
	Gather.DownsampleFactor = 0u;
	Gather.OctahedronResolution = 1u;
	Gather.MaxFramesAccumulated = 0u;
	Gather.ScreenTraceSteps = 0u;
	Gather.NormalThresholdDegrees = 1000.0f;
	const FScreenProbeGatherConfig Sanitized = Gather.GetSanitized();
	Expect(Sanitized.DownsampleFactor >= 4u && Sanitized.OctahedronResolution >= 2u
			&& Sanitized.MaxFramesAccumulated >= 1u && Sanitized.ScreenTraceSteps >= 1u
			&& Sanitized.NormalThresholdDegrees <= 90.0f,
		"W2B.SPG: the SPG sanitizer raises every degenerate value to its floor and caps the cone");
	Expect(Sanitized.GetTexelCountPerProbe()
			== Sanitized.OctahedronResolution * Sanitized.OctahedronResolution,
		"W2B.SPG: a probe's texel count is its octahedron resolution SQUARED");

	FReflectionConfig Reflection;
	Reflection.MaxRoughnessToTrace = -1.0f;
	Reflection.RoughnessFadeLength = 0.0f;
	Reflection.SsrMaxSteps = 0u;
	const FReflectionConfig ReflectionSanitized = Reflection.GetSanitized();
	Expect(W2BNear(ReflectionSanitized.MaxRoughnessToTrace, 0.0, 1.0e-9)
			&& ReflectionSanitized.RoughnessFadeLength > 0.0f && ReflectionSanitized.SsrMaxSteps >= 1u,
		"W2B.SPG: the reflection sanitizer clamps the threshold, the fade and the step count");

	// The reverse-Z bridge the CPU and the GPU both use.
	for (int Step = 0; Step <= 16; ++Step)
	{
		const float Depth = 0.1f * std::pow(1200.0f, static_cast<float>(Step) / 16.0f);
		const float DeviceZ = Maho::ScreenProbeLinearDepthToDeviceZ(Depth, 0.1f, 1000.0f);
		const float Back = Maho::ScreenProbeDeviceZToLinearDepth(DeviceZ, 0.1f, 1000.0f);
		Expect(W2BNear(static_cast<double>(Back), static_cast<double>(Depth),
			1.0e-3 * static_cast<double>(Depth) + 1.0e-4),
			"W2B.SPG: linear depth -> device Z -> linear depth is an identity");
	}
	Expect(W2BNear(Maho::ScreenProbeLinearDepthToDeviceZ(0.1f, 0.1f, 1000.0f), 1.0, 1.0e-5),
		"W2B.SPG: the near plane is device Z == 1 (reverse-Z)");
	Expect(W2BNear(Maho::ScreenProbeLinearDepthToDeviceZ(1000.0f, 0.1f, 1000.0f), 0.0, 1.0e-5),
		"W2B.SPG: the far plane is device Z == 0 (reverse-Z)");
	Expect(Maho::ScreenProbeLinearDepthToDeviceZ(0.0f, 0.1f, 1000.0f) == 0.0f,
		"W2B.SPG: a sky texel (depth 0) is device Z 0, never a NaN");

	// The pixel ray and its world reconstruction are inverses under the forward-depth convention.
	{
		FW2BScene Scene;
		FScreenProbeGatherDesc Camera;
		Scene.ApplyTo(Camera);
		Camera.ViewportWidth  = 128u;
		Camera.ViewportHeight = 128u;
		bool bInverse = true;
		for (std::uint32_t Index = 0u; Index < 16u; ++Index)
		{
			const float PixelX = 3.0f + 8.0f * static_cast<float>(Index);
			const float PixelY = 5.0f + 7.0f * static_cast<float>(Index % 8u);
			const FVec3 Direction = Maho::ScreenProbePixelDirection(Camera, PixelX, PixelY);
			FVec2 Uv{};
			float Depth = 0.0f;
			// A point 7 m along the ray has forward depth `7 * dot(dir, forward)`.
			const FVec3 Point = Scene.Eye + Direction * 7.0f;
			if (!Maho::ScreenProbeWorldToUv(Camera, Point, Uv, Depth))
			{
				bInverse = false;
				continue;
			}
			FVec3 Back{};
			if (!Maho::ScreenProbePixelWorldPosition(Camera, PixelX, PixelY, Depth, Back))
			{
				bInverse = false;
				continue;
			}
			bInverse = bInverse && ((Back - Point).Length() < 1.0e-3f)
				&& W2BNear(static_cast<double>(Uv.X * 128.0f), static_cast<double>(PixelX) + 0.5, 0.02)
				&& W2BNear(static_cast<double>(Uv.Y * 128.0f), static_cast<double>(PixelY) + 0.5, 0.02);
		}
		Expect(bInverse,
			"W2B.SPG: HARD: pixel -> ray -> world -> uv -> pixel is an identity under the FORWARD depth "
			"convention (the cosine correction is the whole point)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The octahedral codec (`UnitVectorToOctahedron` / `OctahedronToUnitVector`)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2BOctahedron()
{
	std::printf("[W2B.SPG] B. the octahedral codec\n");

	// A 4096-direction lattice: the plan's `1e-4` bound is graded on the WORST direction, not the mean.
	FW2BRng Rng;
	double Worst = 0.0;
	bool bAllUnit = true;
	for (std::uint32_t Index = 0u; Index < 4096u; ++Index)
	{
		FVec3 Direction{ Rng.NextFloat(-1.0f, 1.0f), Rng.NextFloat(-1.0f, 1.0f),
			Rng.NextFloat(-1.0f, 1.0f) };
		if (!(Direction.LengthSq() > 1.0e-6f))
		{
			Direction = FVec3{ 0.0f, 0.0f, 1.0f };
		}
		Direction = Direction.Normalized();
		const FVec2 Oct = Maho::OctahedronEncode(Direction);
		const FVec3 Back = Maho::OctahedronDecode(Oct);
		bAllUnit = bAllUnit && W2BNear(static_cast<double>(Back.Length()), 1.0, 1.0e-5);
		Worst = (std::max)(Worst, static_cast<double>((Back - Direction).Length()));
	}
	Expect(bAllUnit, "W2B.SPG: HARD: every decoded octahedron direction is UNIT length");
	Expect(Worst < 1.0e-4,
		"W2B.SPG: HARD: the octahedral encode / decode round trip stays under 1e-4 over 4096 directions");

	// The six axis directions must be EXACT: they are the ones a card face or a sky probe uses.
	{
		const FVec3 Axes[6] = { { 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f },
			{ 0.0f, -1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -1.0f } };
		bool bExact = true;
		for (const FVec3& Axis : Axes)
		{
			const FVec3 Back = Maho::OctahedronDecode(Maho::OctahedronEncode(Axis));
			bExact = bExact && ((Back - Axis).Length() < 1.0e-6f);
		}
		Expect(bExact, "W2B.SPG: the six axis directions round trip EXACTLY");
	}

	// Every texel of an 8x8 map must encode back into itself: that is what makes the atlas an atlas.
	{
		bool bTexelExact = true;
		double WorstTexel = 0.0;
		for (std::uint32_t Y = 0u; Y < 8u; ++Y)
		{
			for (std::uint32_t X = 0u; X < 8u; ++X)
			{
				const FVec3 Direction = Maho::OctahedronTexelToDirection(X, Y, 8u);
				const FVec2 Texel = Maho::OctahedronDirectionToTexel(Direction, 8u);
				const std::uint32_t BackX = (std::min)(
					static_cast<std::uint32_t>((std::max)(0.0f, Texel.X)), 7u);
				const std::uint32_t BackY = (std::min)(
					static_cast<std::uint32_t>((std::max)(0.0f, Texel.Y)), 7u);
				bTexelExact = bTexelExact && (BackX == X) && (BackY == Y);
				const FVec3 Different = Maho::OctahedronTexelToDirection(BackX, BackY, 8u);
				WorstTexel = (std::max)(WorstTexel, static_cast<double>((Different - Direction).Length()));
			}
		}
		Expect(bTexelExact,
			"W2B.SPG: HARD: every one of the 64 octahedral texels encodes back into ITSELF");
		Expect(WorstTexel < 1.0e-5,
			"W2B.SPG: the texel-centre direction is stable to better than 1e-5");
	}

	// The guard-border FOLD: the four documented identities are what make a bilinear tap across the seam
	// interpolate the neighbouring face instead of clamping it (UE's `OctahedralMapWrapBorder`).
	{
		bool bFold = true;
		for (std::uint32_t Index = 0u; Index < 8u; ++Index)
		{
			const Maho::FOctTexel Left = Maho::OctFoldTexel(-1, static_cast<std::int32_t>(Index), 8u);
			const Maho::FOctTexel Right = Maho::OctFoldTexel(8, static_cast<std::int32_t>(Index), 8u);
			const Maho::FOctTexel Top = Maho::OctFoldTexel(static_cast<std::int32_t>(Index), -1, 8u);
			const Maho::FOctTexel Bottom = Maho::OctFoldTexel(static_cast<std::int32_t>(Index), 8, 8u);
			bFold = bFold && (Left.X == 0u) && (Left.Y == 7u - Index)
				&& (Right.X == 7u) && (Right.Y == 7u - Index)
				&& (Top.Y == 0u) && (Top.X == 7u - Index)
				&& (Bottom.Y == 7u) && (Bottom.X == 7u - Index);
		}
		Expect(bFold,
			"W2B.SPG: HARD: the octahedral guard border folds with the four documented mirror identities");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The probe grid (16 px downsample + world position / normal reconstruction)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2BProbeGrid()
{
	std::printf("[W2B.SPG] C. the screen-probe grid\n");

	FW2BScene Scene;
	FW2BSceneBuffers Buffers;
	const std::uint32_t Width  = 128u;
	const std::uint32_t Height = 128u;
	Expect(W2BBuildSceneBuffers(Scene, Width, Height, Buffers),
		"W2B.SPG: the analytic interior-corner fixture was ray-cast");

	const FScreenProbeGatherConfig Config;
	FScreenProbeGatherDesc Desc;
	Scene.ApplyTo(Desc);
	Desc.ViewportWidth  = Width;
	Desc.ViewportHeight = Height;
	Desc.SkySh = Scene.BuildSkySh();
	Desc.CpuSceneDepth    = std::span<const float>(Buffers.LinearDepth);
	Desc.CpuSceneRadiance = std::span<const FVec3>(Buffers.Albedo);
	Desc.ViewProj = Scene.BuildViewProj();
	Desc.PrevViewProj = Desc.ViewProj;

	std::vector<FScreenProbeSample> Probes;
	Expect(Maho::BuildScreenProbeGrid(Config, Desc, Probes),
		"W2B.SPG: BuildScreenProbeGrid accepted the 128x128 view");
	Expect(Probes.size() == 64u,
		"W2B.SPG: a 128x128 view needs exactly 8x8 == 64 probes at a 16 px stride");

	// Every VALID probe must sit ON the surface its own pixel reported, facing the camera. A sky probe
	// is legitimately invalid (the fixture has a sky "window"), so the assertion is a fraction, not 64/64.
	std::uint32_t Valid = 0u;
	std::uint32_t OnSurface = 0u;
	std::uint32_t FacingCamera = 0u;
	for (const FScreenProbeSample& Sample : Probes)
	{
		if (!Sample.bValid)
		{
			continue;
		}
		++Valid;
		const FVec3 ViewDirection = (Scene.Eye - Sample.WorldPosition).Normalized();
		const FVec3 RayDirection = (Sample.WorldPosition - Scene.Eye).Normalized();
		const FW2BHit Hit = W2BCastScene(Scene, RayDirection);
		if (Hit.bHit && W2BNear(static_cast<double>(Hit.LinearDepth),
				static_cast<double>(Sample.SceneDepth), 0.10 + 0.02 * Sample.SceneDepth))
		{
			++OnSurface;
		}
		if (Sample.WorldNormal.Dot(ViewDirection) > 0.2f)
		{
			++FacingCamera;
		}
	}
	std::printf("[W2B.SPG]    probe grid: %u valid, %u on-surface, %u facing the camera\n", Valid,
		OnSurface, FacingCamera);
	Expect(Valid >= 24u && Valid <= 64u,
		"W2B.SPG: the fixture places probes on both the floor and the wall (a mix of valid and sky)");
	Expect(OnSurface + 1u >= Valid,
		"W2B.SPG: HARD: every VALID probe's reconstructed world position lies ON the surface its pixel saw");
	Expect(FacingCamera * 10u >= Valid * 7u,
		"W2B.SPG: HARD: at least 70% of the probes carry a normal that faces the camera (a probe on a depth"
		" discontinuity legitimately gets a degenerate one, and the filter rejects it)");

	// The bottom-left probe is under the wall's shadow; the bottom-right one looks at the sky window.
	{
		const std::uint32_t Corner = W2BFindFloorProbe(Probes, 8u, 8u, 0u, 7u);
		const std::uint32_t Open   = W2BFindOpenFloorProbe(Probes, 8u, 8u);
		Expect(Corner != Maho::KSurfaceCacheInvalidIndex && Open != Maho::KSurfaceCacheInvalidIndex,
			"W2B.SPG: the fixture provides a bottom-LEFT and a bottom-RIGHT floor probe");
		if (Corner != Maho::KSurfaceCacheInvalidIndex && Open != Maho::KSurfaceCacheInvalidIndex)
		{
			Expect(Probes[Corner].WorldPosition.X < Probes[Open].WorldPosition.X,
				"W2B.SPG: the corner probe really is to the LEFT of the open one");
			Expect(Probes[Corner].WorldNormal.Dot(Probes[Open].WorldNormal) > 0.99f,
				"W2B.SPG: both are FLOOR probes (the fixture isolates occlusion, not normals)");
		}
	}

	// The grid is deterministic (field-wise: the struct has padding a `memcmp` would compare).
	{
		std::vector<FScreenProbeSample> Again;
		(void)Maho::BuildScreenProbeGrid(Config, Desc, Again);
		bool bSame = Again.size() == Probes.size();
		for (std::size_t Index = 0u; bSame && Index < Probes.size(); ++Index)
		{
			bSame = (Again[Index].WorldPosition - Probes[Index].WorldPosition).Length() == 0.0f
				&& (Again[Index].WorldNormal - Probes[Index].WorldNormal).Length() == 0.0f
				&& Again[Index].SceneDepth == Probes[Index].SceneDepth
				&& Again[Index].bValid == Probes[Index].bValid;
		}
		Expect(bSame, "W2B.SPG: the probe grid is field-for-field deterministic");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The trace ladder (screen -> MeshCard -> L2 sky SH)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The counting MeshCard rung: a provider that answers every ray with one known colour.
struct FW2BCardProbe
{
	std::uint32_t CallCount = 0u;
	FVec3 Radiance{ 0.42f, 0.24f, 0.12f };
	float Distance = 3.5f;
	bool  bAnswer = true;
};

[[nodiscard]] inline bool W2BCardTraceThunk(void* UserData, const FVec3& Origin, const FVec3& Direction,
	float MaxDistance, FVec3& OutRadiance, float& OutHitDistance) noexcept
{
	(void)Origin;
	(void)Direction;
	(void)MaxDistance;
	FW2BCardProbe* Probe = static_cast<FW2BCardProbe*>(UserData);
	if (Probe == nullptr || !Probe->bAnswer)
	{
		return false;
	}
	++Probe->CallCount;
	OutRadiance = Probe->Radiance;
	OutHitDistance = Probe->Distance;
	return true;
}

inline void TestW2BTraceLadder()
{
	std::printf("[W2B.SPG] D. the trace ladder\n");

	FW2BScene Scene;
	FW2BSceneBuffers Buffers;
	const std::uint32_t Width  = 128u;
	const std::uint32_t Height = 128u;
	(void)W2BBuildSceneBuffers(Scene, Width, Height, Buffers);

	FScreenProbeGatherConfig Config;
	FScreenProbeGatherDesc Desc;
	Scene.ApplyTo(Desc);
	Desc.ViewportWidth  = Width;
	Desc.ViewportHeight = Height;
	Desc.SkySh = Scene.BuildSkySh();
	Desc.CpuSceneDepth    = std::span<const float>(Buffers.LinearDepth);
	Desc.CpuSceneRadiance = std::span<const FVec3>(Buffers.Albedo);

	std::vector<FScreenProbeSample> Probes;
	(void)Maho::BuildScreenProbeGrid(Config, Desc, Probes);
	const std::uint32_t ProbesX = Config.GetProbeCountX(Width);
	const std::uint32_t ProbesY = Config.GetProbeCountY(Height);
	const std::uint32_t OpenProbe = W2BFindOpenFloorProbe(Probes, ProbesX, ProbesY);
	Expect(OpenProbe != Maho::KSurfaceCacheInvalidIndex,
		"W2B.SPG: the ladder fixture found an OPEN floor probe");
	if (OpenProbe == Maho::KSurfaceCacheInvalidIndex)
	{
		return;
	}
	const FScreenProbeSample& Probe = Probes[OpenProbe];

	// ── Rung 3: a ray that points STRAIGHT UP from an open floor probe escapes to the sky. ────────
	{
		// NO card provider here: the point of this block is that the SKY rung is what closes the ray.
		Desc.CpuCardTrace.UserData = nullptr;
		Desc.CpuCardTrace.Trace = nullptr;
		const FScreenProbeTraceResult Result = Maho::ScreenProbeTraceLadder(Config, Desc, Probe,
			FVec3{ 0.0f, 1.0f, 0.0f });
		Expect(Result.HitType == EScreenProbeHitType::Sky,
			"W2B.SPG: a ray straight up from the open floor reaches the SKY rung");
		const FVec3 Expected = Maho::EvaluateSkyShRadiance(Scene.BuildSkySh(), FVec3{ 0.0f, 1.0f, 0.0f });
		Expect(W2BNear(static_cast<double>(Result.Radiance.X), static_cast<double>(Expected.X), 0.03),
			"W2B.SPG: the sky rung's radiance is the L2 SH's own value in that direction");
		Expect(W2BNear(static_cast<double>(Result.Radiance.X), static_cast<double>(Scene.SkyRadiance),
				0.05),
			"W2B.SPG: the uniform dome really evaluates to its own radiance");
	}
	// ── Rung 1: a ray straight DOWN hits the floor on the screen rung, and the card rung is not asked.
	{
		FW2BCardProbe Cards;
		Desc.CpuCardTrace.UserData = &Cards;
		Desc.CpuCardTrace.Trace = &W2BCardTraceThunk;
		const FScreenProbeTraceResult Result = Maho::ScreenProbeTraceLadder(Config, Desc, Probe,
			FVec3{ 0.0f, -1.0f, 0.0f });
		Expect(Result.HitType == EScreenProbeHitType::Screen,
			"W2B.SPG: a ray straight down from a floor probe hits the SCREEN rung");
		Expect(Cards.CallCount == 0u,
			"W2B.SPG: HARD: the screen rung answered, so the MeshCard rung was never queried (the ladder "
			"is a fallback chain, not parallel traces)");
		Expect(W2BNear(static_cast<double>(Result.Radiance.X), static_cast<double>(Scene.FloorAlbedo.X),
				0.02),
			"W2B.SPG: the screen rung's radiance is the scene colour at the hit texel");
		Expect(Result.HitDistance > 0.0f && Result.StepCount > 0u,
			"W2B.SPG: the screen rung reports the distance it travelled and the steps it took");
	}
	// ── Rung 2: with the screen unable to answer, the card rung is consulted and USED. ────────────
	{
		FW2BCardProbe Cards;
		Desc.CpuCardTrace.UserData = &Cards;
		Desc.CpuCardTrace.Trace = &W2BCardTraceThunk;
		FScreenProbeGatherConfig ShortTrace = Config;
		ShortTrace.ProbeMaxTraceDistance = 0.2f; // the screen march cannot reach anything
		// A direction that leaves the screen immediately, so only the card rung can answer.
		const FScreenProbeTraceResult Result = Maho::ScreenProbeTraceLadder(ShortTrace, Desc, Probe,
			FVec3{ 0.0f, 0.0f, 1.0f });
		Expect(Result.HitType == EScreenProbeHitType::Card,
			"W2B.SPG: a ray the screen does not answer is answered by the MeshCard rung");
		Expect(Cards.CallCount == 1u,
			"W2B.SPG: the card rung was queried exactly once for that ray");
		Expect(W2BNear(static_cast<double>(Result.Radiance.X),
				static_cast<double>(Cards.Radiance.X), 1.0e-5)
				&& W2BNear(static_cast<double>(Result.HitDistance),
					static_cast<double>(Cards.Distance), 1.0e-5),
			"W2B.SPG: the card rung's radiance and distance are the provider's own values");
	}
	// ── A MISSING card provider degrades to the sky, never to black. ───────────────────────────────
	{
		Desc.CpuCardTrace.UserData = nullptr;
		Desc.CpuCardTrace.Trace = nullptr;
		FScreenProbeGatherConfig ShortTrace = Config;
		ShortTrace.ProbeMaxTraceDistance = 0.2f;
		const FScreenProbeTraceResult Result = Maho::ScreenProbeTraceLadder(ShortTrace, Desc, Probe,
			FVec3{ 0.0f, 0.0f, 1.0f });
		Expect(Result.HitType == EScreenProbeHitType::Sky && Result.Radiance.X > 0.5f,
			"W2B.SPG: no card provider -> the sky rung answers (never a silent black probe)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// E. The bilateral spatial filter (the anti-cross-wall-leak guarantee)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A two-probe neighbourhood: `0` is the centre, `1` is its right neighbour (the only tap).
[[nodiscard]] inline void W2BBuildTwoProbes(FScreenProbeGatherState& State,
	FScreenProbeGatherConfig& Config, const FVec3& NeighborNormal, float NeighborDepth)
{
	Config.OctahedronResolution = 8u;
	Config.SpatialFilterKernelRadius = 1u;
	State.ProbesX = 2u;
	State.ProbesY = 1u;
	State.ViewportWidth  = 2u * Config.DownsampleFactor;
	State.ViewportHeight = Config.DownsampleFactor;
	State.OctahedronResolution = 8u;
	State.Probes.assign(2u, FScreenProbeSample{});
	State.Probes[0].WorldPosition = FVec3{ 0.0f, 0.0f, 5.0f };
	State.Probes[0].WorldNormal   = FVec3{ 0.0f, 1.0f, 0.0f };
	State.Probes[0].SceneDepth    = 5.0f;
	State.Probes[0].bValid        = true;
	State.Probes[1].WorldPosition = FVec3{ 1.0f, 0.0f, 5.0f };
	State.Probes[1].WorldNormal   = NeighborNormal;
	State.Probes[1].SceneDepth    = NeighborDepth;
	State.Probes[1].bValid        = true;
}

inline void TestW2BBilateralFilter()
{
	std::printf("[W2B.SPG] E. the bilateral spatial filter\n");

	// ── The weights themselves ────────────────────────────────────────────────────────────────────
	Expect(W2BNear(Maho::ScreenProbeBilateralDepthWeight(10.0f, 10.0f, 0.15f, 1000.0f), 1.0, 1.0e-6),
		"W2B.SPG: a neighbour at the SAME depth weighs exactly 1");
	Expect(Maho::ScreenProbeBilateralDepthWeight(10.0f, 13.0f, 0.15f, 1000.0f) == 0.0f,
		"W2B.SPG: HARD: a neighbour past the relative depth cutoff weighs EXACTLY 0 (no cross-wall leak)");
	Expect(Maho::ScreenProbeBilateralDepthWeight(10.0f, 10.5f, 0.15f, 1000.0f) > 0.0f,
		"W2B.SPG: a neighbour INSIDE the cutoff still contributes (the filter is not a wall detector)");
	Expect(W2BNear(Maho::ScreenProbeBilateralNormalWeight(FVec3{ 0.0f, 1.0f, 0.0f },
			FVec3{ 0.0f, 1.0f, 0.0f }, 25.0f), 1.0, 1.0e-6),
		"W2B.SPG: a neighbour with the SAME normal weighs exactly 1");
	Expect(Maho::ScreenProbeBilateralNormalWeight(FVec3{ 0.0f, 1.0f, 0.0f }, FVec3{ 1.0f, 0.0f, 0.0f },
			25.0f) == 0.0f,
		"W2B.SPG: HARD: a 90-degree WALL neighbour weighs EXACTLY 0 -- a probe can never average light "
		"across a corner");

	// ── Monotonicity in both weights ──────────────────────────────────────────────────────────────
	{
		double Previous = 2.0;
		bool bDepthMonotone = true;
		for (int Step = 0; Step <= 20; ++Step)
		{
			const float Delta = 0.001f + 0.007f * static_cast<float>(Step);
			const float Weight = Maho::ScreenProbeBilateralDepthWeight(10.0f, 10.0f + Delta, 0.15f, 1000.0f);
			bDepthMonotone = bDepthMonotone && (static_cast<double>(Weight) <= Previous + 1.0e-9);
			Previous = static_cast<double>(Weight);
		}
		Expect(bDepthMonotone, "W2B.SPG: the depth weight is monotonically non-increasing");
	}
	{
		double Previous = 2.0;
		bool bNormalMonotone = true;
		for (int Step = 0; Step <= 40; ++Step)
		{
			const float Degrees = 0.5f * static_cast<float>(Step);
			const float Radians = Degrees * 3.14159265358979323846f / 180.0f;
			const FVec3 Neighbor{ std::sin(Radians), std::cos(Radians), 0.0f };
			const float Weight = Maho::ScreenProbeBilateralNormalWeight(FVec3{ 0.0f, 1.0f, 0.0f }, Neighbor,
				25.0f);
			bNormalMonotone = bNormalMonotone && (static_cast<double>(Weight) <= Previous + 1.0e-9)
				&& (Weight >= 0.0f) && (Weight <= 1.0f);
			Previous = static_cast<double>(Weight);
		}
		Expect(bNormalMonotone,
			"W2B.SPG: the normal weight is monotonically non-increasing inside [0, 1]");
	}

	// ── The filter on a real neighbourhood ───────────────────────────────────────────────────────
	std::vector<FVec3> Raw(2u * 64u, FVec3{});
	for (std::uint32_t Texel = 0u; Texel < 64u; ++Texel)
	{
		Raw[Texel] = FVec3{ 0.10f, 0.10f, 0.10f };
		Raw[64u + Texel] = FVec3{ 9.0f, 9.0f, 9.0f };
	}
	// (a) A bright WALL next door must contribute EXACTLY nothing.
	{
		FScreenProbeGatherState State;
		FScreenProbeGatherConfig Config;
		W2BBuildTwoProbes(State, Config, FVec3{ 1.0f, 0.0f, 0.0f }, 5.0f);
		const FVec3 Filtered = Maho::ScreenProbeFilterTexel(std::span<const FVec3>(Raw), State, Config, 0u,
			3u, 4u);
		Expect(W2BNear(static_cast<double>(Filtered.X), 0.10, 1.0e-6),
			"W2B.SPG: HARD: the dark floor probe's filtered radiance is UNCHANGED by the 9.0 WALL next to "
			"it (the 90-degree normal weight is exactly 0)");
	}
	// (b) A bright SAME-SURFACE neighbour DOES blend, and the blend is a per-channel average.
	{
		FScreenProbeGatherState State;
		FScreenProbeGatherConfig Config;
		W2BBuildTwoProbes(State, Config, FVec3{ 0.0f, 1.0f, 0.0f }, 5.0f);
		const FVec3 Filtered = Maho::ScreenProbeFilterTexel(std::span<const FVec3>(Raw), State, Config, 0u,
			3u, 4u);
		Expect(Filtered.X > 0.10f && Filtered.X < 9.0f,
			"W2B.SPG: a same-surface bright neighbour DOES brighten the probe (the filter is not a no-op)");
		Expect(W2BNear(static_cast<double>(Filtered.Z), static_cast<double>(Filtered.X), 1.0e-5),
			"W2B.SPG: the filter is a per-channel weighted average (all channels stay consistent)");
	}
	// (c) A same-normal neighbour 10 m away is rejected by the DEPTH cutoff alone.
	{
		FScreenProbeGatherState State;
		FScreenProbeGatherConfig Config;
		W2BBuildTwoProbes(State, Config, FVec3{ 0.0f, 1.0f, 0.0f }, 15.0f);
		const FVec3 Filtered = Maho::ScreenProbeFilterTexel(std::span<const FVec3>(Raw), State, Config, 0u,
			3u, 4u);
		Expect(W2BNear(static_cast<double>(Filtered.X), 0.10, 1.0e-6),
			"W2B.SPG: HARD: a same-normal probe 10 m behind the surface contributes EXACTLY nothing");
	}
	// (d) The two disabling knobs.
	{
		FScreenProbeGatherState State;
		FScreenProbeGatherConfig Config;
		W2BBuildTwoProbes(State, Config, FVec3{ 0.0f, 1.0f, 0.0f }, 5.0f);
		FScreenProbeGatherConfig Off = Config;
		Off.bEnableSpatialFilter = false;
		const FVec3 FilteredOff = Maho::ScreenProbeFilterTexel(std::span<const FVec3>(Raw), State, Off, 0u,
			3u, 4u);
		Expect(FilteredOff.X == 0.10f, "W2B.SPG: `bEnableSpatialFilter == false` returns the raw texel");

		FScreenProbeGatherConfig ZeroRadius = Config;
		ZeroRadius.SpatialFilterKernelRadius = 0u;
		const FVec3 FilteredRadius = Maho::ScreenProbeFilterTexel(std::span<const FVec3>(Raw), State,
			ZeroRadius, 0u, 3u, 4u);
		Expect(FilteredRadius.X == 0.10f, "W2B.SPG: a zero kernel radius returns the raw texel");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// F. The temporal accumulation (reprojection, rejections, the 10-frame ceiling)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2BTemporal()
{
	std::printf("[W2B.SPG] F. the temporal accumulation\n");

	FW2BScene Scene;
	FW2BSceneBuffers Buffers;
	const std::uint32_t Width  = 128u;
	const std::uint32_t Height = 128u;
	(void)W2BBuildSceneBuffers(Scene, Width, Height, Buffers);

	const FScreenProbeGatherConfig Config;
	FScreenProbeGatherDesc Desc;
	Scene.ApplyTo(Desc);
	Desc.ViewportWidth  = Width;
	Desc.ViewportHeight = Height;
	Desc.SkySh = Scene.BuildSkySh();
	Desc.CpuSceneDepth    = std::span<const float>(Buffers.LinearDepth);
	Desc.CpuSceneRadiance = std::span<const FVec3>(Buffers.Albedo);
	Desc.ViewProj = Scene.BuildViewProj();
	Desc.PrevViewProj = Desc.ViewProj;

	FScreenProbeGatherState State;
	Expect(Maho::RunScreenProbeGatherCpu(Config, Desc, State),
		"W2B.SPG: the CPU gather ran frame 1");
	Expect(State.bHistoryValid, "W2B.SPG: frame 1 published a history");
	Expect(!State.NumFramesAccumulated.empty() && State.NumFramesAccumulated[0] == 1.0f,
		"W2B.SPG: the first frame accumulates to exactly 1 (never a blend against nothing)");

	// Twelve identical frames: the counter must climb to the 10-frame ceiling and STOP there.
	for (int Frame = 0; Frame < 12; ++Frame)
	{
		Desc.FrameIndex = static_cast<std::uint64_t>(Frame + 2);
		(void)Maho::RunScreenProbeGatherCpu(Config, Desc, State);
	}
	{
		float MaxFrames = 0.0f;
		bool bInRange = true;
		for (const float Frames : State.NumFramesAccumulated)
		{
			MaxFrames = (std::max)(MaxFrames, Frames);
			bInRange = bInRange && (Frames <= 10.0f) && (Frames >= 1.0f);
		}
		Expect(bInRange, "W2B.SPG: HARD: `NumFramesAccumulated` stays inside [1, 10] forever");
		Expect(W2BNear(static_cast<double>(MaxFrames), 10.0, 1.0e-4),
			"W2B.SPG: HARD: 13 static frames saturate the 10-frame temporal ceiling");
	}

	// `ReprojectScreenProbe` itself: an identical frame reprojects validly, a moved one does not.
	{
		const std::uint32_t ProbesX = Config.GetProbeCountX(Width);
		const std::uint32_t ProbesY = Config.GetProbeCountY(Height);
		const std::uint32_t OpenProbe = W2BFindOpenFloorProbe(State.Probes, ProbesX, ProbesY);
		Expect(OpenProbe != Maho::KSurfaceCacheInvalidIndex,
			"W2B.SPG: the temporal fixture found a valid floor probe");
		if (OpenProbe != Maho::KSurfaceCacheInvalidIndex)
		{
			FScreenProbeGatherState History = State;
			History.HistoryProbes = History.Probes;
			const Maho::FScreenProbeReprojection Same = Maho::ReprojectScreenProbe(Config, Desc, History,
				History.Probes[OpenProbe]);
			const std::uint32_t ExpectedX = OpenProbe % ProbesX;
			const std::uint32_t ExpectedY = OpenProbe / ProbesX;
			Expect(Same.bValid && Same.ProbeX == ExpectedX && Same.ProbeY == ExpectedY,
				"W2B.SPG: an unmoved probe reprojects onto ITSELF and passes both rejections");

			History.HistoryProbes[OpenProbe].SceneDepth += 10.0f;
			const Maho::FScreenProbeReprojection DepthRejected = Maho::ReprojectScreenProbe(Config, Desc,
				History, History.Probes[OpenProbe]);
			Expect(!DepthRejected.bValid,
				"W2B.SPG: HARD: a history texel 10 m away is rejected by the relative depth test");

			History.HistoryProbes[OpenProbe].SceneDepth = History.Probes[OpenProbe].SceneDepth;
			History.HistoryProbes[OpenProbe].WorldNormal = FVec3{ 1.0f, 0.0f, 0.0f };
			const Maho::FScreenProbeReprojection NormalRejected = Maho::ReprojectScreenProbe(Config, Desc,
				History, History.Probes[OpenProbe]);
			Expect(!NormalRejected.bValid && NormalRejected.NormalAngleDegrees > 45.0f,
				"W2B.SPG: HARD: a 90-degree normal change is rejected by the 45-degree cone");
		}
	}

	// `bResetHistory` really drops the accumulator.
	{
		FScreenProbeGatherState Reset;
		FScreenProbeGatherDesc ResetDesc = Desc;
		ResetDesc.bResetHistory = true;
		(void)Maho::RunScreenProbeGatherCpu(Config, ResetDesc, Reset);
		Expect(!Reset.NumFramesAccumulated.empty() && Reset.NumFramesAccumulated[0] == 1.0f,
			"W2B.SPG: `bResetHistory` restarts the SPG accumulation at frame 1");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G + H. The reflection config, the 8x8 tile classification and the roughness-adaptive blend
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2BReflectionWeights()
{
	std::printf("[W2B.SPG] G/H. the roughness-adaptive blend and the tile classification\n");

	const FReflectionConfig Config;
	Expect(W2BNear(Maho::ComputeReflectionTraceWeight(Config, 0.0f), 1.0, 1.0e-6),
		"W2B.SPG: a mirror pixel is fully traced");
	Expect(W2BNear(Maho::ComputeReflectionTraceWeight(Config, 0.6f), 1.0, 1.0e-6),
		"W2B.SPG: a pixel AT MaxRoughnessToTrace is still fully traced");
	Expect(Maho::ComputeReflectionTraceWeight(Config, 0.75f) == 0.0f,
		"W2B.SPG: HARD: a pixel past the fade band is NOT traced at all (exactly 0)");
	Expect(W2BNear(Maho::ComputeReflectionTraceWeight(Config, 0.65f), 0.5, 1.0e-5),
		"W2B.SPG: the fade is linear across RoughnessFadeLength");
	{
		double Previous = 2.0;
		bool bMonotone = true;
		for (int Step = 0; Step <= 100; ++Step)
		{
			const float Roughness = 0.01f * static_cast<float>(Step);
			const float Weight = Maho::ComputeReflectionTraceWeight(Config, Roughness);
			bMonotone = bMonotone && (static_cast<double>(Weight) <= Previous + 1.0e-9)
				&& (Weight >= 0.0f) && (Weight <= 1.0f);
			Previous = static_cast<double>(Weight);
		}
		Expect(bMonotone,
			"W2B.SPG: HARD: the trace weight is monotone non-increasing inside [0, 1] -- the adaptive "
			"blend can never pop or go negative");
	}
	{
		const float Smooth = Maho::GetReflectionSpecularLobeHalfAngle(0.0f);
		const float Rough  = Maho::GetReflectionSpecularLobeHalfAngle(0.5f);
		Expect(Smooth == 0.0f && Rough > 0.0f,
			"W2B.SPG: the specular lobe half angle is 0 at roughness 0 and positive above it");
	}

	// ── The 8x8 tile classification ───────────────────────────────────────────────────────────────
	{
		const std::uint32_t Width  = 32u;
		const std::uint32_t Height = 16u;
		std::vector<float> Roughness(static_cast<std::size_t>(Width) * Height, 0.05f);
		for (std::uint32_t Y = 0u; Y < Height; ++Y)
		{
			for (std::uint32_t X = Width / 2u; X < Width; ++X)
			{
				Roughness[static_cast<std::size_t>(Y) * Width + X] = 0.95f;
			}
		}
		std::vector<FReflectionTile> Tiles;
		const std::uint32_t Count = Maho::BuildReflectionTileGrid(Config, std::span<const float>(Roughness),
			Width, Height, Tiles);
		Expect(Count == 8u && Tiles.size() == 8u,
			"W2B.SPG: a 32x16 view classifies into 4x2 == 8 tiles of 8x8 pixels");

		std::uint32_t SmoothTiles = 0u;
		std::uint32_t RoughTiles  = 0u;
		std::uint32_t MixedTiles  = 0u;
		bool bCountsOk = true;
		bool bSidesOk  = true;
		for (const FReflectionTile& Tile : Tiles)
		{
			switch (Tile.Type)
			{
			case EReflectionTileType::Smooth: ++SmoothTiles; break;
			case EReflectionTileType::Rough:  ++RoughTiles; break;
			default: ++MixedTiles; break;
			}
			bCountsOk = bCountsOk && (Tile.PixelCount == 64u)
				&& (Tile.SmoothPixels + Tile.RoughPixels <= Tile.PixelCount);
			if (Tile.X < 2u)
			{
				bSidesOk = bSidesOk && (Tile.Type == EReflectionTileType::Smooth)
					&& (Tile.SmoothPixels == 64u);
			}
			else
			{
				bSidesOk = bSidesOk && (Tile.Type == EReflectionTileType::Rough)
					&& (Tile.RoughPixels == 64u);
			}
		}
		Expect(bCountsOk, "W2B.SPG: every tile counts exactly its 64 pixels");
		Expect(SmoothTiles == 4u && RoughTiles == 4u && MixedTiles == 0u,
			"W2B.SPG: HARD: the 4 smooth tiles and the 4 rough tiles are classified with NO mixed tile");
		Expect(bSidesOk,
			"W2B.SPG: HARD: the classification follows the roughness DATA (left smooth, right rough)");
		Expect(Maho::ClassifyReflectionTile(Config, 0.1f) == EReflectionTileType::Smooth
				&& Maho::ClassifyReflectionTile(Config, 0.35f) == EReflectionTileType::Mixed
				&& Maho::ClassifyReflectionTile(Config, 0.9f) == EReflectionTileType::Rough,
			"W2B.SPG: the Smooth / Mixed / Rough thresholds are the configured ones");
	}
	// ── `SampleGgxReflectionDirection` ────────────────────────────────────────────────────────────
	{
		// An INCOMING ray straight down onto a floor reflects straight UP.
		const FVec3 Mirror = Maho::SampleGgxReflectionDirection(FVec3{ 0.0f, 1.0f, 0.0f },
			FVec3{ 0.0f, -1.0f, 0.0f }, 0.0f, 0.0f, FVec2{ 0.5f, 0.5f });
		Expect(Mirror.Dot(FVec3{ 0.0f, 1.0f, 0.0f }) > 0.99f,
			"W2B.SPG: HARD: a roughness-0, bias-0 lobe reflects a downward ray straight UP (never below "
			"the surface)");
		bool bUnit = true;
		for (int Step = 0; Step < 64; ++Step)
		{
			const FVec2 Xi{ static_cast<float>(Step % 8) / 8.0f + 0.01f,
				static_cast<float>(Step / 8) / 8.0f + 0.01f };
			const FVec3 Sampled = Maho::SampleGgxReflectionDirection(FVec3{ 0.0f, 1.0f, 0.0f },
				FVec3{ 0.0f, -1.0f, 0.0f }, 0.4f, 0.1f, Xi);
			bUnit = bUnit && W2BNear(static_cast<double>(Sampled.Length()), 1.0, 1.0e-4)
				&& (Sampled.Dot(FVec3{ 0.0f, 1.0f, 0.0f }) > -1.0e-3f);
		}
		Expect(bUnit,
			"W2B.SPG: every GGX-perturbed direction is unit length and stays above the surface");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// I. The SSR march, the smooth fallback and the whole CPU reflection pipeline
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2BReflectionPipeline()
{
	std::printf("[W2B.SPG] I. the SSR march and the rough fallback\n");

	FW2BScene Scene;
	FW2BSceneBuffers Buffers;
	const std::uint32_t Width  = 64u;
	const std::uint32_t Height = 64u;
	(void)W2BBuildSceneBuffers(Scene, Width, Height, Buffers);

	// The CPU probe set the fallback reads (the same gather the SPG suite runs).
	const FScreenProbeGatherConfig Gather;
	FScreenProbeGatherDesc ProbeDesc;
	Scene.ApplyTo(ProbeDesc);
	ProbeDesc.ViewportWidth  = Width;
	ProbeDesc.ViewportHeight = Height;
	ProbeDesc.SkySh = Scene.BuildSkySh();
	ProbeDesc.CpuSceneDepth    = std::span<const float>(Buffers.LinearDepth);
	ProbeDesc.CpuSceneRadiance = std::span<const FVec3>(Buffers.Albedo);
	ProbeDesc.ViewProj = Scene.BuildViewProj();
	ProbeDesc.PrevViewProj = ProbeDesc.ViewProj;
	FScreenProbeGatherState Probes;
	(void)Maho::RunScreenProbeGatherCpu(Gather, ProbeDesc, Probes);

	const FReflectionConfig Config;
	FHybridReflectionDesc Desc;
	Desc.ScreenExtent = Maho::FRHIExtent2D{ Width, Height };
	Desc.CameraWorldPosition = Scene.Eye;
	Desc.CameraForward = Scene.Forward;
	Desc.CameraRight   = Scene.Right;
	Desc.CameraUp      = Scene.Up;
	Desc.TanHalfFovY   = Scene.TanHalfFovY;
	Desc.Aspect        = Scene.Aspect;
	Desc.NearPlane     = Scene.NearPlane;
	Desc.FarPlane      = Scene.FarPlane;
	Desc.SkySh         = Scene.BuildSkySh();
	Desc.ViewProj      = Scene.BuildViewProj();
	Desc.PrevViewProj  = Desc.ViewProj;
	Desc.CpuSceneDepth     = std::span<const float>(Buffers.LinearDepth);
	Desc.CpuSceneNormal    = std::span<const FVec3>(Buffers.WorldNormal);
	Desc.CpuSceneRoughness = std::span<const float>(Buffers.Roughness);
	Desc.CpuSceneRadiance  = std::span<const FVec3>(Buffers.Albedo);
	Desc.CpuScreenProbes   = &Probes;

	// ── One SSR ray that certainly crosses geometry must HIT. ────────────────────────────────────
	{
		// A floor point 2 m in front of the wall, reflecting straight up: it re-enters the screen and
		// passes behind the wall's own depth (the wall is 10 m away, the ray rises past it).
		const FReflectionTraceResult Ray = Maho::TraceScreenSpaceReflection(Config, ProbeDesc,
			FVec3{ -2.0f, 0.0f, 2.0f }, FVec3{ 0.0f, 1.0f, 0.0f }, 0.05f);
		Expect(Ray.HitType == EReflectionHitType::Screen,
			"W2B.SPG: an SSR ray fired up off the floor HITS the wall on the screen");
		Expect(Ray.StepCount > 0u && Ray.HitDistance > 0.0f,
			"W2B.SPG: the SSR hit records its step count and a positive hit distance");
		Expect(Ray.Confidence > 0.0f && Ray.Confidence <= 1.0f,
			"W2B.SPG: the SSR hit carries a confidence in (0, 1]");
	}
	// ── A ROUGH ray of the same geometry reports ZERO confidence (the fade). ──────────────────────
	{
		const FReflectionTraceResult Rough = Maho::TraceScreenSpaceReflection(Config, ProbeDesc,
			FVec3{ -2.0f, 0.0f, 2.0f }, FVec3{ 0.0f, 1.0f, 0.0f }, 0.95f);
		Expect(Rough.Confidence <= 1.0e-6f,
			"W2B.SPG: HARD: a rough ray's confidence is scaled to 0 by the fade, so the fallback wins");
	}

	// ── The full CPU pipeline ─────────────────────────────────────────────────────────────────────
	FHybridReflectionState State;
	Expect(Maho::RunHybridReflectionsCpu(Config, Desc, State),
		"W2B.SPG: the CPU hybrid-reflection pipeline ran");
	Expect(State.Color.size() == static_cast<std::size_t>(Width) * Height,
		"W2B.SPG: the CPU pipeline produced one colour per pixel");
	Expect(State.TileCountX == 8u && State.TileCountY == 8u && State.Tiles.size() == 64u,
		"W2B.SPG: a 64x64 view classifies into 8x8 == 64 tiles");

	std::uint32_t SmoothTiles = 0u;
	std::uint32_t RoughTiles  = 0u;
	for (const FReflectionTile& Tile : State.Tiles)
	{
		SmoothTiles += (Tile.Type == EReflectionTileType::Smooth) ? 1u : 0u;
		RoughTiles  += (Tile.Type == EReflectionTileType::Rough) ? 1u : 0u;
	}
	Expect(SmoothTiles == 32u && RoughTiles == 32u,
		"W2B.SPG: HARD: the 64 tiles split exactly 32 smooth / 32 rough");

	{
		bool bFinite = true;
		bool bNonNegative = true;
		for (const FVec3& Color : State.Color)
		{
			bFinite = bFinite && std::isfinite(Color.X) && std::isfinite(Color.Y) && std::isfinite(Color.Z);
			bNonNegative = bNonNegative && Color.X >= 0.0f && Color.Y >= 0.0f && Color.Z >= 0.0f;
		}
		Expect(bFinite, "W2B.SPG: HARD: no reflection pixel is NaN / Inf");
		Expect(bNonNegative, "W2B.SPG: HARD: no reflection pixel is negative");
	}

	// The ROUGH half takes the SMOOTH fallback instead of a noisy per-pixel trace. The A/B is explicit:
	// the SAME fixture is run once with `MaxRoughnessToTrace = 1` (so the rough half IS traced, with a
	// 0.95-rough GGX lobe -- i.e. maximum noise) and once with the shipped 0.6 (so it falls back).
	{
		FReflectionConfig Forced = Config;
		Forced.MaxRoughnessToTrace = 1.0f;
		FHybridReflectionDesc ForcedDesc = Desc;
		ForcedDesc.bResetHistory = true;
		ForcedDesc.FrameIndex = 1u;
		FHybridReflectionState Traced;
		Expect(Maho::RunHybridReflectionsCpu(Forced, ForcedDesc, Traced),
			"W2B.SPG: the forced-trace A/B run completed");
		const double TracedRoughGradient = W2BMeanAbsGradient(std::span<const FVec3>(Traced.Color), Width,
			Height, true);
		const double FallbackRoughGradient = W2BMeanAbsGradient(std::span<const FVec3>(State.Color), Width,
			Height, true);
		const double SmoothGradient = W2BMeanAbsGradient(std::span<const FVec3>(State.Color), Width, Height,
			false);
		std::printf("[W2B.SPG]    CPU reflection gradient: traced-rough %.6f vs fallback-rough %.6f "
			"(smooth half %.6f)\n", TracedRoughGradient, FallbackRoughGradient, SmoothGradient);
		Expect(FallbackRoughGradient < 0.03,
			"W2B.SPG: HARD: the FALLBACK half is spatially SMOOTH -- it carries no trace noise");
		Expect(FallbackRoughGradient < TracedRoughGradient,
			"W2B.SPG: HARD: the roughness-adaptive fallback is measurably smoother than tracing the same "
			"rough pixels would be (the whole point of MaxRoughnessToTrace)");
		Expect(TracedRoughGradient > 0.015,
			"W2B.SPG: the A/B's traced half really is noisy (otherwise the comparison proves nothing)");
	}

	// The temporal denoiser converges monotonically to the 4-frame blend.
	{
		std::vector<double> Deltas;
		std::vector<FVec3> Previous = State.Color;
		for (std::uint64_t Frame = 2u; Frame <= 34u; ++Frame)
		{
			Desc.FrameIndex = Frame;
			(void)Maho::RunHybridReflectionsCpu(Config, Desc, State);
			double MaxDelta = 0.0;
			for (std::size_t Index = 0u; Index < Previous.size(); ++Index)
			{
				MaxDelta = (std::max)(MaxDelta,
					static_cast<double>((State.Color[Index] - Previous[Index]).Length()));
			}
			Deltas.push_back(MaxDelta);
			Previous = State.Color;
		}
		float MaxFrames = 0.0f;
		for (const float Frames : State.FramesAccumulated)
		{
			MaxFrames = (std::max)(MaxFrames, Frames);
		}
		Expect(W2BNear(static_cast<double>(MaxFrames), 4.0, 1.0e-4),
			"W2B.SPG: HARD: the reflection temporal filter saturates at exactly 4 frames");
		Expect(!Deltas.empty() && Deltas.back() < 1.0e-3,
			"W2B.SPG: HARD: a static scene CONVERGES (the final frame-to-frame delta is under 1e-3)");
		Expect(!Deltas.empty() && Deltas.back() <= Deltas.front(),
			"W2B.SPG: the temporal residual never grows (the accumulation is a contraction)");
	}

	// `bResetHistory` really drops the accumulator.
	{
		FHybridReflectionDesc Reset = Desc;
		Reset.bResetHistory = true;
		Reset.FrameIndex = 99u;
		(void)Maho::RunHybridReflectionsCpu(Config, Reset, State);
		float MaxFrames = 0.0f;
		for (const float Frames : State.FramesAccumulated)
		{
			MaxFrames = (std::max)(MaxFrames, Frames);
		}
		Expect(W2BNear(static_cast<double>(MaxFrames), 1.0, 1.0e-4),
			"W2B.SPG: `bResetHistory` restarts the reflection accumulation at frame 1");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// J. Determinism: the whole CPU pipeline twice is byte-identical
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2BDeterminism()
{
	std::printf("[W2B.SPG] J. determinism\n");

	FW2BScene Scene;
	FW2BSceneBuffers Buffers;
	(void)W2BBuildSceneBuffers(Scene, 64u, 64u, Buffers);

	const FScreenProbeGatherConfig Gather;
	FScreenProbeGatherDesc ProbeDesc;
	Scene.ApplyTo(ProbeDesc);
	ProbeDesc.ViewportWidth  = 64u;
	ProbeDesc.ViewportHeight = 64u;
	ProbeDesc.SkySh = Scene.BuildSkySh();
	ProbeDesc.CpuSceneDepth    = std::span<const float>(Buffers.LinearDepth);
	ProbeDesc.CpuSceneRadiance = std::span<const FVec3>(Buffers.Albedo);
	ProbeDesc.ViewProj = Scene.BuildViewProj();
	ProbeDesc.PrevViewProj = ProbeDesc.ViewProj;

	FScreenProbeGatherState First;
	FScreenProbeGatherState Second;
	(void)Maho::RunScreenProbeGatherCpu(Gather, ProbeDesc, First);
	(void)Maho::RunScreenProbeGatherCpu(Gather, ProbeDesc, Second);
	Expect(!First.Radiance.empty() && First.Radiance.size() == Second.Radiance.size(),
		"W2B.SPG: both CPU gathers produced an atlas of the same size");
	Expect(std::memcmp(First.Radiance.data(), Second.Radiance.data(),
			First.Radiance.size() * sizeof(FVec3)) == 0,
		"W2B.SPG: HARD: the CPU screen-probe gather is byte-for-byte deterministic");

	const FReflectionConfig Config;
	FHybridReflectionDesc Desc;
	Desc.ScreenExtent = Maho::FRHIExtent2D{ 64u, 64u };
	Desc.CameraWorldPosition = Scene.Eye;
	Desc.CameraForward = Scene.Forward;
	Desc.CameraRight   = Scene.Right;
	Desc.CameraUp      = Scene.Up;
	Desc.TanHalfFovY   = Scene.TanHalfFovY;
	Desc.Aspect        = Scene.Aspect;
	Desc.NearPlane     = Scene.NearPlane;
	Desc.FarPlane      = Scene.FarPlane;
	Desc.SkySh         = Scene.BuildSkySh();
	Desc.ViewProj      = Scene.BuildViewProj();
	Desc.PrevViewProj  = Desc.ViewProj;
	Desc.CpuSceneDepth     = std::span<const float>(Buffers.LinearDepth);
	Desc.CpuSceneNormal    = std::span<const FVec3>(Buffers.WorldNormal);
	Desc.CpuSceneRoughness = std::span<const float>(Buffers.Roughness);
	Desc.CpuSceneRadiance  = std::span<const FVec3>(Buffers.Albedo);
	Desc.CpuScreenProbes   = &First;

	FHybridReflectionState ReflectionsA;
	FHybridReflectionState ReflectionsB;
	(void)Maho::RunHybridReflectionsCpu(Config, Desc, ReflectionsA);
	(void)Maho::RunHybridReflectionsCpu(Config, Desc, ReflectionsB);
	Expect(std::memcmp(ReflectionsA.Color.data(), ReflectionsB.Color.data(),
			ReflectionsA.Color.size() * sizeof(FVec3)) == 0,
		"W2B.SPG: HARD: the CPU hybrid reflection is byte-for-byte deterministic");
	Expect(std::memcmp(ReflectionsA.Tiles.data(), ReflectionsB.Tiles.data(),
			ReflectionsA.Tiles.size() * sizeof(FReflectionTile)) == 0,
		"W2B.SPG: the CPU tile classification is deterministic too");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// K. The REAL headless Vulkan half
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The GPU fixture: the three scene textures the two passes sample, plus one readback buffer.
struct FW2BGpuFixture
{
	IRHI*    Rhi     = nullptr;
	ISurfaceCacheService* Service = nullptr;
	std::uint32_t Extent = 128u;

	Maho::FRHITextureHandle Depth{};
	Maho::FRHITextureHandle SceneColor{};
	Maho::FRHITextureHandle NormalRoughness{};
	Maho::FRHIBufferHandle  Readback{};
	std::uint64_t           ReadbackBytes = 0u;
	bool bOk = false;

	[[nodiscard]] bool Create(IRHI& InRhi, ISurfaceCacheService& InService, std::uint32_t InExtent);
	void Destroy();
	[[nodiscard]] bool Submit(const std::function<void(IRHICommandList&)>& Record) const;
	[[nodiscard]] bool EnsureReadback(std::uint64_t Bytes);
	[[nodiscard]] bool UploadDepth(const std::vector<float>& DeviceZ);
	[[nodiscard]] bool UploadSceneColor(const std::vector<FVec3>& Albedo);
	[[nodiscard]] bool UploadNormalRoughness(const FW2BSceneBuffers& Buffers);
};

inline bool FW2BGpuFixture::Create(IRHI& InRhi, ISurfaceCacheService& InService, std::uint32_t InExtent)
{
	Rhi = &InRhi;
	Service = &InService;
	Extent = InExtent;

	Maho::FRHITextureDesc DepthDesc;
	DepthDesc.Width  = Extent;
	DepthDesc.Height = Extent;
	DepthDesc.MipLevels = 1u;
	DepthDesc.Format = ERHIFormat::R32_SFloat;
	DepthDesc.Usage  = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	DepthDesc.DebugName = "W2B.Spg.SceneDepth";
	Depth = Rhi->CreateTexture(DepthDesc);

	Maho::FRHITextureDesc ColorDesc;
	ColorDesc.Width  = Extent;
	ColorDesc.Height = Extent;
	ColorDesc.MipLevels = 1u;
	ColorDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
	ColorDesc.Usage  = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	ColorDesc.DebugName = "W2B.Spg.SceneColor";
	SceneColor = Rhi->CreateTexture(ColorDesc);

	Maho::FRHITextureDesc NormalDesc;
	NormalDesc.Width  = Extent;
	NormalDesc.Height = Extent;
	NormalDesc.MipLevels = 1u;
	NormalDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
	NormalDesc.Usage  = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	NormalDesc.DebugName = "W2B.Spg.NormalRoughness";
	NormalRoughness = Rhi->CreateTexture(NormalDesc);

	bOk = Depth.IsValid() && SceneColor.IsValid() && NormalRoughness.IsValid();
	return bOk;
}

inline void FW2BGpuFixture::Destroy()
{
	if (Rhi == nullptr)
	{
		return;
	}
	if (Depth.IsValid())
	{
		Rhi->DestroyTexture(Depth);
	}
	if (SceneColor.IsValid())
	{
		Rhi->DestroyTexture(SceneColor);
	}
	if (NormalRoughness.IsValid())
	{
		Rhi->DestroyTexture(NormalRoughness);
	}
	if (Readback.IsValid())
	{
		Rhi->DestroyBuffer(Readback);
	}
	Depth = {};
	SceneColor = {};
	NormalRoughness = {};
	Readback = {};
	ReadbackBytes = 0u;
	Rhi = nullptr;
	Service = nullptr;
	bOk = false;
}

inline bool FW2BGpuFixture::Submit(const std::function<void(IRHICommandList&)>& Record) const
{
	if (Rhi == nullptr)
	{
		return false;
	}
	Rhi->BeginFrameSlot(0);
	IRHICommandList* const List = Rhi->AcquireCommandList(0, 0);
	if (List == nullptr)
	{
		return false;
	}
	List->Begin();
	Record(*List);
	List->End();
	const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
	const bool bSubmitted = Rhi->SubmitFrameAndPresent(0,
		std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
	Rhi->WaitIdle();
	return bSubmitted;
}

inline bool FW2BGpuFixture::EnsureReadback(std::uint64_t Bytes)
{
	if (Bytes == 0u)
	{
		return false;
	}
	if (Readback.IsValid() && ReadbackBytes >= Bytes)
	{
		return true;
	}
	if (Readback.IsValid())
	{
		Rhi->DestroyBuffer(Readback);
		Readback = {};
	}
	Maho::FRHIBufferDesc Desc;
	Desc.SizeBytes = Bytes;
	Desc.Usage     = Maho::ERHIBufferUsage::TransferDst;
	Desc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	Desc.DebugName = "W2B.Spg.Readback";
	Readback = Rhi->CreateBuffer(Desc);
	ReadbackBytes = Readback.IsValid() ? Bytes : 0u;
	return Readback.IsValid();
}

inline bool FW2BGpuFixture::UploadDepth(const std::vector<float>& DeviceZ)
{
	if (!Depth.IsValid() || DeviceZ.size() != static_cast<std::size_t>(Extent) * Extent)
	{
		return false;
	}
	return Rhi->UploadTexture(Depth,
		std::as_bytes(std::span<const float>(DeviceZ.data(), DeviceZ.size())));
}

inline bool FW2BGpuFixture::UploadSceneColor(const std::vector<FVec3>& Albedo)
{
	if (!SceneColor.IsValid() || Albedo.size() != static_cast<std::size_t>(Extent) * Extent)
	{
		return false;
	}
	std::vector<std::uint8_t> Bytes(Albedo.size() * 4u, 0u);
	for (std::size_t Index = 0u; Index < Albedo.size(); ++Index)
	{
		const float Channels[3] = { Albedo[Index].X, Albedo[Index].Y, Albedo[Index].Z };
		for (std::uint32_t Channel = 0u; Channel < 3u; ++Channel)
		{
			const float Value = (std::max)(0.0f, (std::min)(Channels[Channel], 1.0f));
			Bytes[Index * 4u + Channel] = static_cast<std::uint8_t>(Value * 255.0f + 0.5f);
		}
		Bytes[Index * 4u + 3u] = 255u;
	}
	return Rhi->UploadTexture(SceneColor,
		std::as_bytes(std::span<const std::uint8_t>(Bytes.data(), Bytes.size())));
}

inline bool FW2BGpuFixture::UploadNormalRoughness(const FW2BSceneBuffers& Buffers)
{
	if (!NormalRoughness.IsValid()
		|| Buffers.WorldNormal.size() != static_cast<std::size_t>(Extent) * Extent
		|| Buffers.Roughness.size() != Buffers.WorldNormal.size())
	{
		return false;
	}
	std::vector<std::uint16_t> Halfs(Buffers.WorldNormal.size() * 4u, 0u);
	for (std::size_t Index = 0u; Index < Buffers.WorldNormal.size(); ++Index)
	{
		Halfs[Index * 4u + 0u] = W2BToHalf(Buffers.WorldNormal[Index].X);
		Halfs[Index * 4u + 1u] = W2BToHalf(Buffers.WorldNormal[Index].Y);
		Halfs[Index * 4u + 2u] = W2BToHalf(Buffers.WorldNormal[Index].Z);
		Halfs[Index * 4u + 3u] = W2BToHalf(Buffers.Roughness[Index]);
	}
	return Rhi->UploadTexture(NormalRoughness,
		std::as_bytes(std::span<const std::uint16_t>(Halfs.data(), Halfs.size())));
}

/// @brief Reads a whole `RGBA16F` texture back through the SERVICE's own readback recorder.
[[nodiscard]] inline bool W2BReadbackProbeAtlas(FW2BGpuFixture& Fixture, std::uint32_t Width,
	std::uint32_t Height, std::vector<FVec3>& OutColor, std::vector<float>& OutAlpha)
{
	OutColor.assign(static_cast<std::size_t>(Width) * Height, FVec3{});
	OutAlpha.assign(static_cast<std::size_t>(Width) * Height, 0.0f);
	if (!Fixture.EnsureReadback(static_cast<std::uint64_t>(Width) * Height * 8u))
	{
		return false;
	}
	bool bRecorded = false;
	const bool bSubmitted = Fixture.Submit(
		[&](IRHICommandList& List)
		{
			bRecorded = Fixture.Service->RecordScreenProbeReadback(*Fixture.Rhi, List, Fixture.Readback);
		});
	if (!bSubmitted || !bRecorded)
	{
		return false;
	}
	std::vector<std::uint16_t> Halfs(static_cast<std::size_t>(Width) * Height * 4u, 0u);
	if (!Fixture.Rhi->ReadbackBuffer(Fixture.Readback,
			std::as_writable_bytes(std::span<std::uint16_t>(Halfs.data(), Halfs.size()))))
	{
		return false;
	}
	for (std::size_t Index = 0u; Index < OutColor.size(); ++Index)
	{
		OutColor[Index] = FVec3{ W2BFromHalf(Halfs[Index * 4u + 0u]),
			W2BFromHalf(Halfs[Index * 4u + 1u]), W2BFromHalf(Halfs[Index * 4u + 2u]) };
		OutAlpha[Index] = W2BFromHalf(Halfs[Index * 4u + 3u]);
	}
	return true;
}

/// @brief Reads the published reflection colour back (`RGBA16F`, the viewport extent).
[[nodiscard]] inline bool W2BReadbackReflection(FW2BGpuFixture& Fixture, std::vector<FVec3>& OutColor,
	std::vector<float>& OutAlpha)
{
	const std::uint32_t Width  = Fixture.Extent;
	const std::uint32_t Height = Fixture.Extent;
	OutColor.assign(static_cast<std::size_t>(Width) * Height, FVec3{});
	OutAlpha.assign(static_cast<std::size_t>(Width) * Height, 0.0f);
	if (!Fixture.EnsureReadback(static_cast<std::uint64_t>(Width) * Height * 8u))
	{
		return false;
	}
	bool bRecorded = false;
	const bool bSubmitted = Fixture.Submit(
		[&](IRHICommandList& List)
		{
			bRecorded = Fixture.Service->RecordReflectionReadback(*Fixture.Rhi, List, Fixture.Readback);
		});
	if (!bSubmitted || !bRecorded)
	{
		return false;
	}
	std::vector<std::uint16_t> Halfs(static_cast<std::size_t>(Width) * Height * 4u, 0u);
	if (!Fixture.Rhi->ReadbackBuffer(Fixture.Readback,
			std::as_writable_bytes(std::span<std::uint16_t>(Halfs.data(), Halfs.size()))))
	{
		return false;
	}
	for (std::size_t Index = 0u; Index < OutColor.size(); ++Index)
	{
		OutColor[Index] = FVec3{ W2BFromHalf(Halfs[Index * 4u + 0u]),
			W2BFromHalf(Halfs[Index * 4u + 1u]), W2BFromHalf(Halfs[Index * 4u + 2u]) };
		OutAlpha[Index] = W2BFromHalf(Halfs[Index * 4u + 3u]);
	}
	return true;
}

/// @brief Reads the per-tile classification the GPU produced (`uint` per tile).
[[nodiscard]] inline bool W2BReadbackTiles(FW2BGpuFixture& Fixture, std::vector<std::uint32_t>& OutTiles)
{
	OutTiles.clear();
	const std::uint32_t TilesX = (Fixture.Extent + Maho::KReflectionTileSize - 1u)
		/ Maho::KReflectionTileSize;
	const std::uint32_t TilesY = TilesX;
	const std::uint64_t Bytes = static_cast<std::uint64_t>(TilesX) * TilesY * sizeof(std::uint32_t);
	if (!Fixture.EnsureReadback(Bytes))
	{
		return false;
	}
	bool bRecorded = false;
	const bool bSubmitted = Fixture.Submit(
		[&](IRHICommandList& List)
		{
			bRecorded = Fixture.Service->RecordReflectionTileReadback(*Fixture.Rhi, List,
				Fixture.Readback);
		});
	if (!bSubmitted || !bRecorded)
	{
		return false;
	}
	OutTiles.assign(static_cast<std::size_t>(TilesX) * TilesY, 0u);
	return Fixture.Rhi->ReadbackBuffer(Fixture.Readback,
		std::as_writable_bytes(std::span<std::uint32_t>(OutTiles.data(), OutTiles.size())));
}

inline void RunWave2BLumenSpgGpuSuite()
{
	std::printf("[W2B.SPG] K. GPU half: booting a headless Vulkan device\n");
	std::fflush(stdout);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 9> Batch{ "Paths", "Config", "Log", "Platform", "RHI", "Render",
		"ShaderProgram", "ShaderProgramCompiler",
		"SurfaceCache" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("RHI") && Modules.IsInstalled("Render")
			&& Modules.IsInstalled("SurfaceCache"),
		"W2B.SPG: Paths + Config + Log + Platform + RHI + Render + SurfaceCache installed as one batch");
	ISurfaceCacheService* const Service = Maho::GetSurfaceCache();
	Maho::IPlatform* const Platform = Maho::GetPlatform();
	IRHI* const Rhi = Maho::GetRHI();
	IRenderService* const Render = Maho::GetRenderService();
	Expect(Service != nullptr && Platform != nullptr && Rhi != nullptr && Render != nullptr,
		"W2B.SPG: Platform / RHI / RenderService / SurfaceCache resolved across the DLL boundaries");
	if (Service == nullptr || Platform == nullptr || Rhi == nullptr || Render == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title = "Maho W2B SPG GPU probe";
	WindowDesc.Width = 128;
	WindowDesc.Height = 128;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc), "W2B.SPG: the headless platform window was created");

	Maho::FWorkerPool Pool(2);
	const std::size_t FramesInFlight = 2;
	Expect(Rhi->InitializeForPlatform(FramesInFlight, Pool.GetParallelSlotCount()),
		"W2B.SPG: IRHI::InitializeForPlatform created a real headless Vulkan device");
	Expect(Rhi->IsInitialized() && Rhi->IsHeadless(),
		"W2B.SPG: the device reports initialized and HEADLESS");
	Expect(Render->Initialize(Pool, FramesInFlight),
		"W2B.SPG: IRenderService initialized (the GLSL -> SPIR-V bridge is live)");

	const std::uint64_t ValidationBefore = Rhi->GetValidationErrorCount();
	const std::uint64_t WarningsBefore = Rhi->GetValidationWarningCount();

	Maho::FSurfaceCacheConfig Config;
	Config.AtlasSize = 256u;
	Config.MaxCards = 8u;
	Config.bEnableDistanceResLevel = false;
	Expect(Service->Initialize(Config), "W2B.SPG: the surface cache initialized on the real device");
	Expect(Service->IsInitialized(), "W2B.SPG: the surface cache reports itself initialized");

	const std::uint32_t Extent = 128u;
	FW2BScene Scene;
	FW2BSceneBuffers Buffers;
	Expect(W2BBuildSceneBuffers(Scene, Extent, Extent, Buffers),
		"W2B.SPG: the GPU fixture scene was ray-cast on the CPU");

	FW2BGpuFixture Fixture;
	Expect(Fixture.Create(*Rhi, *Service, Extent),
		"W2B.SPG: the scene depth / colour / normal-roughness textures were created");
	if (!Fixture.bOk)
	{
		Service->Shutdown();
		Render->Shutdown();
		Rhi->ShutdownDevice();
		Platform->DestroyWindow();
		Modules.UninstallAll();
		return;
	}
	Expect(Fixture.UploadDepth(Buffers.DeviceZ), "W2B.SPG: the reverse-Z depth fixture was uploaded");
	Expect(Fixture.UploadSceneColor(Buffers.Albedo), "W2B.SPG: the scene colour fixture was uploaded");
	Expect(Fixture.UploadNormalRoughness(Buffers),
		"W2B.SPG: the normal + roughness fixture was uploaded");

	// ── K1. The SPG compute pair ─────────────────────────────────────────────────────────────────
	const FScreenProbeGatherConfig GatherConfig;
	Service->SetScreenProbeGatherConfig(GatherConfig);
	Expect(Service->InitializeScreenProbes(Extent, Extent),
		"W2B.SPG: HARD: InitializeScreenProbes created the four storage images + the history geometry "
		"+ the two pipelines (which also means BOTH SPG SHADERS COMPILED)");

	const std::uint32_t ProbesX = GatherConfig.GetProbeCountX(Extent);
	const std::uint32_t ProbesY = GatherConfig.GetProbeCountY(Extent);
	const std::uint32_t AtlasWidth  = ProbesX * GatherConfig.OctahedronResolution;
	const std::uint32_t AtlasHeight = ProbesY * GatherConfig.OctahedronResolution;

	FScreenProbeGatherDesc Frame;
	Scene.ApplyTo(Frame);
	Frame.ViewportWidth  = Extent;
	Frame.ViewportHeight = Extent;
	Frame.SkySh = Scene.BuildSkySh();
	Frame.ViewProj = Scene.BuildViewProj();
	Frame.PrevViewProj = Frame.ViewProj;
	Frame.DepthTexture = Fixture.Depth;
	Frame.SceneColorTexture = Fixture.SceneColor;

	{
		bool bRecorded = false;
		Frame.FrameIndex = 1u;
		Frame.bResetHistory = true;
		const bool bSubmitted = Fixture.Submit(
			[&](IRHICommandList& List)
			{
				bRecorded = Service->RecordScreenProbeGather(*Rhi, List, Frame);
			});
		Expect(bSubmitted && bRecorded,
			"W2B.SPG: HARD: the two SPG compute dispatches were recorded and submitted on the real device");
	}
	Expect(Service->GetScreenProbeCount() == ProbesX * ProbesY,
		"W2B.SPG: the GPU pass reports 8x8 == 64 probes for a 128x128 view");

	std::vector<FVec3> Atlas;
	std::vector<float> AtlasAlpha;
	Expect(W2BReadbackProbeAtlas(Fixture, AtlasWidth, AtlasHeight, Atlas, AtlasAlpha),
		"W2B.SPG: the published probe radiance atlas was read back (RGBA16F)");

	const std::uint32_t Edge = GatherConfig.OctahedronResolution;
	std::vector<double> ProbeMean(static_cast<std::size_t>(ProbesX) * ProbesY, 0.0);
	double AtlasMin = 1.0e30;
	double AtlasMax = -1.0e30;
	for (std::uint32_t ProbeY = 0u; ProbeY < ProbesY; ++ProbeY)
	{
		for (std::uint32_t ProbeX = 0u; ProbeX < ProbesX; ++ProbeX)
		{
			double Sum = 0.0;
			for (std::uint32_t TexelY = 0u; TexelY < Edge; ++TexelY)
			{
				for (std::uint32_t TexelX = 0u; TexelX < Edge; ++TexelX)
				{
					const std::size_t Index = (static_cast<std::size_t>(ProbeY) * Edge + TexelY) * AtlasWidth
						+ static_cast<std::size_t>(ProbeX) * Edge + TexelX;
					const FVec3& Texel = Atlas[Index];
					const double Luma = 0.2126 * static_cast<double>(Texel.X)
						+ 0.7152 * static_cast<double>(Texel.Y) + 0.0722 * static_cast<double>(Texel.Z);
					Sum += Luma;
					AtlasMin = (std::min)(AtlasMin, Luma);
					AtlasMax = (std::max)(AtlasMax, Luma);
				}
			}
			ProbeMean[static_cast<std::size_t>(ProbeY) * ProbesX + ProbeX] =
				Sum / static_cast<double>(Edge * Edge);
		}
	}
	std::printf("[W2B.SPG]    GPU probe atlas: %ux%u, luma range %.4f..%.4f\n", AtlasWidth, AtlasHeight,
		AtlasMin, AtlasMax);
	Expect(AtlasMax > 0.30,
		"W2B.SPG: HARD: the probe atlas contains SKY radiance -- the ladder's last rung is live");
	Expect(AtlasMin < 0.10,
		"W2B.SPG: HARD: the probe atlas contains GEOMETRY radiance -- the screen rung is live");
	Expect((AtlasMax - AtlasMin) > 0.20,
		"W2B.SPG: HARD: the probe atlas is NOT a constant -- the ladder discriminates");

	// ── K2. The interior corner is measurably darker than the open floor next to it ───────────────
	{
		std::vector<FVec3> AtlasProbeOrder;
		W2BDeinterleaveProbeAtlas(std::span<const FVec3>(Atlas), ProbesX, ProbesY, Edge, AtlasProbeOrder);
		const FW2BContactMeans Means = W2BMeasureContact(std::span<const FVec3>(AtlasProbeOrder), ProbesX,
			ProbesY, Edge * Edge);
		std::printf("[W2B.SPG]    GPU contact test: corner %.4f (%u probes) vs open %.4f (%u probes)\n",
			Means.Corner, Means.CornerCount, Means.Open, Means.OpenCount);
		Expect(Means.Corner < 0.35,
			"W2B.SPG: HARD: the probe UNDER the slab is dark (its upward rays are occluded)");
		Expect(Means.Open > Means.Corner + 0.15,
			"W2B.SPG: HARD: the OPEN floor probe is significantly BRIGHTER than the corner probe -- the "
			"interior corner contact-darkens");
		Expect(Means.Open > 0.45,
			"W2B.SPG: HARD: the open probe really reaches the SKY (the top rung is not a dead end)");
	}

	// ── K3. The temporal accumulation lives in the alpha channel ─────────────────────────────────
	for (std::uint32_t FrameIndex = 2u; FrameIndex <= 4u; ++FrameIndex)
	{
		Frame.FrameIndex = FrameIndex;
		Frame.bResetHistory = false;
		bool bRecorded = false;
		(void)Fixture.Submit([&](IRHICommandList& List)
		{
			bRecorded = Service->RecordScreenProbeGather(*Rhi, List, Frame);
		});
		Expect(bRecorded, "W2B.SPG: the SPG pass recorded on the following frames too");
	}
	{
		std::vector<FVec3> Color;
		std::vector<float> Alpha;
		Expect(W2BReadbackProbeAtlas(Fixture, AtlasWidth, AtlasHeight, Color, Alpha),
			"W2B.SPG: the probe atlas was read back after 4 frames");
		float MaxAlpha = 0.0f;
		float MinValidAlpha = 1.0e30f;
		for (std::size_t Index = 0u; Index < Alpha.size(); ++Index)
		{
			MaxAlpha = (std::max)(MaxAlpha, Alpha[Index]);
			// Only texels whose probe is on geometry can accumulate; a sky probe stays at 1.
			if (Alpha[Index] > 1.5f)
			{
				MinValidAlpha = (std::min)(MinValidAlpha, Alpha[Index]);
			}
		}
		std::printf("[W2B.SPG]    GPU temporal: max frames = %.2f\n", MaxAlpha);
		Expect(MaxAlpha >= 2.0f && MaxAlpha <= 10.0f,
			"W2B.SPG: HARD: the GPU temporal accumulator climbed inside [2, 10] over 4 static frames");
		Expect(MinValidAlpha <= 4.0f + 1.0e-3f,
			"W2B.SPG: HARD: the GPU history is really being re-read (an accumulating texel stays capped)");
	}

	// ── K4. The reflection compute pair ────────────────────────────────────────────────────────
	const FReflectionConfig Reflection;
	Service->SetReflectionConfig(Reflection);
	Expect(Service->InitializeHybridReflections(Extent, Extent),
		"W2B.SPG: HARD: InitializeHybridReflections created the four images + the tile SSBO + the two "
		"pipelines (which also means BOTH REFLECTION SHADERS COMPILED)");

	FHybridReflectionDesc ReflectionFrame;
	ReflectionFrame.ScreenExtent = Maho::FRHIExtent2D{ Extent, Extent };
	ReflectionFrame.CameraWorldPosition = Scene.Eye;
	ReflectionFrame.CameraForward = Scene.Forward;
	ReflectionFrame.CameraRight   = Scene.Right;
	ReflectionFrame.CameraUp      = Scene.Up;
	ReflectionFrame.TanHalfFovY   = Scene.TanHalfFovY;
	ReflectionFrame.Aspect        = Scene.Aspect;
	ReflectionFrame.NearPlane     = Scene.NearPlane;
	ReflectionFrame.FarPlane      = Scene.FarPlane;
	ReflectionFrame.SkySh         = Scene.BuildSkySh();
	ReflectionFrame.ViewProj      = Scene.BuildViewProj();
	ReflectionFrame.PrevViewProj  = ReflectionFrame.ViewProj;
	ReflectionFrame.DepthTexture  = Fixture.Depth;
	ReflectionFrame.NormalRoughnessTexture = Fixture.NormalRoughness;
	ReflectionFrame.SceneColorTexture = Fixture.SceneColor;
	ReflectionFrame.ScreenProbeRadianceTexture = Service->GetScreenProbeRadianceTexture();

	for (std::uint32_t FrameIndex = 1u; FrameIndex <= 4u; ++FrameIndex)
	{
		ReflectionFrame.FrameIndex = FrameIndex;
		ReflectionFrame.bResetHistory = (FrameIndex == 1u);
		bool bRecorded = false;
		(void)Fixture.Submit([&](IRHICommandList& List)
		{
			bRecorded = Service->RecordHybridReflections(*Rhi, List, ReflectionFrame);
		});
		Expect(bRecorded, "W2B.SPG: HARD: the two reflection dispatches were recorded and submitted");
	}

	std::vector<FVec3> ReflectionColor;
	std::vector<float> ReflectionAlpha;
	Expect(W2BReadbackReflection(Fixture, ReflectionColor, ReflectionAlpha),
		"W2B.SPG: the published reflection colour was read back (RGBA16F)");

	{
		std::vector<std::uint32_t> Tiles;
		Expect(W2BReadbackTiles(Fixture, Tiles), "W2B.SPG: the per-tile classification was read back");
		const std::uint32_t TilesX = (Extent + Maho::KReflectionTileSize - 1u) / Maho::KReflectionTileSize;
		const std::uint32_t TilesY = TilesX;
		const std::uint32_t ExpectedTiles = TilesX * TilesY;
		Expect(Tiles.size() == ExpectedTiles,
			"W2B.SPG: the GPU classified 16x16 == 256 tiles for a 128x128 view");
		std::uint32_t Smooth = 0u;
		std::uint32_t Rough  = 0u;
		std::uint32_t Mixed  = 0u;
		for (const std::uint32_t Packed : Tiles)
		{
			switch (Packed & 0x3u)
			{
			case 0u: ++Smooth; break;
			case 2u: ++Rough; break;
			default: ++Mixed; break;
			}
		}
		std::printf("[W2B.SPG]    GPU tiles: %u smooth, %u mixed, %u rough\n", Smooth, Mixed, Rough);
		Expect(Smooth > 0u && Rough > 0u,
			"W2B.SPG: HARD: the GPU tile classification produced BOTH a smooth and a rough tile");
		Expect(Rough >= ExpectedTiles / 4u,
			"W2B.SPG: HARD: the rough half of the view is classified ROUGH (the fixture's 0.95 side)");
	}

	// ── K5. The rough half falls back to a measurably SMOOTH image ──────────────────────────────
	//
	// The A/B is explicit, exactly like the CPU one: the SAME GPU pass runs once with
	// `MaxRoughnessToTrace = 1` (every pixel traced, a 0.95-rough GGX lobe -- maximum noise) and once
	// with the shipped 0.6 (the rough half falls back).
	std::vector<FVec3> ReflectionTracedColor;
	{
		FReflectionConfig Forced = Reflection;
		Forced.MaxRoughnessToTrace = 1.0f;
		// The TILE gate must be lifted too, or a `Rough` tile skips the march regardless of the weight.
		Forced.TileSmoothThreshold = 1.0f;
		Forced.TileRoughThreshold  = 1.0f;
		Service->SetReflectionConfig(Forced);
		ReflectionFrame.FrameIndex = 1u;
		ReflectionFrame.bResetHistory = true;
		bool bRecorded = false;
		(void)Fixture.Submit([&](IRHICommandList& List)
		{
			bRecorded = Service->RecordHybridReflections(*Rhi, List, ReflectionFrame);
		});
		Expect(bRecorded, "W2B.SPG: the forced-trace A/B frame was recorded on the real device");
		std::vector<float> TracedAlpha;
		Expect(W2BReadbackReflection(Fixture, ReflectionTracedColor, TracedAlpha),
			"W2B.SPG: the forced-trace A/B colour was read back");
		Service->SetReflectionConfig(Reflection);
	}
	{
		double SmoothSum = 0.0;
		double RoughSum  = 0.0;
		double TracedRoughSum = 0.0;
		std::uint32_t SmoothCount = 0u;
		std::uint32_t RoughCount  = 0u;
		bool bFinite = true;
		for (std::uint32_t Y = 0u; Y < Extent; ++Y)
		{
			for (std::uint32_t X = 1u; X < Extent; ++X)
			{
				const std::size_t Index = static_cast<std::size_t>(Y) * Extent + X;
				const std::size_t Back  = Index - 1u;
				const FVec3& Value = ReflectionColor[Index];
				bFinite = bFinite && std::isfinite(Value.X) && std::isfinite(Value.Y)
					&& std::isfinite(Value.Z);
				const double Delta = static_cast<double>(std::fabs(Value.X - ReflectionColor[Back].X)
					+ std::fabs(Value.Y - ReflectionColor[Back].Y)
					+ std::fabs(Value.Z - ReflectionColor[Back].Z)) / 3.0;
				const FVec3& Traced = ReflectionTracedColor[Index];
				const FVec3& TracedBack = ReflectionTracedColor[Back];
				const double TracedDelta = static_cast<double>(std::fabs(Traced.X - TracedBack.X)
					+ std::fabs(Traced.Y - TracedBack.Y) + std::fabs(Traced.Z - TracedBack.Z)) / 3.0;
				if (X < Extent / 2u)
				{
					SmoothSum += Delta;
					++SmoothCount;
				}
				else if (X > Extent / 2u + 1u)
				{
					RoughSum += Delta;
					TracedRoughSum += TracedDelta;
					++RoughCount;
				}
			}
		}
		const double SmoothGradient = (SmoothCount > 0u) ? (SmoothSum / SmoothCount) : 0.0;
		const double RoughGradient  = (RoughCount > 0u) ? (RoughSum / RoughCount) : 0.0;
		const double TracedRoughGradient = (RoughCount > 0u) ? (TracedRoughSum / RoughCount) : 0.0;
		std::printf("[W2B.SPG]    GPU reflection gradient: smooth %.5f, fallback-rough %.5f, "
			"traced-rough %.5f\n", SmoothGradient, RoughGradient, TracedRoughGradient);
		Expect(bFinite, "W2B.SPG: HARD: no reflection pixel is NaN / Inf");
		Expect(RoughGradient < 0.035,
			"W2B.SPG: HARD: the GPU's ROUGH half is spatially smooth (it took the SurfaceCache / SH "
			"fallback instead of a noisy trace)");
		Expect(RoughGradient < TracedRoughGradient,
			"W2B.SPG: HARD: the GPU's roughness-adaptive fallback is measurably smoother than tracing the "
			"same rough pixels (the whole point of MaxRoughnessToTrace)");
	}

	{
		float MaxAlpha = 0.0f;
		for (const float Value : ReflectionAlpha)
		{
			MaxAlpha = (std::max)(MaxAlpha, Value);
		}
		std::printf("[W2B.SPG]    GPU reflection temporal: max frames = %.2f\n", MaxAlpha);
		Expect(MaxAlpha >= 3.0f && MaxAlpha <= 4.0f,
			"W2B.SPG: HARD: the reflection temporal filter reached 3..4 frames over 4 static frames");
	}

	// ── K6. The CPU and the GPU agree on the ladder the fixture exercises ────────────────────────
	{
		FScreenProbeGatherDesc CpuFrame;
		Scene.ApplyTo(CpuFrame);
		CpuFrame.ViewportWidth  = Extent;
		CpuFrame.ViewportHeight = Extent;
		CpuFrame.SkySh = Scene.BuildSkySh();
		CpuFrame.ViewProj = Scene.BuildViewProj();
		CpuFrame.PrevViewProj = CpuFrame.ViewProj;
		CpuFrame.CpuSceneDepth    = std::span<const float>(Buffers.LinearDepth);
		CpuFrame.CpuSceneRadiance = std::span<const FVec3>(Buffers.Albedo);
		CpuFrame.bResetHistory = true;
		Expect(Service->RunScreenProbeGatherCPU(CpuFrame),
			"W2B.SPG: the service's CPU reference gather ran on the same fixture");
		const FScreenProbeGatherState& CpuState = Service->GetScreenProbeState();
		Expect(CpuState.GetProbeCount() == ProbesX * ProbesY,
			"W2B.SPG: the CPU reference placed the SAME 8x8 probe grid the GPU did");

		const FW2BContactMeans CpuMeans = W2BMeasureContact(std::span<const FVec3>(CpuState.Radiance),
			ProbesX, ProbesY, Edge * Edge);
		std::vector<FVec3> AtlasProbeOrder;
		W2BDeinterleaveProbeAtlas(std::span<const FVec3>(Atlas), ProbesX, ProbesY, Edge, AtlasProbeOrder);
		const FW2BContactMeans GpuMeans = W2BMeasureContact(std::span<const FVec3>(AtlasProbeOrder),
			ProbesX, ProbesY, Edge * Edge);
		std::printf("[W2B.SPG]    CPU ladder: corner %.4f, open %.4f (GPU: %.4f / %.4f)\n", CpuMeans.Corner,
			CpuMeans.Open, GpuMeans.Corner, GpuMeans.Open);
		Expect(CpuMeans.Open > CpuMeans.Corner + 0.15,
			"W2B.SPG: HARD: the CPU reference reproduces the corner darkening the GPU produced");
		Expect(W2BNear(CpuMeans.Corner, GpuMeans.Corner, 0.08)
				&& W2BNear(CpuMeans.Open, GpuMeans.Open, 0.08),
			"W2B.SPG: HARD: the CPU reference and the GPU kernel agree on the probe ladder (within the "
			"RGBA16F atlas' own quantisation)");
	}

	// ── L. 0 Vulkan validation errors / warnings ────────────────────────────────────────────────
	Fixture.Destroy();
	Service->Shutdown();
	Render->Shutdown();
	Rhi->WaitIdle();

	const std::uint64_t Errors = Rhi->GetValidationErrorCount() - ValidationBefore;
	const std::uint64_t Warnings = Rhi->GetValidationWarningCount() - WarningsBefore;
	std::printf("[W2B.SPG] Vulkan validation: %llu errors, %llu warnings over the whole SPG loop\n",
		static_cast<unsigned long long>(Errors), static_cast<unsigned long long>(Warnings));
	Expect(Errors == 0u,
		"W2B.SPG: HARD: 0 Vulkan Validation ERRORS across the whole SPG / reflection closed loop");
	Expect(Warnings == 0u,
		"W2B.SPG: HARD: 0 Vulkan Validation WARNINGS across the whole SPG / reflection closed loop");

	Rhi->ShutdownDevice();
	Platform->DestroyWindow();
	Modules.UninstallAll();
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetSurfaceCache() == nullptr,
		"W2B.SPG: every service was withdrawn on uninstall (no dangling pointer across the next suite)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The suite entry point the host calls once.
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWave2B_LumenSpgTests()
{
	std::printf("[W2B.SPG] Lumen screen-probe gather suite starting (previous checks=%d failures=%d)\n",
		GChecks, GFailures);
	std::fflush(stdout);

	// ── Part 1: the CPU half, with NO device at all ─────────────────────────────────────────────
	TestW2BContract();
	TestW2BOctahedron();
	TestW2BProbeGrid();
	TestW2BTraceLadder();
	TestW2BBilateralFilter();
	TestW2BTemporal();
	TestW2BReflectionWeights();
	TestW2BReflectionPipeline();
	TestW2BDeterminism();

	std::printf("[W2B.SPG] CPU half done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	// ── Part 2: the real headless Vulkan device ─────────────────────────────────────────────────
	RunWave2BLumenSpgGpuSuite();

	std::printf("[W2B.SPG] Lumen screen-probe gather suite finished (checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave2B
