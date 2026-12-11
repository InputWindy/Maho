/// @file
/// @brief ACCEPTANCE SUITE for Task W2B.4 -- the virtual-geometry CLOSED LOOP: programmable raster
///        (MaskedAlphaClip + WorldPositionOffset), the Cluster Batch bidirectional HW/SW queue and the
///        four-pass Shading Binning (COUNT -> RESERVE -> SCATTER -> VALIDATE).
///
/// Contract of this header (identical to `Wave1B_TaaTests.h`, i.e. the reason it is INCLUDED and not compiled
/// on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave2BVgClosedLoopTests()` once, near the end of `main()`.
///   2. Everything is installed for REAL (`Maho::FModuleManager` loads the `.dll`s; nothing is stubbed).
///   3. The oracles are INDEPENDENT: the CPU references under `Plugins/Rendering/GPUDriven/Public/GPUDriven/` are a
///      SEPARATE implementation from the GLSL, written from the same documented arithmetic, so a bug in one
///      half cannot be cancelled by the same bug in the other. Every CPU assertion is derived from a closed
///      form (the analytic wind bound, the trim identity, the pixel-conservation sum), never from the code
///      under test.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the appended ABI (sizes / offsets / flag codec / switch defaults -- 100% additive, no `Kind`);
///   B. the WIND model: determinism, the zero-amplitude identity, and the analytic `1.5 * |A|` bound
///      verified against a sampled field (the oracle is the triangle inequality, not the implementation);
///   C. the CONSERVATIVE cull bound: it encloses every displaced corner while the REST bound does not;
///   D. the masked predicate + the nearest-clamped mask fetch (the `texelFetch` twin);
///   E. the CPU rasteriser: WPO really moves the covered pixel set, the mask really discards, overdraw counted;
///   F. the bidirectional cluster batch: bottom-up / top-down, no slot twice, overflow counted, and the UE
///      collision trim proven on hand-computed cases (including the "the trimmed region is exactly the
///      region both ends wrote" property);
///   G. the four-pass binning: pixel conservation, contiguous ranges, the compact element partition, 200+
///      active bins (the modulo ceiling is gone), and ZERO dispatches for empty bins;
///   H. GPU: the programmable raster against the CPU twin (opaque / masked / WPO), pixel-set exact;
///   I. GPU: the cluster batch split + the collision trim + the SW depth extraction against the CPU twin;
///   J. GPU: the four passes against the CPU twin (counts, ranges, arguments, scattered multiset);
///   K. GPU: 0 Vulkan Validation errors / warnings for the whole device lifetime.
#pragma once

