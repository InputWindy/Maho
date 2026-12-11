/// @file
/// @brief ACCEPTANCE SUITE for Wave 3 / W3.3 -- `Foliage` per-instance LOD (LOD0 / LOD1 / octahedral
///        Impostor / Culled) + PivotPainter two-level hierarchical wind, and the `PCGScatter` declarative
///        PCG node graph (`Plugins/WorldFX/Foliage` + `Plugins/WorldFX/PCG/PCGScatter`).
///
/// Contract of this header (identical to `Wave2A_VsmTests.h` / `Wave2B_*Tests.h` / `Wave2C_*Tests.h`,
/// i.e. the reason it is INCLUDED and not compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave3_FoliagePcgTests()` once, near the end of `main()`.
///   2. Everything is installed for REAL (`Maho::FModuleManager` loads the `.dll`s: nothing is stubbed).
///      `Foliage.lib` / `PCGScatter.lib` are never linked -- only their header-only `Foliage.Interfaces`
///      / `PCGScatter.Interfaces` targets are named, and the services are resolved through
///      `Maho::GetFoliage()` / `Maho::GetPCGScatter()`.
///   3. The oracles are INDEPENDENT. The LOD ladder is re-derived here from `(distance, thresholds)`
///      arithmetic, the impostor atlas addressing is re-derived from the octahedral tile geometry, the
///      PCG acceptance is re-checked by re-sampling the surface through the service's OWN `SampleSurface`
///      (the documented bilinear / central-difference oracle), and the road corridor is re-measured with a
///      segment-distance function written in this file. Nothing is graded by re-reading the
///      implementation's diagnostics.
///   4. Not one warning-suppression pragma, no helper that swallows a failure, and every assertion carries
///      the reason it matters.
///
/// What is graded (each numbered block below):
///   A. the W3.3 Foliage ABI: `EFoliageLodLevelType` ordinals `Lod0/Lod1/Impostor/Culled`, the 16 B
///      `FFoliageLodInstanceResult` record, `FFoliageLodConfig` defaults, and the load-bearing property
///      that `Foliage.dll` still installs with NO RHI / Render / Terrain / Water in the process;
///   B. the three-level ladder + per-archetype cull + coverage promotion: exact boundary behaviour at
///      `Lod0MaxDistance` / `Lod1MaxDistance`, a 60 m bush archetype culled at 120 m while a tree is an
///      impostor there, an out-of-range archetype id inheriting the global cull, and a NaN distance culling
///      rather than leaking a level;
///   C. the dither fade: `Fade01` rises monotonically across the band, the KEpt fraction tracks
///      `1 - Fade01` (statistically, over 4096 deterministic per-instance hashes), a fully faded level
///      keeps NOTHING (no double draw at the hand-over) and `DitherStrength == 0` degenerates to a hard
///      switch;
///   D. the octahedral impostor: encode/decode round-trip error, the selected tile's view direction being
///      within the octahedral quantisation of the requested view, the tile index round-tripping for all 64
///      tiles of an 8x8 atlas, and the degenerate 0/1-tile configurations;
///   E. the PivotPainter wind: the ROOT is pinned EXACTLY (`h == 0` is `(0, 0, 0)` in all 3 components for
///      both pivot depths), the trunk term scales exactly as `h * h`, a vertex sitting ON its pivot does not
///      move under the level-2 rotation, the branch level is inert below `BranchHeightStart` and active
///      above it, two pivots with different phases really do differ, and the whole function is bit-stable
///      across repeated calls;
///   F. the Foliage service: `SetLodConfig` / `GetLodConfig` clamp-and-roundtrip (`Lod1 < Lod0` is pulled
///      up to `Lod0`), `SelectLodLevels` agrees with the header reference on 8 instances 100%, and
///      `SetPivotWindConfig` normalises a zero direction to `+X`;
///   G. the PCGScatter 12-node DAG (two surface samplers -> two slope/height filters -> density filter ->
///      transform jitter -> union -> spline DIFFERENCE -> point prune -> bounds modifier -> static mesh
///      spawner): the topological order is a real DAG order for every edge, every surviving point honours
///      the filters re-checked through `SampleSurface`, no point sits inside the road / plaza exclusion
///      corridors (re-measured here), the bounds modifier really removes points, and the point array is
///      sorted in the documented total order;
///   H. determinism: TWO executions of the same graph produce byte-identical point arrays
///      (`memcmp == 0`), identical topological orders and identical counters, and a second pass over a
///      rebuilt (but equal) description reproduces them again;
///   I. the refusals: `EmptyGraph`, `CyclicGraph` (with the offending node id), a self edge / duplicate
///      port / edge into a generator (`InvalidEdge`), an unknown node type (`InvalidNodeType`), a missing
///      input (`MissingInput`), an out-of-range output node (`InvalidOutputNode`), too many nodes
///      (`TooManyNodes`) and an invalid surface (`InvalidSurface`) are each typed and leave no points.
#pragma once

