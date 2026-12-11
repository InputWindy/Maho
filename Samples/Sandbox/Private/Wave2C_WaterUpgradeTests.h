/// @file
/// @brief ACCEPTANCE SUITE for Task W2C.5 -- the water subsystem's three-piece upgrade in
///        `Plugins/WorldFX/Water`:
///
///   1. **`WaterQuadTree`** -- the screen-space adaptive quadtree that replaces the fixed `96^2` patch:
///      `FWaterQuadTreeConfig` (>= 2048 m root, depth 6..8, near-field refine radius, anti-crack skirt), the
///      64 B POD `FWaterQuadTreeNode`, the deterministic `BuildWaterQuadTree` cutter (nested lattices +
///      continuous morph + frustum / distance culling) and the instanced GPU node-table draw.
///   2. **`WaterInfoTexture`** -- the whole-system shared `R16G16B16A16_SFloat` water map (R = surface
///      height, G = water depth, BA = 2D flow) with a CPU bake, a CPU sampler and BOTH a blocking full
///      upload and a frame-recorded PARTIAL upload.
///   3. **The underwater optics** -- `FWaterUnderwaterState` plus a wave-sampled `EvaluateUnderwaterState`
///      (signed `SubmersionDepth`, per-channel transmittance, exponential fog, caustic attenuation,
///      waterline band) and the parameter-driven `KWaterUnderwaterGlsl` snippet.
///
/// Contract of this header (identical to `Wave2B_VolumetricFogTests.h`, i.e. the reason it is INCLUDED and
/// not compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared and calls
///      `RunWave2CWaterUpgradeTests()` once, near the end of `main()`.
///   2. Everything is installed for REAL (`Maho::FModuleManager` loads the `.dll`: nothing is stubbed).
///   3. The oracles are INDEPENDENT: the binary16 codec, the Gerstner height the bake is compared against,
///      the bilinear fetch and the frustum containment test are all re-derived here instead of borrowed
///      from the plugin under test.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each lettered block below):
///   A. the appended ABI: `FWaterGpuFrame` is STILL exactly 544 B (the upgrade added no GPU block field),
///      the node record is 64 B with the GLSL std430 offsets, the info sample is 16 B, the configuration
///      clamps land where they are documented, and the Set 0 slot law is still `0..3 / 4..11 / 12..19 /
///      20..23`;
///   B. the cutter's DETERMINISM (two builds are bit-identical, the service and the free function agree)
///      and its near-dense / far-sparse structure (the split-radius invariant, the level histogram, the
///      LOD dynamic range, the near -> far emission order);
///   C. the cutter's COVERAGE: the cut is a complete partition of the root (no hole, no overlap), even when
///      the node capacity is far too small, and the frustum / distance cuts only ever REMOVE nodes;
///   D. the cutter's CRACK-FREE property: at the hand-over distance a fine node's border vertices land on
///      its coarse neighbour's lattice -- so the shared edge is the SAME world position and therefore the
///      same Gerstner height -- and the residual T-junction stays inside the skirt;
///   E. the water-info BAKE: the surface channel matches an independent Gerstner oracle, the depth channel
///      is `clamp(level - terrain, 0, MaxDepth)` for both the analytic bowl and a real height field, the
///      flow channels round-trip, and a PARTIAL bake touches only its rectangle;
///   F. the water-info CPU ROUND TRIP: `SampleWaterInfoCpu` is the exact bilinear fetch of the mirror
///      (texel centres, clamp-to-edge), and `CopyWaterInfoTexels` hands the mirror back unchanged;
///   G. the UNDERWATER state: `bUnderwater` follows the SIGNED wave-sampled depth, the transmittance / fog /
///      caustic / sun parameters are monotone in the depth, the waterline band is `1` exactly at the
///      surface, the debounce threshold works, and a 1 cm camera sweep through the surface flips the state
///      exactly once;
///   H. GPU, on a REAL headless Vulkan device: the `R16G16B16A16_SFloat` image is created and a FULL upload
///      is read back texel for texel against the CPU mirror;
///   I. GPU: a PARTIAL upload lands exactly in its rectangle and leaves every texel outside it untouched;
///   J. GPU: the adaptive cut actually DRAWS through the instanced node-table pipeline, a camera that sees
///      no water draws nothing at all, and the pre-existing fixed patch still draws;
///   K. 0 Vulkan Validation errors / warnings for the whole device lifetime.
#pragma once

#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Water/IWater.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxWave2CWater
{

using Maho::ERHIBufferUsage;
using Maho::ERHIFormat;
using Maho::ERHIMemoryUsage;
using Maho::ERHISamplerType;
using Maho::ERHITextureState;
using Maho::ERHITextureUsage;
using Maho::FGerstnerWave;
using Maho::FMat4;
using Maho::FRHIBufferDesc;
using Maho::FRHIBufferHandle;
using Maho::FRHIClearColor;
using Maho::FRHIExtent2D;
using Maho::FRHIExtent3D;
using Maho::FRHIOffset3D;
using Maho::FRHITextureCopyRegion;
using Maho::FRHITextureDesc;
using Maho::FRHITextureHandle;
using Maho::FVec2;
using Maho::FVec3;
using Maho::FVec4;
using Maho::FWaterConfig;
using Maho::FWaterDrawDesc;
using Maho::FWaterGpuFrame;
using Maho::FWaterInfoBakeDesc;
using Maho::FWaterInfoDesc;
using Maho::FWaterInfoRect;
using Maho::FWaterInfoSample;
using Maho::FWaterQuadTreeBuildStats;
using Maho::FWaterQuadTreeConfig;
using Maho::FWaterQuadTreeNode;
using Maho::FWaterStats;
using Maho::FWaterSurfaceSample;
using Maho::FWaterUnderwaterConfig;
using Maho::FWaterUnderwaterState;
using Maho::IRHI;
using Maho::IRHICommandList;
using Maho::IRenderService;
using Maho::IWaterService;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The harness primitives (independent of the plugin under test)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The vertical field of view the fixture cameras use (`60` degrees).
inline constexpr float KW2C5FovY = 1.0471975512f;

/// @brief The near plane of the fixture cameras (`0.5 m`: a wading character is closer than a metre).
inline constexpr float KW2C5NearZ = 0.5f;

/// @brief The far plane of the fixture cameras (`4000 m`: a whole 2 km+ water body plus its skyline).
inline constexpr float KW2C5FarZ = 4000.0f;

[[nodiscard]] inline bool W2C5Near(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

/// @brief IEEE binary16 encode, written HERE (the oracle for the image's `R16G16B16A16_SFloat` texels).
[[nodiscard]] inline std::uint16_t W2C5EncodeHalf(float Value) noexcept
{
	const std::uint32_t Bits = std::bit_cast<std::uint32_t>(Value);
	const std::uint32_t Sign = (Bits >> 16u) & 0x8000u;
	const std::uint32_t Abs  = Bits & 0x7FFFFFFFu;

	if (Abs >= 0x7F800000u)
	{
		const std::uint32_t NanBit = (Abs > 0x7F800000u) ? 0x0200u : 0u;
		return static_cast<std::uint16_t>(Sign | 0x7C00u | NanBit);
	}
	if (Abs >= 0x477FF000u)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u);
	}
	const std::uint32_t Exponent = (Abs >> 23u) & 0xFFu;
	if (Exponent < 103u)
	{
		const std::uint32_t Mantissa24 = (Abs & 0x7FFFFFu) | 0x800000u;
		const std::uint32_t Shift      = 126u - Exponent;
		if (Shift >= 25u)
		{
			return static_cast<std::uint16_t>(Sign);
		}
		const std::uint32_t Rounded = (Mantissa24 + (1u << (Shift - 1u))) >> Shift;
		return static_cast<std::uint16_t>(Sign | ((Rounded >= 0x400u) ? 0x400u : Rounded));
	}
	std::uint32_t HalfExponent = Exponent - 112u;
	std::uint32_t Mantissa     = (Abs & 0x7FFFFFu) + 0x1000u;
	if ((Mantissa & 0x800000u) != 0u)
	{
		Mantissa      = 0u;
		HalfExponent += 1u;
	}
	if (HalfExponent >= 31u)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u);
	}
	return static_cast<std::uint16_t>(Sign | (HalfExponent << 10u) | (Mantissa >> 13u));
}

/// @brief IEEE binary16 decode (the inverse of `W2C5EncodeHalf`).
[[nodiscard]] inline float W2C5DecodeHalf(std::uint16_t Half) noexcept
{
	const std::uint32_t Sign = (static_cast<std::uint32_t>(Half) & 0x8000u) << 16u;
	std::uint32_t Exponent   = (static_cast<std::uint32_t>(Half) >> 10u) & 0x1Fu;
	std::uint32_t Mantissa   = static_cast<std::uint32_t>(Half) & 0x3FFu;
	if (Exponent == 0u)
	{
		if (Mantissa == 0u)
		{
			return std::bit_cast<float>(Sign);
		}
		Exponent = 113u;
		while ((Mantissa & 0x400u) == 0u)
		{
			Mantissa <<= 1u;
			Exponent -= 1u;
		}
		Mantissa &= 0x3FFu;
		return std::bit_cast<float>(Sign | (Exponent << 23u) | (Mantissa << 13u));
	}
	if (Exponent == 31u)
	{
		return std::bit_cast<float>(Sign | 0x7F800000u | (Mantissa << 13u));
	}
	return std::bit_cast<float>(Sign | ((Exponent - 15u + 127u) << 23u) | (Mantissa << 13u));
}

/// @brief A deterministic LCG (`<random>`'s distributions are implementation-defined, this is not).
struct FW2C5Rng
{
	std::uint32_t State = 0x2F019E37u;

	[[nodiscard]] std::uint32_t Next() noexcept
	{
		State = State * 1664525u + 1013904223u;
		return State;
	}

	/// @brief A float in `[0, 1)` (24 significant bits, so every bit of a float is exercised).
	[[nodiscard]] float Next01() noexcept
	{
		return static_cast<float>(Next() >> 8u) * (1.0f / 16777216.0f);
	}
};

/// @brief A fixture camera: eye / target -> `ViewProj` (the engine's Reverse-Z projection).
struct FW2C5Camera
{
	FVec3 Eye{ 0.0f, 40.0f, 0.0f };
	FVec3 Target{ 0.0f, 0.0f, 0.0f };
	FMat4 View{};
	FMat4 Proj{};
	FMat4 ViewProj{};
	FMat4 InvViewProj{};

	void Build(FVec3 InEye, FVec3 InTarget, float FarZ = KW2C5FarZ);
};

inline void FW2C5Camera::Build(FVec3 InEye, FVec3 InTarget, float FarZ)
{
	Eye    = InEye;
	Target = InTarget;
	View   = FMat4::LookAt(Eye, Target, FVec3{ 0.0f, 1.0f, 0.0f });
	Proj   = FMat4::Perspective(KW2C5FovY, 1.0f, KW2C5NearZ, FarZ);
	ViewProj = Proj * View;
	(void)Maho::WaterInvertMat4(ViewProj, InvViewProj);
}

/// @brief The test's OWN Gribb/Hartmann extraction -- the config of the frustum cut, re-derived here.
inline void W2C5ExtractPlanes(const FMat4& ViewProj, std::span<FVec4> OutPlanes)
{
	if (OutPlanes.size() < 6u)
	{
		return;
	}
	const auto Row = [&ViewProj](int Index) noexcept
	{
		return FVec4{ ViewProj.At(0, Index), ViewProj.At(1, Index), ViewProj.At(2, Index),
			ViewProj.At(3, Index) };
	};
	const FVec4 R0 = Row(0);
	const FVec4 R1 = Row(1);
	const FVec4 R2 = Row(2);
	const FVec4 R3 = Row(3);

	OutPlanes[0] = FVec4{ R0.X + R3.X, R0.Y + R3.Y, R0.Z + R3.Z, R0.W + R3.W };
	OutPlanes[1] = FVec4{ R3.X - R0.X, R3.Y - R0.Y, R3.Z - R0.Z, R3.W - R0.W };
	OutPlanes[2] = FVec4{ R1.X + R3.X, R1.Y + R3.Y, R1.Z + R3.Z, R1.W + R3.W };
	OutPlanes[3] = FVec4{ R3.X - R1.X, R3.Y - R1.Y, R3.Z - R1.Z, R3.W - R1.W };
	OutPlanes[4] = FVec4{ R2.X, R2.Y, R2.Z, R2.W };
	OutPlanes[5] = FVec4{ R3.X - R2.X, R3.Y - R2.Y, R3.Z - R2.Z, R3.W - R2.W };
	for (std::uint32_t Index = 0; Index < 6u; ++Index)
	{
		FVec4& Plane = OutPlanes[Index];
		const float Length = std::sqrt(Plane.X * Plane.X + Plane.Y * Plane.Y + Plane.Z * Plane.Z);
		if (Length > 1.0e-6f)
		{
			const float Inv = 1.0f / Length;
			Plane.X *= Inv;
			Plane.Y *= Inv;
			Plane.Z *= Inv;
			Plane.W *= Inv;
		}
	}
}

/// @brief A point-in-frustum test that is INDEPENDENT of the plane extraction: the clip-space definition.
///
/// A point is inside when `|x_clip| <= w`, `|y_clip| <= w` and `0 <= z_clip <= w` (Vulkan's clip volume,
/// which is exactly the Reverse-Z projection's `[0, 1]` range). Comparing this against the plane-based test
/// is what proves the extracted planes really describe the frustum.
[[nodiscard]] inline bool W2C5InsideByClip(const FMat4& ViewProj, FVec3 Point) noexcept
{
	const FVec4 Clip = ViewProj * FVec4{ Point.X, Point.Y, Point.Z, 1.0f };
	if (!(Clip.W > 1.0e-6f))
	{
		return false;
	}
	// A small epsilon so a point exactly ON a plane is classified the same way by both tests.
	const float Tolerance = 1.0e-3f * Clip.W;
	return std::fabs(Clip.X) <= Clip.W + Tolerance && std::fabs(Clip.Y) <= Clip.W + Tolerance
		&& Clip.Z >= -Tolerance && Clip.Z <= Clip.W + Tolerance;
}

/// @brief The plugin's plane test recomputed here (so the culling assertions never trust the callee).
[[nodiscard]] inline bool W2C5InsideByPlanes(std::span<const FVec4> Planes, FVec3 Point) noexcept
{
	for (const FVec4& Plane : Planes)
	{
		if (Plane.X * Point.X + Plane.Y * Point.Y + Plane.Z * Point.Z + Plane.W < -1.0e-4f)
		{
			return false;
		}
	}
	return true;
}