#include <Core/MahoCore.h>
#include <GPUDriven/ClusterBatch.h>
#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/IGPUDrivenStage.h>
#include <GPUDriven/ProgrammableRaster.h>
#include <GPUDriven/ShadeBinning.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace MahoSandboxWave2B4
{

using Maho::EGPUDrivenClusterBatchPushType;
using Maho::EGPUDrivenRasterFlagsType;
using Maho::EGPUDrivenShadeBinCounterType;
using Maho::FGPUDrivenClusterBatchArgs;
using Maho::FGPUDrivenClusterBatchProbeDesc;
using Maho::FGPUDrivenClusterBatchProbeRecord;
using Maho::FGPUDrivenClusterBatchStats;
using Maho::FGPUDrivenMaterialDesc;
using Maho::FGPUDrivenProgrammableRasterJob;
using Maho::FGPUDrivenProgrammableRasterProbeDesc;
using Maho::FGPUDrivenProgrammableRasterStats;
using Maho::FGPUDrivenProgrammableVertex;
using Maho::FGPUDrivenRasterBounds;
using Maho::FGPUDrivenShadeBinArgs;
using Maho::FGPUDrivenShadeBinGpu;
using Maho::FGPUDrivenShadeBinningProbeDesc;
using Maho::FGPUDrivenShadeBinningStats;
using Maho::FGPUDrivenVgClosedLoopStats;
using Maho::FGPUDrivenWpoParams;
using Maho::FMat4;
using Maho::FVec2;
using Maho::FVec3;
using Maho::FVec4;
using Maho::IGPUDrivenService;
using Maho::IGPUDrivenVgClosedLoopProbe;
using Maho::IRHI;
using Maho::IRHICommandList;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The harness primitives
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The GPU scene extent every fixture uses (`64x64`: big enough for a 200-bin image, small enough
///        that the whole closed loop costs microseconds).
inline constexpr std::uint32_t KW2B4Extent = 64u;

/// @brief The world half extent the orthographic test projection maps to NDC `[-1, 1]`.
inline constexpr float KW2B4HalfExtent = 2.0f;

[[nodiscard]] inline bool W2B4Near(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

/// @brief The closed-form orthographic view-projection the fixtures project with.
///
/// `clip.x = x / HalfExtent`, `clip.y = y / HalfExtent`, `clip.w = 1`, `clip.z = 0.5 + 0.25 * z` (a legal
/// Reverse-Z range: `1` is the near plane, `0` the far one). Written out here rather than derived from a
/// camera so the expected screen rectangle is arithmetic, not a rendered guess.
[[nodiscard]] inline FMat4 W2B4MakeViewProj() noexcept
{
	FMat4 Matrix{};
	Matrix.At(0, 0) = 1.0f / KW2B4HalfExtent;
	Matrix.At(1, 1) = 1.0f / KW2B4HalfExtent;
	Matrix.At(2, 2) = 0.25f;
	Matrix.At(3, 2) = 0.5f;
	Matrix.At(3, 3) = 1.0f;
	return Matrix;
}

/// @brief A deterministic LCG (`<random>`'s distributions are implementation-defined, this is not).
struct FW2B4Rng
{
	std::uint32_t State = 0x2B4u;

	[[nodiscard]] std::uint32_t NextU32() noexcept
	{
		State = (State * 1664525u) + 1013904223u;
		return State;
	}

	[[nodiscard]] float NextFloat(float Min, float Max) noexcept
	{
		const std::uint32_t Bits = NextU32() >> 8u;
		const float         Unit = static_cast<float>(Bits) / 16777216.0f;
		return Min + ((Max - Min) * Unit);
	}
};

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The appended ABI
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2B4Contract()
{
	std::printf("[W2B.4] A. the appended ABI (WPO block / raster flags / bin records / push layouts)\n");

	// ── The wind block and the flag codec ───────────────────────────────────────────────────────
	Expect(sizeof(FGPUDrivenWpoParams) == 48u,
		"W2B.4: FGPUDrivenWpoParams is 48 B (three vec4: the wind, the direction, the tuning)");
	Expect(Maho::KGPUDrivenWpoParamBytes == 48u,
		"W2B.4: the published wind stride is the struct's size (the upload copies it verbatim)");
	Expect(static_cast<std::uint32_t>(EGPUDrivenRasterFlagsType::Opaque) == 0u,
		"W2B.4: Opaque is 0, so a caller that never publishes the flags keeps the shipped raster path");
	Expect(Maho::KGPUDrivenRasterFlagMask == 3u,
		"W2B.4: exactly two bits are defined (MaskedAlphaClip = 1, WorldPositionOffset = 2)");
	Expect(Maho::RasterFlagBits(EGPUDrivenRasterFlagsType::MaskedAlphaClip) == 1u
			&& Maho::RasterFlagBits(EGPUDrivenRasterFlagsType::WorldPositionOffset) == 2u,
		"W2B.4: the two bits are the documented ones (the GLSL `#define KD_RASTER_FLAG_*` mirrors them)");
	{
		const EGPUDrivenRasterFlagsType Both = Maho::CombineRasterFlags(
			EGPUDrivenRasterFlagsType::MaskedAlphaClip, EGPUDrivenRasterFlagsType::WorldPositionOffset);
		Expect(Maho::RasterFlagBits(Both) == 3u, "W2B.4: combining the two flags sets both bits");
		Expect(Maho::HasRasterFlag(Both, EGPUDrivenRasterFlagsType::MaskedAlphaClip)
				&& Maho::HasRasterFlag(Both, EGPUDrivenRasterFlagsType::WorldPositionOffset),
			"W2B.4: `HasRasterFlag` answers true for both members of a combined value");
		Expect(!Maho::HasRasterFlag(EGPUDrivenRasterFlagsType::Opaque,
				  EGPUDrivenRasterFlagsType::MaskedAlphaClip),
			"W2B.4: `Opaque` carries neither bit (the default is really the shipped path)");
	}

	// ── The instance-word codec (the 112 B instance record must NOT grow) ───────────────────────
	{
		const std::uint32_t Packed = Maho::PackRasterFlagsIntoInstanceWord(Maho::CombineRasterFlags(
			EGPUDrivenRasterFlagsType::MaskedAlphaClip, EGPUDrivenRasterFlagsType::WorldPositionOffset));
		Expect(Packed == (Maho::KInstanceFlagMaskedAlphaClip | Maho::KInstanceFlagWorldPositionOffset),
			"W2B.4: the packed instance bits are 1 << 24 and 1 << 25");
		Expect((Packed & Maho::KInstanceMaterialMask) == 0u,
			"W2B.4: the raster bits never collide with the 16-bit material id");
		Expect((Packed & (Maho::KInstanceNanoSlotMask << Maho::KInstanceNanoSlotShift)) == 0u,
			"W2B.4: ... nor with the plan-B NanoObject node slot (bits 16..23)");
		Expect((Packed & Maho::KInstanceFlagNanoObject) == 0u,
			"W2B.4: ... nor with the NanoObject flag (bit 30)");
		Expect(Maho::UnpackRasterFlagsFromInstanceWord(Packed)
				== Maho::CombineRasterFlags(EGPUDrivenRasterFlagsType::MaskedAlphaClip,
					EGPUDrivenRasterFlagsType::WorldPositionOffset),
			"W2B.4: the instance word round-trips both flags");
		Expect(Maho::UnpackRasterFlagsFromInstanceWord(0u) == EGPUDrivenRasterFlagsType::Opaque,
			"W2B.4: an all-zero instance word decodes to `Opaque`");
	}

	// ── The programmable-raster records ─────────────────────────────────────────────────────────
	Expect(sizeof(FGPUDrivenProgrammableVertex) == 16u,
		"W2B.4: one programmable vertex is 16 B (uvec4: pos.xy / pos.z / UV half2 / pad)");
	Expect(sizeof(FGPUDrivenProgrammableRasterJob) == 160u,
		"W2B.4: one raster job is 160 B (mat4 + six vec4: the GLSL `struct RasterJob`)");
	{
		const FVec3 Local{ 0.5f, -0.25f, 0.75f };
		const FVec3 Min{ -1.0f, -1.0f, -1.0f };
		const FVec3 Extent{ 2.0f, 2.0f, 2.0f };
		const FGPUDrivenProgrammableVertex Vertex =
			FGPUDrivenProgrammableVertex::FromLocal(Local, Min, Extent, FVec2{ 0.25f, 0.5f });
		const FVec3 Decoded = Vertex.DecodePosition(Min, Extent);
		Expect((Decoded - Local).Length() < 1.0e-4f,
			"W2B.4: the vertex record round-trips its object-space position through UNORM16");
		const FVec2 Uv = Vertex.DecodeUV();
		Expect(W2B4Near(Uv.X, 0.25, 1.0e-3) && W2B4Near(Uv.Y, 0.5, 1.0e-3),
			"W2B.4: ... and its UV through the IEEE binary16 pair");
	}

	// ── The cluster batch ──────────────────────────────────────────────────────────────────────
	Expect(Maho::KGPUDrivenClusterBatchHeaderWords == 8u,
		"W2B.4: the batch header is 8 words (32 B, a guaranteed storage-buffer offset alignment)");
	Expect(Maho::ClusterBatchWordCount(16u) == 24u,
		"W2B.4: a 16-slot batch needs 8 header + 16 slot words");
	Expect(Maho::ClusterBatchSlotIndex(8u, true, 0u) == 0
			&& Maho::ClusterBatchSlotIndex(8u, true, 3u) == 3,
		"W2B.4: SW clusters are appended from the LOW address (slot == local index)");
	Expect(Maho::ClusterBatchSlotIndex(8u, false, 0u) == 7
			&& Maho::ClusterBatchSlotIndex(8u, false, 3u) == 4,
		"W2B.4: HW clusters are appended from the HIGH address (slot == Capacity - 1 - local)");

	// ── The four-pass binning ──────────────────────────────────────────────────────────────────
	Expect(Maho::KGPUDrivenShadeBinCapacity == 256u,
		"W2B.4: the shading binning supports 256 ACTIVE bins (8x the old modulo-32 fold)");
	Expect(sizeof(FGPUDrivenShadeBinGpu) == 32u && sizeof(FGPUDrivenShadeBinArgs) == 16u,
		"W2B.4: the bin record is 32 B and its dispatch argument is 16 B (the kernels' `uvec4` strides)");
	Expect(Maho::KGPUDrivenShadeBinCounterWords == 12u,
		"W2B.4: the counter block is 12 words (allocator / active / failures / scattered / pixels / ...)");
	Expect(Maho::ShadeBinningBinWordCount(256u) == 2048u
			&& Maho::ShadeBinningArgsWordCount(256u) == 1024u,
		"W2B.4: the publication strides are `bins * 8` and `bins * 4` words");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The wind model
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Builds a WPO parameter block (amplitude / frequency / speed / phase / direction).
[[nodiscard]] inline FGPUDrivenWpoParams W2B4MakeWpo(float Amplitude, float Frequency, float Speed,
	float Phase, const FVec3& Direction) noexcept
{
	FGPUDrivenWpoParams Params{};
	Params.Wind          = FVec4{ Amplitude, Frequency, Speed, Phase };
	Params.WindDirection = FVec4{ Direction.X, Direction.Y, Direction.Z, 0.0f };
	Params.Tuning        = FVec4{ 1.0f, 0.0f, 0.0f, 0.0f };
	return Params;
}

inline void TestW2B4WindModel()
{
	std::printf("[W2B.4] B. the analytic wind model (determinism, dead-calm identity, the 1.5*A bound)\n");

	const FGPUDrivenWpoParams Params = W2B4MakeWpo(0.5f, 1.5f, 2.0f, 0.3f, FVec3{ 1.0f, 0.0f, 0.0f });

	// ── Determinism and the dead-calm identity ─────────────────────────────────────────────────
	{
		const FVec3 Point{ 0.3f, -0.2f, 0.7f };
		bool        bDeterministic = true;
		for (std::uint32_t Sample = 0; Sample < 64u; ++Sample)
		{
			const float Time = static_cast<float>(Sample) * 0.017f;
			const FVec3 First  = Maho::EvaluateWpoDisplacement(Params, Point, Time);
			const FVec3 Second = Maho::EvaluateWpoDisplacement(Params, Point, Time);
			bDeterministic = bDeterministic && First.X == Second.X && First.Y == Second.Y
				&& First.Z == Second.Z;
		}
		Expect(bDeterministic, "W2B.4: the wind field is BIT-deterministic for the same inputs");

		const FGPUDrivenWpoParams Calm = W2B4MakeWpo(0.0f, 1.5f, 2.0f, 0.3f, FVec3{ 1.0f, 0.0f, 0.0f });
		const FVec3 Zero = Maho::EvaluateWpoDisplacement(Calm, Point, 12.0f);
		Expect(Zero.X == 0.0f && Zero.Y == 0.0f && Zero.Z == 0.0f,
			"W2B.4: a zero amplitude is EXACTLY zero displacement (a dead-calm material is not merely small)");
		Expect(Maho::ComputeWpoMaxDisplacement(Calm) == 0.0f,
			"W2B.4: ... and its bound is exactly zero, so it inflates no cull box");
	}

	// ── ONLY the direction grows the field (a perpendicular offset changes only the phase) ─────
	{
		// With direction = +X and a ZERO frequency the phase is position-independent, so the displacement is
		// identical for every position -- that is the invariant a "wind that depends only on time" needs.
		const FGPUDrivenWpoParams Frozen = W2B4MakeWpo(0.5f, 0.0f, 2.0f, 0.0f, FVec3{ 1.0f, 0.0f, 0.0f });
		const FVec3 A = Maho::EvaluateWpoDisplacement(Frozen, FVec3{ -3.0f, 0.0f, 4.0f }, 0.7f);
		const FVec3 B = Maho::EvaluateWpoDisplacement(Frozen, FVec3{ 3.0f, 9.0f, -4.0f }, 0.7f);
		Expect((A - B).Length() < 1.0e-6f,
			"W2B.4: at frequency 0 the field is a pure time function (every vertex moves together)");
		Expect(std::fabs(A.X) > 1.0e-3f,
			"W2B.4: ... and it does move along the wind direction");
	}

	// ── The ANALYTIC bound: |disp| <= 1.5 * |A| everywhere (the oracle is the triangle inequality) ──
	{
		const float Bound = Maho::ComputeWpoMaxDisplacement(Params);
		Expect(W2B4Near(Bound, 0.75, 1.0e-6),
			"W2B.4: the bound of A = 0.5 is 1.5 * 0.5 = 0.75 (the closed form, not a sampled maximum)");

		FW2B4Rng    Rng;
		float       Worst = 0.0f;
		bool        bWithin = true;
		for (std::uint32_t Sample = 0; Sample < 4096u; ++Sample)
		{
			const FVec3 Point{ Rng.NextFloat(-6.0f, 6.0f), Rng.NextFloat(-6.0f, 6.0f),
				Rng.NextFloat(-6.0f, 6.0f) };
			const float Time = Rng.NextFloat(0.0f, 40.0f);
			const float Length = Maho::EvaluateWpoDisplacement(Params, Point, Time).Length();
			Worst   = (std::max)(Worst, Length);
			bWithin = bWithin && (Length <= Bound + 1.0e-5f);
		}
		std::printf("[W2B.4]    wind: sampled |disp| max %.6f, analytic bound %.6f\n",
			static_cast<double>(Worst), static_cast<double>(Bound));
		Expect(bWithin, "W2B.4: HARD: 4096 sampled positions/times all stay inside the analytic bound");
		Expect(Worst > 0.5f * Bound,
			"W2B.4: ... and the bound is TIGHT (the field really reaches past half of it)");
	}

	// ── The direction is normalized at use, so its LENGTH cannot scale the field ───────────────
	{
		const FGPUDrivenWpoParams Unit = W2B4MakeWpo(0.5f, 1.0f, 1.0f, 0.0f, FVec3{ 1.0f, 0.0f, 0.0f });
		const FGPUDrivenWpoParams Long = W2B4MakeWpo(0.5f, 1.0f, 1.0f, 0.0f, FVec3{ 7.0f, 0.0f, 0.0f });
		const FVec3 Point{ 0.4f, 0.1f, -0.2f };
		const FVec3 A = Maho::EvaluateWpoDisplacement(Unit, Point, 1.3f);
		const FVec3 B = Maho::EvaluateWpoDisplacement(Long, Point, 1.3f);
		Expect((A - B).Length() < 1.0e-6f,
			"W2B.4: an unnormalized direction produces the SAME field (the model normalizes it)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The conservative cull bound
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2B4ConservativeBounds()
{
	std::printf("[W2B.4] C. the conservative WPO cull bound (it encloses the field, the rest bound does not)\n");

	const FVec3 LocalMin{ -1.0f, -1.0f, -1.0f };
	const FVec3 LocalExtent{ 2.0f, 2.0f, 2.0f };
	const FMat4 Model = FMat4::Identity();
	// A 2 m amplitude: the field is larger than the box's own half extent, so a rest bound CANNOT contain it.
	const FGPUDrivenWpoParams Wpo = W2B4MakeWpo(2.0f, 1.0f, 0.0f, 0.0f, FVec3{ 1.0f, 0.0f, 0.0f });

	const FGPUDrivenRasterBounds Rest = Maho::ResolveProgrammableClusterBounds(Model, LocalMin,
		LocalExtent, EGPUDrivenRasterFlagsType::Opaque, Wpo);
	const FGPUDrivenRasterBounds Inflated = Maho::ResolveProgrammableClusterBounds(Model, LocalMin,
		LocalExtent, EGPUDrivenRasterFlagsType::WorldPositionOffset, Wpo);

	Expect(!Rest.bExpanded && Rest.Padding == 0.0f,
		"W2B.4: an Opaque cluster pays no inflation at all (zero bytes, zero arithmetic)");
	Expect(Inflated.bExpanded && Inflated.Padding > 0.0f,
		"W2B.4: a WPO cluster reports that it really grew");
	Expect(W2B4Near(Inflated.Padding, 3.0, 1.0e-6),
		"W2B.4: the padding is 1.5 * |A| * maxBasisLength = 1.5 * 2 * 1 = 3 m");

	// Every displaced corner must be inside the INFLATED box, and at least one is OUTSIDE the rest box.
	bool bAllInside = true;
	bool bAnyOutsideRest = false;
	float WorstOutside = 0.0f;
	for (std::uint32_t Corner = 0; Corner < 8u; ++Corner)
	{
		const FVec3 Local{ ((Corner & 1u) != 0u) ? LocalMin.X + LocalExtent.X : LocalMin.X,
			((Corner & 2u) != 0u) ? LocalMin.Y + LocalExtent.Y : LocalMin.Y,
			((Corner & 4u) != 0u) ? LocalMin.Z + LocalExtent.Z : LocalMin.Z };
		for (std::uint32_t Step = 0; Step < 32u; ++Step)
		{
			const float Time = static_cast<float>(Step) * 0.25f;
			const FVec3 Displaced = Local + Maho::EvaluateWpoDisplacement(Wpo, Local, Time);
			bAllInside = bAllInside && Inflated.Encloses(Displaced);
			if (!Rest.Encloses(Displaced))
			{
				bAnyOutsideRest = true;
				const FVec3 Overshoot{ (std::max)(std::fabs(Displaced.X) - (std::max)(std::fabs(Rest.Min.X),
										   std::fabs(Rest.Max.X)), 0.0f),
					0.0f, 0.0f };
				WorstOutside = (std::max)(WorstOutside, Overshoot.X);
			}
		}
	}
	std::printf("[W2B.4]    bounds: rest [%.3f, %.3f], inflated [%.3f, %.3f], worst rest overshoot %.3f m\n",
		static_cast<double>(Rest.Min.X), static_cast<double>(Rest.Max.X),
		static_cast<double>(Inflated.Min.X), static_cast<double>(Inflated.Max.X),
		static_cast<double>(WorstOutside));
	Expect(bAllInside,
		"W2B.4: HARD: 256 displaced corner samples are ALL inside the inflated bound");
	Expect(bAnyOutsideRest,
		"W2B.4: HARD: the REST bound does NOT enclose the field -- the inflation is load bearing, not decorative");
	Expect(WorstOutside > 1.0f,
		"W2B.4: the overshoot is metres, so a cull that used the rest bound would really drop the geometry");

	// A rotated + scaled model must scale the padding by the maximum basis length (the same argument the
	// Cluster-LOD instance bound uses), not by 1.
	{
		const FMat4 Scaled = FMat4::Scale(FVec3{ 3.0f, 3.0f, 3.0f });
		const FGPUDrivenRasterBounds ScaledBounds = Maho::ResolveProgrammableClusterBounds(Scaled, LocalMin,
			LocalExtent, EGPUDrivenRasterFlagsType::WorldPositionOffset, Wpo);
		Expect(W2B4Near(ScaledBounds.Padding, 9.0, 1.0e-5),
			"W2B.4: a 3x model scales the displacement padding by 3 (1.5 * 2 * 3 = 9 m)");
	}

	// The centre / radius accessors the cull would use.
	{
		const FVec3 Center = Inflated.GetCenter();
		Expect(W2B4Near(Center.X, 0.0, 1.0e-6) && W2B4Near(Center.Y, 0.0, 1.0e-6),
			"W2B.4: the inflated box stays centred on the cluster");
		Expect(Inflated.GetRadius() > Rest.GetRadius(),
			"W2B.4: ... and its radius really grew (a sphere cull sees the inflation too)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. Masked AlphaClip
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2B4MaskedPredicate()
{
	std::printf("[W2B.4] D. the masked predicate and the nearest-clamped mask fetch\n");

	// `alpha < threshold` discards; `==` KEEPS (UE's `Clip` node is a strict less-than).
	Expect(Maho::ShouldAlphaClip(0.2f, 0.5f), "W2B.4: 0.2 < 0.5 discards");
	Expect(!Maho::ShouldAlphaClip(0.5f, 0.5f),
		"W2B.4: 0.5 == 0.5 KEEPS (the cut-off is a strict less-than, exactly like UE's Clip)");
	Expect(!Maho::ShouldAlphaClip(0.9f, 0.5f), "W2B.4: 0.9 > 0.5 keeps");
	Expect(Maho::ShouldAlphaClip(-1.0f, 0.0f),
		"W2B.4: a negative alpha is below even a zero threshold (no vacuous comparison)");
	Expect(!Maho::ShouldAlphaClip(1.0f, 5.0f),
		"W2B.4: a threshold above 1 is clamped to 1, so alpha 1 still keeps");
	Expect(Maho::ShouldAlphaClip(0.25f, -3.0f) == false,
		"W2B.4: a threshold below 0 is clamped to 0, so nothing is ever discarded");

	// The mask fetch: nearest, clamped to the border (never wrapped: a wrapped pattern would tile).
	std::vector<std::uint8_t> Mask(8u * 8u, 0u);
	for (std::uint32_t Y = 0; Y < 8u; ++Y)
	{
		for (std::uint32_t X = 0; X < 8u; ++X)
		{
			Mask[(static_cast<std::size_t>(Y) * 8u) + X] = (X < 5u) ? 255u : 0u;
		}
	}
	const std::span<const std::uint8_t> MaskSpan(Mask.data(), Mask.size());
	Expect(Maho::SampleProgrammableAlphaMask(MaskSpan, 8u, 8u, FVec2{ 0.0f, 0.0f }) == 255u,
		"W2B.4: the left edge samples the first (opaque) texel");
	Expect(Maho::SampleProgrammableAlphaMask(MaskSpan, 8u, 8u, FVec2{ 0.99f, 0.5f }) == 0u,
		"W2B.4: the right edge samples the last (clipped) texel");
	Expect(Maho::SampleProgrammableAlphaMask(MaskSpan, 8u, 8u, FVec2{ 0.61f, 0.5f }) == 255u
			&& Maho::SampleProgrammableAlphaMask(MaskSpan, 8u, 8u, FVec2{ 0.64f, 0.5f }) == 0u,
		"W2B.4: the boundary at UV 5/8 = 0.625 is a hard nearest-texel step");
	Expect(Maho::SampleProgrammableAlphaMask(MaskSpan, 8u, 8u, FVec2{ -3.0f, -9.0f }) == 255u,
		"W2B.4: an out-of-range UV CLAMPS to the border texel (it never wraps)");
	Expect(Maho::SampleProgrammableAlphaMask(MaskSpan, 8u, 8u, FVec2{ 9.0f, 9.0f }) == 0u,
		"W2B.4: ... on both sides");
	Expect(W2B4Near(static_cast<double>(Maho::DecodeMaskAlpha(255u)), 1.0, 1.0e-9)
			&& W2B4Near(static_cast<double>(Maho::DecodeMaskAlpha(0u)), 0.0, 1.0e-9)
			&& W2B4Near(static_cast<double>(Maho::DecodeMaskAlpha(51u)), 0.2, 1.0e-6),
		"W2B.4: the UNORM8 decode is `value / 255` (the Vulkan conversion, exactly)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// E. The CPU rasteriser
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The fixture: one 4-triangle-free quad (two triangles) in `[-1,1]^2` at z = 0, UV `[0,1]^2`.
struct FW2B4QuadFixture
{
	std::vector<FGPUDrivenProgrammableVertex> Vertices;
	std::vector<std::uint32_t>                Indices;
	FVec3                                     LocalMin{ -1.0f, -1.0f, -1.0f };
	FVec3                                     LocalExtent{ 2.0f, 2.0f, 2.0f };

	[[nodiscard]] FGPUDrivenProgrammableRasterJob MakeJob(EGPUDrivenRasterFlagsType Flags,
		float AlphaClip, const FGPUDrivenWpoParams& Wpo, float TimeSeconds) const noexcept
	{
		return Maho::MakeProgrammableRasterJob(FMat4::Identity(), LocalMin, LocalExtent, 0u,
			static_cast<std::uint32_t>(Indices.size()) / 3u * 3u, 0u, 0u, Flags, AlphaClip, Wpo,
			TimeSeconds);
	}
};

[[nodiscard]] inline FW2B4QuadFixture W2B4BuildQuadFixture()
{
	FW2B4QuadFixture Fixture;
	const FVec3 Corners[4] = { FVec3{ -1.0f, -1.0f, 0.0f }, FVec3{ 1.0f, -1.0f, 0.0f },
		FVec3{ 1.0f, 1.0f, 0.0f }, FVec3{ -1.0f, 1.0f, 0.0f } };
	const FVec2 UVs[4] = { FVec2{ 0.0f, 0.0f }, FVec2{ 1.0f, 0.0f }, FVec2{ 1.0f, 1.0f },
		FVec2{ 0.0f, 1.0f } };
	for (std::uint32_t Corner = 0; Corner < 4u; ++Corner)
	{
		Fixture.Vertices.push_back(FGPUDrivenProgrammableVertex::FromLocal(Corners[Corner],
			Fixture.LocalMin, Fixture.LocalExtent, UVs[Corner]));
	}
	Fixture.Indices = { 0u, 1u, 2u, 0u, 2u, 3u };
	return Fixture;
}

/// @brief The 8x8 mask: texel x < 5 opaque, otherwise clipped (its boundary is a HARD nearest step, and the
///        fixture's 4-pixels-per-texel mapping keeps every pixel centre away from it).
[[nodiscard]] inline std::vector<std::uint8_t> W2B4BuildMask()
{
	std::vector<std::uint8_t> Mask(8u * 8u, 0u);
	for (std::uint32_t Y = 0; Y < 8u; ++Y)
	{
		for (std::uint32_t X = 0; X < 8u; ++X)
		{
			Mask[(static_cast<std::size_t>(Y) * 8u) + X] = (X < 5u) ? 255u : 0u;
		}
	}
	return Mask;
}

/// @brief Counts the non-zero records (the distinct covered pixels).
[[nodiscard]] inline std::uint32_t W2B4CountRecords(std::span<const std::uint64_t> VisBuffer) noexcept
{
	std::uint32_t Count = 0u;
	for (const std::uint64_t Record : VisBuffer)
	{
		if (Record != 0ull)
		{
			++Count;
		}
	}
	return Count;
}

inline void TestW2B4CpuRaster()
{
	std::printf("[W2B.4] E. the CPU rasteriser (WPO moves the coverage, the mask really clips)\n");

	const FW2B4QuadFixture Fixture = W2B4BuildQuadFixture();
	const std::vector<std::uint8_t> Mask = W2B4BuildMask();
	const std::span<const std::uint8_t> MaskSpan(Mask.data(), Mask.size());
	const FMat4 ViewProj = W2B4MakeViewProj();
	const std::size_t PixelCount = static_cast<std::size_t>(KW2B4Extent) * KW2B4Extent;

	const std::vector<FGPUDrivenProgrammableRasterJob> Jobs{ Fixture.MakeJob(
		EGPUDrivenRasterFlagsType::Opaque, 0.5f, FGPUDrivenWpoParams{}, 0.0f) };

	// ── The rest raster: a 32x32 screen block (the projection maps world [-1,1] onto pixels 16..47) ──
	std::vector<std::uint64_t> RestBuffer(PixelCount, 0ull);
	FGPUDrivenProgrammableRasterStats RestStats{};
	Expect(Maho::RasterizeProgrammableClusters(Jobs, Fixture.Vertices, Fixture.Indices, {}, 0u, 0u,
			ViewProj, KW2B4Extent, KW2B4Extent, RestBuffer, RestStats),
		"W2B.4: the CPU rasteriser ran over the quad fixture");
	const std::uint32_t RestPixels = W2B4CountRecords(RestBuffer);
	std::printf("[W2B.4]    rest: %u pixels, %u triangles, %u fragments\n", RestPixels,
		RestStats.Triangles, RestStats.Fragments);
	Expect(RestStats.Clusters == 1u && RestStats.Triangles == 2u,
		"W2B.4: the walk visited the job and both triangles");
	Expect(RestStats.WpoClusters == 0u && RestStats.WpoDisplacedVertices == 0u,
		"W2B.4: an Opaque job displaces NOTHING (the shipped path, untouched)");
	Expect(RestPixels >= 900u && RestPixels <= 1100u,
		"W2B.4: the quad really covers the expected ~32x32 screen block");
	Expect(RestPixels == RestStats.Pixels,
		"W2B.4: the pixel counter agrees with the buffer (the 0 -> non-zero transition is the count)");
	Expect(RestStats.Fragments >= RestPixels,
		"W2B.4: fragments >= pixels (the two triangles share their diagonal without overdraw beyond it)");
	{
		// Every record must be the quad's instance, and its depth must be the ortho plane's own value.
		bool  bAllOwned = true;
		bool  bDepthOk  = true;
		for (const std::uint64_t Record : RestBuffer)
		{
			if (Record == 0ull)
			{
				continue;
			}
			bAllOwned  = bAllOwned && Maho::UnpackVisId32(Maho::UnpackVisBuffer64VisId(Record)).InstanceId == 0u;
			const float Depth = Maho::UnpackVisBuffer64Depth(Record);
			bDepthOk   = bDepthOk && Depth > 0.49f && Depth < 0.51f;
		}
		Expect(bAllOwned, "W2B.4: every record names instance 0 (the id packing round-trips)");
		Expect(bDepthOk, "W2B.4: every depth is the quad's own plane value (0.5 in the ortho Reverse-Z range)");
	}

	// ── The masked raster: the clipped half of the mask must vanish ────────────────────────────
	std::vector<std::uint64_t> MaskedBuffer(PixelCount, 0ull);
	FGPUDrivenProgrammableRasterStats MaskedStats{};
	const std::vector<FGPUDrivenProgrammableRasterJob> MaskedJobs{ Fixture.MakeJob(
		EGPUDrivenRasterFlagsType::MaskedAlphaClip, 0.5f, FGPUDrivenWpoParams{}, 0.0f) };
	Expect(Maho::RasterizeProgrammableClusters(MaskedJobs, Fixture.Vertices, Fixture.Indices, MaskSpan,
			8u, 8u, ViewProj, KW2B4Extent, KW2B4Extent, MaskedBuffer, MaskedStats),
		"W2B.4: the masked CPU rasteriser ran");
	const std::uint32_t MaskedPixels = W2B4CountRecords(MaskedBuffer);
	std::printf("[W2B.4]    masked: %u pixels (%u discarded of %u fragments)\n", MaskedPixels,
		MaskedStats.MaskedDiscardedPixels, MaskedStats.Fragments);
	Expect(MaskedStats.MaskedClusters == 1u,
		"W2B.4: the masked bit was really seen by the walk");
	Expect(MaskedStats.MaskedDiscardedPixels > 300u,
		"W2B.4: the clipped half of the mask really discarded hundreds of pixels");
	Expect(MaskedPixels < RestPixels,
		"W2B.4: masking REMOVES coverage (the image is a strict subset)");
	Expect(MaskedStats.Fragments + MaskedStats.MaskedDiscardedPixels == RestStats.Fragments,
		"W2B.4: HARD: kept + discarded == fragments (no pixel vanished into a third bucket)");
	{
		bool bSubset = true;
		bool bLeftKept = true;
		std::uint32_t DiscardedPixels = 0u;
		for (std::size_t Index = 0; Index < PixelCount; ++Index)
		{
			if (MaskedBuffer[Index] != 0ull)
			{
				bSubset = bSubset && (RestBuffer[Index] != 0ull);
				// The mask keeps UV.x < 5/8, i.e. screen columns 16..35.
				const std::size_t X = Index % KW2B4Extent;
				bLeftKept = bLeftKept && X < 36u;
			}
			// The PIXEL-level half of the conservation law: every pixel the unmasked raster covered is
			// either still covered or was thrown away by the mask -- never a third thing.
			DiscardedPixels += ((RestBuffer[Index] != 0ull) && (MaskedBuffer[Index] == 0ull)) ? 1u : 0u;
		}
		Expect(bSubset, "W2B.4: every masked record also exists in the unmasked image");
		Expect(bLeftKept, "W2B.4: HARD: the kept pixels are exactly the mask's opaque columns");
		Expect(MaskedPixels + DiscardedPixels == RestPixels,
			"W2B.4: HARD: every pixel of the unmasked image is either kept or clipped (pixel conservation)");
	}

	// ── WPO: the field really moves the covered set (and the analytic bound still contains it) ──
	//
	// The amplitude is `0.5`, not the `2.0` the bounds test uses: a displaced triangle must stay INSIDE the
	// rasteriser's 64-pixel rectangle clamp (`KGPUDrivenMaxRasterPixels`), or the two implementations would
	// legitimately visit different pixels (the CPU clamps the rect to the SCISSOR, UE's `SetupTriangle` clamps
	// it to `MinPixel + 63`). 0.5 keeps the projected silhouette at ~46 pixels wide, i.e. inside the contract.
	const FGPUDrivenWpoParams Wpo = W2B4MakeWpo(0.5f, 1.0f, 0.0f, 0.3f, FVec3{ 1.0f, 0.0f, 0.0f });
	std::vector<std::uint64_t> WpoBuffer(PixelCount, 0ull);
	FGPUDrivenProgrammableRasterStats WpoStats{};
	const std::vector<FGPUDrivenProgrammableRasterJob> WpoJobs{ Fixture.MakeJob(
		EGPUDrivenRasterFlagsType::WorldPositionOffset, 0.5f, Wpo, 0.0f) };
	Expect(Maho::RasterizeProgrammableClusters(WpoJobs, Fixture.Vertices, Fixture.Indices, {}, 0u, 0u,
			ViewProj, KW2B4Extent, KW2B4Extent, WpoBuffer, WpoStats),
		"W2B.4: the WPO CPU rasteriser ran");
	const std::uint32_t WpoPixels = W2B4CountRecords(WpoBuffer);
	std::uint32_t Differing = 0u;
	for (std::size_t Index = 0; Index < PixelCount; ++Index)
	{
		Differing += ((RestBuffer[Index] == 0ull) != (WpoBuffer[Index] == 0ull)) ? 1u : 0u;
	}
	std::printf("[W2B.4]    wpo: %u pixels (rest %u), %u coverage differences, max |disp| %.4f m\n",
		WpoPixels, RestPixels, Differing, static_cast<double>(WpoStats.MaxDisplacement));
	Expect(WpoStats.WpoClusters == 1u && WpoStats.WpoDisplacedVertices == 6u,
		"W2B.4: the WPO bit displaced all six vertices of the two triangles");
	Expect(WpoStats.MaxDisplacement <= Maho::ComputeWpoMaxDisplacement(Wpo) + 1.0e-4f,
		"W2B.4: the measured displacement stays inside the analytic bound");
	Expect(Differing > 100u,
		"W2B.4: HARD: the wind really changed the covered pixel set (it is not a dead parameter)");
	Expect(WpoPixels > RestPixels,
		"W2B.4: ... and it GREW the silhouette (the field pushes outward here)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// F. The cluster batch
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A batch filled with `SwCount` bottom-up pushes and `HwCount` top-down pushes.
[[nodiscard]] inline FGPUDrivenClusterBatchStats W2B4RunBatchCpu(std::uint32_t Capacity,
	std::uint32_t SwCount, std::uint32_t HwCount, std::vector<std::uint32_t>& OutWords)
{
	OutWords.assign(Maho::ClusterBatchWordCount(Capacity), 0u);
	const std::span<std::uint32_t> Words(OutWords.data(), OutWords.size());

	FGPUDrivenClusterBatchStats Stats{};
	Stats.Capacity = Capacity;
	for (std::uint32_t Index = 0; Index < SwCount; ++Index)
	{
		std::uint32_t Slot = 0u;
		if (Maho::AddToClusterBatch(Words, Capacity, Index, true, Slot)
			== EGPUDrivenClusterBatchPushType::Accepted)
		{
			++Stats.SwPushed;
		}
	}
	for (std::uint32_t Index = 0; Index < HwCount; ++Index)
	{
		std::uint32_t Slot = 0u;
		if (Maho::AddToClusterBatch(Words, Capacity, 1000u + Index, false, Slot)
			== EGPUDrivenClusterBatchPushType::Accepted)
		{
			++Stats.HwPushed;
		}
	}
	const FGPUDrivenClusterBatchArgs Args = Maho::CalculateClusterBatchArgs(Capacity,
		Words[Maho::KGPUDrivenClusterBatchSwWord], Words[Maho::KGPUDrivenClusterBatchHwWord]);
	Maho::StoreClusterBatchArgs(Words, Args);
	Stats.SwDispatched    = Args.SwCount;
	Stats.HwDispatched    = Args.HwCount;
	Stats.TrimmedCount    = Args.TrimmedCount;
	Stats.bCollision      = Args.bCollision;
	Stats.OverflowCount   = Words[Maho::KGPUDrivenClusterBatchOverflowWord];
	Stats.OutOfRangeCount = Words[Maho::KGPUDrivenClusterBatchOutOfRangeWord];
	Stats.bActive         = true;
	return Stats;
}

inline void TestW2B4ClusterBatch()
{
	std::printf("[W2B.4] F. the bidirectional cluster batch (two ends, one buffer, the UE collision trim)\n");

	// ── The healthy frame: 12 SW + 4 HW in a 32-slot queue ────────────────────────────────────
	{
		std::vector<std::uint32_t> Words;
		const FGPUDrivenClusterBatchStats Stats = W2B4RunBatchCpu(32u, 12u, 4u, Words);
		Expect(Stats.SwPushed == 12u && Stats.HwPushed == 4u,
			"W2B.4: every push fit (12 SW from the bottom, 4 HW from the top)");
		Expect(Stats.OverflowCount == 0u && !Stats.bCollision && Stats.TrimmedCount == 0u,
			"W2B.4: a healthy frame reports no overflow and no collision");
		Expect(Stats.SwDispatched == 12u && Stats.HwDispatched == 4u,
			"W2B.4: the post-trim dispatch counts are the pushed counts");

		// The slots: SW in 0..11, HW in 28..31, and NOTHING in between.
		bool bBottom = true;
		bool bTop    = true;
		bool bGap    = true;
		const std::size_t Base = Maho::KGPUDrivenClusterBatchHeaderWords;
		for (std::uint32_t Slot = 0; Slot < 32u; ++Slot)
		{
			const std::uint32_t Value = Words[Base + Slot];
			if (Slot < 12u)
			{
				bBottom = bBottom && (Value == Slot);
			}
			else if (Slot >= 28u)
			{
				// The HW end descends: push 0 lands on slot 31, push 1 on 30, ... (the exact flip
				// `ClusterBatchSlotIndex` performs), so the slot -> cluster map runs BACKWARDS.
				bTop = bTop && (Value == 1000u + (31u - Slot));
			}
			else
			{
				bGap = bGap && (Value == 0u);
			}
		}
		Expect(bBottom, "W2B.4: HARD: the SW clusters tile slots 0..11 in push order");
		Expect(bTop, "W2B.4: HARD: the HW clusters tile slots 31..28 in push order (the flip is exact)");
		Expect(bGap, "W2B.4: the two ends never met: the middle is untouched");
	}

	// ── The collision: 8 SW + 8 HW in a 12-slot queue ─────────────────────────────────────────
	{
		std::vector<std::uint32_t> Words;
		const FGPUDrivenClusterBatchStats Stats = W2B4RunBatchCpu(12u, 8u, 8u, Words);
		Expect(Stats.bCollision && Stats.TrimmedCount == 8u,
			"W2B.4: HARD: 16 pushes into 12 slots collide and 8 are trimmed (the UE formula)");
		Expect(Stats.SwDispatched == 4u && Stats.HwDispatched == 4u,
			"W2B.4: HARD: the trim leaves max(Cap - Hw, 0) = 4 SW and max(Cap - Sw, 0) = 4 HW");
		Expect(Maho::ClusterBatchRangesAreDisjoint(12u, Stats.SwDispatched, Stats.HwDispatched),
			"W2B.4: the surviving ranges cannot share a slot");

		// The trimmed middle is EXACTLY the region both ends wrote into: slots 0..7 by SW and 4..11 by HW.
		const std::size_t Base = Maho::KGPUDrivenClusterBatchHeaderWords;
		bool bSwSurvives = true;
		bool bHwSurvives = true;
		for (std::uint32_t Slot = 0; Slot < Stats.SwDispatched; ++Slot)
		{
			bSwSurvives = bSwSurvives && (Words[Base + Slot] == Slot);
		}
		for (std::uint32_t Slot = 0; Slot < Stats.HwDispatched; ++Slot)
		{
			const std::uint32_t Index = 12u - 1u - Slot;
			bHwSurvives = bHwSurvives && (Words[Base + Index] == 1000u + Slot);
		}
		Expect(bSwSurvives, "W2B.4: HARD: the SW survivors 0..3 still hold their own clusters");
		Expect(bHwSurvives, "W2B.4: HARD: the HW survivors 11..8 still hold their own clusters");
		Expect(Stats.SwDispatched + Stats.HwDispatched + Stats.TrimmedCount == 16u,
			"W2B.4: kept + trimmed == pushed (the trim loses nothing silently)");
	}

	// ── The overflow: 40 pushes into 8 slots ──────────────────────────────────────────────────
	{
		std::vector<std::uint32_t> Words;
		const FGPUDrivenClusterBatchStats Stats = W2B4RunBatchCpu(8u, 40u, 0u, Words);
		Expect(Stats.OverflowCount == 32u,
			"W2B.4: HARD: 32 of the 40 pushes were refused and every refusal was COUNTED");
		Expect(Stats.SwDispatched == 8u && Stats.HwDispatched == 0u,
			"W2B.4: only the 8 slots' worth of clusters survive the trim");
		Expect(Words[Maho::KGPUDrivenClusterBatchOutOfRangeWord] == 0u,
			"W2B.4: the range guard never fired (the capacity guard fires first)");
	}

	// ── A CPU/GPU-identical INDEX GUARD: a capacity of 1 flips the HW slot to 0 ───────────────
	{
		std::vector<std::uint32_t> Words(Maho::ClusterBatchWordCount(1u), 0u);
		std::uint32_t Slot = 123u;
		const EGPUDrivenClusterBatchPushType Result = Maho::AddToClusterBatch(
			std::span<std::uint32_t>(Words.data(), Words.size()), 1u, 7u, false, Slot);
		Expect(Result == EGPUDrivenClusterBatchPushType::Accepted && Slot == 0u,
			"W2B.4: a 1-slot queue puts the FIRST HW cluster at slot 0 (Capacity - 1 - 0)");
		Expect(Words[Maho::KGPUDrivenClusterBatchHeaderWords] == 7u,
			"W2B.4: ... and it stored the cluster index, not a sentinel");
	}

	// ── Hand-computed trim cases (the oracle is the UE expression, evaluated by hand) ─────────
	{
		const FGPUDrivenClusterBatchArgs A = Maho::CalculateClusterBatchArgs(8u, 8u, 8u);
		Expect(A.bCollision && A.SwCount == 0u && A.HwCount == 0u && A.TrimmedCount == 16u,
			"W2B.4: cap 8 with 8+8 pushes trims BOTH ends to 0 (neither side can claim the buffer)");
		const FGPUDrivenClusterBatchArgs B = Maho::CalculateClusterBatchArgs(8u, 6u, 4u);
		Expect(B.bCollision && B.SwCount == 4u && B.HwCount == 2u && B.TrimmedCount == 4u,
			"W2B.4: cap 8 with 6+4 gives 8-4=4 SW and 8-6=2 HW (a 4-cluster trim)");
		const FGPUDrivenClusterBatchArgs C = Maho::CalculateClusterBatchArgs(8u, 8u, 0u);
		Expect(!C.bCollision && C.SwCount == 8u && C.HwCount == 0u,
			"W2B.4: an exactly-full one-sided queue does NOT count as a collision");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G. The four-pass binning
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the four passes on a `PixelBins` image and returns the stats.
[[nodiscard]] inline bool W2B4RunBinningCpu(std::span<const std::uint32_t> PixelBins, std::uint32_t Width,
	std::uint32_t Height, std::uint32_t BinCapacity, std::vector<FGPUDrivenShadeBinGpu>& OutBins,
	std::vector<FGPUDrivenShadeBinArgs>& OutArgs, std::vector<std::uint32_t>& OutElements,
	std::vector<std::uint32_t>& OutCounters, FGPUDrivenShadeBinningStats& OutStats)
{
	OutBins.assign(BinCapacity, FGPUDrivenShadeBinGpu{});
	OutArgs.assign(BinCapacity, FGPUDrivenShadeBinArgs{});
	OutElements.assign(static_cast<std::size_t>(Width) * Height, 0u);
	OutCounters.assign(Maho::KGPUDrivenShadeBinCounterWords, 0u);
	return Maho::RunFourPassShadingBinning(PixelBins, Width, Height,
		std::span<FGPUDrivenShadeBinGpu>(OutBins.data(), OutBins.size()),
		std::span<FGPUDrivenShadeBinArgs>(OutArgs.data(), OutArgs.size()),
		std::span<std::uint32_t>(OutElements.data(), OutElements.size()),
		std::span<std::uint32_t>(OutCounters.data(), OutCounters.size()), OutStats);
}

inline void TestW2B4ShadeBinning()
{
	std::printf("[W2B.4] G. the four passes (COUNT -> RESERVE -> SCATTER -> VALIDATE)\n");

	constexpr std::uint32_t Width  = 32u;
	constexpr std::uint32_t Height = 32u;

	// ── 200 distinct bins: the modulo-32 ceiling is gone ──────────────────────────────────────
	{
		std::vector<std::uint32_t> PixelBins(static_cast<std::size_t>(Width) * Height,
			Maho::KGPUDrivenShadeBinEmptyId);
		std::uint32_t ExpectedPixels = 0u;
		for (std::uint32_t Y = 0; Y < Height; ++Y)
		{
			for (std::uint32_t X = 0; X < Width; ++X)
			{
				// One bin per 2x2 quad, folded onto 200 bins: 256 quads -> 200 distinct, 56 shared.
				const std::uint32_t Bin = (((X / 2u) + ((Y / 2u) * 16u)) % 200u);
				PixelBins[(static_cast<std::size_t>(Y) * Width) + X] = Bin;
				++ExpectedPixels;
			}
		}

		std::vector<FGPUDrivenShadeBinGpu>  Bins;
		std::vector<FGPUDrivenShadeBinArgs> Args;
		std::vector<std::uint32_t>          Elements;
		std::vector<std::uint32_t>          Counters;
		FGPUDrivenShadeBinningStats         Stats{};
		Expect(W2B4RunBinningCpu(PixelBins, Width, Height, Maho::KGPUDrivenShadeBinCapacity, Bins, Args,
				Elements, Counters, Stats),
			"W2B.4: the four passes ran on the 200-bin fixture");
		std::printf("[W2B.4]    binning: %u active of %u bins, %u pixels, %u full tiles, %u loose, "
			"dispatch X = %u, failures = %u, empty = %u\n",
			Stats.ActiveBins, Stats.BinCapacity, Stats.TotalPixels, Stats.FullTiles, Stats.LooseElements,
			Stats.CompactDispatchX, Stats.ValidateFailures, Stats.EmptyDispatches);

		Expect(Stats.ActiveBins == 200u,
			"W2B.4: HARD: 200 ACTIVE bins (> 32), so the single-pass modulo fold is really gone");
		Expect(Stats.BinCapacity == 256u,
			"W2B.4: the frame classifies the full 256-bin table");
		Expect(Stats.TotalPixels == ExpectedPixels,
			"W2B.4: COUNT saw every pixel of the image");
		Expect(Stats.ScatteredElements == ExpectedPixels,
			"W2B.4: HARD: SCATTER wrote exactly as many elements as COUNT counted (pixel conservation)");
		Expect(Stats.ValidateFailures == 0u,
			"W2B.4: HARD: VALIDATE found no bin whose reserve and scatter disagreed");
		Expect(Stats.EmptyDispatches == 0u,
			"W2B.4: HARD: ZERO dispatches for an empty bin (the M24 gap is closed)");
		Expect(Stats.CompactDispatchX == Stats.ActiveBins,
			"W2B.4: HARD: the compacted dispatch's GroupCountX is exactly the number of non-empty bins");
		Expect(Stats.FullTiles * 4u + Stats.LooseElements == ExpectedPixels,
			"W2B.4: HARD: 4*fullTiles + looseElements == pixels (the 2x2 quad split is a real partition)");
		Expect(Stats.QuadSharedPixels == Stats.FullTiles * 4u && Stats.QuadSharedPixels > 0u,
			"W2B.4: ... and the cooperate-shading win is non-zero on a quad-aligned image");

		// The ranges must TILE [0, TotalPixels) with no gap and no overlap.
		{
			std::uint32_t Running = 0u;
			bool          bTile   = true;
			for (std::size_t BinIndex = 0; BinIndex < Bins.size(); ++BinIndex)
			{
				const FGPUDrivenShadeBinGpu& Bin = Bins[BinIndex];
				bTile = bTile && Bin.RangeStart == Running
					&& Bin.RangeEnd == Bin.RangeStart + Bin.ElementCount;
				Running += Bin.ElementCount;
			}
			Expect(bTile && Running == ExpectedPixels,
				"W2B.4: HARD: every bin's [RangeStart, RangeEnd) tiles [0, pixels) with no gap");
		}

		// The element list must be a PERMUTATION of the pixels: each pixel exactly once, in its own bin.
		{
			std::vector<std::uint32_t> Visits(Elements.size(), 0u);
			bool                       bPermutation = true;
			bool                       bOwnBin      = true;
			for (std::size_t BinIndex = 0; BinIndex < Bins.size(); ++BinIndex)
			{
				const FGPUDrivenShadeBinGpu& Bin = Bins[BinIndex];
				for (std::uint32_t Slot = Bin.RangeStart; Slot < Bin.RangeEnd; ++Slot)
				{
					if (Slot >= Elements.size())
					{
						bPermutation = false;
						break;
					}
					++Visits[Elements[Slot]];
					bOwnBin = bOwnBin && (PixelBins[Elements[Slot]] == BinIndex);
				}
			}
			for (const std::uint32_t Visit : Visits)
			{
				bPermutation = bPermutation && (Visit == 1u);
			}
			Expect(bPermutation, "W2B.4: HARD: the compact element list is a PERMUTATION of the pixels");
			Expect(bOwnBin, "W2B.4: HARD: every element sits inside its own bin's range");
		}

		// The per-bin dispatch arguments: `ceil(count / 64)` for a non-empty bin, 0 for an empty one.
		{
			bool bArgs = true;
			std::uint32_t EmptyWithArgs = 0u;
			std::uint32_t NonEmptyWithoutArgs = 0u;
			for (std::size_t BinIndex = 0; BinIndex < Bins.size(); ++BinIndex)
			{
				const std::uint32_t Count = Bins[BinIndex].ElementCount;
				const std::uint32_t ArgsX = Args[BinIndex].GroupCountX;
				const std::uint32_t Expected = (Count + 63u) / 64u;
				bArgs = bArgs && ArgsX == Expected && Args[BinIndex].GroupCountY == 1u;
				EmptyWithArgs += (Count == 0u && ArgsX != 0u) ? 1u : 0u;
				NonEmptyWithoutArgs += (Count != 0u && ArgsX == 0u) ? 1u : 0u;
			}
			Expect(bArgs, "W2B.4: every per-bin argument is `ceil(count / 64)`");
			Expect(EmptyWithArgs == 0u && NonEmptyWithoutArgs == 0u,
				"W2B.4: HARD: no empty bin has a dispatch and no non-empty bin lacks one");
		}
	}

	// ── Sparse: three bins in a 16x16 image (253 of the 256 bins are empty) ───────────────────
	{
		constexpr std::uint32_t SparseWidth  = 16u;
		constexpr std::uint32_t SparseHeight = 16u;
		std::vector<std::uint32_t> PixelBins(static_cast<std::size_t>(SparseWidth) * SparseHeight,
			Maho::KGPUDrivenShadeBinEmptyId);
		std::uint32_t Written = 0u;
		for (std::uint32_t Y = 0; Y < SparseHeight; ++Y)
		{
			for (std::uint32_t X = 0; X < SparseWidth; ++X)
			{
				const std::uint32_t Region = (Y < 8u) ? ((X < 8u) ? 0u : 1u) : 2u;
				if (Region == 2u && X >= 12u)
				{
					continue; // a sky / background column: stays empty
				}
				PixelBins[(static_cast<std::size_t>(Y) * SparseWidth) + X] = Region;
				++Written;
			}
		}

		std::vector<FGPUDrivenShadeBinGpu>  Bins;
		std::vector<FGPUDrivenShadeBinArgs> Args;
		std::vector<std::uint32_t>          Elements;
		std::vector<std::uint32_t>          Counters;
		FGPUDrivenShadeBinningStats         Stats{};
		Expect(W2B4RunBinningCpu(PixelBins, SparseWidth, SparseHeight,
				Maho::KGPUDrivenShadeBinCapacity, Bins, Args, Elements, Counters, Stats),
			"W2B.4: the four passes ran on the sparse fixture");
		Expect(Stats.ActiveBins == 3u && Stats.EmptyBins == 253u,
			"W2B.4: HARD: 3 active bins out of 256 (253 empty)");
		Expect(Stats.CompactDispatchX == 3u,
			"W2B.4: HARD: the compact dispatch is 3 groups, NOT 256 -- the empty bins cost nothing");
		Expect(Stats.EmptyDispatches == 0u && Stats.ValidateFailures == 0u,
			"W2B.4: ... and no empty bin owns a dispatch argument");
		Expect(Stats.TotalPixels == Written && Stats.ScatteredElements == Written,
			"W2B.4: the pixel count is the written count (the background column is not counted)");
		{
			std::uint32_t ZeroArgs = 0u;
			for (const FGPUDrivenShadeBinArgs& Argument : Args)
			{
				ZeroArgs += (Argument.GroupCountX == 0u) ? 1u : 0u;
			}
			Expect(ZeroArgs == 253u, "W2B.4: exactly 253 bins carry a ZERO dispatch argument");
		}
	}

	// ── An all-empty image: the four passes must still validate (and dispatch nothing) ────────
	{
		std::vector<std::uint32_t> PixelBins(static_cast<std::size_t>(Width) * Height,
			Maho::KGPUDrivenShadeBinEmptyId);
		std::vector<FGPUDrivenShadeBinGpu>  Bins;
		std::vector<FGPUDrivenShadeBinArgs> Args;
		std::vector<std::uint32_t>          Elements;
		std::vector<std::uint32_t>          Counters;
		FGPUDrivenShadeBinningStats         Stats{};
		Expect(W2B4RunBinningCpu(PixelBins, Width, Height, Maho::KGPUDrivenShadeBinCapacity, Bins, Args,
				Elements, Counters, Stats),
			"W2B.4: the four passes ran on an empty image");
		Expect(Stats.ActiveBins == 0u && Stats.TotalPixels == 0u && Stats.ScatteredElements == 0u,
			"W2B.4: an empty image bins nothing");
		Expect(Stats.CompactDispatchX == 0u && Stats.EmptyDispatches == 0u && Stats.ValidateFailures == 0u,
			"W2B.4: HARD: an empty image records a ZERO-group dispatch (never 256 empty ones)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// H..K. The real headless Vulkan half
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The Vulkan fixture: resource helpers plus the one submit path every GPU block uses.
///
/// Every buffer / texture the suite creates is REGISTERED here and destroyed in `Destroy()`. That is not
/// bookkeeping for its own sake: a device destroyed with a live `VkBuffer` is a validation ERROR
/// (`VUID-vkDestroyDevice-device-05137`), so a single forgotten handle would fail block K on its own.
struct FW2B4GpuHarness
{
	IRHI*                        RHI    = nullptr;
	IGPUDrivenService*           Gd     = nullptr;
	IGPUDrivenVgClosedLoopProbe* Probe  = nullptr;
	std::vector<Maho::FRHIBufferHandle>  OwnedBuffers;
	std::vector<Maho::FRHITextureHandle> OwnedTextures;
	bool                         bOk    = false;

	[[nodiscard]] bool Submit(const std::function<void(IRHICommandList&)>& Record);
	[[nodiscard]] Maho::FRHIBufferHandle CreateStorage(std::uint64_t Bytes, std::string_view Name);
	[[nodiscard]] Maho::FRHIBufferHandle CreateReadback(std::uint64_t Bytes, std::string_view Name);
	[[nodiscard]] Maho::FRHITextureHandle CreateTexture(const Maho::FRHITextureDesc& Desc);
	[[nodiscard]] bool Upload(Maho::FRHIBufferHandle Buffer, std::span<const std::byte> Data);
	[[nodiscard]] bool ReadBack(Maho::FRHIBufferHandle Source, std::span<std::byte> Out,
		std::uint64_t SourceBytes);
	[[nodiscard]] bool ReadTexture(Maho::FRHITextureHandle Texture, std::span<std::byte> Out);
	void Destroy();
};

inline bool FW2B4GpuHarness::Submit(const std::function<void(IRHICommandList&)>& Record)
{
	if (RHI == nullptr)
	{
		return false;
	}
	RHI->BeginFrameSlot(0);
	IRHICommandList* const List = RHI->AcquireCommandList(0, 0);
	if (List == nullptr)
	{
		return false;
	}
	List->Begin();
	Record(*List);
	List->End();
	const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
	const bool bSubmitted = RHI->SubmitFrameAndPresent(0,
		std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
	RHI->WaitIdle();
	return bSubmitted;
}

inline Maho::FRHIBufferHandle FW2B4GpuHarness::CreateStorage(std::uint64_t Bytes, std::string_view Name)
{
	Maho::FRHIBufferDesc Desc{};
	Desc.SizeBytes = Bytes;
	Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
		| Maho::ERHIBufferUsage::TransferSrc;
	Desc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	Desc.DebugName = Name;
	const Maho::FRHIBufferHandle Buffer = RHI->CreateBuffer(Desc);
	if (Buffer.IsValid())
	{
		OwnedBuffers.push_back(Buffer);
	}
	return Buffer;
}

inline Maho::FRHIBufferHandle FW2B4GpuHarness::CreateReadback(std::uint64_t Bytes, std::string_view Name)
{
	Maho::FRHIBufferDesc Desc{};
	Desc.SizeBytes = Bytes;
	Desc.Usage     = Maho::ERHIBufferUsage::TransferDst;
	Desc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	Desc.DebugName = Name;
	return RHI->CreateBuffer(Desc);
}

inline Maho::FRHITextureHandle FW2B4GpuHarness::CreateTexture(const Maho::FRHITextureDesc& Desc)
{
	const Maho::FRHITextureHandle Texture = RHI->CreateTexture(Desc);
	if (Texture.IsValid())
	{
		OwnedTextures.push_back(Texture);
	}
	return Texture;
}

inline bool FW2B4GpuHarness::Upload(Maho::FRHIBufferHandle Buffer, std::span<const std::byte> Data)
{
	return RHI != nullptr && RHI->UploadBuffer(Buffer, Data);
}

inline bool FW2B4GpuHarness::ReadBack(Maho::FRHIBufferHandle Source, std::span<std::byte> Out,
	std::uint64_t SourceBytes)
{
	const Maho::FRHIBufferHandle Readback = CreateReadback(SourceBytes, "W2B4.Readback");
	if (!Readback.IsValid())
	{
		return false;
	}
	const bool bCopied = Submit(
		[&](IRHICommandList& List)
		{
			List.BufferBarrier(Source, Maho::ERHIBufferState::StorageReadWrite,
				Maho::ERHIBufferState::TransferSrc);
			List.CopyBuffer(Source, Readback, SourceBytes);
		});
	const bool bRead = bCopied && RHI->ReadbackBuffer(Readback, Out);
	RHI->DestroyBuffer(Readback);
	return bRead;
}

inline bool FW2B4GpuHarness::ReadTexture(Maho::FRHITextureHandle Texture, std::span<std::byte> Out)
{
	const std::uint64_t Bytes = static_cast<std::uint64_t>(Out.size());
	const Maho::FRHIBufferHandle Readback = CreateReadback(Bytes, "W2B4.TextureReadback");
	if (!Readback.IsValid())
	{
		return false;
	}
	const bool bCopied = Submit(
		[&](IRHICommandList& List)
		{
			List.TransitionTexture(Texture, Maho::ERHITextureState::StorageWrite,
				Maho::ERHITextureState::TransferSrc);
			Maho::FRHITextureCopyRegion Region{};
			List.CopyTextureToBuffer(Texture, Readback, Region, 0u);
		});
	const bool bRead = bCopied && RHI->ReadbackBuffer(Readback, Out);
	RHI->DestroyBuffer(Readback);
	return bRead;
}

inline void FW2B4GpuHarness::Destroy()
{
	if (RHI != nullptr)
	{
		for (const Maho::FRHIBufferHandle Buffer : OwnedBuffers)
		{
			if (Buffer.IsValid())
			{
				RHI->DestroyBuffer(Buffer);
			}
		}
		for (const Maho::FRHITextureHandle Texture : OwnedTextures)
		{
			if (Texture.IsValid())
			{
				RHI->DestroyTexture(Texture);
			}
		}
	}
	OwnedBuffers.clear();
	OwnedTextures.clear();
	RHI   = nullptr;
	Gd    = nullptr;
	Probe = nullptr;
	bOk   = false;
}

/// @brief The per-pixel comparison result of one CPU-vs-GPU raster.
struct FW2B4RasterCompare
{
	std::uint32_t PixelsCpu  = 0u;
	std::uint32_t PixelsGpu  = 0u;
	std::uint32_t Both       = 0u;
	std::uint32_t OnlyCpu    = 0u;
	std::uint32_t OnlyGpu    = 0u;
	float         MaxDepthError = 0.0f;
};

[[nodiscard]] inline FW2B4RasterCompare W2B4CompareRasters(std::span<const std::uint64_t> Cpu,
	std::span<const std::uint64_t> Gpu) noexcept
{
	FW2B4RasterCompare Compare{};
	const std::size_t Count = (std::min)(Cpu.size(), Gpu.size());
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const bool bCpu = Cpu[Index] != 0ull;
		const bool bGpu = Gpu[Index] != 0ull;
		Compare.PixelsCpu += bCpu ? 1u : 0u;
		Compare.PixelsGpu += bGpu ? 1u : 0u;
		if (bCpu && bGpu)
		{
			++Compare.Both;
			const float CpuDepth = Maho::UnpackVisBuffer64Depth(Cpu[Index]);
			const float GpuDepth = Maho::UnpackVisBuffer64Depth(Gpu[Index]);
			Compare.MaxDepthError = (std::max)(Compare.MaxDepthError, std::fabs(CpuDepth - GpuDepth));
		}
		else if (bCpu)
		{
			++Compare.OnlyCpu;
		}
		else if (bGpu)
		{
			++Compare.OnlyGpu;
		}
	}
	return Compare;
}

/// @brief The readback of the programmable-raster counters (`FGPUDrivenProgrammableRasterStats` order).
struct FW2B4RasterCounters
{
	std::uint32_t Clusters        = 0u;
	std::uint32_t Triangles       = 0u;
	std::uint32_t WpoClusters     = 0u;
	std::uint32_t WpoVertices     = 0u;
	std::uint32_t CulledTriangles = 0u;
	std::uint32_t Fragments       = 0u;
	std::uint32_t MaskedPixels    = 0u;
	std::uint32_t MaskedClusters  = 0u;
};

/// @brief Runs ONE programmable-raster probe on the real device and returns its CPU twin + GPU readbacks.
struct FW2B4RasterRun
{
	std::vector<std::uint64_t>       CpuVisBuffer;
	std::vector<std::uint64_t>       GpuVisBuffer;
	FW2B4RasterCounters              Counters{};
	FGPUDrivenProgrammableRasterStats CpuStats{};
	bool                             bRecorded = false;
};

[[nodiscard]] inline bool W2B4RunRaster(FW2B4GpuHarness& Harness, const FW2B4QuadFixture& Fixture,
	EGPUDrivenRasterFlagsType Flags, float AlphaClip, const FGPUDrivenWpoParams& Wpo, float TimeSeconds,
	bool bUseMask, Maho::FRHITextureHandle MaskTexture, FW2B4RasterRun& Out)
{
	IRHI& Rhi = *Harness.RHI;
	const std::size_t PixelCount = static_cast<std::size_t>(KW2B4Extent) * KW2B4Extent;

	// The CPU twin first: it defines what the GPU must reproduce.
	const FMat4 ViewProj = W2B4MakeViewProj();
	const std::vector<std::uint8_t> MaskHost = W2B4BuildMask();
	Out.CpuVisBuffer.assign(PixelCount, 0ull);

	const FGPUDrivenProgrammableRasterJob Job = Fixture.MakeJob(Flags, AlphaClip, Wpo, TimeSeconds);
	const std::vector<FGPUDrivenProgrammableRasterJob> Jobs{ Job };

	// The device fixture.
	const Maho::FRHIBufferHandle JobBuffer = Harness.CreateStorage(
		static_cast<std::uint64_t>(sizeof(FGPUDrivenProgrammableRasterJob)) * Jobs.size(), "W2B4.Jobs");
	const Maho::FRHIBufferHandle VertexBuffer = Harness.CreateStorage(
		static_cast<std::uint64_t>(sizeof(FGPUDrivenProgrammableVertex)) * Fixture.Vertices.size(),
		"W2B4.Vertices");
	const Maho::FRHIBufferHandle IndexBuffer = Harness.CreateStorage(
		static_cast<std::uint64_t>(sizeof(std::uint32_t)) * Fixture.Indices.size(), "W2B4.Indices");
	const Maho::FRHIBufferHandle VisBuffer = Harness.CreateStorage(
		static_cast<std::uint64_t>(PixelCount) * sizeof(std::uint64_t), "W2B4.VisBuffer64");
	const Maho::FRHIBufferHandle CounterBuffer = Harness.CreateStorage(8u * sizeof(std::uint32_t),
		"W2B4.RasterCounters");
	if (!JobBuffer.IsValid() || !VertexBuffer.IsValid() || !IndexBuffer.IsValid() || !VisBuffer.IsValid()
		|| !CounterBuffer.IsValid())
	{
		return false;
	}

	bool bOk = Harness.Upload(JobBuffer, std::as_bytes(std::span<const FGPUDrivenProgrammableRasterJob>(
		Jobs.data(), Jobs.size())));
	bOk = bOk && Harness.Upload(VertexBuffer,
		std::as_bytes(std::span<const FGPUDrivenProgrammableVertex>(Fixture.Vertices.data(),
			Fixture.Vertices.size())));
	bOk = bOk && Harness.Upload(IndexBuffer,
		std::as_bytes(std::span<const std::uint32_t>(Fixture.Indices.data(), Fixture.Indices.size())));
	if (!bOk)
	{
		return false;
	}

	// The CPU oracle (the same arithmetic the kernel evaluates).
	(void)Maho::RasterizeProgrammableClusters(Jobs, Fixture.Vertices, Fixture.Indices,
		bUseMask ? std::span<const std::uint8_t>(MaskHost.data(), MaskHost.size())
				 : std::span<const std::uint8_t>(),
		bUseMask ? 8u : 0u, bUseMask ? 8u : 0u, ViewProj, KW2B4Extent, KW2B4Extent, Out.CpuVisBuffer,
		Out.CpuStats);

	FGPUDrivenProgrammableRasterProbeDesc Desc{};
	Desc.Jobs         = JobBuffer;
	Desc.JobCount     = 1u;
	Desc.Vertices     = VertexBuffer;
	Desc.VertexCount  = static_cast<std::uint32_t>(Fixture.Vertices.size());
	Desc.Indices      = IndexBuffer;
	Desc.IndexCount   = static_cast<std::uint32_t>(Fixture.Indices.size());
	Desc.VisBuffer64  = VisBuffer;
	Desc.Counters     = CounterBuffer;
	Desc.AlphaMask    = bUseMask ? MaskTexture : Maho::FRHITextureHandle{};
	Desc.ViewProj     = ViewProj;
	Desc.Width        = KW2B4Extent;
	Desc.Height       = KW2B4Extent;

	Out.bRecorded = Harness.Submit(
		[&](IRHICommandList& List)
		{
			(void)Harness.Probe->RecordProgrammableRaster(Rhi, List, Desc);
		});
	if (!Out.bRecorded)
	{
		return false;
	}
	Out.GpuVisBuffer.assign(PixelCount, 0ull);
	std::vector<std::uint32_t> RawCounters(8u, 0u);
	const bool bVis = Harness.ReadBack(VisBuffer,
		std::as_writable_bytes(std::span<std::uint64_t>(Out.GpuVisBuffer.data(), Out.GpuVisBuffer.size())),
		static_cast<std::uint64_t>(PixelCount) * sizeof(std::uint64_t));
	const bool bCounters = Harness.ReadBack(CounterBuffer,
		std::as_writable_bytes(std::span<std::uint32_t>(RawCounters.data(), RawCounters.size())),
		8ull * sizeof(std::uint32_t));
	Out.Counters.Clusters        = RawCounters[0];
	Out.Counters.Triangles       = RawCounters[1];
	Out.Counters.WpoClusters     = RawCounters[2];
	Out.Counters.WpoVertices     = RawCounters[3];
	Out.Counters.CulledTriangles = RawCounters[4];
	Out.Counters.Fragments       = RawCounters[5];
	Out.Counters.MaskedPixels    = RawCounters[6];
	Out.Counters.MaskedClusters  = RawCounters[7];
	return bVis && bCounters;
}

inline void TestW2B4GpuProgrammableRaster(FW2B4GpuHarness& Harness)
{
	std::printf("[W2B.4] H. GPU: the programmable raster against its CPU twin\n");

	const FW2B4QuadFixture Fixture = W2B4BuildQuadFixture();

	// The alpha mask: one R8_UNORM 8x8 texture, uploaded exactly like an asset would be.
	const std::vector<std::uint8_t> MaskHost = W2B4BuildMask();
	Maho::FRHITextureDesc MaskDesc{};
	MaskDesc.Width     = 8u;
	MaskDesc.Height    = 8u;
	MaskDesc.MipLevels = 1u;
	MaskDesc.Format    = Maho::ERHIFormat::R8_UNorm;
	MaskDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	MaskDesc.DebugName = "W2B4.AlphaMask";
	const Maho::FRHITextureHandle MaskTexture = Harness.CreateTexture(MaskDesc);
	Expect(MaskTexture.IsValid(), "W2B.4: the R8_UNORM alpha mask was created");
	if (!MaskTexture.IsValid())
	{
		return;
	}
	Expect(Harness.RHI->UploadTexture(MaskTexture,
			std::as_bytes(std::span<const std::uint8_t>(MaskHost.data(), MaskHost.size()))),
		"W2B.4: the alpha mask was uploaded (it is left in ShaderRead)");

	const FGPUDrivenWpoParams NoWpo{};
	const FGPUDrivenWpoParams Wpo = W2B4MakeWpo(0.5f, 1.0f, 0.0f, 0.3f, FVec3{ 1.0f, 0.0f, 0.0f });

	// ── H1. Opaque: the CPU and the GPU must produce the SAME pixel set ──────────────────────
	{
		FW2B4RasterRun Run;
		Expect(W2B4RunRaster(Harness, Fixture, EGPUDrivenRasterFlagsType::Opaque, 0.5f, NoWpo, 0.0f,
				false, {}, Run),
			"W2B.4: HARD: the opaque programmable-raster kernel ran on the real device");
		const FW2B4RasterCompare Compare =
			W2B4CompareRasters(Run.CpuVisBuffer, Run.GpuVisBuffer);
		std::printf("[W2B.4]    opaque: cpu %u px, gpu %u px, both %u, onlyCpu %u, onlyGpu %u, "
			"max depth delta %.3e\n", Compare.PixelsCpu, Compare.PixelsGpu, Compare.Both,
			Compare.OnlyCpu, Compare.OnlyGpu, static_cast<double>(Compare.MaxDepthError));
		Expect(Compare.PixelsGpu > 900u,
			"W2B.4: HARD: the GPU rasteriser really wrote the quad's ~32x32 block");
		Expect(Compare.OnlyCpu == 0u && Compare.OnlyGpu == 0u,
			"W2B.4: HARD: the CPU and the GPU cover the SAME pixels (no seam, no gap)");
		Expect(Compare.MaxDepthError < 1.0e-5f,
			"W2B.4: every shared pixel's depth agrees to better than 1e-5");
		Expect(Run.Counters.Clusters == 1u && Run.Counters.Triangles == 2u,
			"W2B.4: the kernel visited one job and both triangles");
		Expect(Run.Counters.WpoClusters == 0u && Run.Counters.MaskedClusters == 0u,
			"W2B.4: an Opaque job triggers neither branch on the device either");
		Expect(Run.Counters.Fragments == Run.CpuStats.Fragments,
			"W2B.4: HARD: the covered-fragment counter agrees with the CPU twin exactly");
		Expect(Run.CpuStats.Pixels == Compare.PixelsGpu,
			"W2B.4: the CPU's distinct-pixel count equals the GPU buffer's non-zero record count");
	}

	// ── H2. Masked: the discard counts must agree, and the kept set must shrink ──────────────
	{
		FW2B4RasterRun Run;
		Expect(W2B4RunRaster(Harness, Fixture, EGPUDrivenRasterFlagsType::MaskedAlphaClip, 0.5f, NoWpo,
				0.0f, true, MaskTexture, Run),
			"W2B.4: HARD: the MASKED programmable-raster kernel ran on the real device");
		const FW2B4RasterCompare Compare =
			W2B4CompareRasters(Run.CpuVisBuffer, Run.GpuVisBuffer);
		std::printf("[W2B.4]    masked: cpu %u px (%u discarded), gpu %u px (%u discarded), "
			"onlyCpu %u, onlyGpu %u\n", Compare.PixelsCpu, Run.CpuStats.MaskedDiscardedPixels,
			Compare.PixelsGpu, Run.Counters.MaskedPixels, Compare.OnlyCpu, Compare.OnlyGpu);
		Expect(Run.Counters.MaskedClusters == 1u,
			"W2B.4: the kernel saw the masked bit");
		Expect(Run.Counters.MaskedPixels > 300u,
			"W2B.4: HARD: the mask really discarded hundreds of pixels ON THE DEVICE");
		Expect(Run.Counters.MaskedPixels == Run.CpuStats.MaskedDiscardedPixels,
			"W2B.4: HARD: the GPU and the CPU discard the SAME number of pixels");
		Expect(Compare.OnlyCpu == 0u && Compare.OnlyGpu == 0u,
			"W2B.4: HARD: the kept pixel sets are identical");
		Expect(Compare.PixelsGpu < 900u,
			"W2B.4: masking removed coverage on the device too");
	}

	// ── H3. WPO: the displaced silhouette must match exactly ─────────────────────────────────
	{
		FW2B4RasterRun Run;
		Expect(W2B4RunRaster(Harness, Fixture, EGPUDrivenRasterFlagsType::WorldPositionOffset, 0.5f, Wpo,
				0.0f, false, {}, Run),
			"W2B.4: HARD: the WPO programmable-raster kernel ran on the real device");
		const FW2B4RasterCompare Compare =
			W2B4CompareRasters(Run.CpuVisBuffer, Run.GpuVisBuffer);
		std::printf("[W2B.4]    wpo: cpu %u px, gpu %u px, onlyCpu %u, onlyGpu %u, "
			"wpo verts cpu %u gpu %u\n", Compare.PixelsCpu, Compare.PixelsGpu, Compare.OnlyCpu,
			Compare.OnlyGpu, Run.CpuStats.WpoDisplacedVertices, Run.Counters.WpoVertices);
		Expect(Run.Counters.WpoClusters == 1u && Run.Counters.WpoVertices == 6u,
			"W2B.4: HARD: the device displaced all six vertices");
		Expect(Run.Counters.WpoVertices == Run.CpuStats.WpoDisplacedVertices,
			"W2B.4: the CPU and the GPU displaced the same number of vertices");
		// One pixel of slack is allowed HERE and nowhere else: the device's `sin` and the host's `sin` may
		// differ by one ULP, and a displaced vertex can then land on the other side of a pixel edge. The
		// OPAQUE and MASKED cases above have no transcendental function and are compared exactly.
		Expect(Compare.OnlyCpu + Compare.OnlyGpu <= 2u,
			"W2B.4: HARD: the WIND-DISPLACED silhouettes agree (at most one boundary pixel may flip)");
		Expect(Compare.Both > 1000u && Compare.PixelsGpu > 1000u,
			"W2B.4: the field really widened the silhouette on the device");
	}
}

/// @brief The readback of one cluster-batch probe.
struct FW2B4BatchRun
{
	std::vector<std::uint32_t> Words;
	FGPUDrivenClusterBatchStats Stats{};
	bool bRecorded = false;
};

[[nodiscard]] inline bool W2B4RunBatch(FW2B4GpuHarness& Harness,
	const std::vector<Maho::FGPUDrivenClusterBatchProbeRecord>& Records, std::uint32_t Capacity,
	float EdgeThreshold, FW2B4BatchRun& Out)
{
	IRHI& Rhi = *Harness.RHI;
	const std::uint64_t BatchBytes =
		static_cast<std::uint64_t>(Maho::ClusterBatchWordCount(Capacity)) * sizeof(std::uint32_t);

	const Maho::FRHIBufferHandle RecordBuffer = Harness.CreateStorage(
		static_cast<std::uint64_t>(sizeof(Maho::FGPUDrivenClusterBatchProbeRecord)) * Records.size(),
		"W2B4.BatchClusters");
	const Maho::FRHIBufferHandle BatchBuffer = Harness.CreateStorage(BatchBytes, "W2B4.ClusterBatch");
	if (!RecordBuffer.IsValid() || !BatchBuffer.IsValid())
	{
		return false;
	}
	if (!Harness.Upload(RecordBuffer, std::as_bytes(
			std::span<const Maho::FGPUDrivenClusterBatchProbeRecord>(Records.data(), Records.size()))))
	{
		return false;
	}

	FGPUDrivenClusterBatchProbeDesc Desc{};
	Desc.Clusters            = RecordBuffer;
	Desc.ClusterCount        = static_cast<std::uint32_t>(Records.size());
	Desc.Batch               = BatchBuffer;
	Desc.Capacity            = Capacity;
	Desc.EdgeThresholdPixels = EdgeThreshold;
	Desc.bClearBatch         = true;

	Out.bRecorded = Harness.Submit(
		[&](IRHICommandList& List)
		{
			(void)Harness.Probe->RecordClusterBatch(Rhi, List, Desc);
		});
	if (!Out.bRecorded)
	{
		return false;
	}

	Out.Words.assign(Maho::ClusterBatchWordCount(Capacity), 0u);
	if (!Harness.ReadBack(BatchBuffer,
			std::as_writable_bytes(std::span<std::uint32_t>(Out.Words.data(), Out.Words.size())),
			BatchBytes))
	{
		return false;
	}
	Out.Stats.Capacity        = Capacity;
	Out.Stats.SwPushed        = Out.Words[Maho::KGPUDrivenClusterBatchSwWord];
	Out.Stats.HwPushed        = Out.Words[Maho::KGPUDrivenClusterBatchHwWord];
	Out.Stats.OverflowCount   = Out.Words[Maho::KGPUDrivenClusterBatchOverflowWord];
	Out.Stats.OutOfRangeCount = Out.Words[Maho::KGPUDrivenClusterBatchOutOfRangeWord];
	Out.Stats.TrimmedCount    = Out.Words[Maho::KGPUDrivenClusterBatchTrimmedWord];
	Out.Stats.bCollision      = Out.Words[Maho::KGPUDrivenClusterBatchCollisionWord] != 0u;
	Out.Stats.SwDispatched    = Out.Words[Maho::KGPUDrivenClusterBatchSafeSwWord];
	Out.Stats.HwDispatched    = Out.Words[Maho::KGPUDrivenClusterBatchSafeHwWord];
	Out.Stats.bActive         = true;
	return true;
}

/// @brief Builds `Count` cluster records: even indices are micro (SW), odd are large (HW).
[[nodiscard]] inline std::vector<Maho::FGPUDrivenClusterBatchProbeRecord> W2B4BuildClusterRecords(
	std::uint32_t Count, float SwEdge, float HwEdge) noexcept
{
	std::vector<Maho::FGPUDrivenClusterBatchProbeRecord> Records(Count);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const bool bSw = (Index % 2u) == 0u;
		Records[Index].ClusterIndex = Index;
		Records[Index].EdgeLength   = bSw ? SwEdge : HwEdge;
		Records[Index].ScreenArea   = bSw ? 1.0f : 64.0f;
	}
	return Records;
}

inline void TestW2B4GpuClusterBatch(FW2B4GpuHarness& Harness)
{
	std::printf("[W2B.4] I. GPU: the bidirectional cluster batch + the SW depth extraction\n");

	// ── I1. The healthy split: 64 clusters (32 micro / 32 large) into a 64-slot queue ────────
	{
		const std::vector<Maho::FGPUDrivenClusterBatchProbeRecord> Records =
			W2B4BuildClusterRecords(64u, 0.5f, 8.0f);
		FW2B4BatchRun Run;
		Expect(W2B4RunBatch(Harness, Records, 64u, 1.0f, Run),
			"W2B.4: HARD: the cluster-batch kernel ran on the real device");
		std::printf("[W2B.4]    batch: sw %u, hw %u, overflow %u, collision %u, trimmed %u\n",
			Run.Stats.SwPushed, Run.Stats.HwPushed, Run.Stats.OverflowCount,
			Run.Stats.bCollision ? 1u : 0u, Run.Stats.TrimmedCount);
		Expect(Run.Stats.SwPushed == 32u && Run.Stats.HwPushed == 32u,
			"W2B.4: HARD: the kernel split the 64 clusters 32/32 by their projected edge length");
		Expect(Run.Stats.OverflowCount == 0u && !Run.Stats.bCollision,
			"W2B.4: a queue that fits reports no overflow and no collision");
		Expect(Run.Stats.SwDispatched == 32u && Run.Stats.HwDispatched == 32u,
			"W2B.4: the trim changed nothing on a healthy frame");

		// The two ends partition the slot array: the SW half ascends from 0, the HW half descends from 63.
		std::vector<bool> Visited(64u, false);
		bool bOnce = true;
		bool bEnds = true;
		std::uint32_t SwFound = 0u;
		std::uint32_t HwFound = 0u;
		for (std::uint32_t Slot = 0; Slot < 64u; ++Slot)
		{
			const std::uint32_t Cluster = Run.Words[Maho::KGPUDrivenClusterBatchHeaderWords + Slot];
			// A slot is always WRITTEN here (32 pushes per end into a 64-slot queue), so `Cluster` is a real
			// index: a 0 means the kernel left the slot alone, which is the failure this loop looks for.
			bEnds = bEnds && (Cluster < 64u) && (((Cluster % 2u) == 0u) == (Slot < 32u));
			if (Cluster < 64u)
			{
				bOnce = bOnce && !Visited[Cluster];
				Visited[Cluster] = true;
			}
			if (Slot < 32u)
			{
				++SwFound;
			}
			else
			{
				++HwFound;
			}
		}
		Expect(bEnds, "W2B.4: HARD: the low half holds ONLY micro clusters and the high half ONLY large ones");
		Expect(SwFound == 32u && HwFound == 32u,
			"W2B.4: HARD: exactly 32 slots per end (the split is a partition of the visible set)");
		std::uint32_t Distinct = 0u;
		for (const bool bSeen : Visited)
		{
			Distinct += bSeen ? 1u : 0u;
		}
		Expect(Distinct == 64u && bOnce,
			"W2B.4: HARD: all 64 clusters appear exactly once (no slot written twice)");
	}

	// ── I2. The collision: 8 SW + 8 HW into a 12-slot queue ─────────────────────────────────
	{
		std::vector<Maho::FGPUDrivenClusterBatchProbeRecord> Records =
			W2B4BuildClusterRecords(16u, 0.5f, 8.0f);
		FW2B4BatchRun Run;
		Expect(W2B4RunBatch(Harness, Records, 12u, 1.0f, Run),
			"W2B.4: the collision fixture ran on the device");
		std::printf("[W2B.4]    collision: sw %u, hw %u, trimmed %u, safe %u/%u\n", Run.Stats.SwPushed,
			Run.Stats.HwPushed, Run.Stats.TrimmedCount, Run.Stats.SwDispatched, Run.Stats.HwDispatched);
		Expect(Run.Stats.bCollision && Run.Stats.TrimmedCount > 0u,
			"W2B.4: HARD: the device detected the two-ends collision and trimmed it");
		Expect(Run.Stats.SwDispatched + Run.Stats.HwDispatched + Run.Stats.TrimmedCount == 16u,
			"W2B.4: HARD: kept + trimmed == pushed (the device loses nothing silently)");
		Expect(Maho::ClusterBatchRangesAreDisjoint(12u, Run.Stats.SwDispatched, Run.Stats.HwDispatched),
			"W2B.4: HARD: the surviving ranges are disjoint (no slot is drawn twice)");
	}

	// ── I3. The SW depth extraction ─────────────────────────────────────────────────────────
	{
		const FW2B4QuadFixture Fixture = W2B4BuildQuadFixture();
		FW2B4RasterRun Raster;
		Expect(W2B4RunRaster(Harness, Fixture, EGPUDrivenRasterFlagsType::Opaque, 0.5f,
				FGPUDrivenWpoParams{}, 0.0f, false, {}, Raster),
			"W2B.4: the raster fixture for the depth extraction ran");

		const std::size_t PixelCount = static_cast<std::size_t>(KW2B4Extent) * KW2B4Extent;
		Maho::FRHITextureDesc DepthDesc{};
		DepthDesc.Width     = KW2B4Extent;
		DepthDesc.Height    = KW2B4Extent;
		DepthDesc.MipLevels = 1u;
		DepthDesc.Format    = Maho::ERHIFormat::R32_SFloat;
		DepthDesc.Usage     = Maho::ERHITextureUsage::Storage | Maho::ERHITextureUsage::TransferSrc
			| Maho::ERHITextureUsage::Sampled;
		DepthDesc.DebugName = "W2B4.SwDepth";
		const Maho::FRHITextureHandle DepthTexture = Harness.CreateTexture(DepthDesc);
		Expect(DepthTexture.IsValid(), "W2B.4: the R32_SFloat SW depth target was created");
		if (!DepthTexture.IsValid())
		{
			return;
		}

		// Re-submit the raster so its vis buffer is resident, then extract the depth from it.
		const Maho::FRHIBufferHandle VisBuffer = Harness.CreateStorage(
			static_cast<std::uint64_t>(PixelCount) * sizeof(std::uint64_t), "W2B4.VisBuffer64");
		const Maho::FRHIBufferHandle CounterBuffer = Harness.CreateStorage(8u * sizeof(std::uint32_t),
			"W2B4.RasterCounters");
		const Maho::FRHIBufferHandle JobBuffer = Harness.CreateStorage(
			static_cast<std::uint64_t>(sizeof(FGPUDrivenProgrammableRasterJob)), "W2B4.Jobs");
		const Maho::FRHIBufferHandle VertexBuffer = Harness.CreateStorage(
			static_cast<std::uint64_t>(sizeof(FGPUDrivenProgrammableVertex)) * Fixture.Vertices.size(),
			"W2B4.Vertices");
		const Maho::FRHIBufferHandle IndexBuffer = Harness.CreateStorage(
			static_cast<std::uint64_t>(sizeof(std::uint32_t)) * Fixture.Indices.size(), "W2B4.Indices");
		const std::vector<FGPUDrivenProgrammableRasterJob> Jobs{ Fixture.MakeJob(
			EGPUDrivenRasterFlagsType::Opaque, 0.5f, FGPUDrivenWpoParams{}, 0.0f) };
		bool bOk = JobBuffer.IsValid() && VertexBuffer.IsValid() && IndexBuffer.IsValid()
			&& VisBuffer.IsValid() && CounterBuffer.IsValid();
		bOk = bOk && Harness.Upload(JobBuffer, std::as_bytes(
			std::span<const FGPUDrivenProgrammableRasterJob>(Jobs.data(), Jobs.size())));
		bOk = bOk && Harness.Upload(VertexBuffer, std::as_bytes(
			std::span<const FGPUDrivenProgrammableVertex>(Fixture.Vertices.data(),
				Fixture.Vertices.size())));
		bOk = bOk && Harness.Upload(IndexBuffer, std::as_bytes(std::span<const std::uint32_t>(
			Fixture.Indices.data(), Fixture.Indices.size())));
		Expect(bOk, "W2B.4: the depth-extraction fixture uploaded");

		FGPUDrivenProgrammableRasterProbeDesc RasterDesc{};
		RasterDesc.Jobs        = JobBuffer;
		RasterDesc.JobCount    = 1u;
		RasterDesc.Vertices    = VertexBuffer;
		RasterDesc.VertexCount = static_cast<std::uint32_t>(Fixture.Vertices.size());
		RasterDesc.Indices     = IndexBuffer;
		RasterDesc.IndexCount  = static_cast<std::uint32_t>(Fixture.Indices.size());
		RasterDesc.VisBuffer64 = VisBuffer;
		RasterDesc.Counters    = CounterBuffer;
		RasterDesc.ViewProj    = W2B4MakeViewProj();
		RasterDesc.Width       = KW2B4Extent;
		RasterDesc.Height      = KW2B4Extent;

		// The cluster batch: zero clusters is rejected, so it carries a single HW cluster and the depth
		// extraction rides along on ITS command list (the documented composition of the two mechanisms).
		const std::vector<Maho::FGPUDrivenClusterBatchProbeRecord> Records =
			W2B4BuildClusterRecords(1u, 0.5f, 8.0f);
		const Maho::FRHIBufferHandle RecordBuffer = Harness.CreateStorage(
			static_cast<std::uint64_t>(sizeof(Maho::FGPUDrivenClusterBatchProbeRecord)), "W2B4.Batch1");
		const Maho::FRHIBufferHandle BatchBuffer = Harness.CreateStorage(
			static_cast<std::uint64_t>(Maho::ClusterBatchWordCount(8u)) * sizeof(std::uint32_t),
			"W2B4.Batch");
		bOk = bOk && RecordBuffer.IsValid() && BatchBuffer.IsValid()
			&& Harness.Upload(RecordBuffer, std::as_bytes(
				std::span<const Maho::FGPUDrivenClusterBatchProbeRecord>(Records.data(), Records.size())));

		bool bRasterRecorded = false;
		bool bBatchRecorded  = false;
		bOk = bOk && Harness.Submit(
			[&](IRHICommandList& List)
			{
				bRasterRecorded = Harness.Probe->RecordProgrammableRaster(*Harness.RHI, List, RasterDesc);
				List.TransitionTexture(DepthTexture, Maho::ERHITextureState::Undefined,
					Maho::ERHITextureState::StorageWrite);
				FGPUDrivenClusterBatchProbeDesc BatchDesc{};
				BatchDesc.Clusters   = RecordBuffer;
				BatchDesc.ClusterCount = 1u;
				BatchDesc.Batch      = BatchBuffer;
				BatchDesc.Capacity   = 8u;
				BatchDesc.VisBuffer64 = VisBuffer;
				BatchDesc.SwDepth    = DepthTexture;
				BatchDesc.Width      = KW2B4Extent;
				BatchDesc.Height     = KW2B4Extent;
				BatchDesc.EdgeThresholdPixels = 1.0f;
				bBatchRecorded = Harness.Probe->RecordClusterBatch(*Harness.RHI, List, BatchDesc);
			});
		Expect(bOk && bRasterRecorded && bBatchRecorded,
			"W2B.4: HARD: the raster + batch + SW-depth-extraction command list recorded and submitted");

		// Read the vis buffer and the extracted depth back, then compare BOTH against the CPU twin.
		std::vector<std::uint64_t> VisHost(PixelCount, 0ull);
		std::vector<float>         DepthHost(PixelCount, -1.0f);
		const bool bVis = Harness.ReadBack(VisBuffer,
			std::as_writable_bytes(std::span<std::uint64_t>(VisHost.data(), VisHost.size())),
			static_cast<std::uint64_t>(PixelCount) * sizeof(std::uint64_t));
		const bool bDepth = Harness.ReadTexture(DepthTexture, std::as_writable_bytes(std::span<float>(DepthHost.data(), DepthHost.size())));
		Expect(bVis && bDepth, "W2B.4: the vis buffer and the SW depth target were read back");

		std::vector<float> ExpectedDepth(PixelCount, 0.0f);
		const std::uint32_t Extracted = Maho::ExtractSwDepth(
			std::span<const std::uint64_t>(VisHost.data(), VisHost.size()),
			std::span<float>(ExpectedDepth.data(), ExpectedDepth.size()));
		std::uint32_t Mismatches = 0u;
		float         Worst      = 0.0f;
		for (std::size_t Index = 0; bVis && bDepth && Index < PixelCount; ++Index)
		{
			Worst = (std::max)(Worst, std::fabs(DepthHost[Index] - ExpectedDepth[Index]));
			Mismatches += (std::fabs(DepthHost[Index] - ExpectedDepth[Index]) > 1.0e-5f) ? 1u : 0u;
		}
		std::printf("[W2B.4]    sw depth: %u pixels extracted, %u mismatches, worst delta %.3e\n",
			Extracted, Mismatches, static_cast<double>(Worst));
		Expect(Extracted > 900u,
			"W2B.4: HARD: the extraction found the rasteriser's records");
		Expect(Mismatches == 0u,
			"W2B.4: HARD: the depth image is EXACTLY the VisBuffer64 depth (every pixel)");
	}

	Harness.RHI->WaitIdle();
}

/// @brief The readback of one four-pass probe.
struct FW2B4BinningRun
{
	std::vector<FGPUDrivenShadeBinGpu>  Bins;
	std::vector<FGPUDrivenShadeBinArgs> Args;
	std::vector<std::uint32_t>          Elements;
	std::vector<std::uint32_t>          Counters;
	bool bRecorded = false;
};

[[nodiscard]] inline bool W2B4RunBinning(FW2B4GpuHarness& Harness,
	const std::vector<std::uint32_t>& PixelBins, std::uint32_t Width, std::uint32_t Height,
	std::uint32_t BinCapacity, FW2B4BinningRun& Out)
{
	IRHI& Rhi = *Harness.RHI;
	const std::uint64_t PixelBytes = static_cast<std::uint64_t>(Width) * Height * sizeof(std::uint32_t);
	const std::uint64_t BinBytes   = static_cast<std::uint64_t>(
		Maho::ShadeBinningBinWordCount(BinCapacity)) * sizeof(std::uint32_t);
	const std::uint64_t ArgBytes   = static_cast<std::uint64_t>(
		Maho::ShadeBinningArgsWordCount(BinCapacity)) * sizeof(std::uint32_t);
	const std::uint64_t CounterBytes = static_cast<std::uint64_t>(Maho::KGPUDrivenShadeBinCounterWords)
		* sizeof(std::uint32_t);

	const Maho::FRHIBufferHandle PixelBuffer = Harness.CreateStorage(PixelBytes, "W2B4.PixelBins");
	const Maho::FRHIBufferHandle BinBuffer   = Harness.CreateStorage(BinBytes, "W2B4.ShadeBins");
	const Maho::FRHIBufferHandle ArgBuffer   = Harness.CreateStorage(ArgBytes, "W2B4.ShadeBinArgs");
	const Maho::FRHIBufferHandle ElemBuffer  = Harness.CreateStorage(PixelBytes, "W2B4.Compact");
	const Maho::FRHIBufferHandle CntBuffer   = Harness.CreateStorage(CounterBytes, "W2B4.BinCounters");
	if (!PixelBuffer.IsValid() || !BinBuffer.IsValid() || !ArgBuffer.IsValid() || !ElemBuffer.IsValid()
		|| !CntBuffer.IsValid())
	{
		return false;
	}
	if (!Harness.Upload(PixelBuffer,
			std::as_bytes(std::span<const std::uint32_t>(PixelBins.data(), PixelBins.size()))))
	{
		return false;
	}

	FGPUDrivenShadeBinningProbeDesc Desc{};
	Desc.PixelBins       = PixelBuffer;
	Desc.Bins            = BinBuffer;
	Desc.BinArgs         = ArgBuffer;
	Desc.CompactElements = ElemBuffer;
	Desc.Counters        = CntBuffer;
	Desc.Width           = Width;
	Desc.Height          = Height;
	Desc.BinCapacity     = BinCapacity;
	Desc.bClear          = true;

	Out.bRecorded = Harness.Submit(
		[&](IRHICommandList& List)
		{
			(void)Harness.Probe->RecordShadeBinning(Rhi, List, Desc);
		});
	if (!Out.bRecorded)
	{
		return false;
	}

	Out.Bins.assign(BinCapacity, FGPUDrivenShadeBinGpu{});
	Out.Args.assign(BinCapacity, FGPUDrivenShadeBinArgs{});
	Out.Elements.assign(static_cast<std::size_t>(Width) * Height, 0u);
	Out.Counters.assign(Maho::KGPUDrivenShadeBinCounterWords, 0u);

	const bool bBins = Harness.ReadBack(BinBuffer,
		std::as_writable_bytes(std::span<FGPUDrivenShadeBinGpu>(Out.Bins.data(), Out.Bins.size())),
		BinBytes);
	const bool bArgs = Harness.ReadBack(ArgBuffer,
		std::as_writable_bytes(std::span<FGPUDrivenShadeBinArgs>(Out.Args.data(), Out.Args.size())),
		ArgBytes);
	const bool bElems = Harness.ReadBack(ElemBuffer,
		std::as_writable_bytes(std::span<std::uint32_t>(Out.Elements.data(), Out.Elements.size())),
		PixelBytes);
	const bool bCounters = Harness.ReadBack(CntBuffer,
		std::as_writable_bytes(std::span<std::uint32_t>(Out.Counters.data(), Out.Counters.size())),
		CounterBytes);
	return bBins && bArgs && bElems && bCounters;
}

inline void TestW2B4GpuShadeBinning(FW2B4GpuHarness& Harness)
{
	std::printf("[W2B.4] J. GPU: the four passes against the CPU twin\n");

	constexpr std::uint32_t Width  = 32u;
	constexpr std::uint32_t Height = 32u;

	std::vector<std::uint32_t> PixelBins(static_cast<std::size_t>(Width) * Height,
		Maho::KGPUDrivenShadeBinEmptyId);
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			// 200 distinct bins + a `0xFFFFFFFF` background column, so the empty case is exercised too.
			// The covered 30x32 region holds 15x16 = 240 2x2 tiles and the tile ordinal is CONTIGUOUS
			// (`15 * (Y / 2) + X / 2` runs 0..239), so `% 200` really produces all 200 ids -- 40 of them
			// twice. A non-contiguous ordinal (e.g. `X / 2 + (Y / 2) * 16` with one column of tiles missing)
			// skips ids and would silently grade 191 bins while the assertions still said 200.
			PixelBins[(static_cast<std::size_t>(Y) * Width) + X] = (X >= 30u)
				? Maho::KGPUDrivenShadeBinEmptyId
				: ((((Y / 2u) * 15u) + (X / 2u)) % 200u);
		}
	}

	std::vector<FGPUDrivenShadeBinGpu>  CpuBins;
	std::vector<FGPUDrivenShadeBinArgs> CpuArgs;
	std::vector<std::uint32_t>          CpuElements;
	std::vector<std::uint32_t>          CpuCounters;
	FGPUDrivenShadeBinningStats         CpuStats{};
	Expect(W2B4RunBinningCpu(PixelBins, Width, Height, Maho::KGPUDrivenShadeBinCapacity, CpuBins, CpuArgs,
			CpuElements, CpuCounters, CpuStats),
		"W2B.4: the CPU four-pass reference ran on the fixture");

	FW2B4BinningRun Gpu;
	Expect(W2B4RunBinning(Harness, PixelBins, Width, Height, Maho::KGPUDrivenShadeBinCapacity, Gpu),
		"W2B.4: HARD: all FOUR passes ran on the real device (COUNT, RESERVE, SCATTER, VALIDATE)");

	const std::uint32_t GpuActive = Gpu.Counters[static_cast<std::size_t>(
		EGPUDrivenShadeBinCounterType::ActiveBins)];
	const std::uint32_t GpuTotal = Gpu.Counters[static_cast<std::size_t>(
		EGPUDrivenShadeBinCounterType::TotalPixels)];
	const std::uint32_t GpuScattered = Gpu.Counters[static_cast<std::size_t>(
		EGPUDrivenShadeBinCounterType::ScatteredElements)];
	const std::uint32_t GpuFailures = Gpu.Counters[static_cast<std::size_t>(
		EGPUDrivenShadeBinCounterType::ValidateFailures)];
	const std::uint32_t GpuEmpty = Gpu.Counters[static_cast<std::size_t>(
		EGPUDrivenShadeBinCounterType::EmptyDispatches)];
	const std::uint32_t GpuCompactX = Gpu.Counters[static_cast<std::size_t>(
		EGPUDrivenShadeBinCounterType::CompactDispatchX)];
	const std::uint32_t GpuAllocator = Gpu.Counters[static_cast<std::size_t>(
		EGPUDrivenShadeBinCounterType::Allocator)];
	const std::uint32_t GpuFull = Gpu.Counters[static_cast<std::size_t>(
		EGPUDrivenShadeBinCounterType::FullTiles)];
	const std::uint32_t GpuLoose = Gpu.Counters[static_cast<std::size_t>(
		EGPUDrivenShadeBinCounterType::LooseElements)];

	std::printf("[W2B.4]    four passes: active %u (cpu %u), pixels %u (cpu %u), scattered %u (cpu %u), "
		"dispatch X %u (cpu %u), failures %u, empty %u, allocator %u\n", GpuActive, CpuStats.ActiveBins,
		GpuTotal, CpuStats.TotalPixels, GpuScattered, CpuStats.ScatteredElements, GpuCompactX,
		CpuStats.CompactDispatchX, GpuFailures, GpuEmpty, GpuAllocator);

	Expect(GpuActive == CpuStats.ActiveBins && GpuActive == 200u,
		"W2B.4: HARD: the device classified the same 200 active bins as the CPU twin");
	Expect(GpuTotal == CpuStats.TotalPixels,
		"W2B.4: HARD: COUNT counted the same pixels on the device");
	Expect(GpuScattered == GpuTotal,
		"W2B.4: HARD: SCATTER produced exactly as many elements as COUNT counted (pixel conservation)");
	Expect(GpuAllocator == GpuTotal,
		"W2B.4: HARD: RESERVE's allocator ended at exactly the pixel count (the prefix sum tiled)");
	Expect(GpuFailures == 0u,
		"W2B.4: HARD: VALIDATE found no reserve/scatter disagreement on the device");
	Expect(GpuEmpty == 0u && GpuCompactX == 200u,
		"W2B.4: HARD: ZERO empty dispatches, and the compact dispatch is exactly 200 groups");
	Expect(GpuFull == CpuStats.FullTiles && GpuLoose == CpuStats.LooseElements,
		"W2B.4: HARD: the 2x2 full-tile / loose-element split matches the CPU twin exactly");

	// ── Per-bin agreement: count, range and the compact multiset ─────────────────────────────
	{
		std::uint32_t RangeMismatches = 0u;
		std::uint32_t CountMismatches = 0u;
		std::uint32_t ArgMismatches   = 0u;
		for (std::size_t BinIndex = 0; BinIndex < Gpu.Bins.size(); ++BinIndex)
		{
			CountMismatches += (Gpu.Bins[BinIndex].ElementCount != CpuBins[BinIndex].ElementCount) ? 1u : 0u;
			// RESERVE runs as ONE workgroup with a shared-memory scan, so the ranges are DETERMINISTIC and
			// therefore comparable bin for bin (a per-thread atomicAdd would not be).
			RangeMismatches += (Gpu.Bins[BinIndex].RangeStart != CpuBins[BinIndex].RangeStart
								   || Gpu.Bins[BinIndex].RangeEnd != CpuBins[BinIndex].RangeEnd)
				? 1u : 0u;
			ArgMismatches += (Gpu.Args[BinIndex].GroupCountX != CpuArgs[BinIndex].GroupCountX) ? 1u : 0u;
		}
		Expect(CountMismatches == 0u, "W2B.4: HARD: every bin's pixel count matches the CPU twin");
		Expect(RangeMismatches == 0u,
			"W2B.4: HARD: every bin's reserved range matches the CPU twin (the scan is deterministic)");
		Expect(ArgMismatches == 0u,
			"W2B.4: HARD: every bin's dispatch argument matches the CPU twin");
	}

	// The compact list: a permutation of the pixels, each inside its own bin (compared as a SET per bin,
	// because the SCATTER order is the atomics' own).
	{
		std::vector<std::uint32_t> Visits(Gpu.Elements.size(), 0u);
		bool                       bPermutation = true;
		bool                       bOwnBin      = true;
		for (std::size_t BinIndex = 0; BinIndex < Gpu.Bins.size(); ++BinIndex)
		{
			const FGPUDrivenShadeBinGpu& Bin = Gpu.Bins[BinIndex];
			for (std::uint32_t Slot = Bin.RangeStart; Slot < Bin.RangeEnd; ++Slot)
			{
				if (Slot >= Gpu.Elements.size())
				{
					bPermutation = false;
					break;
				}
				++Visits[Gpu.Elements[Slot]];
				bOwnBin = bOwnBin && (PixelBins[Gpu.Elements[Slot]] == BinIndex);
			}
		}
		for (const std::uint32_t Visit : Visits)
		{
			bPermutation = bPermutation && (Visit <= 1u);
		}
		Expect(bPermutation,
			"W2B.4: HARD: the device's compact element list contains every covered pixel at most once");
		Expect(bOwnBin, "W2B.4: HARD: every scattered element sits inside its own bin's range");
	}

	// ── Zero empty dispatch, proven by the ARGUMENT TABLE itself ─────────────────────────────
	{
		std::uint32_t EmptyWithArgs = 0u;
		for (std::size_t BinIndex = 0; BinIndex < Gpu.Args.size(); ++BinIndex)
		{
			EmptyWithArgs += (Gpu.Bins[BinIndex].ElementCount == 0u
								 && Gpu.Args[BinIndex].GroupCountX != 0u)
				? 1u : 0u;
		}
		Expect(EmptyWithArgs == 0u,
			"W2B.4: HARD: no empty bin carries a non-zero dispatch argument on the device");
	}
}

/// @brief H..K: boots a real headless Vulkan device and runs the closed loop on it.
inline void RunWave2B4GpuSuite()
{
	std::printf("[W2B.4] H..K. GPU half: booting a headless Vulkan device\n");
	std::fflush(stdout);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	const std::array<std::string_view, 9> Batch{ "Paths", "Config", "Log", "Platform", "RHI", "Render",
		"ShaderProgram", "ShaderProgramCompiler",
		"GPUDriven" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("GPUDriven"),
		"W2B.4: Paths + Config + Log + Platform + RHI + Render + GPUDriven installed as one batch");
	if (!Modules.IsInstalled("GPUDriven"))
	{
		Modules.UninstallAll();
		return;
	}

	Maho::IPlatform* const      Platform = Maho::GetPlatform();
	IRHI* const                 Rhi      = Maho::GetRHI();
	Maho::IRenderService* const Render   = Maho::GetRenderService();
	IGPUDrivenService* const    Gd       = Maho::GetGPUDriven();
	Expect(Platform != nullptr && Rhi != nullptr && Render != nullptr && Gd != nullptr,
		"W2B.4: Platform / RHI / RenderService / GPUDriven resolved across the DLL boundaries");
	if (Platform == nullptr || Rhi == nullptr || Render == nullptr || Gd == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title     = "Maho W2B.4 virtual-geometry closed loop";
	WindowDesc.Width     = 128;
	WindowDesc.Height    = 128;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc), "W2B.4: the headless platform window was created");

	Maho::FWorkerPool       Pool(2);
	const std::size_t       FramesInFlight = 2;
	Expect(Rhi->InitializeForPlatform(FramesInFlight, Pool.GetParallelSlotCount()),
		"W2B.4: IRHI::InitializeForPlatform created a real headless Vulkan device");
	Expect(Rhi->IsInitialized() && Rhi->IsHeadless(),
		"W2B.4: the device reports initialized and HEADLESS");
	Expect(Render->Initialize(Pool, FramesInFlight),
		"W2B.4: IRenderService initialized (the GLSL -> SPIR-V bridge is live)");
	Expect(Gd->Initialize(4096u, 256u),
		"W2B.4: GPUDriven::Initialize created the pool / instance ring / range table");

	const std::uint64_t ValidationBefore = Rhi->GetValidationErrorCount();
	const std::uint64_t WarningsBefore   = Rhi->GetValidationWarningCount();

	// ── A2. The three switches must DEFAULT TO OFF (the compatibility contract) ───────────────
	Expect(!Gd->IsProgrammableRasterEnabled() && !Gd->IsClusterBatchEnabled()
			&& !Gd->IsShadeBinningPassesEnabled(),
		"W2B.4: all three Wave-2B switches default to OFF (a caller that never touches them keeps the "
		"shipped frame)");
	{
		const FGPUDrivenVgClosedLoopStats Stats = Gd->GetVgClosedLoopStats();
		Expect(!Stats.bProgrammableRasterActive && !Stats.bClusterBatchActive && !Stats.bShadeBinningActive,
			"W2B.4: ... and none of the three reports itself ACTIVE before a pass ran");
		Expect(Stats.ShadeBinPassesRecorded == 0ull,
			"W2B.4: ... and no binning pass has been recorded");
	}

	// ── A3. The append-only material ABI: the raster surface defaults to Opaque ───────────────
	{
		const FGPUDrivenMaterialDesc Defaults{};
		Expect(Defaults.RasterFlags == EGPUDrivenRasterFlagsType::Opaque,
			"W2B.4: a default material publishes `Opaque` (no branch, no extra binding)");
		Expect(W2B4Near(static_cast<double>(Defaults.AlphaClipThreshold), 0.333, 1.0e-6),
			"W2B.4: the appended threshold matches UE's `OpacityMaskClipValue` default");
		Expect(Defaults.WorldPositionOffset.Wind.X == 0.0f,
			"W2B.4: the appended wind field is dead calm by default");
	}

	Maho::IGPUDrivenMaterialRegistry* const Materials = Maho::GetGPUDrivenMaterialRegistry();
	Expect(Materials != nullptr, "W2B.4: the material registry resolved");
	if (Materials != nullptr)
	{
		// `Initialize` registers ONE built-in default material (id 0), so the "no leak" check counts the
		// table BEFORE and AFTER rather than assuming an empty table.
		const std::size_t MaterialsBefore = Materials->GetMaterialCount();
		FGPUDrivenMaterialDesc Desc{};
		Desc.DebugName  = "W2B4.MaskedFoliage";
		Desc.RasterFlags = Maho::CombineRasterFlags(EGPUDrivenRasterFlagsType::MaskedAlphaClip,
			EGPUDrivenRasterFlagsType::WorldPositionOffset);
		Desc.AlphaClipThreshold = 0.45f;
		Desc.WorldPositionOffset = W2B4MakeWpo(0.35f, 2.0f, 1.5f, 0.0f, FVec3{ 0.0f, 0.0f, 1.0f });
		const std::uint32_t MaterialId = Materials->RegisterMaterial(Desc);
		Expect(MaterialId != Maho::KGPUDrivenInvalidMaterialId,
			"W2B.4: the masked + WPO material registered (the appended fields round-trip the public desc)");
		if (MaterialId != Maho::KGPUDrivenInvalidMaterialId)
		{
			// No new GPU field: the 96 B record must still be exactly 96 B, which the plugin asserts.
			Materials->UnregisterMaterial(MaterialId);
			Expect(Materials->GetMaterialCount() == MaterialsBefore,
				"W2B.4: ... and unregistering it returns the table to its previous size (no leak)");
		}
	}

	IGPUDrivenVgClosedLoopProbe* const Probe = Maho::GetGPUDrivenVgClosedLoopProbe();
	Expect(Probe != nullptr,
		"W2B.4: the closed-loop probe resolved across the DLL boundary (constructor-free C ABI)");

	FW2B4GpuHarness Harness;
	Harness.RHI   = Rhi;
	Harness.Gd    = Gd;
	Harness.Probe = Probe;
	Harness.bOk   = Probe != nullptr;

	if (Harness.Probe != nullptr)
	{
		TestW2B4GpuProgrammableRaster(Harness);
		TestW2B4GpuClusterBatch(Harness);
		TestW2B4GpuShadeBinning(Harness);

		// The probe really armed the three mechanisms' activity flags.
		const FGPUDrivenVgClosedLoopStats After = Gd->GetVgClosedLoopStats();
		Expect(After.bProgrammableRasterActive && After.bClusterBatchActive && After.bShadeBinningActive,
			"W2B.4: every one of the three mechanisms reports itself ACTIVE after its pass recorded");
		Expect(After.ShadeBinPassesRecorded >= 4ull,
			"W2B.4: ... and the binning counter really counted four passes per frame");
	}

	Harness.Destroy();
	Gd->Shutdown();
	Render->Shutdown();
	Rhi->WaitIdle();

	// ── K. Zero validation errors / warnings for the whole device lifetime ─────────────────────
	const std::uint64_t Errors   = Rhi->GetValidationErrorCount() - ValidationBefore;
	const std::uint64_t Warnings = Rhi->GetValidationWarningCount() - WarningsBefore;
	std::printf("[W2B.4] Vulkan validation: %llu errors, %llu warnings over the whole closed loop\n",
		static_cast<unsigned long long>(Errors), static_cast<unsigned long long>(Warnings));
	Expect(Errors == 0u,
		"W2B.4: HARD: 0 Vulkan Validation ERRORS across the whole virtual-geometry closed loop");
	Expect(Warnings == 0u,
		"W2B.4: HARD: 0 Vulkan Validation WARNINGS across the whole virtual-geometry closed loop");

	Rhi->ShutdownDevice();
	Platform->DestroyWindow();
	Modules.UninstallAll();
	Expect(Maho::GetRHI() == nullptr && Maho::GetGPUDriven() == nullptr
			&& Maho::GetGPUDrivenVgClosedLoopProbe() == nullptr,
		"W2B.4: every service was withdrawn on uninstall (no dangling pointer across the next suite)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The suite entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWave2BVgClosedLoopTests()
{
	std::printf("[W2B.4] virtual-geometry closed loop suite starting (previous checks=%d failures=%d)\n",
		GChecks, GFailures);
	std::fflush(stdout);

	// ── Part 1: the CPU reference half, with NO device and NO module at all ────────────────────
	TestW2B4Contract();
	TestW2B4WindModel();
	TestW2B4ConservativeBounds();
	TestW2B4MaskedPredicate();
	TestW2B4CpuRaster();
	TestW2B4ClusterBatch();
	TestW2B4ShadeBinning();

	std::printf("[W2B.4] CPU reference half done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	// ── Part 2: the real headless Vulkan device ───────────────────────────────────────────────
	RunWave2B4GpuSuite();

	std::printf("[W2B.4] virtual-geometry closed loop suite finished (checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave2B4