#include <Core/MahoCore.h>
#include <Foliage/IFoliage.h>
#include <Math/IMath.h>
#include <PCGScatter/IPCGScatter.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace MahoSandboxWave3
{

using Maho::EPCGGraphErrorType;
using Maho::EPCGGraphPortType;
using Maho::EPCGNodeType;
using Maho::EFoliageLodLevelType;
using Maho::FModuleManager;
using Maho::FPCGExclusionSpline;
using Maho::FPCGGraphDesc;
using Maho::FPCGGraphEdgeDesc;
using Maho::FPCGGraphExecResult;
using Maho::FPCGGraphNodeDesc;
using Maho::FPCGPoint;
using Maho::FPCGScatterSurfaceSample;
using Maho::FPCGScatterSurfaceView;
using Maho::FFoliageLodConfig;
using Maho::FFoliageLodInstanceInput;
using Maho::FFoliageLodInstanceResult;
using Maho::FFoliagePivotWindConfig;
using Maho::FVec2;
using Maho::FVec3;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Fixtures shared by the two halves
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A deterministic height field plus the view that borrows it (the same struct the service takes).
///
/// The field is three superimposed sines, so it has flat meadow, a long ridge and a steep flank -- the
/// filter blocks only mean something on terrain that really varies. It owns the storage, so the span the
/// view carries always points at it.
struct FWave3SurfaceFixture
{
	std::vector<float>           Heights;
	FPCGScatterSurfaceView       View{};
};

/// @brief Builds the 96x96 / 256 m x 256 m acceptance terrain (heights in metres, water at `-6`).
[[nodiscard]] inline FWave3SurfaceFixture MakeWave3Surface()
{
	constexpr std::uint32_t Resolution = 96u;
	constexpr float         Extent = 256.0f;

	FWave3SurfaceFixture Fixture;
	Fixture.Heights.assign(static_cast<std::size_t>(Resolution) * Resolution, 0.0f);
	for (std::uint32_t Z = 0; Z < Resolution; ++Z)
	{
		for (std::uint32_t X = 0; X < Resolution; ++X)
		{
			const float WorldX = (static_cast<float>(X) + 0.5f) * Extent
				/ static_cast<float>(Resolution);
			const float WorldZ = (static_cast<float>(Z) + 0.5f) * Extent
				/ static_cast<float>(Resolution);
			const float Ridge = 9.0f * std::sin(WorldX * 0.035f) + 5.0f * std::cos(WorldZ * 0.050f)
				+ 2.5f * std::sin((WorldX + WorldZ) * 0.021f);
			Fixture.Heights[static_cast<std::size_t>(Z) * Resolution + X] = Ridge;
		}
	}

	Fixture.View.WorldOriginX = 0.0f;
	Fixture.View.WorldOriginZ = 0.0f;
	Fixture.View.WorldSizeX = Extent;
	Fixture.View.WorldSizeZ = Extent;
	Fixture.View.GridWidth = Resolution;
	Fixture.View.GridHeight = Resolution;
	Fixture.View.Heights = std::span<const float>(Fixture.Heights.data(), Fixture.Heights.size());
	Fixture.View.WaterLevel = -6.0f;
	return Fixture;
}

/// @brief The `XZ` distance from `(WorldX, WorldZ)` to one exclusion spline (the file's own oracle).
///
/// A one-point spline is a disc (a single centre), a longer one is a polyline through its points -- the
/// same two cases the sampler walks, re-implemented here so the corridor assertion cannot be satisfied by
/// a bug that is shared with the implementation.
[[nodiscard]] inline float Wave3DistanceToSpline(const FPCGExclusionSpline& Spline, float WorldX,
	float WorldZ) noexcept
{
	if (Spline.Points.empty())
	{
		return std::numeric_limits<float>::infinity();
	}
	if (Spline.Points.size() == 1u)
	{
		const float Dx = WorldX - Spline.Points[0].X;
		const float Dz = WorldZ - Spline.Points[0].Y;
		return std::sqrt(Dx * Dx + Dz * Dz);
	}
	float Best = std::numeric_limits<float>::infinity();
	for (std::size_t Index = 0; (Index + 1u) < Spline.Points.size(); ++Index)
	{
		const FVec2& A = Spline.Points[Index];
		const FVec2& B = Spline.Points[Index + 1u];
		const float  AbX = B.X - A.X;
		const float  AbZ = B.Y - A.Y;
		const float  ApX = WorldX - A.X;
		const float  ApZ = WorldZ - A.Y;
		const float  LengthSq = AbX * AbX + AbZ * AbZ;
		float        T = 0.0f;
		if (LengthSq > 1.0e-9f)
		{
			T = (ApX * AbX + ApZ * AbZ) / LengthSq;
			T = (T < 0.0f) ? 0.0f : ((T > 1.0f) ? 1.0f : T);
		}
		const float Dx = ApX - AbX * T;
		const float Dz = ApZ - AbZ * T;
		Best = (std::min)(Best, std::sqrt(Dx * Dx + Dz * Dz));
	}
	return Best;
}

/// @brief The closest an exclusion spline gets to a point (`+inf` for an empty list).
[[nodiscard]] inline float Wave3DistanceToSplines(std::span<const FPCGExclusionSpline> Splines,
	float WorldX, float WorldZ) noexcept
{
	float Best = std::numeric_limits<float>::infinity();
	for (const FPCGExclusionSpline& Spline : Splines)
	{
		Best = (std::min)(Best, Wave3DistanceToSpline(Spline, WorldX, WorldZ));
	}
	return Best;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Foliage: LOD ladder + octahedral impostor + PivotPainter wind
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The second half of the Foliage suite (the octahedral atlas, the wind and the service surface).
inline void RunWave3FoliageImpostorAndWind(Maho::IFoliageService& Foliage);

/// @brief A + B + C: the frozen ABI, the CPU-only install, the three-level ladder and the dither.
///
/// Owns the `FModuleManager` for the whole Foliage half (the module has to stay loaded while the wind and
/// the impostor blocks run), and uninstalls everything at the end of the block.
inline void RunWave3FoliageTests()
{
	static_assert(sizeof(FFoliageLodInstanceResult) == 16u,
		"the LOD result is a 16 B per-instance record");
	static_assert(Maho::KFoliageLodLevelCount == 4u && Maho::KFoliageLodMaxArchetypes == 8u,
		"four LOD states and eight archetype cull slots");

	Expect(static_cast<std::uint8_t>(EFoliageLodLevelType::Lod0) == 0u
			&& static_cast<std::uint8_t>(EFoliageLodLevelType::Lod1) == 1u
			&& static_cast<std::uint8_t>(EFoliageLodLevelType::Impostor) == 2u
			&& static_cast<std::uint8_t>(EFoliageLodLevelType::Culled) == 3u,
		"W3.3.F: EFoliageLodLevelType is Lod0 / Lod1 / Impostor / Culled at ordinals 0..3 (the numbers a "
		"per-instance GPU buffer carries)");
	Expect(std::string_view(Maho::ToString(EFoliageLodLevelType::Impostor)) == "Impostor",
		"W3.3.F: ToString names the impostor state (diagnostics read it in a log line)");

	const FFoliageLodConfig Defaults{};
	Expect(Defaults.Lod0MaxDistance > 0.0f && Defaults.Lod0MaxDistance < Defaults.Lod1MaxDistance
			&& Defaults.Lod1MaxDistance < Defaults.ImpostorMaxDistance,
		"W3.3.F: the default ladder is MONOTONIC (0 < LOD0 < LOD1 < impostor distance) -- a backwards "
		"ladder would make a level unreachable, which reads as a missing-impostor bug");
	Expect(Defaults.DitherStrength == 1.0f && Defaults.Lod0FadeStartRatio < 1.0f,
		"W3.3.F: the default dither is fully enabled with a real fade band");

	FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetFoliage() == nullptr,
		"W3.3.F: no IFoliageService exists before Foliage.dll is installed");

	// Environment-independent form of the "zero device dependency" claim: installing `Foliage.dll` must not
	// PULL IN an RHI, whatever the rest of the process already had.
	const bool bHadRhi = Maho::GetRHI() != nullptr;

	const std::array<std::string_view, 1> Batch{ "Foliage" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Foliage"),
		"W3.3.F: InstallBatch installed Foliage.dll on its own");

	Maho::IFoliageService* Foliage = Maho::GetFoliage();
	Expect(Foliage != nullptr, "W3.3.F: IFoliageService resolves across the DLL boundary");
	Expect((Maho::GetRHI() != nullptr) == bHadRhi,
		"W3.3.F: the LOD ladder + the wind are PURE VALUE MATH -- installing Foliage.dll brings in no RHI, "
		"so a cook or server process grades the whole W3.3 contract with no device");

	if (Foliage == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FFoliageConfig Config{};
	Expect(Foliage->Initialize(Config),
		"W3.3.F: the meadow initialises with no device (the CPU half is the authority)");
	Expect(!Foliage->IsGpuReady(),
		"W3.3.F: with no RHI the GPU half is absent and the CPU reference stays live");

	// ── B. The ladder, the per-archetype cull and the coverage promotion ────────────────────────────
	const FVec3 Camera{ 0.0f, 0.0f, 0.0f };
	const FFoliageLodConfig Config2 = Foliage->GetLodConfig();

	FFoliageLodInstanceInput Instance{};
	Instance.BoundingRadius = 1.0f;
	Instance.ArchetypeId = 0u;
	Instance.SeedHash = 0x9E3779B9u;

	Instance.Position = FVec3{ 10.0f, 0.0f, 0.0f };
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, Config2) == EFoliageLodLevelType::Lod0,
		"W3.3.F: an instance 10 m from the eye is Lod0");

	Instance.Position = FVec3{ Config2.Lod0MaxDistance, 0.0f, 0.0f };
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, Config2) == EFoliageLodLevelType::Lod0,
		"W3.3.F: the Lod0 threshold is INCLUSIVE (an instance exactly at Lod0MaxDistance is still Lod0)");
	Instance.Position = FVec3{ Config2.Lod0MaxDistance + 0.5f, 0.0f, 0.0f };
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, Config2) == EFoliageLodLevelType::Lod1,
		"W3.3.F: half a metre past the threshold the instance is Lod1 (a ladder, not a clamp)");

	Instance.Position = FVec3{ Config2.Lod1MaxDistance, 0.0f, 0.0f };
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, Config2) == EFoliageLodLevelType::Lod1,
		"W3.3.F: the Lod1 threshold is inclusive too");
	Instance.Position = FVec3{ Config2.Lod1MaxDistance + 1.0f, 0.0f, 0.0f };
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, Config2) == EFoliageLodLevelType::Impostor,
		"W3.3.F: past the Lod1 threshold the instance switches to the octahedral impostor");

	Instance.Position = FVec3{ Config2.ImpostorMaxDistance + 1.0f, 0.0f, 0.0f };
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, Config2) == EFoliageLodLevelType::Culled,
		"W3.3.F: past the impostor distance the instance is CULLED (never drawn as an infinite billboard)");

	// Per-archetype cull: a 60 m bush archetype retires far earlier than a tree. 120 m sits between the
	// global `Lod1MaxDistance` (95) and the global impostor distance (240), so the tree is an impostor
	// there while the bush is already gone.
	FFoliageLodConfig ArchetypeConfig = Config2;
	ArchetypeConfig.ArchetypeCullDistances[1] = 60.0f;
	Instance.Position = FVec3{ 120.0f, 0.0f, 0.0f };
	Instance.ArchetypeId = 0u;
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, ArchetypeConfig) == EFoliageLodLevelType::Impostor,
		"W3.3.F: a 120 m tree (archetype 0, no override) is still an impostor");
	Instance.ArchetypeId = 1u;
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, ArchetypeConfig) == EFoliageLodLevelType::Culled,
		"W3.3.F: a 120 m BUSH (archetype 1, 60 m cull) is culled -- per-type CullDistance really is a "
		"hard, per-archetype limit, not a global one");
	Instance.ArchetypeId = 9u;
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, ArchetypeConfig) == EFoliageLodLevelType::Impostor,
		"W3.3.F: an archetype id past the 8 slots inherits the global impostor distance");

	// Coverage promotion: a 12 m tree keeps Lod0 at 40 m, a 0.4 m shrub does not.
	FFoliageLodConfig CoverageConfig = Config2;
	CoverageConfig.bUseScreenCoverage = true;
	CoverageConfig.Lod0MinCoverage = 0.20f;
	CoverageConfig.Lod1MinCoverage = 0.05f;
	Instance.Position = FVec3{ 40.0f, 0.0f, 0.0f };
	Instance.ArchetypeId = 0u;
	Instance.BoundingRadius = 12.0f;
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, CoverageConfig) == EFoliageLodLevelType::Lod0,
		"W3.3.F: a 12 m tree at 40 m has 0.3 coverage and is PROMOTED to Lod0 (a big asset keeps its "
		"silhouette further out)");
	Instance.BoundingRadius = 0.4f;
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, CoverageConfig) == EFoliageLodLevelType::Lod1,
		"W3.3.F: a 0.4 m shrub at 40 m has 0.01 coverage and stays Lod1 -- promotion can only ever "
		"improve a level, never demote one");

	// A NaN distance must cull, never leak through the comparisons into a random level.
	const float Nan = std::numeric_limits<float>::quiet_NaN();
	Instance.Position = FVec3{ Nan, 0.0f, 0.0f };
	Instance.BoundingRadius = 1.0f;
	Expect(Maho::FoliageSelectLodLevel(Instance.Position, Camera, Instance.BoundingRadius,
			   Instance.ArchetypeId, Config2) == EFoliageLodLevelType::Culled,
		"W3.3.F: a NaN position is CULLED (a hostile transform must never grow a random LOD level)");

	// ── C. The dither fade ─────────────────────────────────────────────────────────────────────────
	FFoliageLodInstanceInput Band{};
	Band.Position = FVec3{ 0.0f, 0.0f, 0.0f };
	Band.BoundingRadius = 1.0f;
	Band.ArchetypeId = 0u;
	Band.SeedHash = 0x12345678u;

	float FadeStart = 0.0f;
	float FadeEnd = 0.0f;
	Maho::FoliageLodFadeWindow(EFoliageLodLevelType::Lod0, 0u, Config2, FadeStart, FadeEnd);
	Expect(FadeStart > 0.0f && FadeEnd > FadeStart,
		"W3.3.F: the Lod0 dither band is a real interval (start < end)");

	Band.Position = FVec3{ FadeStart * 0.5f, 0.0f, 0.0f };
	Expect(Maho::FoliageLodFade01(EFoliageLodLevelType::Lod0, 0u, Band.Position.X, Config2) == 0.0f,
		"W3.3.F: before the band the fade is exactly 0 (every instance is drawn)");
	Band.Position = FVec3{ (FadeStart + FadeEnd) * 0.5f, 0.0f, 0.0f };
	const float MidFade = Maho::FoliageLodFade01(EFoliageLodLevelType::Lod0, 0u, Band.Position.X,
		Config2);
	Expect(MidFade > 0.4f && MidFade < 0.6f,
		"W3.3.F: the middle of the band is a ~0.5 fade (a linear, not a stepped, transition)");
	Band.Position = FVec3{ FadeEnd, 0.0f, 0.0f };
	Expect(Maho::FoliageLodFade01(EFoliageLodLevelType::Lod0, 0u, Band.Position.X, Config2) >= 1.0f,
		"W3.3.F: at the far edge the fade is 1 (the level is fully handed over)");

	// The kept fraction has to track `1 - fade`: sample 4096 deterministic per-instance hashes.
	const std::uint32_t DitherSamples = 4096u;
	std::uint32_t       Visible = 0u;
	for (std::uint32_t Index = 0; Index < DitherSamples; ++Index)
	{
		const float Threshold = Maho::FoliageLodDitherThreshold(Index * 2654435761u);
		if (Maho::FoliageLodDitherVisible(0.5f, Threshold, 1.0f))
		{
			++Visible;
		}
	}
	const float KeptFraction = static_cast<float>(Visible) / static_cast<float>(DitherSamples);
	Expect(KeptFraction > 0.45f && KeptFraction < 0.55f,
		"W3.3.F: a 0.5 fade keeps ~50% of the instances (the dither is a probability, not a switch)");

	std::uint32_t KeptAtEnd = 0u;
	for (std::uint32_t Index = 0; Index < DitherSamples; ++Index)
	{
		const float Threshold = Maho::FoliageLodDitherThreshold(Index * 2654435761u);
		if (Maho::FoliageLodDitherVisible(1.0f, Threshold, 1.0f))
		{
			++KeptAtEnd;
		}
	}
	Expect(KeptAtEnd == 0u,
		"W3.3.F: HARD: at fade == 1 the previous level keeps NOTHING -- a single overlapping instance "
		"would be a visible double draw at every tree line");

	std::uint32_t KeptAtStart = 0u;
	for (std::uint32_t Index = 0; Index < DitherSamples; ++Index)
	{
		const float Threshold = Maho::FoliageLodDitherThreshold(Index * 2654435761u);
		if (Maho::FoliageLodDitherVisible(0.0f, Threshold, 1.0f))
		{
			++KeptAtStart;
		}
	}
	Expect(KeptAtStart == DitherSamples,
		"W3.3.F: at fade == 0 every instance is kept (entering a band never punches a hole)");

	Expect(Maho::FoliageLodDitherVisible(0.9f, Maho::FoliageLodDitherThreshold(0xABCDEF01u), 0.0f),
		"W3.3.F: DitherStrength == 0 degenerates to a hard switch (nothing is dithered away)");
	Expect(Maho::FoliageLodDitherThreshold(0xABCDEF01u) == Maho::FoliageLodDitherThreshold(0xABCDEF01u),
		"W3.3.F: the dither threshold is a pure function of the instance hash (stable across frames, so "
		"the TAA can converge on the pattern)");

	// ── D / E / F: the octahedral atlas, the wind and the service surface ──────────────────────────
	RunWave3FoliageImpostorAndWind(*Foliage);

	Modules.UninstallAll();
	Expect(Maho::GetFoliage() == nullptr && Modules.InstalledCount() == 0u,
		"W3.3.F: UninstallAll withdrew the service and unloaded the plugin");
}