/// @brief An INDEPENDENT multi-train Gerstner HEIGHT (the oracle the water-info bake is graded against).
///
/// Written from the documented expression tree (`D.y += A * sin(k * dot(d, xz) - omega * t)`) rather than
/// called from the plugin, so a bake that silently changed its phase or its amplitude cannot pass by
/// accident.
[[nodiscard]] inline float W2C5GerstnerHeight(std::span<const FGerstnerWave> Waves, float WorldX,
	float WorldZ, float TimeSeconds, float WaterLevelY) noexcept
{
	float Height = WaterLevelY;
	for (const FGerstnerWave& Wave : Waves)
	{
		if (!(Wave.Steepness > 0.0f) || !(Wave.Wavelength > 0.05f))
		{
			continue;
		}
		const float LengthSq = Wave.Direction.X * Wave.Direction.X + Wave.Direction.Y * Wave.Direction.Y;
		if (!(LengthSq > 1.0e-12f))
		{
			continue;
		}
		const float Inv       = 1.0f / std::sqrt(LengthSq);
		const float DirX      = Wave.Direction.X * Inv;
		const float DirZ      = Wave.Direction.Y * Inv;
		const float WaveNumber = (2.0f * Maho::KPi) / Wave.Wavelength;
		const float Speed      = (Wave.Speed > 1.0e-4f) ? Wave.Speed : 1.0e-4f;
		const float Omega      = std::sqrt(9.81f * WaveNumber) * Speed;
		const float Amplitude  = Wave.Steepness / WaveNumber;
		const float Phase      = WaveNumber * (DirX * WorldX + DirZ * WorldZ) - Omega * TimeSeconds;
		Height += Amplitude * std::sin(Phase);
	}
	return Height;
}

/// @brief The test's OWN bilinear water-info fetch (the oracle for `SampleWaterInfoCpu`).
[[nodiscard]] inline FWaterInfoSample W2C5BilinearInfo(const FWaterInfoDesc& Desc,
	std::span<const FWaterInfoSample> Texels, float WorldX, float WorldZ) noexcept
{
	FWaterInfoSample Out{};
	const std::uint32_t Resolution = Desc.Resolution;
	if (Resolution < 2u || Texels.size() < static_cast<std::size_t>(Resolution) * Resolution)
	{
		return Out;
	}
	const float TexelSize = Desc.WorldSize / static_cast<float>(Resolution);
	const float TexelX    = (WorldX - Desc.WorldOriginXZ.X) / TexelSize;
	const float TexelZ    = (WorldZ - Desc.WorldOriginXZ.Y) / TexelSize;
	const float BaseX     = std::floor(TexelX);
	const float BaseZ     = std::floor(TexelZ);
	const float FracX     = TexelX - BaseX;
	const float FracZ     = TexelZ - BaseZ;

	const auto ClampIndex = [Resolution](float Value) noexcept
	{
		const float Clamped = (Value < 0.0f) ? 0.0f
			: ((Value > static_cast<float>(Resolution - 1u)) ? static_cast<float>(Resolution - 1u) : Value);
		return static_cast<std::uint32_t>(Clamped);
	};
	const std::uint32_t X0 = ClampIndex(BaseX);
	const std::uint32_t X1 = ClampIndex(BaseX + 1.0f);
	const std::uint32_t Z0 = ClampIndex(BaseZ);
	const std::uint32_t Z1 = ClampIndex(BaseZ + 1.0f);

	const auto At = [&Texels, Resolution](std::uint32_t X, std::uint32_t Z) noexcept
	{
		return Texels[static_cast<std::size_t>(Z) * Resolution + X];
	};
	const FWaterInfoSample T00 = At(X0, Z0);
	const FWaterInfoSample T10 = At(X1, Z0);
	const FWaterInfoSample T01 = At(X0, Z1);
	const FWaterInfoSample T11 = At(X1, Z1);

	const auto Lerp = [FracX, FracZ](float A00, float A10, float A01, float A11) noexcept
	{
		const float Bottom = A00 + (A10 - A00) * FracX;
		const float Top    = A01 + (A11 - A01) * FracX;
		return Bottom + (Top - Bottom) * FracZ;
	};
	Out.SurfaceHeight = Lerp(T00.SurfaceHeight, T10.SurfaceHeight, T01.SurfaceHeight, T11.SurfaceHeight);
	Out.TerrainDepth  = Lerp(T00.TerrainDepth, T10.TerrainDepth, T01.TerrainDepth, T11.TerrainDepth);
	Out.FlowX         = Lerp(T00.FlowX, T10.FlowX, T01.FlowX, T11.FlowX);
	Out.FlowZ         = Lerp(T00.FlowZ, T10.FlowZ, T01.FlowZ, T11.FlowZ);
	return Out;
}

/// @brief The water body configuration every test in this header initialises the service with.
[[nodiscard]] inline FWaterConfig W2C5MakeWaterConfig() noexcept
{
	FWaterConfig Config;
	Config.WaterLevelY     = 0.0f;
	Config.WaveCount       = Maho::KWaterMaxGerstnerWaves;
	Config.MeshResolution  = 48u;
	Config.MeshWorldSize   = 768.0f;
	Config.MaxWaterDepth   = 48.0f;
	Config.ColorFormat     = ERHIFormat::R8G8B8A8_UNorm;
	Config.DepthFormat     = ERHIFormat::D32_SFloat;
	return Config;
}