/// @brief D + E + F: the octahedral impostor, the PivotPainter wind and the service surface.
inline void RunWave3FoliageImpostorAndWind(Maho::IFoliageService& Foliage)
{
	// ── D. The octahedral impostor atlas ───────────────────────────────────────────────────────────
	const std::array<FVec3, 10> Directions{ FVec3{ 0.0f, 1.0f, 0.0f }, FVec3{ 0.0f, -1.0f, 0.0f },
		FVec3{ 1.0f, 0.0f, 0.0f }, FVec3{ -1.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 1.0f },
		FVec3{ 0.0f, 0.0f, -1.0f }, FVec3{ 0.577f, 0.577f, 0.577f },
		FVec3{ -0.267f, 0.535f, -0.802f }, FVec3{ 0.801f, -0.535f, 0.267f },
		FVec3{ -0.0469f, -0.9989f, 0.0133f } };

	for (const FVec3& Direction : Directions)
	{
		const FVec3 Unit = Direction.Normalized();
		const FVec2 Oct = Maho::FoliageOctahedralEncode(Unit);
		const FVec3 Decoded = Maho::FoliageOctahedralDecode(Oct);
		Expect(Decoded.Dot(Unit) > 0.99999f,
			"W3.3.F: the octahedral encode/decode round trip preserves the view direction (dot > 0.99999)");
		Expect(Oct.X >= -1.0001f && Oct.X <= 1.0001f && Oct.Y >= -1.0001f && Oct.Y <= 1.0001f,
			"W3.3.F: the encoded octahedral position stays inside [-1, 1]^2");

		const std::uint32_t Frame = Maho::FoliageImpostorFrameIndex(Unit, Maho::KFoliageImpostorFramesPerAxis);
		Expect(Frame < Maho::KFoliageImpostorFramesPerAxis * Maho::KFoliageImpostorFramesPerAxis,
			"W3.3.F: the selected atlas tile is inside the 8x8 impostor atlas");
		const FVec3 TileDirection = Maho::FoliageImpostorFrameDirection(Frame,
			Maho::KFoliageImpostorFramesPerAxis);
		// The octahedral atlas distorts: a tile at the sphere's "poles" covers ~11 degrees, one on the
		// octahedron's diagonal edge up to ~29 degrees, so the honest bound for an 8x8 atlas is
		// `dot > cos(30 deg) ~ 0.86`. These ten probes must all land well inside that.
		Expect(TileDirection.Dot(Unit) > 0.90f,
			"W3.3.F: the tile's own view direction is within the octahedral quantisation of the request "
			"(dot > 0.90, versus the 8x8 worst case of ~0.86)");
		if (std::fabs(std::fabs(Unit.Y) - 1.0f) < 1.0e-4f)
		{
			Expect(TileDirection.Dot(Unit) > 0.96f,
				"W3.3.F: a view straight down the up axis is near a tile CENTRE (dot > 0.96), which is "
				"the case a longitude/latitude atlas gets wrong");
		}
	}

	// Every tile of an 8x8 atlas must map back to itself: that is what makes the address reversible.
	bool bTilesRoundTrip = true;
	for (std::uint32_t Frame = 0; Frame < Maho::KFoliageImpostorFramesPerAxis
			* Maho::KFoliageImpostorFramesPerAxis;
		++Frame)
	{
		const FVec3 TileDirection = Maho::FoliageImpostorFrameDirection(Frame,
			Maho::KFoliageImpostorFramesPerAxis);
		const std::uint32_t Recovered = Maho::FoliageImpostorFrameIndex(TileDirection,
			Maho::KFoliageImpostorFramesPerAxis);
		if (Recovered != Frame)
		{
			bTilesRoundTrip = false;
		}
		const FVec2 Uv = Maho::FoliageImpostorFrameUv(Frame, Maho::KFoliageImpostorFramesPerAxis);
		if (!(Uv.X > 0.0f && Uv.X < 1.0f && Uv.Y > 0.0f && Uv.Y < 1.0f))
		{
			bTilesRoundTrip = false;
		}
	}
	Expect(bTilesRoundTrip,
		"W3.3.F: all 64 tiles of the 8x8 atlas round-trip through their own view direction, with centre "
		"UVs strictly inside (0, 1) -- a tile whose UV sits on the atlas border would bleed its neighbour");

	Expect(Maho::FoliageImpostorFrameIndex(FVec3{ 0.0f, 1.0f, 0.0f }, 0u) == 0u
			&& Maho::FoliageImpostorFrameIndex(FVec3{ 0.0f, 1.0f, 0.0f }, 1u) == 0u,
		"W3.3.F: a zero- or one-tile atlas degenerates to tile 0 instead of dividing by zero");
	const FVec2 SingleUv = Maho::FoliageImpostorFrameUv(0u, 1u);
	Expect(SingleUv.X == 0.5f && SingleUv.Y == 0.5f,
		"W3.3.F: the single-tile atlas samples the tile centre");

	// ── E. The PivotPainter two-level wind ────────────────────────────────────────────────────────
	const FFoliagePivotWindConfig Wind = Foliage.GetPivotWindConfig();
	const FVec2 Root{ 12.0f, -7.0f };

	// The root is pinned EXACTLY, for both pivot depths and for a vertex far from its pivot.
	for (std::uint32_t Depth = 1u; Depth <= 2u; ++Depth)
	{
		const FVec3 RootDisplacement = Maho::FoliageEvaluatePivotWindCpu(Root,
			FVec3{ 0.35f, 0.0f, -0.2f }, 0.0f, 3.7f, FVec3{ 0.1f, 0.6f, 0.0f }, 1.9f, Depth, Wind);
		Expect(RootDisplacement.X == 0.0f && RootDisplacement.Y == 0.0f && RootDisplacement.Z == 0.0f,
			"W3.3.F: HARD: the root vertex (h == 0) is EXACTLY (0, 0, 0) for both pivot depths -- a tree "
			"whose root slides along the ground is the one artefact a vegetation system is judged by");
	}

	// The trunk term is exactly quadratic in `h`: `h == 0.5` is one quarter of `h == 1`.
	const FVec3 TrunkTip = Maho::FoliageEvaluatePivotWindCpu(Root, FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f,
		5.25f, FVec3{ 0.0f, 0.0f, 0.0f }, 0.0f, 1u, Wind);
	const FVec3 TrunkHalf = Maho::FoliageEvaluatePivotWindCpu(Root, FVec3{ 0.0f, 0.5f, 0.0f }, 0.5f,
		5.25f, FVec3{ 0.0f, 0.0f, 0.0f }, 0.0f, 1u, Wind);
	Expect(TrunkHalf.X == TrunkTip.X * 0.25f && TrunkHalf.Y == TrunkTip.Y * 0.25f
			&& TrunkHalf.Z == TrunkTip.Z * 0.25f,
		"W3.3.F: the trunk sway is exactly h*h -- h == 0.5 is bit-for-bit a quarter of h == 1 (the CPU "
		"mirror of the GLSL `H2` multiply)");
	Expect(TrunkTip.LengthSq() > 1.0e-6f,
		"W3.3.F: the trunk term actually moves the tip (a zero-amplitude wind would make the test vacuous)");

	// A vertex sitting ON its own pivot does not move under the level-2 rotation (arm == 0).
	const FVec3 Pivot{ 0.4f, 0.55f, -0.15f };
	const FVec3 OnPivotBranch = Maho::FoliageEvaluatePivotWindCpu(Root, Pivot, 0.8f, 2.5f, Pivot, 0.7f,
		2u, Wind);
	const FVec3 OnPivotTrunk = Maho::FoliageEvaluatePivotWindCpu(Root, Pivot, 0.8f, 2.5f, Pivot, 0.7f,
		1u, Wind);
	Expect(OnPivotBranch.X == OnPivotTrunk.X && OnPivotBranch.Y == OnPivotTrunk.Y
			&& OnPivotBranch.Z == OnPivotTrunk.Z,
		"W3.3.F: a vertex AT its pivot has a zero arm, so the level-2 rocking leaves it bit-identical to "
		"the level-1 trunk result (rotation about a zero-length arm is the identity)");

	// The level-2 term engages only above `BranchHeightStart` and is inert below it.
	const FVec3 TipPosition{ 1.2f, 1.0f, 0.6f };
	const FVec3 LowBranch = Maho::FoliageEvaluatePivotWindCpu(Root, FVec3{ TipPosition.X,
			Wind.BranchHeightStart * 0.5f, TipPosition.Z }, Wind.BranchHeightStart * 0.5f, 6.0f, Pivot,
		1.3f, 2u, Wind);
	const FVec3 LowTrunk = Maho::FoliageEvaluatePivotWindCpu(Root, FVec3{ TipPosition.X,
			Wind.BranchHeightStart * 0.5f, TipPosition.Z }, Wind.BranchHeightStart * 0.5f, 6.0f, Pivot,
		1.3f, 1u, Wind);
	Expect(LowBranch.X == LowTrunk.X && LowBranch.Y == LowTrunk.Y && LowBranch.Z == LowTrunk.Z,
		"W3.3.F: below BranchHeightStart the branch level is INERT (a trunk's lower third must not "
		"chatter like a twig)");

	const FVec3 HighBranch = Maho::FoliageEvaluatePivotWindCpu(Root, TipPosition, 1.0f, 6.0f, Pivot,
		1.3f, 2u, Wind);
	const FVec3 HighTrunk = Maho::FoliageEvaluatePivotWindCpu(Root, TipPosition, 1.0f, 6.0f, Pivot,
		1.3f, 1u, Wind);
	const FVec3 BranchDelta{ HighBranch.X - HighTrunk.X, HighBranch.Y - HighTrunk.Y,
		HighBranch.Z - HighTrunk.Z };
	Expect(BranchDelta.LengthSq() > 1.0e-8f,
		"W3.3.F: above BranchHeightStart the branch level really adds a displacement of its own");

	// Two pivots of one tree must not move in lockstep: the per-pivot phase has to matter.
	const FVec3 BranchPhaseA = Maho::FoliageEvaluatePivotWindCpu(Root, TipPosition, 1.0f, 6.0f, Pivot,
		0.0f, 2u, Wind);
	const FVec3 BranchPhaseB = Maho::FoliageEvaluatePivotWindCpu(Root, TipPosition, 1.0f, 6.0f, Pivot,
		3.14159265f, 2u, Wind);
	Expect(BranchPhaseA.X != BranchPhaseB.X || BranchPhaseA.Y != BranchPhaseB.Y
			|| BranchPhaseA.Z != BranchPhaseB.Z,
		"W3.3.F: two pivots with different phases move differently -- without that, a whole canopy "
		"rotates as one rigid plate");

	// Bit-stability: the same arguments twice produce the same bits (the CPU/GPU contract).
	const FVec3 RepeatA = Maho::FoliageEvaluatePivotWindCpu(Root, TipPosition, 0.9f, 4.125f, Pivot,
		2.2f, 2u, Wind);
	const FVec3 RepeatB = Maho::FoliageEvaluatePivotWindCpu(Root, TipPosition, 0.9f, 4.125f, Pivot,
		2.2f, 2u, Wind);
	Expect(RepeatA.X == RepeatB.X && RepeatA.Y == RepeatB.Y && RepeatA.Z == RepeatB.Z,
		"W3.3.F: the wind is a pure function of its arguments (two calls are bit-identical)");

	// ── F. The service surface: clamp + roundtrip + 100% agreement with the reference ─────────────
	FFoliageLodConfig Installed{};
	Installed.Lod0MaxDistance = 20.0f;
	Installed.Lod1MaxDistance = 60.0f;
	Installed.ImpostorMaxDistance = 200.0f;
	Installed.ArchetypeCullDistances[2] = 45.0f;
	Foliage.SetLodConfig(Installed);
	const FFoliageLodConfig InstalledQuery = Foliage.GetLodConfig();
	Expect(InstalledQuery.Lod0MaxDistance == 20.0f && InstalledQuery.Lod1MaxDistance == 60.0f
			&& InstalledQuery.ImpostorMaxDistance == 200.0f
			&& InstalledQuery.ArchetypeCullDistances[2] == 45.0f,
		"W3.3.F: a valid LOD ladder round-trips through the service unchanged");

	FFoliageLodConfig Backwards{};
	Backwards.Lod0MaxDistance = 40.0f;
	Backwards.Lod1MaxDistance = 10.0f;
	Backwards.ImpostorMaxDistance = 5.0f;
	Backwards.Lod0FadeStartRatio = -3.0f;
	Backwards.ArchetypeCullDistances[0] = -12.0f;
	Foliage.SetLodConfig(Backwards);
	const FFoliageLodConfig Clamped = Foliage.GetLodConfig();
	Expect(Clamped.Lod1MaxDistance >= Clamped.Lod0MaxDistance
			&& Clamped.ImpostorMaxDistance >= Clamped.Lod1MaxDistance,
		"W3.3.F: a BACKWARDS ladder is clamped monotonic (a level can never become unreachable)");
	Expect(Clamped.Lod0FadeStartRatio >= 0.05f && Clamped.Lod0FadeStartRatio <= 1.0f,
		"W3.3.F: a negative fade ratio is clamped into the documented band");
	Expect(Clamped.ArchetypeCullDistances[0] == 0.0f,
		"W3.3.F: a negative per-archetype cull distance normalises to 0 == inherit");

	// `SelectLodLevels` must agree with the header reference on every instance.
	Foliage.SetLodConfig(Installed);
	const FFoliageLodConfig Live = Foliage.GetLodConfig();
	std::array<FFoliageLodInstanceInput, 8> Instances{};
	std::array<FFoliageLodInstanceResult, 8> Results{};
	const std::array<float, 8> Distances{ 5.0f, 19.9f, 20.1f, 45.0f, 59.9f, 60.1f, 150.0f, 250.0f };
	for (std::size_t Index = 0; Index < Instances.size(); ++Index)
	{
		Instances[Index].Position = FVec3{ Distances[Index], 0.0f, 0.0f };
		Instances[Index].BoundingRadius = 1.0f;
		Instances[Index].ArchetypeId = (Index == 3u) ? 2u : 0u; // the 45 m archetype
		Instances[Index].SeedHash = static_cast<std::uint32_t>(0x1000u + Index);
	}
	const FVec3 Camera{ 0.0f, 0.0f, 0.0f };
	const std::uint32_t Written = Foliage.SelectLodLevels(Camera,
		std::span<const FFoliageLodInstanceInput>(Instances.data(), Instances.size()),
		std::span<FFoliageLodInstanceResult>(Results.data(), Results.size()));
	Expect(Written == static_cast<std::uint32_t>(Instances.size()),
		"W3.3.F: SelectLodLevels wrote one result per instance");

	bool bAgrees = true;
	for (std::size_t Index = 0; Index < Instances.size(); ++Index)
	{
		const FFoliageLodInstanceResult Reference = Maho::FoliageEvaluateLodCpu(Instances[Index], Camera,
			Live);
		if (Results[Index].Level != Reference.Level || Results[Index].Distance != Reference.Distance
			|| Results[Index].Fade01 != Reference.Fade01
			|| Results[Index].DitherThreshold != Reference.DitherThreshold
			|| Results[Index].bDitherVisible != Reference.bDitherVisible)
		{
			bAgrees = false;
		}
	}
	Expect(bAgrees,
		"W3.3.F: HARD: the DLL's ladder agrees with the header reference on all 8 instances, 100% -- one "
		"expression tree, so a divergence is impossible by construction");

	FFoliagePivotWindConfig Directionless{};
	Directionless.Direction = FVec2{ 0.0f, 0.0f };
	Directionless.TrunkAmplitude = -5.0f;
	Directionless.BranchAmplitude = 99.0f;
	Foliage.SetPivotWindConfig(Directionless);
	const FFoliagePivotWindConfig PivotLive = Foliage.GetPivotWindConfig();
	Expect(PivotLive.Direction.X == 1.0f && PivotLive.Direction.Y == 0.0f,
		"W3.3.F: a zero wind direction normalises to +X (never a NaN from a zero-length divide)");
	Expect(PivotLive.TrunkAmplitude >= 0.0f && PivotLive.BranchAmplitude <= 1.5f,
		"W3.3.F: the wind configuration is clamped into its documented bounds");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// PCGScatter: the declarative graph
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The exclusion splines of the acceptance map: one road polyline and one plaza disc.
[[nodiscard]] inline std::vector<FPCGExclusionSpline> MakeWave3Splines()
{
	FPCGExclusionSpline Road;
	Road.Points = { FVec2{ 20.0f, 30.0f }, FVec2{ 20.0f, 210.0f }, FVec2{ 210.0f, 210.0f } };
	Road.HalfWidth = 6.0f;
	Road.DebugName = "VillageRoad";

	FPCGExclusionSpline Plaza;
	Plaza.Points = { FVec2{ 60.0f, 180.0f } };
	Plaza.HalfWidth = 6.0f;
	Plaza.DebugName = "Plaza";

	std::vector<FPCGExclusionSpline> Splines;
	Splines.push_back(Road);
	Splines.push_back(Plaza);
	return Splines;
}

/// @brief The 12-node acceptance graph (see the header block for the stage list).
///
/// Node indices and their jobs (the numbers are referenced by the assertions, so they are documented
/// here instead of being magic constants at every call site):
///   `0`  SurfaceSampler    -- meadow, 4 m lattice
///   `1`  SurfaceSampler    -- boulders, 9 m lattice
///   `2`  SplineSampler     -- the road + plaza centreline at 0.125 m (a dense cutter set)
///   `3`  SlopeHeightFilter -- meadow rules (slope 0..25 deg, height -40..40 m)
///   `4`  SlopeHeightFilter -- boulder rules (same ranges, its own seed path)
///   `5`  DensityFilter     -- 85% keep
///   `6`  TransformJitter   -- +-1.2 m, +-180 deg yaw, 0.75..1.3 scale
///   `3`  SlopeHeightFilter -- meadow rules on the JITTERED position (slope 0..25 deg, height -40..40 m,
///                             >= 0.5 m above the water plane), i.e. the filter runs after the jitter
///   `7`  Union             -- jittered + filtered meadow + boulders
///   `8`  Difference        -- minus the 6 m road / plaza corridors
///   `9`  PointPrune        -- 2.0 m minimum spacing
///   `10` BoundsModifier    -- the playable rectangle (X <= 200)
///   `11` StaticMeshSpawner -- archetype 7, 0.15 m into the ground, half-aligned to the normal
[[nodiscard]] inline FPCGGraphDesc MakeWave3EcologyGraph()
{
	FPCGGraphDesc Graph;
	Graph.Splines = MakeWave3Splines();

	FPCGGraphNodeDesc Node{};
	Node.NodeType = EPCGNodeType::SurfaceSampler;
	Node.Seed = 11u;
	Node.Spacing = 4.0f;
	Node.EdgeMargin = 6.0f;
	Node.MaxPoints = 40000u;
	Graph.Nodes.push_back(Node);

	Node = FPCGGraphNodeDesc{};
	Node.NodeType = EPCGNodeType::SurfaceSampler;
	Node.Seed = 17u;
	Node.Spacing = 9.0f;
	Node.EdgeMargin = 6.0f;
	Node.MaxPoints = 40000u;
	Graph.Nodes.push_back(Node);

	Node = FPCGGraphNodeDesc{};
	Node.NodeType = EPCGNodeType::SplineSampler;
	Node.Seed = 23u;
	Node.Spacing = 0.125f;
	Node.bAllSplines = true;
	Node.MaxPoints = 40000u;
	Graph.Nodes.push_back(Node);

	for (std::uint32_t Index = 0; Index < 2u; ++Index)
	{
		Node = FPCGGraphNodeDesc{};
		Node.NodeType = EPCGNodeType::SlopeHeightFilter;
		Node.Seed = 31u + Index;
		Node.MinSlopeDeg = 0.0f;
		Node.MaxSlopeDeg = 25.0f;
		Node.MinHeight = -40.0f;
		Node.MaxHeight = 40.0f;
		Node.MinDistanceFromWater = 0.5f;
		Graph.Nodes.push_back(Node);
	}

	Node = FPCGGraphNodeDesc{};
	Node.NodeType = EPCGNodeType::DensityFilter;
	Node.Seed = 41u;
	Node.Density = 0.85f;
	Graph.Nodes.push_back(Node);

	Node = FPCGGraphNodeDesc{};
	Node.NodeType = EPCGNodeType::TransformJitter;
	Node.Seed = 47u;
	Node.JitterMin = FVec3{ -1.2f, -0.1f, -1.2f };
	Node.JitterMax = FVec3{ 1.2f, 0.1f, 1.2f };
	Node.YawJitterDegrees = 180.0f;
	Node.ScaleMin = 0.75f;
	Node.ScaleMax = 1.30f;
	Graph.Nodes.push_back(Node);

	Node = FPCGGraphNodeDesc{};
	Node.NodeType = EPCGNodeType::Union;
	Node.Seed = 53u;
	Node.MergeRadius = 0.75f;
	Graph.Nodes.push_back(Node);

	Node = FPCGGraphNodeDesc{};
	Node.NodeType = EPCGNodeType::Difference;
	Node.Seed = 59u;
	Node.MergeRadius = 6.0f; // == every spline's HalfWidth, so the corridor is carved exactly
	Graph.Nodes.push_back(Node);

	Node = FPCGGraphNodeDesc{};
	Node.NodeType = EPCGNodeType::PointPrune;
	Node.Seed = 61u;
	Node.MinSpacing = 2.0f;
	Graph.Nodes.push_back(Node);

	Node = FPCGGraphNodeDesc{};
	Node.NodeType = EPCGNodeType::BoundsModifier;
	Node.Seed = 67u;
	Node.BoundsMin = FVec3{ -1.0e9f, -1.0e9f, -1.0e9f };
	Node.BoundsMax = FVec3{ 200.0f, 1.0e9f, 1.0e9f };
	Graph.Nodes.push_back(Node);

	Node = FPCGGraphNodeDesc{};
	Node.NodeType = EPCGNodeType::StaticMeshSpawner;
	Node.Seed = 71u;
	Node.ArchetypeId = 7u;
	Node.SinkIntoGround = 0.15f;
	Node.NormalAlign = 0.5f;
	Graph.Nodes.push_back(Node);

	/// Adds one edge (`From -> To:Port`).
	const auto Connect = [&Graph](std::uint32_t FromNode, std::uint32_t ToNode,
		EPCGGraphPortType Port) noexcept
	{
		FPCGGraphEdgeDesc Edge;
		Edge.FromNode = FromNode;
		Edge.ToNode = ToNode;
		Edge.ToPort = Port;
		Graph.Edges.push_back(Edge);
	};

	Connect(0u, 5u, EPCGGraphPortType::Base);
	Connect(1u, 4u, EPCGGraphPortType::Base);
	Connect(5u, 6u, EPCGGraphPortType::Base);
	// The slope / height / water filter runs AFTER the placement jitter (`6 -> 3`), not before it: the
	// jitter displaces a point by up to 1.2 m in XZ, so a point that stood 0.6 m above the water line when
	// it was sampled can end up INSIDE the water once it is moved. Filtering the FINAL position is what
	// makes "no ecology point grows in the water" true of the output, not of an intermediate buffer.
	Connect(6u, 3u, EPCGGraphPortType::Base);
	Connect(3u, 7u, EPCGGraphPortType::Base);
	Connect(4u, 7u, EPCGGraphPortType::Mask);
	Connect(7u, 8u, EPCGGraphPortType::Base);
	Connect(2u, 8u, EPCGGraphPortType::Mask);
	Connect(8u, 9u, EPCGGraphPortType::Base);
	Connect(9u, 10u, EPCGGraphPortType::Base);
	Connect(10u, 11u, EPCGGraphPortType::Base);

	Graph.OutputNode = 11u; // the spawner
	return Graph;
}

/// @brief `true` when `Order` is a real topological order for every edge (the DAG proof).
[[nodiscard]] inline bool Wave3IsTopologicalOrder(const FPCGGraphDesc& Graph,
	std::span<const std::uint32_t> Order)
{
	if (Order.size() != Graph.Nodes.size())
	{
		return false;
	}
	std::vector<std::int32_t> Position(Graph.Nodes.size(), -1);
	for (std::size_t Index = 0; Index < Order.size(); ++Index)
	{
		if (Order[Index] >= Graph.Nodes.size())
		{
			return false;
		}
		Position[Order[Index]] = static_cast<std::int32_t>(Index);
	}
	for (const FPCGGraphEdgeDesc& Edge : Graph.Edges)
	{
		if (Edge.FromNode >= Graph.Nodes.size() || Edge.ToNode >= Graph.Nodes.size())
		{
			return false;
		}
		if (Position[Edge.FromNode] < 0 || Position[Edge.ToNode] < 0
			|| Position[Edge.FromNode] >= Position[Edge.ToNode])
		{
			return false;
		}
	}
	return true;
}

/// @brief `true` when the array is sorted by the documented total order (`X`, `Z`, `SeedHash`).
[[nodiscard]] inline bool Wave3IsSorted(std::span<const FPCGPoint> Points)
{
	for (std::size_t Index = 1; Index < Points.size(); ++Index)
	{
		const FPCGPoint& Previous = Points[Index - 1u];
		const FPCGPoint& Current = Points[Index];
		if (Previous.Position.X > Current.Position.X)
		{
			return false;
		}
		if (Previous.Position.X == Current.Position.X && Previous.Position.Z > Current.Position.Z)
		{
			return false;
		}
		if (Previous.Position.X == Current.Position.X && Previous.Position.Z == Current.Position.Z
			&& Previous.SeedHash > Current.SeedHash)
		{
			return false;
		}
	}
	return true;
}

/// @brief G + H: the 12-node DAG, its filters, the corridors, the bounds and the two-run memcmp.
inline void RunWave3PcgGraph(Maho::IPCGScatterService& Scatter, const FPCGScatterSurfaceView& Surface)
{
	Expect(static_cast<std::uint8_t>(EPCGNodeType::SurfaceSampler) == 0u
			&& static_cast<std::uint8_t>(EPCGNodeType::SplineSampler) == 1u
			&& static_cast<std::uint8_t>(EPCGNodeType::DensityFilter) == 2u
			&& static_cast<std::uint8_t>(EPCGNodeType::SlopeHeightFilter) == 3u
			&& static_cast<std::uint8_t>(EPCGNodeType::BoundsModifier) == 4u
			&& static_cast<std::uint8_t>(EPCGNodeType::Difference) == 5u
			&& static_cast<std::uint8_t>(EPCGNodeType::Union) == 6u
			&& static_cast<std::uint8_t>(EPCGNodeType::TransformJitter) == 7u
			&& static_cast<std::uint8_t>(EPCGNodeType::PointPrune) == 8u
			&& static_cast<std::uint8_t>(EPCGNodeType::StaticMeshSpawner) == 9u,
		"W3.3.P: the ten EPCGNodeType ordinals are frozen 0..9 (a serialised graph carries them)");
	Expect(std::string_view(Maho::ToString(EPCGNodeType::StaticMeshSpawner)) == "StaticMeshSpawner",
		"W3.3.P: ToString names the terminal spawner");

	const FPCGGraphDesc Graph = MakeWave3EcologyGraph();
	Expect(Graph.Nodes.size() == 12u && Graph.Edges.size() == 11u,
		"W3.3.P: the acceptance graph is a 12-node / 11-edge DAG (8+ nodes, as the plan requires)");

	FPCGGraphExecResult First{};
	Expect(Scatter.ExecuteGraph(Graph, Surface, First) && First.bSucceeded,
		"W3.3.P: the 12-node ecology graph executes");
	Expect(First.ErrorType == EPCGGraphErrorType::None && First.NodesEvaluated == 12u,
		"W3.3.P: every node was evaluated and the run reports no error");
	Expect(First.TopologicalOrder.size() == Graph.Nodes.size(),
		"W3.3.P: the engine reports the order it used");
	Expect(Wave3IsTopologicalOrder(Graph, First.TopologicalOrder),
		"W3.3.P: HARD: the reported order is a REAL topological order -- every edge's producer appears "
		"before its consumer (otherwise a filter would read an unfinished buffer)");
	Expect(!First.TopologicalOrder.empty() && First.TopologicalOrder.front() == 0u,
		"W3.3.P: the smallest ready index (0) is emitted first -- ties are broken by declaration order, so "
		"the order is a total function of the graph");

	Expect(First.PointsSampled > 4000u && First.PointsRejected > 0u,
		"W3.3.P: the samplers emitted thousands of candidates and the filters really rejected some (an "
		"empty filter chain would make the acceptance vacuous)");
	Expect(First.Points.size() > 300u && First.Points.size() < 60000u,
		"W3.3.P: the surviving layout is a real ecology (hundreds of points, not thousands of duplicates)");

	std::printf("[W3.3.P] graph: points=%llu sampled=%llu rejected=%llu merged=%llu work=%llu\n",
		static_cast<unsigned long long>(First.Points.size()),
		static_cast<unsigned long long>(First.PointsSampled),
		static_cast<unsigned long long>(First.PointsRejected),
		static_cast<unsigned long long>(First.PointsMerged),
		static_cast<unsigned long long>(First.WorkItems));

	Expect(Wave3IsSorted(std::span<const FPCGPoint>(First.Points.data(), First.Points.size())),
		"W3.3.P: the point array is in the documented total order (X, then Z, then SeedHash)");

	// Every surviving point must honour the filters, re-checked through the service's own SampleSurface
	// (the bilinear / central-difference oracle `ScatterWorld` uses) -- never through the graph's counters.
	std::size_t SlopeViolations = 0u;
	std::size_t HeightViolations = 0u;
	std::size_t WaterViolations = 0u;
	std::size_t OutsideWorld = 0u;
	std::size_t BoundsViolations = 0u;
	std::size_t CorridorViolations = 0u;
	float       WorstCorridor = std::numeric_limits<float>::infinity();
	for (const FPCGPoint& Point : First.Points)
	{
		FPCGScatterSurfaceSample Sample{};
		if (!Scatter.SampleSurface(Surface, Point.Position.X, Point.Position.Z, Sample)
			|| !Sample.bInsideWorld)
		{
			++OutsideWorld;
			continue;
		}
		if (Sample.SlopeDegrees > 25.0f + 1.0e-3f || Sample.SlopeDegrees < -1.0e-3f)
		{
			++SlopeViolations;
		}
		if (Sample.Height < -40.0f - 1.0e-3f || Sample.Height > 40.0f + 1.0e-3f)
		{
			++HeightViolations;
		}
		if (Sample.DistanceFromWater < 0.5f - 1.0e-3f)
		{
			++WaterViolations;
		}
		if (Point.Position.X > 200.0f + 1.0e-3f)
		{
			++BoundsViolations;
		}
		const float Corridor = Wave3DistanceToSplines(Graph.Splines, Point.Position.X, Point.Position.Z);
		WorstCorridor = (std::min)(WorstCorridor, Corridor);
		if (Corridor < 6.0f - 0.2f)
		{
			++CorridorViolations;
		}
	}
	Expect(OutsideWorld == 0u, "W3.3.P: every surviving point is inside the surface rectangle");
	Expect(SlopeViolations == 0u,
		"W3.3.P: HARD: no surviving point stands on a slope past 25 degrees -- the slope/height filter "
		"really pruned the graph, and the pruning is re-measured by an independent surface query");
	Expect(HeightViolations == 0u, "W3.3.P: every surviving point is inside the height range");
	Expect(WaterViolations == 0u, "W3.3.P: every surviving point is at least 0.5 m above the water plane");
	Expect(BoundsViolations == 0u,
		"W3.3.P: the bounds modifier removed everything past X == 200");
	Expect(WorstCorridor > 5.8f,
		"W3.3.P: HARD: no surviving point sits inside the road / plaza corridors -- the spline DIFFERENCE "
		"really carved them, re-measured by this file's own segment-distance oracle");
	Expect(CorridorViolations == 0u, "W3.3.P: the corridor margin holds for every single point");
	std::printf("[W3.3.P] graph: worst corridor distance %.3f m (6.0 m half width)\n",
		static_cast<double>(WorstCorridor));

	// The bounds modifier must have done something: without it the same graph yields MORE points.
	{
		FPCGGraphDesc Unbounded = Graph;
		Unbounded.Nodes[10].BoundsMax = FVec3{ 1.0e9f, 1.0e9f, 1.0e9f };
		FPCGGraphExecResult Result{};
		Expect(Scatter.ExecuteGraph(Unbounded, Surface, Result) && Result.bSucceeded,
			"W3.3.P: the graph also runs with the bounds modifier disabled");
		Expect(Result.Points.size() > First.Points.size(),
			"W3.3.P: removing the bound really ADDS points -- the modifier is a live stage, not a no-op");
	}

	// An UNFILTERED variant must keep more points than the filtered graph (the filters bite).
	{
		FPCGGraphDesc Unfiltered = Graph;
		Unfiltered.Nodes[3].MaxSlopeDeg = 90.0f;
		Unfiltered.Nodes[3].MinHeight = -1.0e9f;
		Unfiltered.Nodes[3].MaxHeight = 1.0e9f;
		Unfiltered.Nodes[3].MinDistanceFromWater = -1.0e9f;
		FPCGGraphExecResult Result{};
		Expect(Scatter.ExecuteGraph(Unfiltered, Surface, Result) && Result.bSucceeded,
			"W3.3.P: the graph also runs with the meadow filter relaxed");
		Expect(Result.Points.size() > First.Points.size(),
			"W3.3.P: relaxing the slope / height / water ranges ADDS points, so the filter block is what "
			"removed them");
	}

	// A Union of two IDENTICAL samplers must collapse to exactly ONE copy. Measured exactly (not
	// statistically): the dedupe rule is what keeps a multi-rule graph from emitting duplicates.
	{
		FPCGGraphDesc Duplicate;
		FPCGGraphNodeDesc Sampler{};
		Sampler.NodeType = EPCGNodeType::SurfaceSampler;
		Sampler.Seed = 5u;
		Sampler.Spacing = 6.0f;
		Sampler.EdgeMargin = 6.0f;
		Duplicate.Nodes.push_back(Sampler);
		Duplicate.Nodes.push_back(Sampler); // the same lattice and the same jitter: identical positions

		FPCGGraphNodeDesc Union{};
		Union.NodeType = EPCGNodeType::Union;
		Union.MergeRadius = 0.1f;
		Duplicate.Nodes.push_back(Union);

		FPCGGraphEdgeDesc Edge;
		Edge.FromNode = 0u;
		Edge.ToNode = 2u;
		Edge.ToPort = EPCGGraphPortType::Base;
		Duplicate.Edges.push_back(Edge);
		Edge.FromNode = 1u;
		Edge.ToNode = 2u;
		Edge.ToPort = EPCGGraphPortType::Mask;
		Duplicate.Edges.push_back(Edge);
		Duplicate.OutputNode = 2u;

		FPCGGraphExecResult UnionResult{};
		Expect(Scatter.ExecuteGraph(Duplicate, Surface, UnionResult) && UnionResult.bSucceeded,
			"W3.3.P: a Union of two identical samplers executes");
		Duplicate.OutputNode = 0u;
		FPCGGraphExecResult SingleResult{};
		Expect(Scatter.ExecuteGraph(Duplicate, Surface, SingleResult) && SingleResult.bSucceeded,
			"W3.3.P: the same graph answers with the raw sampler when the output node is 0");
		Expect(UnionResult.Points.size() == SingleResult.Points.size(),
			"W3.3.P: HARD: the union of two identical point sets has the SAME size as one of them -- "
			"duplicates collapse instead of doubling the prop count");
		Expect(UnionResult.PointsMerged == static_cast<std::uint64_t>(SingleResult.Points.size()),
			"W3.3.P: every one of the mask's points was reported as merged");
	}

	// ── H. Determinism: the same graph twice, byte for byte ─────────────────────────────────────
	FPCGGraphExecResult Second{};
	Expect(Scatter.ExecuteGraph(Graph, Surface, Second) && Second.bSucceeded,
		"W3.3.P: the same graph executes a second time");
	Expect(First.Points.size() == Second.Points.size(),
		"W3.3.P: two runs produce the same point count");
	Expect(First.TopologicalOrder == Second.TopologicalOrder,
		"W3.3.P: two runs produce the same evaluation order (the tie-break is deterministic)");
	bool bBytesIdentical = false;
	if (First.Points.size() == Second.Points.size() && !First.Points.empty())
	{
		bBytesIdentical = std::memcmp(First.Points.data(), Second.Points.data(),
							  First.Points.size() * sizeof(FPCGPoint))
			== 0;
	}
	Expect(bBytesIdentical,
		"W3.3.P: HARD: two executions are MEMCMP-IDENTICAL -- the 48 B points have no indeterminate byte "
		"and every random decision is a pure hash of (node seed, point hash)");
	Expect(First.PointsSampled == Second.PointsSampled && First.PointsRejected == Second.PointsRejected
			&& First.PointsMerged == Second.PointsMerged && First.WorkItems == Second.WorkItems,
		"W3.3.P: the counters are identical too (a different visit order would show up here first)");

	// A rebuilt (but field-for-field equal) description must reproduce the same bytes as well.
	FPCGGraphDesc Rebuilt = MakeWave3EcologyGraph();
	FPCGGraphExecResult Third{};
	Expect(Scatter.ExecuteGraph(Rebuilt, Surface, Third) && Third.bSucceeded,
		"W3.3.P: a rebuilt, equal description executes");
	bool bRebuiltIdentical = Third.Points.size() == First.Points.size() && !First.Points.empty()
		&& std::memcmp(First.Points.data(), Third.Points.data(),
			   First.Points.size() * sizeof(FPCGPoint))
			== 0;
	Expect(bRebuiltIdentical,
		"W3.3.P: a rebuilt description reproduces the identical bytes (determinism is in the data, not in "
		"a cached first run)");
}

/// @brief I: every refusal is typed, leaves no points, and names the offending node.
inline void RunWave3PcgRefusals(Maho::IPCGScatterService& Scatter, const FPCGScatterSurfaceView& Surface)
{
	const FPCGGraphDesc Ecology = MakeWave3EcologyGraph();

	// An empty graph is a declaration mistake, not an empty ecology.
	{
		FPCGGraphDesc Empty;
		FPCGGraphExecResult Result{};
		Expect(!Scatter.ExecuteGraph(Empty, Surface, Result)
				&& Result.ErrorType == EPCGGraphErrorType::EmptyGraph,
			"W3.3.P: an empty graph is REFUSED with EmptyGraph (never a silent empty layout)");
		Expect(Result.Points.empty() && !Result.bSucceeded,
			"W3.3.P: a refused graph leaves no points and reports failure");
	}

	// A cycle: 0 -> 1 -> 2 -> 3 -> (mask of 3) 4 -> back to 3.
	{
		FPCGGraphDesc Cyclic;
		FPCGGraphNodeDesc Sampler{};
		Sampler.NodeType = EPCGNodeType::SurfaceSampler;
		Sampler.Spacing = 8.0f;
		Cyclic.Nodes.push_back(Sampler);

		FPCGGraphNodeDesc Density{};
		Density.NodeType = EPCGNodeType::DensityFilter;
		Density.Density = 0.9f;
		Cyclic.Nodes.push_back(Density);

		FPCGGraphNodeDesc Bounds{};
		Bounds.NodeType = EPCGNodeType::BoundsModifier;
		Cyclic.Nodes.push_back(Bounds);

		FPCGGraphNodeDesc Difference{};
		Difference.NodeType = EPCGNodeType::Difference;
		Cyclic.Nodes.push_back(Difference);

		FPCGGraphNodeDesc Tail{};
		Tail.NodeType = EPCGNodeType::DensityFilter;
		Tail.Density = 0.5f;
		Cyclic.Nodes.push_back(Tail);

		const auto Link = [&Cyclic](std::uint32_t From, std::uint32_t To, EPCGGraphPortType Port)
		{
			FPCGGraphEdgeDesc Edge;
			Edge.FromNode = From;
			Edge.ToNode = To;
			Edge.ToPort = Port;
			Cyclic.Edges.push_back(Edge);
		};
		Link(0u, 1u, EPCGGraphPortType::Base);
		Link(1u, 2u, EPCGGraphPortType::Base);
		Link(2u, 3u, EPCGGraphPortType::Base);
		Link(3u, 4u, EPCGGraphPortType::Base);
		Link(4u, 3u, EPCGGraphPortType::Mask); // closes the loop

		FPCGGraphExecResult Result{};
		Expect(!Scatter.ExecuteGraph(Cyclic, Surface, Result)
				&& Result.ErrorType == EPCGGraphErrorType::CyclicGraph,
			"W3.3.P: HARD: a cyclic graph is REFUSED -- an ecology rule set that feeds itself would "
			"otherwise never terminate");
		Expect(Result.ErrorNodeId == 3u,
			"W3.3.P: the refusal names the smallest node still blocked by the cycle (3), so a tool can "
			"point at the offending node");
		Expect(Result.Points.empty(), "W3.3.P: a cyclic graph produces no points at all");
		Expect(Result.TopologicalOrder.size() == 3u,
			"W3.3.P: the order holds exactly the three nodes the sort did prove before it failed");
	}

	// A self edge is contradictory, not a cycle.
	{
		FPCGGraphDesc SelfEdge = Ecology;
		FPCGGraphEdgeDesc Edge;
		Edge.FromNode = 9u;
		Edge.ToNode = 9u;
		SelfEdge.Edges.push_back(Edge);
		FPCGGraphExecResult Result{};
		Expect(!Scatter.ExecuteGraph(SelfEdge, Surface, Result)
				&& Result.ErrorType == EPCGGraphErrorType::InvalidEdge,
			"W3.3.P: a self edge is refused as InvalidEdge");
	}

	// Two producers into ONE input port is a contradictory declaration.
	{
		FPCGGraphDesc DuplicatePort = Ecology;
		FPCGGraphEdgeDesc Edge;
		Edge.FromNode = 0u;
		Edge.ToNode = 9u;
		Edge.ToPort = EPCGGraphPortType::Base; // node 9 already reads node 8 on that port
		DuplicatePort.Edges.push_back(Edge);
		FPCGGraphExecResult Result{};
		Expect(!Scatter.ExecuteGraph(DuplicatePort, Surface, Result)
				&& Result.ErrorType == EPCGGraphErrorType::InvalidEdge,
			"W3.3.P: two producers into one port is refused as InvalidEdge");
	}

	// An edge into a generator: a sampler takes no input.
	{
		FPCGGraphDesc IntoGenerator = Ecology;
		FPCGGraphEdgeDesc Edge;
		Edge.FromNode = 3u;
		Edge.ToNode = 0u; // node 0 is a SurfaceSampler
		IntoGenerator.Edges.push_back(Edge);
		FPCGGraphExecResult Result{};
		Expect(!Scatter.ExecuteGraph(IntoGenerator, Surface, Result)
				&& Result.ErrorType == EPCGGraphErrorType::InvalidEdge,
			"W3.3.P: an edge into a sampler is refused (a generator has no input port)");
	}

	// An unknown node operation.
	{
		FPCGGraphDesc Unknown = Ecology;
		Unknown.Nodes[4].NodeType = static_cast<EPCGNodeType>(42);
		FPCGGraphExecResult Result{};
		Expect(!Scatter.ExecuteGraph(Unknown, Surface, Result)
				&& Result.ErrorType == EPCGGraphErrorType::InvalidNodeType && Result.ErrorNodeId == 4u,
			"W3.3.P: an unknown node operation is refused and names the node (node 4)");
	}

	// A consumer with no input.
	{
		FPCGGraphDesc Missing;
		FPCGGraphNodeDesc Density{};
		Density.NodeType = EPCGNodeType::DensityFilter;
		Missing.Nodes.push_back(Density);
		FPCGGraphExecResult Result{};
		Expect(!Scatter.ExecuteGraph(Missing, Surface, Result)
				&& Result.ErrorType == EPCGGraphErrorType::MissingInput && Result.ErrorNodeId == 0u,
			"W3.3.P: a filter with no input is refused as MissingInput");
	}

	// A `Difference` with no mask operand.
	{
		FPCGGraphDesc MissingMask;
		FPCGGraphNodeDesc Sampler{};
		Sampler.NodeType = EPCGNodeType::SurfaceSampler;
		MissingMask.Nodes.push_back(Sampler);
		FPCGGraphNodeDesc Difference{};
		Difference.NodeType = EPCGNodeType::Difference;
		MissingMask.Nodes.push_back(Difference);
		FPCGGraphEdgeDesc Edge;
		Edge.FromNode = 0u;
		Edge.ToNode = 1u;
		Edge.ToPort = EPCGGraphPortType::Base;
		MissingMask.Edges.push_back(Edge);
		FPCGGraphExecResult Result{};
		Expect(!Scatter.ExecuteGraph(MissingMask, Surface, Result)
				&& Result.ErrorType == EPCGGraphErrorType::MissingInput && Result.ErrorNodeId == 1u,
			"W3.3.P: a set operator with a missing Mask port is refused (silently treating it as empty "
			"would silently delete nothing)");
	}

	// An output node that does not exist.
	{
		FPCGGraphDesc BadOutput = Ecology;
		BadOutput.OutputNode = 99u;
		FPCGGraphExecResult Result{};
		Expect(!Scatter.ExecuteGraph(BadOutput, Surface, Result)
				&& Result.ErrorType == EPCGGraphErrorType::InvalidOutputNode,
			"W3.3.P: an out-of-range output node is refused");
	}

	// Too many nodes.
	{
		FPCGGraphDesc Huge;
		FPCGGraphNodeDesc Sampler{};
		Sampler.NodeType = EPCGNodeType::SurfaceSampler;
		Sampler.Spacing = 16.0f;
		for (std::uint32_t Index = 0; Index < Maho::KPCGGraphMaxNodes + 1u; ++Index)
		{
			Huge.Nodes.push_back(Sampler);
		}
		FPCGGraphExecResult Result{};
		Expect(!Scatter.ExecuteGraph(Huge, Surface, Result)
				&& Result.ErrorType == EPCGGraphErrorType::TooManyNodes,
			"W3.3.P: a graph past KPCGGraphMaxNodes is refused before a single dispatch");
	}

	// An invalid surface.
	{
		FPCGScatterSurfaceView Broken{};
		FPCGGraphExecResult Result{};
		Expect(!Scatter.ExecuteGraph(Ecology, Broken, Result)
				&& Result.ErrorType == EPCGGraphErrorType::InvalidSurface,
			"W3.3.P: an invalid surface is refused with InvalidSurface");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The entry points
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief W3.3 half 2: the declarative PCG graph (execution, filters, corridors, determinism, refusals).
inline void RunWave3PCGTests()
{
	FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetPCGScatter() == nullptr,
		"W3.3.P: no IPCGScatterService exists before PCGScatter.dll is installed");

	// Environment-independent form of the "zero device dependency" claim.
	const bool bHadRhi = Maho::GetRHI() != nullptr;

	const std::array<std::string_view, 1> Batch{ "PCGScatter" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("PCGScatter"),
		"W3.3.P: InstallBatch installed PCGScatter.dll on its own");
	Expect((Maho::GetRHI() != nullptr) == bHadRhi,
		"W3.3.P: the graph engine has ZERO RHI dependency -- installing PCGScatter.dll brings in no device, "
		"so a cooker or CLI process runs the whole PCG graph");

	Maho::IPCGScatterService* Scatter = Maho::GetPCGScatter();
	Expect(Scatter != nullptr, "W3.3.P: IPCGScatterService resolves across the DLL boundary");
	if (Scatter == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	FWave3SurfaceFixture Fixture = MakeWave3Surface();
	Expect(Fixture.View.IsValid(), "W3.3.P: the acceptance height field is a valid surface view");

	RunWave3PcgGraph(*Scatter, Fixture.View);
	RunWave3PcgRefusals(*Scatter, Fixture.View);

	Modules.UninstallAll();
	Expect(Maho::GetPCGScatter() == nullptr && Modules.InstalledCount() == 0u,
		"W3.3.P: UninstallAll unloaded every plugin and withdrew the service");
}

/// @brief The suite `Main.cpp` calls once, near the end of `main()`.
inline void RunWave3_FoliagePcgTests()
{
	RunWave3FoliageTests();
	std::printf("[W3.3] foliage lod/impostor/pivot wind done\n");
	std::fflush(stdout);

	RunWave3PCGTests();
	std::printf("[W3.3] declarative pcg node graph done\n");
	std::fflush(stdout);
}

} // namespace MahoSandboxWave3