/// @brief The quadtree configuration every test starts from (the shipping fantasy-ocean defaults).
[[nodiscard]] inline FWaterQuadTreeConfig W2C5MakeQuadTreeConfig() noexcept
{
	FWaterQuadTreeConfig Config;
	Config.WorldSize          = 4096.0f;
	Config.MaxDepth           = 8u;
	Config.PatchesPerEdge     = 8u;
	Config.NearRefineDistance = 48.0f;
	Config.SplitRatio         = 2.0f;
	Config.SkirtHeight        = 4.0f;
	Config.MaxViewDistance    = 6144.0f;
	Config.MaxNodes           = 2048u;
	Config.CullBoundsPadding  = 2.0f;
	Config.CullSurfaceY       = 0.0f;
	Config.CullAmplitude      = 3.0f;
	Config.bFollowCamera      = true;
	return Config;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// A. The appended ABI (no device required)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2C5Contract()
{
	// ── A1. The frozen GPU block did NOT grow ────────────────────────────────────────────────────
	Expect(sizeof(FWaterGpuFrame) == 544u,
		"W2C.5: HARD: FWaterGpuFrame is STILL exactly 544 B -- the quad tree / water info / underwater "
		"upgrade added no GPU block field");
	Expect(sizeof(FWaterQuadTreeNode) == 64u,
		"W2C.5: HARD: FWaterQuadTreeNode is a 64 B POD (one std430 node of the GPU node table)");
	Expect(offsetof(FWaterQuadTreeNode, Rect) == 0u && offsetof(FWaterQuadTreeNode, Morph) == 16u
			&& offsetof(FWaterQuadTreeNode, CenterXZ) == 32u
			&& offsetof(FWaterQuadTreeNode, LodLevel) == 40u
			&& offsetof(FWaterQuadTreeNode, PatchGrid) == 44u
			&& offsetof(FWaterQuadTreeNode, NodeIndex) == 48u
			&& offsetof(FWaterQuadTreeNode, Flags) == 52u
			&& offsetof(FWaterQuadTreeNode, MaxWaveHeight) == 56u
			&& offsetof(FWaterQuadTreeNode, BoundingRadius) == 60u,
		"W2C.5: HARD: the node's std430 offsets are the ones the GLSL node table declares");
	Expect(sizeof(FWaterInfoSample) == 16u,
		"W2C.5: HARD: FWaterInfoSample is four floats == one CPU texel of the shared image");

	// ── A2. The Set 0 slot law ───────────────────────────────────────────────────────────────────
	Expect(Maho::KMaxUniformBindings == 4u && Maho::KMaxSampledTextureBindings == 8u
			&& Maho::KMaxStorageBufferBindings == 8u && Maho::KMaxStorageImageBindings == 4u,
		"W2C.5: HARD: Uniform 0..3 / SampledTexture 4..11 / StorageBuffer 12..19 / StorageImage 20..23");
	Expect(Maho::KStorageBufferBindingBase == 12u && Maho::KStorageImageBindingBase == 20u
			&& Maho::KSet0BindingCount == 24u,
		"W2C.5: HARD: the storage-image group really starts at binding 20 and the Set 0 table ends at 24");

	// ── A3. The quadtree configuration defaults and clamps ───────────────────────────────────────
	const FWaterQuadTreeConfig Defaults;
	Expect(Defaults.WorldSize >= Maho::KWaterQuadTreeMinWorldSize,
		"W2C.5: the default root is at least 2048 m (a 2 km+ lake or an open sea)");
	Expect(Defaults.MaxDepth >= Maho::KWaterQuadTreeMinDepthLimit
			&& Defaults.MaxDepth <= Maho::KWaterQuadTreeMaxDepthLimit,
		"W2C.5: the default depth sits inside the plan's 6..8 range");
	Expect(Defaults.SkirtHeight > 0.0f,
		"W2C.5: the default configuration carries a non-zero anti-crack skirt");
	Expect(Defaults.PatchesPerEdge >= 2u && (Defaults.PatchesPerEdge % 2u) == 0u,
		"W2C.5: the default node grid is EVEN (the morph parity argument needs it)");

	FWaterQuadTreeConfig Tiny;
	Tiny.WorldSize      = 64.0f;   // below the floor
	Tiny.MaxDepth       = 2u;      // below the floor
	Tiny.PatchesPerEdge = 3u;      // odd
	Tiny.SplitRatio     = 0.5f;    // below the floor
	Tiny.MaxNodes       = 0u;      // zero capacity
	const FWaterQuadTreeConfig Clamped = Maho::NormalizeWaterQuadTreeConfig(Tiny);
	Expect(W2C5Near(Clamped.WorldSize, Maho::KWaterQuadTreeMinWorldSize, 1.0e-3),
		"W2C.5: a 64 m root is clamped UP to the 2048 m floor");
	Expect(Clamped.MaxDepth == Maho::KWaterQuadTreeMinDepthLimit,
		"W2C.5: a depth of 2 is clamped UP to 6");
	Expect(Clamped.PatchesPerEdge == 4u, "W2C.5: an odd 3-quad grid is rounded UP to the even 4");
	Expect(W2C5Near(Clamped.SplitRatio, 1.25, 1.0e-6), "W2C.5: a 0.5 split ratio is clamped up to 1.25");
	Expect(Clamped.MaxNodes == 1u, "W2C.5: a zero node capacity becomes 1 (the root is always emitted)");

	FWaterQuadTreeConfig Huge;
	Huge.WorldSize      = 1.0e9f;
	Huge.MaxDepth       = 99u;
	Huge.PatchesPerEdge = 99u;
	Huge.MaxNodes       = 1u << 20;
	const FWaterQuadTreeConfig Ceiling = Maho::NormalizeWaterQuadTreeConfig(Huge);
	Expect(Ceiling.WorldSize <= Maho::KWaterQuadTreeMaxWorldSize && Ceiling.MaxDepth == 8u
			&& Ceiling.PatchesPerEdge == Maho::KWaterQuadTreeMaxPatchesPerEdge
			&& Ceiling.MaxNodes == Maho::KWaterQuadTreeMaxNodesLimit,
		"W2C.5: every ceiling of the configuration is enforced (root, depth, grid, capacity)");

	// ── A4. The level ladder (the split radius / morph pair the crack proof rests on) ────────────
	const FWaterQuadTreeConfig Ladder = Maho::NormalizeWaterQuadTreeConfig(W2C5MakeQuadTreeConfig());
	const float FinestRadius = Maho::WaterQuadTreeLevelSplitRadius(Ladder, Ladder.MaxDepth - 1u);
	Expect(W2C5Near(FinestRadius, Ladder.NearRefineDistance, 1.0e-3),
		"W2C.5: the FINEST parent level splits at exactly NearRefineDistance");
	Expect(Maho::WaterQuadTreeLevelSplitRadius(Ladder, 0u)
			> Maho::WaterQuadTreeLevelSplitRadius(Ladder, 1u),
		"W2C.5: the split radius grows geometrically with coarseness (near dense / far sparse)");
	Expect(Maho::WaterQuadTreeLevelSplitRadius(Ladder, Ladder.MaxDepth) == 0.0f,
		"W2C.5: a leaf at MaxDepth has no split radius at all");
	Expect(W2C5Near(Maho::WaterQuadTreeLevelMorphStart(Ladder, 3u),
			Maho::WaterQuadTreeLevelSplitRadius(Ladder, 3u), 1.0e-3)
			&& W2C5Near(Maho::WaterQuadTreeLevelMorphEnd(Ladder, 3u),
				Maho::WaterQuadTreeLevelSplitRadius(Ladder, 2u), 1.0e-3),
		"W2C.5: HARD: a node morphs across exactly the distance band in which it is emitted");
	Expect(Maho::WaterQuadTreeLevelMorphStart(Ladder, 0u) == 0.0f
			&& Maho::WaterQuadTreeLevelMorphEnd(Ladder, 0u) == 0.0f,
		"W2C.5: the root never morphs (it is a leaf only when nothing else is drawn)");
	Expect(Maho::WaterQuadTreeVertexCount(Ladder) == (8u * 8u + 4u * 8u) * 6u,
		"W2C.5: one node submits (Grid^2 + 4 * Grid) quads -- the grid plus its four skirt strips");

	// ── A5. The water-info description ──────────────────────────────────────────────────────────
	const FWaterInfoDesc InfoDefaults;
	Expect(InfoDefaults.Format == ERHIFormat::R16G16B16A16_SFloat
			&& Maho::KWaterInfoTextureFormat == ERHIFormat::R16G16B16A16_SFloat,
		"W2C.5: the shared image is FROZEN to R16G16B16A16_SFloat");
	FWaterInfoDesc InfoClamp;
	InfoClamp.Resolution = 1u;
	InfoClamp.WorldSize  = 0.0f;
	InfoClamp.Format     = ERHIFormat::R8G8B8A8_UNorm;
	const FWaterInfoDesc InfoNormalised = Maho::NormalizeWaterInfoDesc(InfoClamp);
	Expect(InfoNormalised.Resolution == 2u && InfoNormalised.WorldSize >= 1.0f
			&& InfoNormalised.Format == ERHIFormat::R16G16B16A16_SFloat,
		"W2C.5: the info description clamps its resolution / extent and REFUSES any other format");

	// ── A6. The standard GLSL snippets exist and name the published entry points ─────────────────
	const std::string_view Underwater = Maho::KWaterUnderwaterGlsl;
	Expect(Underwater.find("WaterEvaluateUnderwater") != std::string_view::npos
			&& Underwater.find("WaterUnderwaterApply") != std::string_view::npos
			&& Underwater.find("WaterInfoFetch") != std::string_view::npos
			&& Underwater.find("WaterUnderwaterBand") != std::string_view::npos,
		"W2C.5: KWaterUnderwaterGlsl provides the whole underwater model AND the water-info fetch");
	Expect(Underwater.find("layout(") == std::string_view::npos,
		"W2C.5: the underwater snippet declares NO binding (it is parameter-driven, so it composes with "
		"any stage without touching the Set 0 table)");
	const std::string Assembled = Maho::BuildWaterUnderwaterGlsl("void main() {}\n");
	Expect(Assembled.rfind("#version 450", 0) == 0u,
		"W2C.5: BuildWaterUnderwaterGlsl emits a #version 450 stage first");

	// ── A7. The struct defaults are the documented fantasy tuning ────────────────────────────────
	const FWaterUnderwaterConfig UnderDefaults;
	Expect(UnderDefaults.FogExtinction > 0.0f && UnderDefaults.CausticFalloff > 0.0f
			&& UnderDefaults.WaterlineBandHeight > 0.0f && UnderDefaults.SunAttenuation > 0.0f,
		"W2C.5: the underwater configuration has a live fog / caustic / band / sun tuning");
	const FWaterUnderwaterState StateDefaults;
	Expect(!StateDefaults.bUnderwater && StateDefaults.Transmittance.X == 1.0f
			&& StateDefaults.FogDensity == 0.0f && StateDefaults.CausticAttenuation == 1.0f,
		"W2C.5: a default underwater state is the IDENTITY (an above-water camera is unchanged)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// B. The cutter: determinism + near-dense / far-sparse
// ══════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2C5QuadTreeStructure(IWaterService& Water)
{
	Water.SetQuadTreeConfig(W2C5MakeQuadTreeConfig());
	const FWaterQuadTreeConfig Config = Water.GetQuadTreeConfig();
	Expect(W2C5Near(Config.WorldSize, 4096.0, 1.0e-3) && Config.MaxDepth == 8u
			&& Config.PatchesPerEdge == 8u,
		"W2C.5: the service reports the quadtree configuration back (normalised, unchanged)");
	const FVec3 Eye{ 12.5f, 55.0f, -7.25f };

	std::vector<FWaterQuadTreeNode> First(Config.MaxNodes);
	std::vector<FWaterQuadTreeNode> Second(Config.MaxNodes);
	FWaterQuadTreeBuildStats FirstStats{};
	const std::uint32_t FirstCount = Water.BuildWaterQuadTree(Eye, std::span<const FVec4>(),
		Config, std::span<FWaterQuadTreeNode>(First.data(), First.size()), &FirstStats);
	const std::uint32_t SecondCount = Water.BuildWaterQuadTree(Eye, std::span<const FVec4>(),
		Config, std::span<FWaterQuadTreeNode>(Second.data(), Second.size()), nullptr);

	Expect(FirstCount > 0u && FirstCount == SecondCount,
		"W2C.5: HARD: the same camera produces the same node COUNT");
	Expect(std::memcmp(First.data(), Second.data(),
			   static_cast<std::size_t>(FirstCount) * sizeof(FWaterQuadTreeNode)) == 0,
		"W2C.5: HARD: two builds for the same camera are BIT-identical (the cut is deterministic)");
	Expect(FirstStats.TotalNodes == FirstCount && FirstStats.MinNodeEdge > 0.0f
			&& FirstStats.MaxNodeEdge >= FirstStats.MinNodeEdge,
		"W2C.5: the build statistics describe the emitted cut");

	// The free function and the service must be the SAME code path (the service only folds in the body's
	// water level / amplitude, which an empty plane span does not use).
	std::vector<FWaterQuadTreeNode> Free(Config.MaxNodes);
	FWaterQuadTreeBuildStats FreeStats{};
	const std::uint32_t FreeCount = Maho::BuildWaterQuadTree(Eye, std::span<const FVec4>(), Config,
		std::span<FWaterQuadTreeNode>(Free.data(), Free.size()), &FreeStats);
	Expect(FreeCount == FirstCount
			&& std::memcmp(Free.data(), First.data(),
				   static_cast<std::size_t>(FirstCount) * sizeof(FWaterQuadTreeNode)) == 0,
		"W2C.5: HARD: the service's cut and the header-only cutter agree bit for bit");

	// ── B1. Near dense, far sparse ───────────────────────────────────────────────────────────────
	Expect(FirstStats.MaxLevelReached == Config.MaxDepth - 1u,
		"W2C.5: HARD: the near field really subdivides to the deepest level");
	Expect(FirstStats.DeepestLevelNodes >= 16u,
		"W2C.5: HARD: a real near-field frontier exists (at least 16 deepest-level patches)");
	Expect(FirstStats.MaxNodeEdge >= 8.0f * FirstStats.MinNodeEdge,
		"W2C.5: HARD: the cut spans at least a 8x edge dynamic range (near detail, far economy)");
	Expect(W2C5Near(FirstStats.MinNodeEdge, Config.WorldSize / static_cast<float>(1u << (Config.MaxDepth - 1u)),
			1.0e-2),
		"W2C.5: the smallest patch is exactly the deepest level's edge length");

	// Every non-leaf node must be OUTSIDE its own split radius (that is the split rule), and every node
	// whose PARENT exists must be INSIDE its parent's radius. The parent rectangle is reconstructed from the
	// child's own corner -- the tree's lattice is global, so that reconstruction is exact.
	std::uint32_t SplitViolations = 0;
	std::uint32_t ParentViolations = 0;
	std::uint32_t LatticeViolations = 0;
	std::uint32_t LevelHistogram[Maho::KWaterQuadTreeMaxDepthLimit] = {};
	const float LeafEdge = Maho::WaterQuadTreeLevelEdgeSize(Config, Config.MaxDepth - 1u);
	// The lattice is anchored at the ROOT's snapped min corner, not at the world origin: a parent rectangle
	// reconstructed from a child's corner has to be placed on THAT lattice.
	const float RootAnchorX = std::floor((Eye.X - 0.5f * Config.WorldSize) / LeafEdge + 0.5f) * LeafEdge;
	const float RootAnchorZ = std::floor((Eye.Z - 0.5f * Config.WorldSize) / LeafEdge + 0.5f) * LeafEdge;
	for (std::uint32_t Index = 0; Index < FirstCount; ++Index)
	{
		const FWaterQuadTreeNode& Node = First[Index];
		LevelHistogram[Node.LodLevel] += 1u;
		const float Distance = Maho::WaterRectDistanceXZ(Eye, Node.Rect.X, Node.Rect.Y, Node.Rect.Z,
			Node.Rect.W);
		if (Node.LodLevel + 1u < Config.MaxDepth
			&& Distance < Maho::WaterQuadTreeLevelSplitRadius(Config, Node.LodLevel))
		{
			++SplitViolations;
		}

		// Nested lattices: every node's min corner sits on the ROOT-anchored leaf lattice.
		const float LatticeX = (Node.Rect.X - RootAnchorX) / LeafEdge;
		const float LatticeZ = (Node.Rect.Y - RootAnchorZ) / LeafEdge;
		if (std::fabs(LatticeX - std::floor(LatticeX + 0.5f)) > 1.0e-3f
			|| std::fabs(LatticeZ - std::floor(LatticeZ + 0.5f)) > 1.0e-3f)
		{
			++LatticeViolations;
		}

		if (Node.LodLevel > 0u)
		{
			const float ParentEdge = Maho::WaterQuadTreeLevelEdgeSize(Config, Node.LodLevel - 1u);
			const float ParentMinX = RootAnchorX
				+ std::floor((Node.Rect.X - RootAnchorX) / ParentEdge + 0.25f) * ParentEdge;
			const float ParentMinZ = RootAnchorZ
				+ std::floor((Node.Rect.Y - RootAnchorZ) / ParentEdge + 0.25f) * ParentEdge;
			const float ParentDistance = Maho::WaterRectDistanceXZ(Eye, ParentMinX, ParentMinZ,
				ParentMinX + ParentEdge, ParentMinZ + ParentEdge);
			if (ParentDistance >= Maho::WaterQuadTreeLevelSplitRadius(Config, Node.LodLevel - 1u) + 1.0e-2f)
			{
				++ParentViolations;
			}
		}
	}
	Expect(SplitViolations == 0u,
		"W2C.5: HARD: no emitted non-leaf is closer than its own split radius (the rule is the cut)");
	Expect(ParentViolations == 0u,
		"W2C.5: HARD: every child was emitted by a parent that really was inside ITS split radius");
	Expect(LatticeViolations == 0u,
		"W2C.5: HARD: every node's min corner sits on the global leaf lattice (nested lattices)");

	// The frontier's level set must be CONTIGUOUS: if a level is populated then the one above it is too
	// (that is what a quadtree cut means). WHICH levels exist depends on the radii -- a 4096 m root whose
	// level-0/1/2 split radii exceed the root's own diagonal never emits those levels at all.
	std::uint32_t FirstPopulated = Maho::KWaterQuadTreeMaxDepthLimit;
	std::uint32_t MissingLevels = 0u;
	for (std::uint32_t Level = 0u; Level < Config.MaxDepth; ++Level)
	{
		if (LevelHistogram[Level] == 0u)
		{
			if (FirstPopulated != Maho::KWaterQuadTreeMaxDepthLimit)
			{
				++MissingLevels;
			}
		}
		else if (FirstPopulated == Maho::KWaterQuadTreeMaxDepthLimit)
		{
			FirstPopulated = Level;
		}
	}
	Expect(MissingLevels == 0u,
		"W2C.5: HARD: the populated levels form a CONTIGUOUS ladder (a cut is a frontier, never a gap)");
	Expect(LevelHistogram[Config.MaxDepth - 1u] >= 16u,
		"W2C.5: the deepest level carries a real near-field population");
	Expect(LevelHistogram[Config.MaxDepth - 2u] >= 1u,
		"W2C.5: the level just above the deepest one is populated too (the hand-over exists)");

	// The emission order is NEAR -> FAR, so the GPU shades the eye's own patches first.
	std::uint32_t OrderViolations = 0;
	float PreviousDistance = -1.0f;
	for (std::uint32_t Index = 0; Index < FirstCount; ++Index)
	{
		const FWaterQuadTreeNode& Node = First[Index];
		Expect(Node.NodeIndex == Index, "W2C.5: NodeIndex is the instance index after the sort");
		const float Distance = Maho::WaterRectDistanceXZ(Eye, Node.Rect.X, Node.Rect.Y, Node.Rect.Z,
			Node.Rect.W);
		if (Distance < PreviousDistance - 1.0e-3f)
		{
			++OrderViolations;
		}
		PreviousDistance = Distance;
	}
	Expect(OrderViolations == 0u,
		"W2C.5: HARD: the cut is emitted NEAR -> FAR (early-z friendly, and deterministic)");

	// The ROOT is snapped around the eye to a whole leaf cell, so the emitted frontier's bounding box lies
	// inside the root the snap predicts -- which is what keeps the cut comparable across frames.
	const float LeafSize = Config.WorldSize / static_cast<float>(1u << (Config.MaxDepth - 1u));
	const float PredictedRootMinX = std::floor((Eye.X - 0.5f * Config.WorldSize) / LeafSize + 0.5f)
		* LeafSize;
	const float PredictedRootMinZ = std::floor((Eye.Z - 0.5f * Config.WorldSize) / LeafSize + 0.5f)
		* LeafSize;
	float RootMinX = 1.0e30f;
	float RootMinZ = 1.0e30f;
	float RootMaxX = -1.0e30f;
	float RootMaxZ = -1.0e30f;
	for (std::uint32_t Index = 0; Index < FirstCount; ++Index)
	{
		RootMinX = (std::min)(RootMinX, First[Index].Rect.X);
		RootMinZ = (std::min)(RootMinZ, First[Index].Rect.Y);
		RootMaxX = (std::max)(RootMaxX, First[Index].Rect.Z);
		RootMaxZ = (std::max)(RootMaxZ, First[Index].Rect.W);
	}
	Expect(RootMinX >= PredictedRootMinX - 1.0e-2f && RootMinZ >= PredictedRootMinZ - 1.0e-2f
			&& RootMaxX <= PredictedRootMinX + Config.WorldSize + 1.0e-2f
			&& RootMaxZ <= PredictedRootMinZ + Config.WorldSize + 1.0e-2f,
		"W2C.5: HARD: the whole cut lies inside the eye-snapped root the cutter promises");

	// ── B2. Two different depths are genuinely different cuts ───────────────────────────────────
	FWaterQuadTreeConfig Shallow = Config;
	Shallow.MaxDepth = Maho::KWaterQuadTreeMinDepthLimit;
	const FWaterQuadTreeConfig ShallowNorm = Maho::NormalizeWaterQuadTreeConfig(Shallow);
	std::vector<FWaterQuadTreeNode> ShallowNodes(ShallowNorm.MaxNodes);
	const std::uint32_t ShallowCount = Water.BuildWaterQuadTree(Eye, std::span<const FVec4>(),
		ShallowNorm, std::span<FWaterQuadTreeNode>(ShallowNodes.data(), ShallowNodes.size()), nullptr);
	Expect(ShallowCount > 0u && ShallowCount <= FirstCount,
		"W2C.5: a depth-6 tree is a coarser cut than a depth-8 one");
	Expect(W2C5Near(ShallowNorm.WorldSize / static_cast<float>(1u << (ShallowNorm.MaxDepth - 1u)),
			Maho::WaterQuadTreeLevelEdgeSize(ShallowNorm, ShallowNorm.MaxDepth - 1u), 1.0e-3),
		"W2C.5: the level edge length is WorldSize / 2^Level");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// C. The cutter: coverage (no hole, no overlap) + the culls
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many emitted nodes contain one world XZ (`1` is the only correct answer for a partition).
[[nodiscard]] inline std::uint32_t W2C5CoverageCount(std::span<const FWaterQuadTreeNode> Nodes,
	float WorldX, float WorldZ) noexcept
{
	std::uint32_t Count = 0u;
	for (const FWaterQuadTreeNode& Node : Nodes)
	{
		if (WorldX >= Node.Rect.X && WorldX < Node.Rect.Z && WorldZ >= Node.Rect.Y
			&& WorldZ < Node.Rect.W)
		{
			++Count;
		}
	}
	return Count;
}

inline void TestW2C5QuadTreeCoverage(IWaterService& Water)
{
	Water.SetQuadTreeConfig(W2C5MakeQuadTreeConfig());
	const FWaterQuadTreeConfig Config = Water.GetQuadTreeConfig();
	const FVec3 Eye{ 0.0f, 30.0f, 0.0f };

	std::vector<FWaterQuadTreeNode> Nodes(Config.MaxNodes);
	const std::uint32_t Count = Water.BuildWaterQuadTree(Eye, std::span<const FVec4>(), Config,
		std::span<FWaterQuadTreeNode>(Nodes.data(), Nodes.size()), nullptr);
	Expect(Count > 0u, "W2C.5: the no-cull cut is non-empty");

	// The root is snapped around the eye: [-WorldSize/2, +WorldSize/2] here because the eye is at the
	// origin. Sample the interior (never ON a boundary) and demand EXACTLY one owner.
	float RootMinX = 1.0e30f;
	float RootMinZ = 1.0e30f;
	float RootMaxX = -1.0e30f;
	float RootMaxZ = -1.0e30f;
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		RootMinX = (std::min)(RootMinX, Nodes[Index].Rect.X);
		RootMinZ = (std::min)(RootMinZ, Nodes[Index].Rect.Y);
		RootMaxX = (std::max)(RootMaxX, Nodes[Index].Rect.Z);
		RootMaxZ = (std::max)(RootMaxZ, Nodes[Index].Rect.W);
	}
	Expect(W2C5Near(RootMaxX - RootMinX, Config.WorldSize, 1.0e-2)
			&& W2C5Near(RootMaxZ - RootMinZ, Config.WorldSize, 1.0e-2),
		"W2C.5: the cut covers EXACTLY the configured root extent (no overhang, no underhang)");

	std::uint32_t Misses = 0u;
	std::uint32_t Overlaps = 0u;
	std::uint32_t Samples = 0u;
	for (float WorldZ = RootMinZ + 3.0f; WorldZ < RootMaxZ - 3.0f; WorldZ += 41.0f)
	{
		for (float WorldX = RootMinX + 3.0f; WorldX < RootMaxX - 3.0f; WorldX += 41.0f)
		{
			++Samples;
			const std::uint32_t Owners = W2C5CoverageCount(
				std::span<const FWaterQuadTreeNode>(Nodes.data(), Count), WorldX, WorldZ);
			if (Owners == 0u)
			{
				++Misses;
			}
			else if (Owners > 1u)
			{
				++Overlaps;
			}
		}
	}
	Expect(Samples > 1000u, "W2C.5: the coverage sweep sampled a real part of the root");
	Expect(Misses == 0u, "W2C.5: HARD: the cut has NO hole (every world point is covered)");
	Expect(Overlaps == 0u, "W2C.5: HARD: the cut has NO overlap (no patch is drawn twice)");

	// ── C1. A tiny capacity still produces a COMPLETE (coarser) partition, never a hole ─────────
	FWaterQuadTreeConfig Small = Config;
	Small.MaxNodes = 24u;
	const FWaterQuadTreeConfig SmallNorm = Maho::NormalizeWaterQuadTreeConfig(Small);
	std::vector<FWaterQuadTreeNode> SmallNodes(SmallNorm.MaxNodes);
	const std::uint32_t SmallCount = Water.BuildWaterQuadTree(Eye, std::span<const FVec4>(), SmallNorm,
		std::span<FWaterQuadTreeNode>(SmallNodes.data(), SmallNodes.size()), nullptr);
	Expect(SmallCount > 0u && SmallCount <= SmallNorm.MaxNodes,
		"W2C.5: a 24-node capacity is honoured exactly");
	std::uint32_t SmallMisses = 0u;
	std::uint32_t SmallOverlaps = 0u;
	for (float WorldZ = RootMinZ + 3.0f; WorldZ < RootMaxZ - 3.0f; WorldZ += 53.0f)
	{
		for (float WorldX = RootMinX + 3.0f; WorldX < RootMaxX - 3.0f; WorldX += 53.0f)
		{
			const std::uint32_t Owners = W2C5CoverageCount(
				std::span<const FWaterQuadTreeNode>(SmallNodes.data(), SmallCount), WorldX, WorldZ);
			if (Owners == 0u)
			{
				++SmallMisses;
			}
			else if (Owners > 1u)
			{
				++SmallOverlaps;
			}
		}
	}
	Expect(SmallMisses == 0u && SmallOverlaps == 0u,
		"W2C.5: HARD: a starved capacity emits COARSER patches, never a hole (the anti-hole guard)");

	// ── C2. The frustum cut only ever REMOVES nodes, and it removes exactly the invisible ones ────
	FW2C5Camera Camera;
	Camera.Build(FVec3{ 0.0f, 60.0f, -120.0f }, FVec3{ 0.0f, 0.0f, 400.0f });

	std::array<FVec4, 6> OwnPlanes{};
	W2C5ExtractPlanes(Camera.ViewProj, std::span<FVec4>(OwnPlanes.data(), OwnPlanes.size()));
	std::array<FVec4, 6> PluginPlanes{};
	Maho::WaterExtractFrustumPlanes(Camera.ViewProj,
		std::span<FVec4>(PluginPlanes.data(), PluginPlanes.size()));
	float WorstPlaneDelta = 0.0f;
	for (std::uint32_t Index = 0; Index < 6u; ++Index)
	{
		WorstPlaneDelta = (std::max)(WorstPlaneDelta,
			std::fabs(OwnPlanes[Index].X - PluginPlanes[Index].X));
		WorstPlaneDelta = (std::max)(WorstPlaneDelta,
			std::fabs(OwnPlanes[Index].Y - PluginPlanes[Index].Y));
		WorstPlaneDelta = (std::max)(WorstPlaneDelta,
			std::fabs(OwnPlanes[Index].Z - PluginPlanes[Index].Z));
		WorstPlaneDelta = (std::max)(WorstPlaneDelta,
			std::fabs(OwnPlanes[Index].W - PluginPlanes[Index].W));
	}
	Expect(WorstPlaneDelta < 1.0e-5f,
		"W2C.5: WaterExtractFrustumPlanes agrees with the re-derived extraction to 1e-5");

	// The REAL oracle for the extraction is clip space: the two containment tests must agree everywhere.
	std::uint32_t Disagreements = 0u;
	FW2C5Rng Rng;
	for (std::uint32_t Sample = 0; Sample < 400u; ++Sample)
	{
		const FVec3 Point{ (Rng.Next01() - 0.5f) * 4000.0f, Rng.Next01() * 400.0f,
			(Rng.Next01() - 0.1f) * 4000.0f };
		const bool bByClip = W2C5InsideByClip(Camera.ViewProj, Point);
		const bool bByPlanes = W2C5InsideByPlanes(
			std::span<const FVec4>(PluginPlanes.data(), PluginPlanes.size()), Point);
		if (bByClip != bByPlanes)
		{
			++Disagreements;
		}
	}
	Expect(Disagreements <= 4u,
		"W2C.5: HARD: the plane test and the clip-space test classify 400 random points identically "
		"(a handful of boundary points may differ)");

	std::vector<FWaterQuadTreeNode> Culled(Config.MaxNodes);
	FWaterQuadTreeBuildStats CulledStats{};
	const std::uint32_t CulledCount = Water.BuildWaterQuadTree(Camera.Eye,
		std::span<const FVec4>(PluginPlanes.data(), PluginPlanes.size()), Config,
		std::span<FWaterQuadTreeNode>(Culled.data(), Culled.size()), &CulledStats);
	Expect(CulledCount > 0u && CulledCount < Count,
		"W2C.5: HARD: the frustum cut removes nodes (a forward-looking camera sees less than a full root)");
	Expect(CulledStats.FrustumCulledNodes > 0u,
		"W2C.5: the frustum-cull counter observed the rejections");

	std::uint32_t VisibleViolations = 0u;
	for (std::uint32_t Index = 0; Index < CulledCount; ++Index)
	{
		const FWaterQuadTreeNode& Node = Culled[Index];
		// The AABB the cut tests: the configured water level +- the amplitude, padded, plus the skirt.
		const float Bottom = Config.CullSurfaceY - Config.CullAmplitude - Config.SkirtHeight
			- Config.CullBoundsPadding;
		const float Top = Config.CullSurfaceY + Config.CullAmplitude + Config.CullBoundsPadding;
		bool bAnyInside = false;
		for (std::uint32_t Corner = 0; Corner < 8u && !bAnyInside; ++Corner)
		{
			const float X = ((Corner & 1u) != 0u) ? Node.Rect.Z : Node.Rect.X;
			const float Y = ((Corner & 2u) != 0u) ? Top : Bottom;
			const float Z = ((Corner & 4u) != 0u) ? Node.Rect.W : Node.Rect.Y;
			bAnyInside = W2C5InsideByPlanes(
				std::span<const FVec4>(PluginPlanes.data(), PluginPlanes.size()), FVec3{ X, Y, Z });
		}
		if (!bAnyInside)
		{
			++VisibleViolations;
		}
	}
	Expect(VisibleViolations == 0u,
		"W2C.5: HARD: every emitted node has at least one AABB corner inside the frustum");

	// ── C3. The distance cut ─────────────────────────────────────────────────────────────────────
	FWaterQuadTreeConfig NearOnly = Config;
	NearOnly.MaxViewDistance = 320.0f;
	const FWaterQuadTreeConfig NearNorm = Maho::NormalizeWaterQuadTreeConfig(NearOnly);
	std::vector<FWaterQuadTreeNode> NearNodes(NearNorm.MaxNodes);
	FWaterQuadTreeBuildStats NearStats{};
	const std::uint32_t NearCount = Water.BuildWaterQuadTree(Eye, std::span<const FVec4>(), NearNorm,
		std::span<FWaterQuadTreeNode>(NearNodes.data(), NearNodes.size()), &NearStats);
	Expect(NearCount > 0u && NearStats.DistanceCulledNodes > 0u,
		"W2C.5: the view-distance cut rejects the far field and counts it");
	float FarthestDistance = 0.0f;
	for (std::uint32_t Index = 0; Index < NearCount; ++Index)
	{
		FarthestDistance = (std::max)(FarthestDistance,
			Maho::WaterRectDistanceXZ(Eye, NearNodes[Index].Rect.X, NearNodes[Index].Rect.Y,
				NearNodes[Index].Rect.Z, NearNodes[Index].Rect.W));
	}
	Expect(FarthestDistance <= NearNorm.MaxViewDistance + 1.0e-3f,
		"W2C.5: HARD: no emitted patch is farther than MaxViewDistance");

	// ── C4. A camera that looks at the SKY sees no water at all ─────────────────────────────────
	FW2C5Camera SkyCamera;
	SkyCamera.Build(FVec3{ 0.0f, 40.0f, 0.0f }, FVec3{ 0.0f, 4000.0f, 0.0f });
	std::array<FVec4, 6> SkyPlanes{};
	Maho::WaterExtractFrustumPlanes(SkyCamera.ViewProj,
		std::span<FVec4>(SkyPlanes.data(), SkyPlanes.size()));
	std::vector<FWaterQuadTreeNode> SkyNodes(Config.MaxNodes);
	FWaterQuadTreeBuildStats SkyStats{};
	const std::uint32_t SkyCount = Water.BuildWaterQuadTree(SkyCamera.Eye,
		std::span<const FVec4>(SkyPlanes.data(), SkyPlanes.size()), Config,
		std::span<FWaterQuadTreeNode>(SkyNodes.data(), SkyNodes.size()), &SkyStats);
	Expect(SkyCount == 0u && SkyStats.FrustumCulledNodes > 0u,
		"W2C.5: HARD: a camera looking at the sky emits ZERO water patches (the frustum cut works)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// D. The cutter: the CRACK-FREE proof (nested lattices + morph + skirt)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The UNDISPLACED lattice position of one node vertex -- the documented morph expression.
///
/// `EvaluateWaterQuadTreeVertex` returns the DISPLACED world position (the Gerstner horizontal displacement
/// included), so a crack analysis that needs "the same lattice point seen from two nodes" has to reconstruct
/// the base XZ from the published expression instead of inverting the displacement. Doing it here (rather
/// than asking the plugin) is what keeps the crack oracle independent.
[[nodiscard]] inline FVec2 W2C5NodeBaseXZ(const FWaterQuadTreeNode& Node, float LocalX, float LocalZ,
	FVec3 CameraPos) noexcept
{
	const float Edge = Node.Morph.W;
	const float Grid = static_cast<float>((Node.PatchGrid == 0u) ? 1u : Node.PatchGrid);
	const float UnmorphedX = Node.Rect.X + LocalX * Edge;
	const float UnmorphedZ = Node.Rect.Y + LocalZ * Edge;
	const float DeltaX = UnmorphedX - CameraPos.X;
	const float DeltaZ = UnmorphedZ - CameraPos.Z;
	const float Distance = std::sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);

	const float Range = Node.Morph.Y - Node.Morph.X;
	const float RawFactor = (Range > 1.0e-4f) ? ((Distance - Node.Morph.X) / Range) : 0.0f;
	const float Factor = (RawFactor > 0.0f) ? ((RawFactor < 1.0f) ? RawFactor : 1.0f) : 0.0f;

	const float GridX = LocalX * Grid;
	const float GridZ = LocalZ * Grid;
	const float SnapX = std::floor(GridX * 0.5f + 0.5f) * 2.0f;
	const float SnapZ = std::floor(GridZ * 0.5f + 0.5f) * 2.0f;
	const float MorphedX = (GridX + (SnapX - GridX) * Factor) / Grid;
	const float MorphedZ = (GridZ + (SnapZ - GridZ) * Factor) / Grid;
	return FVec2{ Node.Rect.X + MorphedX * Edge, Node.Rect.Y + MorphedZ * Edge };
}

inline void TestW2C5QuadTreeCracks(IWaterService& Water)
{
	Water.SetQuadTreeConfig(W2C5MakeQuadTreeConfig());
	const FWaterQuadTreeConfig Config = Water.GetQuadTreeConfig();
	const FVec3 Eye{ 6.0f, 48.0f, -5.0f };
	const float TimeSeconds = 11.25f;

	std::vector<FWaterQuadTreeNode> Nodes(Config.MaxNodes);
	const std::uint32_t Count = Water.BuildWaterQuadTree(Eye, std::span<const FVec4>(), Config,
		std::span<FWaterQuadTreeNode>(Nodes.data(), Nodes.size()), nullptr);
	Expect(Count > 0u, "W2C.5: the crack fixture built a non-empty cut");

	// Find ADJACENT pairs of different levels: a level-(L+1) node whose max-Z border lies on a level-L
	// node's min-Z border and whose X range overlaps it.
	struct FPair
	{
		std::uint32_t Fine = 0u;
		std::uint32_t Coarse = 0u;
	};
	std::vector<FPair> Pairs;
	for (std::uint32_t Fine = 0; Fine < Count && Pairs.size() < 24u; ++Fine)
	{
		if (Nodes[Fine].LodLevel == 0u)
		{
			continue;
		}
		for (std::uint32_t Coarse = 0; Coarse < Count; ++Coarse)
		{
			if (Nodes[Coarse].LodLevel + 1u != Nodes[Fine].LodLevel)
			{
				continue;
			}
			const bool bTouchZ = std::fabs(Nodes[Fine].Rect.W - Nodes[Coarse].Rect.Y) < 1.0e-3f
				&& Nodes[Fine].Rect.X < Nodes[Coarse].Rect.Z
				&& Nodes[Coarse].Rect.X < Nodes[Fine].Rect.Z;
			if (bTouchZ)
			{
				Pairs.push_back(FPair{ Fine, Coarse });
				break;
			}
		}
	}
	Expect(!Pairs.empty(),
		"W2C.5: the fixture really has adjacent patches of DIFFERENT levels (a crack could exist)");

	std::uint32_t LatticeViolations = 0u;
	float WorstHandoverHeight = 0.0f;
	float WorstHandoverXZ = 0.0f;
	float WorstTeeHeight = 0.0f;
	std::uint32_t Samples = 0u;

	for (const FPair& Pair : Pairs)
	{
		const FWaterQuadTreeNode& Fine = Nodes[Pair.Fine];
		const FWaterQuadTreeNode& Coarse = Nodes[Pair.Coarse];
		const float CoarseEdge = Coarse.Morph.W;
		const float CoarseGrid = static_cast<float>(Coarse.PatchGrid);

		// ── D1. At the HAND-OVER distance the fine node's border is the COARSE node's lattice ───────
		//
		// The hand-over distance is `MorphEnd(Fine) == SplitRadius(Coarse.Level) == MorphStart(Coarse)`,
		// where the fine node has morphed all the way ONTO the coarse lattice and the coarse node is
		// still at its own natural lattice (t == 0). Forcing those two factors is therefore exactly what
		// the two nodes compute at that distance, and it is what the equality below grades.
		FWaterQuadTreeNode HandoverFine = Fine;
		HandoverFine.Morph.X = 0.0f; // a range of [0, 1] -> the factor is 1 everywhere
		HandoverFine.Morph.Y = 1.0f;
		FWaterQuadTreeNode NaturalCoarse = Coarse;
		NaturalCoarse.Morph.X = 1.0e6f; // the factor is 0 everywhere (the distance is below the band)
		NaturalCoarse.Morph.Y = 2.0e6f;
		// D2's worst case is both nodes on their OWN natural lattices (t == 0): that is the configuration in
		// which the fine border vertices bulge furthest off the coarse chord.
		FWaterQuadTreeNode NaturalFine = Fine;
		NaturalFine.Morph.X = 1.0e6f;
		NaturalFine.Morph.Y = 2.0e6f;

		for (std::uint32_t Step = 0; Step <= 16u; ++Step)
		{
			const float LocalX = static_cast<float>(Step) / 16.0f;
			++Samples;
			FVec3 FineWorld{};
			if (!Water.EvaluateWaterQuadTreeVertex(HandoverFine, LocalX, 1.0f, TimeSeconds, Eye, FineWorld))
			{
				++LatticeViolations;
				continue;
			}
			// The vertex's UNDISPLACED position (the returned one includes the Gerstner displacement), which
			// is the coordinate the coarse node's own local parameter is measured in.
			const FVec2 BaseXZ = W2C5NodeBaseXZ(HandoverFine, LocalX, 1.0f, Eye);
			const float LocalU = (BaseXZ.X - Coarse.Rect.X) / CoarseEdge;
			const float LocalV = (BaseXZ.Y - Coarse.Rect.Y) / CoarseEdge;
			FVec3 CoarseWorld{};
			if (!Water.EvaluateWaterQuadTreeVertex(NaturalCoarse, LocalU, LocalV, TimeSeconds, Eye,
					CoarseWorld))
			{
				++LatticeViolations;
				continue;
			}
			const float LatticeU = LocalU * CoarseGrid;
			const float LatticeV = LocalV * CoarseGrid;
			if (std::fabs(LatticeU - std::floor(LatticeU + 0.5f)) > 1.0e-3f
				|| std::fabs(LatticeV - std::floor(LatticeV + 0.5f)) > 1.0e-3f)
			{
				++LatticeViolations;
			}
			WorstHandoverHeight = (std::max)(WorstHandoverHeight,
				std::fabs(FineWorld.Y - CoarseWorld.Y));
			WorstHandoverXZ = (std::max)(WorstHandoverXZ,
				std::fabs(FineWorld.X - CoarseWorld.X) + std::fabs(FineWorld.Z - CoarseWorld.Z));
		}

		// ── D2. At the node's ACTUAL distance the T-junction stays inside the skirt ─────────────────
		//
		// The crack a skirt covers is the vertical distance between a FINE border vertex and the COARSE
		// triangle's chord between the two coarse vertices it spans. Both nodes are evaluated with their
		// REAL morph parameters here, which is exactly what the GPU will draw this frame.
		for (std::uint32_t Step = 0; Step <= 16u; ++Step)
		{
			const float LocalX = static_cast<float>(Step) / 16.0f;
			FVec3 FineWorld{};
			if (!Water.EvaluateWaterQuadTreeVertex(NaturalFine, LocalX, 1.0f, TimeSeconds, Eye, FineWorld))
			{
				continue;
			}
			const FVec2 BaseXZ = W2C5NodeBaseXZ(NaturalFine, LocalX, 1.0f, Eye);
			const float Parameter = (BaseXZ.X - Coarse.Rect.X) / CoarseEdge;
			if (!(Parameter >= 0.0f) || !(Parameter <= 1.0f))
			{
				continue;
			}
			const float Segment = Parameter * CoarseGrid;
			const float SegmentIndex = std::floor(Segment);
			const float SegmentFraction = Segment - SegmentIndex;
			const float LocalA = SegmentIndex / CoarseGrid;
			const float LocalB = (SegmentIndex + 1.0f) / CoarseGrid;
			FVec3 CoarseA{};
			FVec3 CoarseB{};
			if (!Water.EvaluateWaterQuadTreeVertex(NaturalCoarse, LocalA, 1.0f, TimeSeconds, Eye, CoarseA)
				|| !Water.EvaluateWaterQuadTreeVertex(NaturalCoarse, LocalB, 1.0f, TimeSeconds, Eye,
					CoarseB))
			{
				continue;
			}
			const float Chord = CoarseA.Y + (CoarseB.Y - CoarseA.Y) * SegmentFraction;
			WorstTeeHeight = (std::max)(WorstTeeHeight, std::fabs(FineWorld.Y - Chord));
		}
	}
	Expect(LatticeViolations == 0u,
		"W2C.5: HARD: every hand-over border vertex sits on the coarse lattice (nested lattices)");
	Expect(WorstHandoverHeight < 1.0e-3f && WorstHandoverXZ < 1.0e-3f,
		"W2C.5: HARD: at the hand-over distance the two levels evaluate the SAME world position and "
		"therefore the SAME surface height (the Gerstner phase is a pure function of the world XZ)");
	Expect(WorstTeeHeight <= Config.SkirtHeight,
		"W2C.5: HARD: the measured T-junction is INSIDE the skirt, so no crack can open");

	std::printf("[W2C.5] crack fixture: %zu adjacent level pairs, %u border samples, hand-over delta "
				"%.8f m, worst T-junction %.4f m, skirt %.2f m\n",
		Pairs.size(), static_cast<unsigned>(Samples), static_cast<double>(WorstHandoverHeight),
		static_cast<double>(WorstTeeHeight), static_cast<double>(Config.SkirtHeight));

	// ── D3. The morph is continuous and monotone in the distance ──────────────────────────────────
	float PreviousFactor = -1.0f;
	std::uint32_t MorphViolations = 0u;
	for (std::uint32_t Step = 0; Step <= 64u; ++Step)
	{
		const float Start = Maho::WaterQuadTreeLevelMorphStart(Config, 5u);
		const float End = Maho::WaterQuadTreeLevelMorphEnd(Config, 5u);
		const float Distance = Start + (End - Start) * (static_cast<float>(Step) / 64.0f);
		const float Factor = Maho::WaterQuadTreeMorphFactor(Distance, Start, End);
		if (Factor < PreviousFactor - 1.0e-6f || Factor < -1.0e-6f || Factor > 1.0f + 1.0e-6f)
		{
			++MorphViolations;
		}
		PreviousFactor = Factor;
	}
	Expect(MorphViolations == 0u,
		"W2C.5: the morph factor is monotone and inside [0, 1] across the whole hand-over band");
	Expect(Maho::WaterQuadTreeMorphFactor(0.0f, 10.0f, 20.0f) == 0.0f
			&& Maho::WaterQuadTreeMorphFactor(20.0f, 10.0f, 20.0f) == 1.0f
			&& Maho::WaterQuadTreeMorphFactor(1000.0f, 10.0f, 20.0f) == 1.0f,
		"W2C.5: the morph clamps to exactly 0 / 1 at the band's two ends");
	// At t == 1 the snap lands on the EVEN grid rows, which is where the parent's vertices are.
	Expect(W2C5Near(Maho::WaterQuadTreeMorphCoordinate(1.0f, 1.0f), 2.0f, 1.0e-6)
			&& W2C5Near(Maho::WaterQuadTreeMorphCoordinate(3.0f, 1.0f), 4.0f, 1.0e-6)
			&& W2C5Near(Maho::WaterQuadTreeMorphCoordinate(1.0f, 0.0f), 1.0f, 1.0e-6),
		"W2C.5: HARD: the morph snap maps every vertex onto the parent's lattice at t == 1");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// E. The water-info bake (the surface / depth / flow channels)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2C5WaterInfoBake(IWaterService& Water)
{
	const std::uint32_t Resolution = 48u;
	FWaterInfoDesc Desc;
	Desc.WorldOriginXZ        = FVec2{ 0.0f, 0.0f };
	Desc.WorldSize            = 1024.0f;
	Desc.Resolution           = Resolution;
	Desc.MaxDepth             = 40.0f;
	Desc.AnalyticSeabedDepth  = 9.0f;
	Desc.FlowMagnitude        = 1.75f;
	Expect(Water.ConfigureWaterInfo(Desc),
		"W2C.5: HARD: ConfigureWaterInfo allocated the CPU mirror (and, on a device, the image)");
	Expect(Water.GetWaterInfoDesc().Resolution == Resolution,
		"W2C.5: the service reports the normalised water-info description back");

	const float WaterLevel = Water.GetConfig().WaterLevelY;
	const std::span<const FGerstnerWave> Waves = Water.GetWaves();

	// ── E1. A full bake against an INDEPENDENT Gerstner oracle ───────────────────────────────────
	FWaterInfoBakeDesc Source;
	Source.TimeSeconds  = 3.75f;
	Source.bIncludeWaves = true;
	Expect(Water.BakeWaterInfoCpu(Source, FWaterInfoRect{}),
		"W2C.5: HARD: a full water-info bake succeeded");

	std::vector<FWaterInfoSample> Mirror(static_cast<std::size_t>(Resolution) * Resolution);
	Expect(Water.CopyWaterInfoTexels(std::span<FWaterInfoSample>(Mirror.data(), Mirror.size()))
			== Resolution * Resolution,
		"W2C.5: the CPU mirror is readable through CopyWaterInfoTexels");

	const float TexelSize = Desc.WorldSize / static_cast<float>(Resolution);
	float WorstSurface = 0.0f;
	float WorstDepth = 0.0f;
	std::uint32_t WetTexels = 0u;
	for (std::uint32_t Z = 0; Z < Resolution; ++Z)
	{
		for (std::uint32_t X = 0; X < Resolution; ++X)
		{
			const float WorldX = Desc.WorldOriginXZ.X + static_cast<float>(X) * TexelSize;
			const float WorldZ = Desc.WorldOriginXZ.Y + static_cast<float>(Z) * TexelSize;
			const FWaterInfoSample& Sample = Mirror[static_cast<std::size_t>(Z) * Resolution + X];

			const float ExpectedHeight =
				W2C5GerstnerHeight(Waves, WorldX, WorldZ, Source.TimeSeconds, WaterLevel);
			WorstSurface = (std::max)(WorstSurface, std::fabs(Sample.SurfaceHeight - ExpectedHeight));

			// The analytic bowl: the depth must be `clamp(level - terrain, 0, MaxDepth)` and never negative.
			const float Bowl = 0.55f + 0.45f * std::sin(WorldX * 0.0047f + 1.7f)
				* std::cos(WorldZ * 0.0053f - 0.4f);
			const float ClampedBowl = (Bowl > 0.10f) ? ((Bowl < 1.0f) ? Bowl : 1.0f) : 0.10f;
			const float Terrain = WaterLevel - Desc.AnalyticSeabedDepth * ClampedBowl;
			const float ExpectedDepth = (WaterLevel - Terrain > 0.0f)
				? ((WaterLevel - Terrain < Desc.MaxDepth) ? (WaterLevel - Terrain) : Desc.MaxDepth)
				: 0.0f;
			WorstDepth = (std::max)(WorstDepth, std::fabs(Sample.TerrainDepth - ExpectedDepth));
			if (Sample.TerrainDepth > 0.0f)
			{
				++WetTexels;
			}
			// The analytic flow is bounded by the configured magnitude.
			Expect(std::fabs(Sample.FlowX) <= Desc.FlowMagnitude + 1.0e-4f
					&& std::fabs(Sample.FlowZ) <= Desc.FlowMagnitude + 1.0e-4f,
				"W2C.5: the analytic flow never exceeds FlowMagnitude");
		}
	}
	Expect(WorstSurface < 1.0e-3f,
		"W2C.5: HARD: the surface channel is the INDEPENDENT Gerstner height of its own world position "
		"(a wave-sampled height, not the flat level)");
	Expect(WorstDepth < 1.0e-3f,
		"W2C.5: HARD: the depth channel is clamp(level - terrain, 0, MaxDepth) of the analytic bowl");
	Expect(WetTexels > Resolution * Resolution / 2u,
		"W2C.5: the analytic bowl leaves most of the region under water (a real shoreline exists)");

	// The dirty rectangle after a full bake is the whole image.
	Expect(!Water.GetWaterInfoDirtyRect().IsEmpty(),
		"W2C.5: a bake marks the image dirty so an upload knows what to push");

	// ── E2. A real height field + a real flow field, baked into ONE sub-rectangle ─────────────────
	const std::uint32_t TerrainResolution = 33u;
	std::vector<float> Terrain(static_cast<std::size_t>(TerrainResolution) * TerrainResolution, 0.0f);
	for (std::uint32_t Z = 0; Z < TerrainResolution; ++Z)
	{
		for (std::uint32_t X = 0; X < TerrainResolution; ++X)
		{
			// A tilted bank: height rises 1:8 towards +X, so the shoreline is a straight line.
			Terrain[static_cast<std::size_t>(Z) * TerrainResolution + X] =
				-12.0f + static_cast<float>(X) * 0.75f;
		}
	}
	std::vector<FVec2> FlowField(static_cast<std::size_t>(Resolution) * Resolution);
	for (std::size_t Index = 0; Index < FlowField.size(); ++Index)
	{
		FlowField[Index] = FVec2{ static_cast<float>(Index % 7u) * 0.125f,
			-static_cast<float>(Index % 5u) * 0.25f };
	}

	const FWaterInfoRect Region{ 12u, 8u, 20u, 16u };
	FWaterInfoBakeDesc FieldSource;
	FieldSource.TerrainHeights    = std::span<const float>(Terrain.data(), Terrain.size());
	FieldSource.TerrainResolution = TerrainResolution;
	FieldSource.TerrainWorldSize  = Desc.WorldSize;
	FieldSource.TerrainOriginXZ   = FVec2{ 0.0f, 0.0f };
	FieldSource.FlowField         = std::span<const FVec2>(FlowField.data(), FlowField.size());
	FieldSource.TimeSeconds       = 0.0f;
	FieldSource.bIncludeWaves     = false;

	std::vector<FWaterInfoSample> Before = Mirror;
	Expect(Water.BakeWaterInfoCpu(FieldSource, Region),
		"W2C.5: a PARTIAL bake with a real height field succeeded");

	Mirror.assign(static_cast<std::size_t>(Resolution) * Resolution, FWaterInfoSample{});
	(void)Water.CopyWaterInfoTexels(std::span<FWaterInfoSample>(Mirror.data(), Mirror.size()));

	float WorstFieldDepth = 0.0f;
	std::uint32_t OutsideTouched = 0u;
	for (std::uint32_t Z = 0; Z < Resolution; ++Z)
	{
		for (std::uint32_t X = 0; X < Resolution; ++X)
		{
			const std::size_t Index = static_cast<std::size_t>(Z) * Resolution + X;
			const bool bInside = X >= Region.OffsetX && X < Region.OffsetX + Region.Width
				&& Z >= Region.OffsetZ && Z < Region.OffsetZ + Region.Height;
			if (!bInside)
			{
				if (std::memcmp(&Mirror[Index], &Before[Index], sizeof(FWaterInfoSample)) != 0)
				{
					++OutsideTouched;
				}
				continue;
			}
			// Inside: the surface channel is the FLAT level (bIncludeWaves == false) and the depth is the
			// bilinear of the real height field. That field is LINEAR in X, and a bilinear fetch of a linear
			// function is exact -- so the test can state the expected height in closed form.
			Expect(W2C5Near(Mirror[Index].SurfaceHeight, WaterLevel, 1.0e-4),
				"W2C.5: bIncludeWaves == false bakes the flat mean level");
			const float WorldX = Desc.WorldOriginXZ.X + static_cast<float>(X) * TexelSize;
			// The world -> terrain-texel mapping the baker documents (texel CENTRES, clamp-to-edge).
			const float TerrainTexel =
				((WorldX - FieldSource.TerrainOriginXZ.X) / Desc.WorldSize + 0.5f)
					* static_cast<float>(TerrainResolution) - 0.5f;
			const float Height = -12.0f + 0.75f * TerrainTexel;
			const float Expected = (WaterLevel - Height > 0.0f) ? (WaterLevel - Height) : 0.0f;
			WorstFieldDepth = (std::max)(WorstFieldDepth, std::fabs(Mirror[Index].TerrainDepth - Expected));
			Expect(Mirror[Index].FlowX == FlowField[Index].X && Mirror[Index].FlowZ == FlowField[Index].Y,
				"W2C.5: HARD: a supplied flow field round-trips bit for bit");
		}
	}
	Expect(OutsideTouched == 0u,
		"W2C.5: HARD: a partial bake touches ONLY its rectangle");
	Expect(WorstFieldDepth < 0.25f,
		"W2C.5: HARD: the depth channel follows the REAL height field (within the bilinear texel step)");
	const FWaterInfoRect DirtyRect = Water.GetWaterInfoDirtyRect();
	Expect(DirtyRect.OffsetX <= Region.OffsetX && DirtyRect.OffsetZ <= Region.OffsetZ
			&& DirtyRect.OffsetX + DirtyRect.Width >= Region.OffsetX + Region.Width
			&& DirtyRect.OffsetZ + DirtyRect.Height >= Region.OffsetZ + Region.Height,
		"W2C.5: the dirty rectangle covers the baked region (it is a union of everything since the last "
		"upload)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// F. The water-info CPU round trip (the bilinear fetch every consumer uses)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2C5WaterInfoSampling(IWaterService& Water)
{
	const FWaterInfoDesc Desc = Water.GetWaterInfoDesc();
	const std::uint32_t Resolution = Desc.Resolution;
	Expect(Resolution >= 2u, "W2C.5: the sampling fixture has a live mirror");

	std::vector<FWaterInfoSample> Mirror(static_cast<std::size_t>(Resolution) * Resolution);
	(void)Water.CopyWaterInfoTexels(std::span<FWaterInfoSample>(Mirror.data(), Mirror.size()));

	// ── F1. EXACT at every texel centre ──────────────────────────────────────────────────────────
	const float TexelSize = Desc.WorldSize / static_cast<float>(Resolution);
	float WorstCentre = 0.0f;
	for (std::uint32_t Z = 0; Z < Resolution; Z += 7u)
	{
		for (std::uint32_t X = 0; X < Resolution; X += 5u)
		{
			const float WorldX = Desc.WorldOriginXZ.X + static_cast<float>(X) * TexelSize;
			const float WorldZ = Desc.WorldOriginXZ.Y + static_cast<float>(Z) * TexelSize;
			const FWaterInfoSample Sample = Water.SampleWaterInfoCpu(WorldX, WorldZ);
			const FWaterInfoSample& Expected = Mirror[static_cast<std::size_t>(Z) * Resolution + X];
			WorstCentre = (std::max)(WorstCentre, std::fabs(Sample.SurfaceHeight - Expected.SurfaceHeight));
			WorstCentre = (std::max)(WorstCentre, std::fabs(Sample.TerrainDepth - Expected.TerrainDepth));
			WorstCentre = (std::max)(WorstCentre, std::fabs(Sample.FlowX - Expected.FlowX));
			WorstCentre = (std::max)(WorstCentre, std::fabs(Sample.FlowZ - Expected.FlowZ));
		}
	}
	Expect(WorstCentre < 1.0e-5f,
		"W2C.5: HARD: SampleWaterInfoCpu returns the EXACT texel at a texel centre");

	// ── F2. The bilinear fetch, against the test's own re-derivation ─────────────────────────────
	FW2C5Rng Rng;
	float WorstBilinear = 0.0f;
	for (std::uint32_t Sample = 0; Sample < 200u; ++Sample)
	{
		const float WorldX = Desc.WorldOriginXZ.X + (Rng.Next01() - 0.2f) * Desc.WorldSize;
		const float WorldZ = Desc.WorldOriginXZ.Y + (Rng.Next01() - 0.2f) * Desc.WorldSize;
		const FWaterInfoSample Actual = Water.SampleWaterInfoCpu(WorldX, WorldZ);
		const FWaterInfoSample Expected = W2C5BilinearInfo(Desc,
			std::span<const FWaterInfoSample>(Mirror.data(), Mirror.size()), WorldX, WorldZ);
		WorstBilinear = (std::max)(WorstBilinear, std::fabs(Actual.SurfaceHeight - Expected.SurfaceHeight));
		WorstBilinear = (std::max)(WorstBilinear, std::fabs(Actual.TerrainDepth - Expected.TerrainDepth));
		WorstBilinear = (std::max)(WorstBilinear, std::fabs(Actual.FlowX - Expected.FlowX));
		WorstBilinear = (std::max)(WorstBilinear, std::fabs(Actual.FlowZ - Expected.FlowZ));
	}
	Expect(WorstBilinear < 1.0e-5f,
		"W2C.5: HARD: SampleWaterInfoCpu is the bilinear fetch of the mirror (the shader's WaterInfoFetch)");

	// ── F3. Clamp-to-edge outside the region ─────────────────────────────────────────────────────
	const FWaterInfoSample Corner = Water.SampleWaterInfoCpu(
		Desc.WorldOriginXZ.X - 10.0f * Desc.WorldSize, Desc.WorldOriginXZ.Y - 10.0f * Desc.WorldSize);
	const FWaterInfoSample& FirstTexel = Mirror[0];
	Expect(W2C5Near(Corner.SurfaceHeight, FirstTexel.SurfaceHeight, 1.0e-5)
			&& W2C5Near(Corner.TerrainDepth, FirstTexel.TerrainDepth, 1.0e-5),
		"W2C.5: a query far outside the region clamps to the corner texel (never a wrap or a read past "
		"the end)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// G. The underwater optics (the wave-sampled submersion state)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2C5Underwater(IWaterService& Water)
{
	const float WaterLevel = Water.GetConfig().WaterLevelY;
	const float TimeSeconds = 5.5f;
	Water.SetUnderwaterConfig(FWaterUnderwaterConfig{});
	const FWaterUnderwaterConfig Config = Water.GetUnderwaterConfig();

	// ── G1. Above the water: the exact IDENTITY ─────────────────────────────────────────────────
	const FVec3 Above{ 3.0f, WaterLevel + 6.0f, -2.0f };
	const FWaterUnderwaterState AboveState = Water.EvaluateUnderwaterState(Above, TimeSeconds);
	Expect(!AboveState.bUnderwater && AboveState.SubmersionDepth < 0.0f,
		"W2C.5: HARD: a camera 6 m above the surface is NOT underwater and reports a NEGATIVE depth");
	Expect(AboveState.Transmittance.X == 1.0f && AboveState.Transmittance.Y == 1.0f
			&& AboveState.Transmittance.Z == 1.0f,
		"W2C.5: HARD: above water the transmittance is EXACTLY 1 (the pre-W2C.5 pipeline)");
	Expect(AboveState.FogDensity == 0.0f && AboveState.CausticAttenuation == 1.0f
			&& AboveState.SunTransmittance == 1.0f,
		"W2C.5: HARD: above water the fog / caustic / sun parameters are the exact identity");
	Expect(AboveState.WaterlineBand == 0.0f && AboveState.RefractionStrength == 0.0f,
		"W2C.5: 6 m above the surface is far outside the waterline band");

	// ── G2. The surface height really is the WAVE surface, not the level ────────────────────────
	FWaterSurfaceSample Surface{};
	Expect(Water.EvaluateGerstnerCpu(Above.X, Above.Z, TimeSeconds, Surface),
		"W2C.5: the Gerstner reference answered the fixture's query");
	Expect(W2C5Near(AboveState.SurfaceHeight, Surface.Position.Y, 1.0e-4),
		"W2C.5: HARD: EvaluateUnderwaterState samples the SAME displaced surface the mesh / buoyancy probe "
		"read (a passing crest is what flips the state, not a constant level)");
	Expect(W2C5Near(AboveState.SubmersionDepth, AboveState.SurfaceHeight - Above.Y, 1.0e-4),
		"W2C.5: SubmersionDepth is exactly SurfaceHeight - CameraY (signed)");

	// ── G3. Monotone optics with depth ──────────────────────────────────────────────────────────
	float PreviousFog = -1.0f;
	float PreviousCaustic = 2.0f;
	float PreviousSun = 2.0f;
	float PreviousRed = 2.0f;
	std::uint32_t MonotoneViolations = 0u;
	std::uint32_t ChannelOrderViolations = 0u;
	for (std::uint32_t Step = 0; Step <= 40u; ++Step)
	{
		const float Y = AboveState.SurfaceHeight - static_cast<float>(Step) * 0.5f;
		const FWaterUnderwaterState State = Water.EvaluateUnderwaterState(
			FVec3{ Above.X, Y, Above.Z }, TimeSeconds);
		if (State.FogDensity < PreviousFog - 1.0e-7f
			|| State.CausticAttenuation > PreviousCaustic + 1.0e-7f
			|| State.SunTransmittance > PreviousSun + 1.0e-7f
			|| State.Transmittance.X > PreviousRed + 1.0e-7f)
		{
			++MonotoneViolations;
		}
		// Beer-Lambert is per channel: red dies before green before blue.
		if (!(State.Transmittance.X <= State.Transmittance.Y + 1.0e-7f)
			|| !(State.Transmittance.Y <= State.Transmittance.Z + 1.0e-7f))
		{
			++ChannelOrderViolations;
		}
		PreviousFog     = State.FogDensity;
		PreviousCaustic = State.CausticAttenuation;
		PreviousSun     = State.SunTransmittance;
		PreviousRed     = State.Transmittance.X;
	}
	Expect(MonotoneViolations == 0u,
		"W2C.5: HARD: fog UP / caustic DOWN / sun DOWN / transmittance DOWN are all monotone in the depth");
	Expect(ChannelOrderViolations == 0u,
		"W2C.5: HARD: the absorption is per channel (T.red <= T.green <= T.blue at every depth)");

	// The closed form of the deepest sample, checked with the test's own exponentials.
	const float DeepDepth = 12.0f;
	const FWaterUnderwaterState Deep = Water.EvaluateUnderwaterState(
		FVec3{ Above.X, AboveState.SurfaceHeight - DeepDepth, Above.Z }, TimeSeconds);
	const float ExpectedDepth = Deep.SurfaceHeight - (AboveState.SurfaceHeight - DeepDepth);
	Expect(W2C5Near(Deep.SubmersionDepth, ExpectedDepth, 1.0e-3),
		"W2C.5: the submersion depth of a 12 m dive is measured off the wave surface");
	Expect(W2C5Near(Deep.Transmittance.X,
			std::exp(-Water.GetConfig().AbsorptionRGB.X * (std::max)(Deep.SubmersionDepth, 0.0f)),
			2.0e-3), "W2C.5: the red transmittance is exp(-A.r * depth)");
	Expect(W2C5Near(Deep.FogDensity,
			1.0 - std::exp(-Config.FogExtinction * (std::max)(Deep.SubmersionDepth, 0.0f)), 2.0e-3),
		"W2C.5: the fog weight is 1 - exp(-Extinction * depth)");
	Expect(W2C5Near(Deep.CausticAttenuation,
			std::exp(-Config.CausticFalloff * (std::max)(Deep.SubmersionDepth, 0.0f)), 2.0e-3),
		"W2C.5: the caustic attenuation is exp(-Falloff * depth)");

	// ── G4. The waterline band peaks EXACTLY at the surface ─────────────────────────────────────
	const FWaterUnderwaterState AtSurface = Water.EvaluateUnderwaterState(
		FVec3{ Above.X, AboveState.SurfaceHeight, Above.Z }, TimeSeconds);
	Expect(W2C5Near(AtSurface.WaterlineBand, 1.0, 1.0e-4),
		"W2C.5: HARD: the waterline band is EXACTLY 1 at the surface");
	Expect(AtSurface.RefractionStrength > 0.0f
			&& W2C5Near(AtSurface.RefractionStrength, Config.RefractionStrength, 1.0e-5),
		"W2C.5: the refraction scale is the full configured one inside the band");
	const FWaterUnderwaterState BelowBand = Water.EvaluateUnderwaterState(
		FVec3{ Above.X, AboveState.SurfaceHeight - 4.0f * Config.WaterlineBandHeight, Above.Z },
		TimeSeconds);
	Expect(BelowBand.WaterlineBand == 0.0f && BelowBand.RefractionStrength == 0.0f,
		"W2C.5: four band-heights below the surface the band is fully faded out");

	// ── G5. A continuous 1 cm sweep through the surface flips the state EXACTLY once ────────────
	const FVec3 Probe{ Above.X, 0.0f, Above.Z };
	FWaterSurfaceSample ProbeSurface{};
	(void)Water.EvaluateGerstnerCpu(Probe.X, Probe.Z, TimeSeconds, ProbeSurface);
	const float SweepHeight = ProbeSurface.Position.Y;

	std::uint32_t Flips = 0u;
	std::uint32_t ContinuityViolations = 0u;
	bool bPrevious = false;
	float PreviousDepth = 0.0f;
	const float Step = 0.01f;
	for (std::uint32_t Index = 0; Index <= 120u; ++Index)
	{
		const float Y = SweepHeight + 0.6f - Step * static_cast<float>(Index);
		const FWaterUnderwaterState State = Water.EvaluateUnderwaterState(FVec3{ Probe.X, Y, Probe.Z },
			TimeSeconds);
		if (Index > 0u)
		{
			if (State.bUnderwater != bPrevious)
			{
				++Flips;
			}
			if (std::fabs(State.SubmersionDepth - PreviousDepth) > 4.0f * Step + 1.0e-3f)
			{
				++ContinuityViolations;
			}
		}
		bPrevious = State.bUnderwater;
		PreviousDepth = State.SubmersionDepth;
	}
	Expect(Flips == 1u,
		"W2C.5: HARD: a 1 cm sweep from 0.6 m above to 0.6 m below the crest flips bUnderwater EXACTLY once");
	Expect(ContinuityViolations == 0u,
		"W2C.5: HARD: SubmersionDepth is continuous across the waterline (no jump at the crossing)");

	// ── G6. The debounce threshold ──────────────────────────────────────────────────────────────
	FWaterUnderwaterConfig Threshold = FWaterUnderwaterConfig{};
	Threshold.UnderwaterThreshold = 0.25f;
	Water.SetUnderwaterConfig(Threshold);
	const FWaterUnderwaterState Shallow = Water.EvaluateUnderwaterState(
		FVec3{ Probe.X, SweepHeight - 0.10f, Probe.Z }, TimeSeconds);
	const FWaterUnderwaterState DeepEnough = Water.EvaluateUnderwaterState(
		FVec3{ Probe.X, SweepHeight - 0.40f, Probe.Z }, TimeSeconds);
	Expect(!Shallow.bUnderwater && DeepEnough.bUnderwater,
		"W2C.5: HARD: UnderwaterThreshold is a real dead band (0.10 m below is not yet 'underwater', "
		"0.40 m is)");
	Expect(Shallow.SubmersionDepth > 0.0f,
		"W2C.5: the depth stays SIGNED and positive while the debounce suppresses the latched state");
	Water.SetUnderwaterConfig(FWaterUnderwaterConfig{});

	// ── G7. The statistics really counted the work ──────────────────────────────────────────────
	const FWaterStats Stats = Water.GetStats();
	Expect(Stats.UnderwaterEvaluations >= 163u,
		"W2C.5: the underwater evaluation counter advanced once per query");
	Expect(Stats.WaterInfoBakes >= 2u && Stats.WaterInfoQueries >= 200u,
		"W2C.5: the water-info bake / query counters advanced");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// H..K. The real GPU closed loop
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The headless Vulkan harness: one device, one `IWaterService`, serial submissions.
struct FW2C5GpuHarness
{
	IRHI*          Rhi = nullptr;
	IWaterService* Water = nullptr;

	/// @brief The 96x96 RGBA8 colour target the water passes draw into (`TransferSrc` for the readback).
	FRHITextureHandle ColorTarget{};

	/// @brief The Reverse-Z depth target the water passes test against.
	FRHITextureHandle DepthTarget{};

	/// @brief The opaque scene snapshot the optics refract (`R8G8B8A8_UNorm`).
	FRHITextureHandle SceneColor{};

	/// @brief The opaque scene's stored Reverse-Z depth (`R32_SFloat`: an uploadable float texture).
	FRHITextureHandle SceneDepth{};

	/// @brief The LIVE layout of the two pass targets (`Undefined` until the first recorded pass).
	///
	/// The harness owns this exactly like a render graph does: a texture that was created but never used is
	/// in `UNDEFINED`, and a barrier that claims otherwise is the classic first-frame validation error.
	ERHITextureState ColorState = ERHITextureState::Undefined;
	ERHITextureState DepthState = ERHITextureState::Undefined;

	[[nodiscard]] bool Create(IRHI& InRhi, IWaterService& InWater, const FWaterConfig& Config);
	void Release();
	[[nodiscard]] bool Submit(const std::function<void(IRHICommandList&)>& Record);
	[[nodiscard]] bool UploadScene();
	[[nodiscard]] bool DrawWater(const FW2C5Camera& Camera, bool bQuadTree, std::uint32_t Width,
		std::uint32_t Height, FRHIClearColor Clear);
	[[nodiscard]] bool ReadColor(std::uint32_t Width, std::uint32_t Height,
		std::vector<std::uint8_t>& OutRgba8);
	[[nodiscard]] bool ReadTextureFloat(FRHITextureHandle Texture, std::uint32_t Width,
		std::uint32_t Height, std::vector<std::byte>& OutBytes);
};

inline bool FW2C5GpuHarness::Create(IRHI& InRhi, IWaterService& InWater, const FWaterConfig& Config)
{
	Rhi = &InRhi;
	Water = &InWater;
	if (!Water->Initialize(Config) || !Water->IsGpuReady())
	{
		return false;
	}

	FRHITextureDesc ColorDesc{};
	ColorDesc.Width = 96u;
	ColorDesc.Height = 96u;
	ColorDesc.MipLevels = 1;
	ColorDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
	ColorDesc.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	ColorDesc.DebugName = "W2C.5.ColorTarget";
	ColorTarget = Rhi->CreateTexture(ColorDesc);

	FRHITextureDesc DepthDesc{};
	DepthDesc.Width = 96u;
	DepthDesc.Height = 96u;
	DepthDesc.MipLevels = 1;
	DepthDesc.Format = ERHIFormat::D32_SFloat;
	DepthDesc.Usage = ERHITextureUsage::DepthStencilAttachment | ERHITextureUsage::Sampled;
	DepthDesc.DebugName = "W2C.5.DepthTarget";
	DepthTarget = Rhi->CreateTexture(DepthDesc);

	FRHITextureDesc SceneColorDesc{};
	SceneColorDesc.Width = 96u;
	SceneColorDesc.Height = 96u;
	SceneColorDesc.MipLevels = 1;
	SceneColorDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
	SceneColorDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	SceneColorDesc.DebugName = "W2C.5.SceneColor";
	SceneColor = Rhi->CreateTexture(SceneColorDesc);

	FRHITextureDesc SceneDepthDesc{};
	SceneDepthDesc.Width = 96u;
	SceneDepthDesc.Height = 96u;
	SceneDepthDesc.MipLevels = 1;
	// `R32_SFloat` rather than `D32_SFloat`: the shader samples it as a plain `sampler2D` `.r`, and a
	// colour format is the one an upload can actually write (a depth format has no CPU upload path).
	SceneDepthDesc.Format = ERHIFormat::R32_SFloat;
	SceneDepthDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	SceneDepthDesc.DebugName = "W2C.5.SceneDepth";
	SceneDepth = Rhi->CreateTexture(SceneDepthDesc);

	return ColorTarget.IsValid() && DepthTarget.IsValid() && SceneColor.IsValid()
		&& SceneDepth.IsValid();
}

inline void FW2C5GpuHarness::Release()
{
	if (Rhi != nullptr)
	{
		if (ColorTarget.IsValid())
		{
			Rhi->DestroyTexture(ColorTarget);
		}
		if (DepthTarget.IsValid())
		{
			Rhi->DestroyTexture(DepthTarget);
		}
		if (SceneColor.IsValid())
		{
			Rhi->DestroyTexture(SceneColor);
		}
		if (SceneDepth.IsValid())
		{
			Rhi->DestroyTexture(SceneDepth);
		}
	}
	ColorTarget  = FRHITextureHandle{};
	DepthTarget  = FRHITextureHandle{};
	SceneColor   = FRHITextureHandle{};
	SceneDepth   = FRHITextureHandle{};
	if (Water != nullptr)
	{
		Water->Shutdown();
	}
	Water = nullptr;
	Rhi = nullptr;
}

inline bool FW2C5GpuHarness::Submit(const std::function<void(IRHICommandList&)>& Record)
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
		std::span<const Maho::FRHICommandListHandle>(Handles, 1), FRHITextureHandle{});
	Rhi->WaitIdle();
	return bSubmitted;
}

inline bool FW2C5GpuHarness::UploadScene()
{
	if (Rhi == nullptr)
	{
		return false;
	}
	// A flat grey opaque scene, so the water's own optics are the only colour in the frame; and the FAR
	// plane in the depth channel (`0.0` under Reverse-Z), so the water's occlusion compare never discards.
	std::vector<std::uint8_t> Grey(96u * 96u * 4u);
	for (std::size_t Index = 0; Index < Grey.size(); Index += 4u)
	{
		Grey[Index + 0u] = 96u;
		Grey[Index + 1u] = 104u;
		Grey[Index + 2u] = 112u;
		Grey[Index + 3u] = 255u;
	}
	std::vector<float> Far(96u * 96u, 0.0f);

	const bool bColor = Rhi->UploadTexture(SceneColor,
		std::as_bytes(std::span<const std::uint8_t>(Grey.data(), Grey.size())), FRHITextureCopyRegion{},
		ERHITextureState::ShaderRead);
	const bool bDepth = Rhi->UploadTexture(SceneDepth,
		std::as_bytes(std::span<const float>(Far.data(), Far.size())), FRHITextureCopyRegion{},
		ERHITextureState::ShaderRead);
	return bColor && bDepth;
}

inline bool FW2C5GpuHarness::DrawWater(const FW2C5Camera& Camera, bool bQuadTree, std::uint32_t Width,
	std::uint32_t Height, FRHIClearColor Clear)
{
	if (Rhi == nullptr || Water == nullptr)
	{
		return false;
	}
	FWaterDrawDesc Desc{};
	Desc.ViewProj = Camera.ViewProj;
	Desc.InvViewProj = Camera.InvViewProj;
	Desc.CameraPos = Camera.Eye;
	Desc.SunDirection = FVec3{ 0.35f, 0.80f, 0.25f };
	Desc.TimeSeconds = 4.25f;
	Desc.SunIntensity = 3.0f;
	Desc.ColorTarget = ColorTarget;
	Desc.DepthTarget = DepthTarget;
	Desc.Extent = FRHIExtent2D{ Width, Height };
	Desc.ClearColor = Clear;
	Desc.ClearDepth = 0.0f;
	Desc.bClearColor = true;
	Desc.bClearDepth = true;
	Desc.SceneColorTexture = SceneColor;
	Desc.SceneDepthTexture = SceneDepth;
	Desc.ColorCurrentState = ColorState;
	Desc.DepthCurrentState = DepthState;
	Desc.bUseQuadTree = bQuadTree;

	bool bDrawn = false;
	const bool bSubmitted = Submit([&](IRHICommandList& List)
	{
		bDrawn = Water->RecordWaterPass(*Rhi, List, Desc);
	});
	if (bSubmitted && bDrawn)
	{
		ColorState = ERHITextureState::ColorAttachment;
		DepthState = ERHITextureState::DepthStencilAttachment;
	}
	return bSubmitted && bDrawn;
}

inline bool FW2C5GpuHarness::ReadColor(std::uint32_t Width, std::uint32_t Height,
	std::vector<std::uint8_t>& OutRgba8)
{
	OutRgba8.clear();
	if (Rhi == nullptr || !ColorTarget.IsValid())
	{
		return false;
	}
	std::uint32_t ReadWidth = 0u;
	std::uint32_t ReadHeight = 0u;
	std::vector<std::byte> Bytes;
	// `ReadbackTexture` restores exactly the state it was handed, so the harness's own tracking stays true.
	if (!Rhi->ReadbackTexture(ColorTarget, ReadWidth, ReadHeight, Bytes, ColorState))
	{
		return false;
	}
	if (ReadWidth != Width || ReadHeight != Height || Bytes.size() < static_cast<std::size_t>(Width) * Height * 4u)
	{
		return false;
	}
	OutRgba8.resize(static_cast<std::size_t>(Width) * Height * 4u);
	std::memcpy(OutRgba8.data(), Bytes.data(), OutRgba8.size());
	return true;
}

inline bool FW2C5GpuHarness::ReadTextureFloat(FRHITextureHandle Texture, std::uint32_t Width,
	std::uint32_t Height, std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();
	if (Rhi == nullptr || !Texture.IsValid())
	{
		return false;
	}
	const std::uint64_t CopyBytes =
		static_cast<std::uint64_t>(Width) * Height * Maho::KWaterInfoGpuTexelBytes;
	FRHIBufferDesc BufferDesc{};
	BufferDesc.SizeBytes = CopyBytes;
	BufferDesc.Usage     = ERHIBufferUsage::TransferDst;
	BufferDesc.Memory    = ERHIMemoryUsage::GpuToCpu;
	BufferDesc.DebugName = "W2C.5.Readback";
	const FRHIBufferHandle Buffer = Rhi->CreateBuffer(BufferDesc);
	if (!Buffer.IsValid())
	{
		return false;
	}

	const bool bSubmitted = Submit([&](IRHICommandList& List)
	{
		List.TransitionTexture(Texture, ERHITextureState::ShaderRead, ERHITextureState::TransferSrc);
		FRHITextureCopyRegion Region{};
		Region.Extent = FRHIExtent3D{ Width, Height, 1u };
		List.CopyTextureToBuffer(Texture, Buffer, Region, 0u);
		List.TransitionTexture(Texture, ERHITextureState::TransferSrc, ERHITextureState::ShaderRead);
	});

	bool bOk = false;
	if (bSubmitted)
	{
		std::vector<std::byte> Staged(static_cast<std::size_t>(BufferDesc.SizeBytes));
		if (Rhi->ReadbackBuffer(Buffer, std::span<std::byte>(Staged.data(), Staged.size())))
		{
			OutBytes = std::move(Staged);
			bOk = true;
		}
	}
	Rhi->DestroyBuffer(Buffer);
	return bOk;
}

// ── H. The water-info image: creation + FULL upload + readback ────────────────────────────────────

inline void TestW2C5GpuWaterInfo(FW2C5GpuHarness& Harness)
{
	const std::uint32_t Resolution = 32u;
	FWaterInfoDesc Desc;
	Desc.WorldOriginXZ       = FVec2{ 0.0f, 0.0f };
	Desc.WorldSize           = 512.0f;
	Desc.Resolution          = Resolution;
	Desc.MaxDepth            = 32.0f;
	Desc.AnalyticSeabedDepth = 7.0f;
	Expect(Harness.Water->ConfigureWaterInfo(Desc),
		"W2C.5: HARD: a 32x32 R16G16B16A16_SFloat water-info image was created on the real device");
	Expect(Harness.Water->GetWaterInfoTexture().IsValid(),
		"W2C.5: HARD: GetWaterInfoTexture() hands out a live GPU handle once a device exists");

	FWaterInfoBakeDesc Source;
	Source.TimeSeconds = 2.5f;
	Expect(Harness.Water->BakeWaterInfoCpu(Source, FWaterInfoRect{}),
		"W2C.5: the water-info mirror baked on the device side too");
	Expect(Harness.Water->UploadWaterInfoTexture(true),
		"W2C.5: HARD: a BLOCKING full upload of the mirror succeeded");

	std::vector<FWaterInfoSample> Mirror(static_cast<std::size_t>(Resolution) * Resolution);
	(void)Harness.Water->CopyWaterInfoTexels(std::span<FWaterInfoSample>(Mirror.data(), Mirror.size()));

	std::vector<std::byte> Bytes;
	Expect(Harness.ReadTextureFloat(Harness.Water->GetWaterInfoTexture(), Resolution, Resolution, Bytes),
		"W2C.5: HARD: the uploaded image was copied back through CopyTextureToBuffer + ReadbackBuffer");
	if (Bytes.size() < static_cast<std::size_t>(Resolution) * Resolution * Maho::KWaterInfoGpuTexelBytes)
	{
		return;
	}

	float WorstHalfError = 0.0f;
	std::uint32_t Mismatched = 0u;
	for (std::uint32_t Z = 0; Z < Resolution; ++Z)
	{
		for (std::uint32_t X = 0; X < Resolution; ++X)
		{
			const std::size_t Index = static_cast<std::size_t>(Z) * Resolution + X;
			const std::uint16_t* Halves = reinterpret_cast<const std::uint16_t*>(
				Bytes.data() + Index * Maho::KWaterInfoGpuTexelBytes);
			const FWaterInfoSample& Expected = Mirror[Index];
			const float Heights[4] = { Expected.SurfaceHeight, Expected.TerrainDepth, Expected.FlowX,
				Expected.FlowZ };
			for (std::uint32_t Channel = 0; Channel < 4u; ++Channel)
			{
				const float Actual = W2C5DecodeHalf(Halves[Channel]);
				const float Tolerance = 1.0e-3f * (1.0f + std::fabs(Heights[Channel]));
				const float Delta = std::fabs(Actual - Heights[Channel]);
				WorstHalfError = (std::max)(WorstHalfError, Delta);
				if (Delta > Tolerance)
				{
					++Mismatched;
				}
			}
		}
	}
	Expect(Mismatched == 0u,
		"W2C.5: HARD: every texel of the GPU image is the CPU mirror in binary16 (the full upload path is "
		"exact)");

	std::printf("[W2C.5] water-info full upload: %ux%u RGBA16F, worst half-precision delta %.6f\n",
		static_cast<unsigned>(Resolution), static_cast<unsigned>(Resolution),
		static_cast<double>(WorstHalfError));

	// ── I. A PARTIAL upload lands in its rectangle and preserves everything outside ───────────────
	const FWaterInfoRect Region{ 4u, 6u, 12u, 10u };
	std::vector<float> Terrain(33u * 33u, -6.0f);
	for (std::uint32_t Z = 0; Z < 33u; ++Z)
	{
		for (std::uint32_t X = 0; X < 33u; ++X)
		{
			Terrain[static_cast<std::size_t>(Z) * 33u + X] = -6.0f + static_cast<float>(X) * 0.5f;
		}
	}
	FWaterInfoBakeDesc FieldSource;
	FieldSource.TerrainHeights    = std::span<const float>(Terrain.data(), Terrain.size());
	FieldSource.TerrainResolution = 33u;
	FieldSource.TerrainWorldSize  = Desc.WorldSize;
	FieldSource.TimeSeconds       = 0.0f;
	FieldSource.bIncludeWaves     = false;
	Expect(Harness.Water->BakeWaterInfoCpu(FieldSource, Region),
		"W2C.5: a partial bake with a real height field succeeded on the device side");

	const std::vector<std::byte> BeforePartial = Bytes;
	bool bRecorded = false;
	const bool bSubmitted = Harness.Submit([&](IRHICommandList& List)
	{
		bRecorded = Harness.Water->RecordWaterInfoUpload(*Harness.Rhi, List, Region);
	});
	Expect(bSubmitted && bRecorded,
		"W2C.5: HARD: the frame-recorded PARTIAL upload was recorded into a real command list");

	std::vector<std::byte> AfterBytes;
	Expect(Harness.ReadTextureFloat(Harness.Water->GetWaterInfoTexture(), Resolution, Resolution,
			AfterBytes), "W2C.5: the partially updated image was read back");
	// A failed readback must REPORT, never walk off the end of an empty buffer: the two comparisons below
	// index `AfterBytes` at every texel, so the suite returns early instead of dereferencing nothing.
	if (AfterBytes.size() < static_cast<std::size_t>(Resolution) * Resolution
			* Maho::KWaterInfoGpuTexelBytes)
	{
		return;
	}

	std::vector<FWaterInfoSample> MirrorAfter(static_cast<std::size_t>(Resolution) * Resolution);
	(void)Harness.Water->CopyWaterInfoTexels(
		std::span<FWaterInfoSample>(MirrorAfter.data(), MirrorAfter.size()));

	std::uint32_t RectMismatched = 0u;
	std::uint32_t OutsideChanged = 0u;
	for (std::uint32_t Z = 0; Z < Resolution; ++Z)
	{
		for (std::uint32_t X = 0; X < Resolution; ++X)
		{
			const std::size_t Index = static_cast<std::size_t>(Z) * Resolution + X;
			const std::uint16_t* Halves = reinterpret_cast<const std::uint16_t*>(
				AfterBytes.data() + Index * Maho::KWaterInfoGpuTexelBytes);
			const bool bInside = X >= Region.OffsetX && X < Region.OffsetX + Region.Width
				&& Z >= Region.OffsetZ && Z < Region.OffsetZ + Region.Height;
			if (bInside)
			{
				const float Actual = W2C5DecodeHalf(Halves[1]);
				const float Expected = MirrorAfter[Index].TerrainDepth;
				if (std::fabs(Actual - Expected) > 1.0e-3f * (1.0f + std::fabs(Expected)))
				{
					++RectMismatched;
				}
			}
			else
			{
				const std::uint16_t* BeforeHalves = reinterpret_cast<const std::uint16_t*>(
					BeforePartial.data() + Index * Maho::KWaterInfoGpuTexelBytes);
				if (Halves[0] != BeforeHalves[0] || Halves[1] != BeforeHalves[1]
					|| Halves[2] != BeforeHalves[2] || Halves[3] != BeforeHalves[3])
				{
					++OutsideChanged;
				}
			}
		}
	}
	Expect(RectMismatched == 0u,
		"W2C.5: HARD: the partial upload landed EXACTLY in its rectangle (the depth channel matches the "
		"new mirror)");
	Expect(OutsideChanged == 0u,
		"W2C.5: HARD: a partial upload PRESERVES every texel outside its rectangle (explicit barriers, not "
		"a discard transition)");

	const FWaterStats Stats = Harness.Water->GetStats();
	Expect(Stats.WaterInfoUploads >= 2u && Stats.WaterInfoFullUploads >= 1u,
		"W2C.5: the upload counters distinguish the full upload from the partial ones");
}

// ── J. The adaptive cut draws on the real device ──────────────────────────────────────────────────

inline void TestW2C5GpuQuadTree(FW2C5GpuHarness& Harness)
{
	Expect(Harness.Water->IsQuadTreeReady(),
		"W2C.5: HARD: the instanced quad-tree pipeline (node SSBO + vertex stage) compiled and was created "
		"on the real device");

	FWaterQuadTreeConfig Config = W2C5MakeQuadTreeConfig();
	Config.WorldSize = 3072.0f;
	Config.MaxViewDistance = 3072.0f;
	Harness.Water->SetQuadTreeConfig(Config);

	const std::uint32_t Width = 96u;
	const std::uint32_t Height = 96u;
	const FRHIClearColor Clear{ 0.0f, 0.0f, 0.0f, 1.0f };

	// A camera 40 m above the surface looking down at it: the whole frame is water.
	FW2C5Camera Downward;
	Downward.Build(FVec3{ 0.0f, 40.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 60.0f }, 2000.0f);

	Expect(Harness.DrawWater(Downward, true, Width, Height, Clear),
		"W2C.5: HARD: a quad-tree water pass was recorded and drawn on the real device");

	std::vector<std::uint8_t> QuadTreePixels;
	Expect(Harness.ReadColor(Width, Height, QuadTreePixels),
		"W2C.5: the quad-tree frame was read back");
	std::uint32_t QuadTreeLit = 0u;
	for (std::size_t Index = 0; Index + 3u < QuadTreePixels.size(); Index += 4u)
	{
		if (QuadTreePixels[Index] != 0u || QuadTreePixels[Index + 1u] != 0u
			|| QuadTreePixels[Index + 2u] != 0u)
		{
			++QuadTreeLit;
		}
	}
	const std::uint32_t TotalPixels = Width * Height;
	Expect(QuadTreeLit > TotalPixels / 4u,
		"W2C.5: HARD: the adaptive cut really RASTERISED (more than a quarter of the frame is water, not "
		"the clear colour)");

	// The counters describe the LAST recorded water pass, so they are read HERE: the fixed patch below
	// overwrites `DrawnVertices` / `DrawnTriangles` with its own draw, and the sky-facing cut after it is
	// deliberately EMPTY (its honest contribution is `0` nodes / `0` vertices).
	const FWaterStats CutStats = Harness.Water->GetStats();
	Expect(CutStats.QuadTreePasses >= 1u && CutStats.QuadTreeNodeCount > 0u,
		"W2C.5: the quad-tree pass / node counters advanced (the cut the GPU drew had real nodes)");
	Expect(CutStats.DrawnVertices > 0u && CutStats.DrawnTriangles > 0u,
		"W2C.5: the cut's vertex / triangle counters are live");

	// The pre-existing fixed patch into the same targets: the old path must be untouched.
	Expect(Harness.DrawWater(Downward, false, Width, Height, Clear),
		"W2C.5: HARD: the pre-existing fixed 96^2-equivalent patch still records and draws");
	std::vector<std::uint8_t> PatchPixels;
	Expect(Harness.ReadColor(Width, Height, PatchPixels), "W2C.5: the fixed-patch frame was read back");
	std::uint32_t PatchLit = 0u;
	for (std::size_t Index = 0; Index + 3u < PatchPixels.size(); Index += 4u)
	{
		if (PatchPixels[Index] != 0u || PatchPixels[Index + 1u] != 0u
			|| PatchPixels[Index + 2u] != 0u)
		{
			++PatchLit;
		}
	}
	Expect(PatchLit > TotalPixels / 4u,
		"W2C.5: the fixed patch is still a real water surface (it is NOT a regression)");

	// A camera looking at the SKY: the cut is empty, so nothing may be drawn at all.
	FW2C5Camera Skyward;
	Skyward.Build(FVec3{ 0.0f, 40.0f, 0.0f }, FVec3{ 0.0f, 4000.0f, 0.0f }, 2000.0f);
	Expect(Harness.DrawWater(Skyward, true, Width, Height, Clear),
		"W2C.5: a sky-facing quad-tree pass records successfully (with an EMPTY cut)");
	std::vector<std::uint8_t> SkyPixels;
	Expect(Harness.ReadColor(Width, Height, SkyPixels), "W2C.5: the sky-facing frame was read back");
	std::uint32_t SkyLit = 0u;
	for (std::size_t Index = 0; Index + 3u < SkyPixels.size(); Index += 4u)
	{
		if (SkyPixels[Index] != 0u || SkyPixels[Index + 1u] != 0u || SkyPixels[Index + 2u] != 0u)
		{
			++SkyLit;
		}
	}
	Expect(SkyLit == 0u,
		"W2C.5: HARD: a camera that sees no water rasterises NOTHING (the frustum cut reaches the GPU)");

	const FWaterStats Stats = Harness.Water->GetStats();
	Expect(Stats.QuadTreePasses >= 2u && Stats.QuadTreeFallbacks == 0u,
		"W2C.5: HARD: both quad-tree passes went through the instanced pipeline -- NOT ONE fell back to "
		"the fixed patch on this device");
	Expect(Stats.QuadTreeNodeCount == 0u && Stats.DrawnVertices == 0u && Stats.DrawnTriangles == 0u,
		"W2C.5: the sky-facing cut published an EMPTY cut (0 nodes / 0 vertices), i.e. the counters are "
		"live measurements of the last pass and not stale totals");
}

inline void RunWave2CWaterGpuSuite()
{
	std::printf("[W2C.5] GPU half: booting a headless Vulkan device\n");
	std::fflush(stdout);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	// `Water` declares ZERO runtime dependencies, so it is installed next to the device stack it is asked to
	// draw with -- never linked.
	const std::array<std::string_view, 9> Batch{ "Paths", "Config", "Log", "Platform", "RHI", "Render",
		"ShaderProgram", "ShaderProgramCompiler",
		"Water" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("RHI") && Modules.IsInstalled("Render")
			&& Modules.IsInstalled("Water"),
		"W2C.5: Paths + Config + Log + Platform + RHI + Render + Water installed as one batch");
	if (!Modules.IsInstalled("RHI") || !Modules.IsInstalled("Render") || !Modules.IsInstalled("Water"))
	{
		Modules.UninstallAll();
		return;
	}

	Maho::IPlatform* const Platform = Maho::GetPlatform();
	IRHI* const            Rhi      = Maho::GetRHI();
	IRenderService* const  Render   = Maho::GetRenderService();
	IWaterService* const   Water    = Maho::GetWater();
	Expect(Platform != nullptr && Rhi != nullptr && Render != nullptr && Water != nullptr,
		"W2C.5: Platform / RHI / RenderService / Water resolved across the DLL boundaries");
	if (Platform == nullptr || Rhi == nullptr || Render == nullptr || Water == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title     = "Maho W2C.5 water probe";
	WindowDesc.Width     = 128;
	WindowDesc.Height    = 128;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc), "W2C.5: the headless platform window was created");

	Maho::FWorkerPool Pool(2);
	const std::size_t FramesInFlight = 2;
	Expect(Rhi->InitializeForPlatform(FramesInFlight, Pool.GetParallelSlotCount()),
		"W2C.5: IRHI::InitializeForPlatform created a real headless Vulkan device");
	Expect(Rhi->IsInitialized() && Rhi->IsHeadless(),
		"W2C.5: the device reports initialized and HEADLESS");
	Expect(Render->Initialize(Pool, FramesInFlight),
		"W2C.5: IRenderService initialized (the GLSL -> SPIR-V bridge is live)");

	const std::uint64_t ValidationBefore = Rhi->GetValidationErrorCount();
	const std::uint64_t WarningsBefore   = Rhi->GetValidationWarningCount();

	FW2C5GpuHarness Harness;
	Expect(Harness.Create(*Rhi, *Water, W2C5MakeWaterConfig()),
		"W2C.5: HARD: Water::Initialize created the eight pipelines (four fixed + four quad-tree), the "
		"uniform ring and the targets on a real device");
	if (!Water->IsGpuReady())
	{
		Harness.Release();
		Render->Shutdown();
		Rhi->ShutdownDevice();
		Platform->DestroyWindow();
		Modules.UninstallAll();
		return;
	}

	Expect(Harness.UploadScene(), "W2C.5: the opaque scene snapshot (colour + Reverse-Z depth) uploaded");

	TestW2C5GpuWaterInfo(Harness);
	TestW2C5GpuQuadTree(Harness);

	Harness.Release();
	Render->Shutdown();
	Rhi->WaitIdle();

	// ── K. Zero validation errors / warnings for the whole device lifetime ────────────────────────
	const std::uint64_t Errors   = Rhi->GetValidationErrorCount() - ValidationBefore;
	const std::uint64_t Warnings = Rhi->GetValidationWarningCount() - WarningsBefore;
	std::printf("[W2C.5] Vulkan validation: %llu errors, %llu warnings over the whole water upgrade\n",
		static_cast<unsigned long long>(Errors), static_cast<unsigned long long>(Warnings));
	Expect(Errors == 0u,
		"W2C.5: HARD: 0 Vulkan Validation ERRORS across the image upload, the partial upload and both "
		"water passes");
	Expect(Warnings == 0u,
		"W2C.5: HARD: 0 Vulkan Validation WARNINGS across the same closed loop");

	Rhi->ShutdownDevice();
	Platform->DestroyWindow();
	Modules.UninstallAll();
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetWater() == nullptr,
		"W2C.5: every service was withdrawn on uninstall (no dangling pointer across the next suite)");
}

/// @brief The suite entry point the host calls once.
inline void RunWave2CWaterUpgradeTests()
{
	std::printf("[W2C.5] water upgrade suite starting (previous checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);

	// ── Part 1: the appended contract, with NO device at all ───────────────────────────────────────
	TestW2C5Contract();

	{
		Maho::FModuleManager Modules;
		Modules.SetShadowCopyEnabled(true);
		const std::array<std::string_view, 1> Batch{ "Water" };
		Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Water"),
			"W2C.5: Water.dll installed STANDALONE (the whole CPU reference needs no device)");
		IWaterService* const Water = Maho::GetWater();
		Expect(Water != nullptr,
			"W2C.5: GetWater() resolved the appended W2C.5 contract across the DLL boundary");
		if (Water != nullptr)
		{
			Expect(!Water->IsInitialized(),
				"W2C.5: with no device the service reports uninitialized (a cook process can still build "
				"the cut, bake the image and grade the underwater state)");
			Expect(Water->GetStats().QuadTreeBuilds == 0u,
				"W2C.5: the new counters start at zero (they count work, not intent)");
			Expect(Water->Initialize(W2C5MakeWaterConfig()),
				"W2C.5: Initialize succeeded with NO RHI at all (the CPU half is independent)");
			Expect(Water->IsInitialized() && !Water->IsGpuReady(),
				"W2C.5: the CPU half is live and the GPU half is honestly reported as absent");
			Expect(!Water->IsQuadTreeReady(),
				"W2C.5: without a device the quad-tree pipelines are reported as absent (a legal "
				"degradation, not an error)");

			TestW2C5QuadTreeStructure(*Water);
			TestW2C5QuadTreeCoverage(*Water);
			TestW2C5QuadTreeCracks(*Water);
			TestW2C5WaterInfoBake(*Water);
			TestW2C5WaterInfoSampling(*Water);
			TestW2C5Underwater(*Water);

			// The GPU-only observables must stay absent on a cook process.
			Expect(!Water->GetWaterInfoTexture().IsValid(),
				"W2C.5: with no device GetWaterInfoTexture() is invalid (nothing was allocated)");
			Expect(!Water->UploadWaterInfoTexture(true),
				"W2C.5: the blocking upload refuses to run with no device (and does not crash)");
		}
		Modules.UninstallAll();
		Expect(Maho::GetWater() == nullptr,
			"W2C.5: UninstallAll unloaded Water.dll and withdrew the service");
	}

	std::printf("[W2C.5] CPU reference half done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	// ── Part 2: the real headless Vulkan device ───────────────────────────────────────────────────
	RunWave2CWaterGpuSuite();

	std::printf("[W2C.5] water upgrade suite finished (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave2CWater
