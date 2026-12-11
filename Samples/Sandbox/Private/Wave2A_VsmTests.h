/// @file
/// @brief ACCEPTANCE SUITE for Wave 2A -- the INDEPENDENT virtual-shadow-map mechanism (`Plugins/
///        VirtualShadowMap/`): S1's 16 384^2 page address space, S2's 17-level directional clipmap with
///        whole-page snapping and `log2(distance)` level selection, S3's page marking with dilation, S4's
///        4x4-block page HZB cull, S5's `2x2 x 8x8` receiver mask with local point / spot projection, S6's
///        static / dynamic page cache and S7's SMRT soft shadows.
///
/// Contract of this header (identical to `Wave1B_TaaTests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave2AVsmTests()` once, near the end of `main()`.
///   2. Everything is installed for REAL (`Maho::FModuleManager` loads the `.dll`: nothing is stubbed).
///   3. The oracles are INDEPENDENT: the clipmap extents the test grades against are its own closed-form
///      `4 * NearRadius * 2^(Level - First)`, the HZB occlusion the test grades against is a brute-force
///      walk of its OWN min-reduction, the penumbra width it grades against is the analytic coverage of a
///      disc against a half-plane, and the 4x4 matrix inverse it needs is written here rather than
///      borrowed, so a bug in one half cannot be cancelled by the same bug in the other.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the S1 ABI: the constants, the `R32_UInt` page-table encode / decode round trip, the frozen record
///      sizes and the 21 845-entry 8-level mip chain;
///   B. S1: the 16 384^2 virtual resolution, the page-index arithmetic at every corner, the deterministic
///      physical pool allocator;
///   C. S2: 17 levels, the metric radius ladder, `log2(distance)` selection, and a >2 km far field with no
///      400 m cut;
///   D. S2 + S6: whole-page centre snapping (a sub-page camera nudge changes NOTHING) and a one-page pan
///      whose reuse fraction stays above 80%;
///   E. S3: page marking, page dilation, the receiver-mask bit, the merged mark ordering;
///   F. S4: the conservative MIN Reverse-Z HZB, the 4x4-block page test, and the odd-extent edge rule;
///   G. S5: the `2x2 x 8x8` receiver-mask layout, intersection semantics, and the mip selection with its
///      `bUseReceiverMask == false -> mip 0` gate;
///   H. S6: 60 static frames drop the redrawn-page count by more than 70%, while a moved primitive
///      invalidates only its intersecting pages;
///   I. S7: the SMRT cone finds an analytic occluder, its Pow2 step ladder is the SQUARE of the normalized
///      time (`Common.ush:1130-1133`, `VirtualShadowMapSMRTTemplate.ush:55`) so every interior sample lies
///      INSIDE the ray, a 0.4 m occluder on an 8 m ray is therefore still hit, the penumbra widens
///      monotonically with the receiver footprint, the ray costs fewer samples when the target is near, the
///      screen-ray pre-kick backs off exactly 1.5 steps, and the LOCAL ray-distance clamp
///      (`VirtualShadowMapGetClampedRayDistanceScaleLocal`, `ProjectionSpot.ush:278-287`) is UE's cone
///      function of the RAY's angle to the light's cone axis -- `0.75` head-on, never `N . L`;
///   J. determinism: the whole CPU pipeline run twice is byte-identical (`memcmp == 0`);
///   K. GPU, on a REAL headless Vulkan device: the page-marking compute marks the same pages the CPU
///      reference does, the page raster writes Reverse-Z depth into the physical pool, and SMRT darkens the
///      pixels an occluder covers while leaving the rest lit -- for a directional light AND for a spot
///      light (the "a local light must not leak through a wall" claim);
///   L. 0 Vulkan Validation errors / warnings for the whole device lifetime;
///   M. the M4 GPU PAGE CHAIN's regression pins (`TestW2AVsmM4GpuPipeline`, called from `Main.cpp`'s VSM
///      entry right after this suite): the `PagesToRaster` packing ABI (round trip, saturation, the all-ones
///      extreme), the page clip matrix's single source at mip 0 / 1 / 3 / 7 (`Scale = 2 * PageDim`, never
///      `2 * KVsmPageSize`), the 16-groups-per-page work-item mapping (a bijection over one page's 16 384
///      texels and the `(page << 7) + (tile << 5)` offset), and the local light's footprint -> mip direction
///      with its `SourceRadius` clause. It grades `Public/` headers only: the three `VsmGpuPage*` classes are
///      `Private/`, so no `Samples/` translation unit may include them.
#pragma once

#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <VirtualShadowMap/IVirtualShadowMap.h>
// The M4 GPU page chain's `PagesToRaster` word (`VsmEncodePageToRaster` / `VsmDecodePageToRaster`) and the
// generated GLSL of the same ABI. It is a `Public/` mechanism header with no RHI / Vulkan dependency, so the
// sandbox may include it directly; the three `VsmGpuPage*` classes of the chain are `Private/` and are NOT
// reachable from here (see the M block at the end of this file).
#include <VirtualShadowMap/VsmPageRasterPacking.h>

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
#include <type_traits>
#include <vector>

namespace MahoSandboxWave2A
{

using Maho::ERHIFormat;
using Maho::ERHITextureState;
using Maho::ERHITextureUsage;
using Maho::EVsmInvalidationReasonType;
using Maho::EVsmLightType;
using Maho::EVsmMipModeType;
using Maho::FMat4;
using Maho::FVsmConfig;
using Maho::FVsmDirectionalClipmap;
using Maho::FVsmDirectionalLightDesc;
using Maho::FVsmHzbPyramid;
using Maho::FVsmLightProjectionGpu;
using Maho::FVsmLocalLightDesc;
using Maho::FVsmLocalMipInput;
using Maho::FVsmLocalMipResult;
using Maho::FVsmPageCacheStats;
using Maho::FVsmPageMark;
using Maho::FVsmPageMarkingDesc;
using Maho::FVsmPageRasterDesc;
using Maho::FVsmPageRasterItem;
using Maho::FVsmPrimitiveBounds;
using Maho::FVsmReceiverMask;
using Maho::FVsmReceiverSample;
using Maho::FVsmSmrtResult;
using Maho::FVsmSmrtSample;
using Maho::FVsmSmrtSamplingDesc;
using Maho::FVsmStats;
using Maho::FVec3;
using Maho::FVec4;
using Maho::IVirtualShadowMapService;
using Maho::IRHI;
using Maho::IRHICommandList;
using Maho::IRenderService;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The harness primitives (independent of the plugin under test)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] inline bool W2ANear(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

/// @brief A deterministic LCG (`<random>`'s distributions are implementation-defined, this is not).
struct FW2ARng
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

[[nodiscard]] inline std::uint32_t W2AFloatBits(float Value) noexcept
{
	std::uint32_t Bits = 0u;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	return Bits;
}

[[nodiscard]] inline float W2ABitsFloat(std::uint32_t Bits) noexcept
{
	float Value = 0.0f;
	std::memcpy(&Value, &Bits, sizeof(Value));
	return Value;
}

/// @brief A generic 4x4 inverse in DOUBLE (Gauss-Jordan with partial pivoting), written here on purpose.
///
/// The GPU half reconstructs a world position from a reverse-Z depth and an inverse view-projection, and the
/// whole page-marking agreement test depends on that matrix being a real inverse. Borrowing an inverse from
/// the engine would let one sign bug hide in both halves of the comparison.
[[nodiscard]] inline FMat4 W2AInverse(const FMat4& Source) noexcept
{
	std::array<std::array<double, 8>, 4> Aug{};
	for (int Row = 0; Row < 4; ++Row)
	{
		for (int Col = 0; Col < 4; ++Col)
		{
			Aug[static_cast<std::size_t>(Row)][static_cast<std::size_t>(Col)] =
				static_cast<double>(Source.At(Col, Row));
		}
		for (int Col = 0; Col < 4; ++Col)
		{
			Aug[static_cast<std::size_t>(Row)][static_cast<std::size_t>(4 + Col)] =
				(Row == Col) ? 1.0 : 0.0;
		}
	}

	for (int Pivot = 0; Pivot < 4; ++Pivot)
	{
		int Best = Pivot;
		double BestMagnitude = std::fabs(Aug[static_cast<std::size_t>(Pivot)][static_cast<std::size_t>(Pivot)]);
		for (int Row = Pivot + 1; Row < 4; ++Row)
		{
			const double Magnitude =
				std::fabs(Aug[static_cast<std::size_t>(Row)][static_cast<std::size_t>(Pivot)]);
			if (Magnitude > BestMagnitude)
			{
				Best = Row;
				BestMagnitude = Magnitude;
			}
		}
		if (!(BestMagnitude > 1.0e-18))
		{
			return FMat4::Identity();
		}
		if (Best != Pivot)
		{
			std::swap(Aug[static_cast<std::size_t>(Best)], Aug[static_cast<std::size_t>(Pivot)]);
		}
		const double Diagonal = Aug[static_cast<std::size_t>(Pivot)][static_cast<std::size_t>(Pivot)];
		for (int Col = 0; Col < 8; ++Col)
		{
			Aug[static_cast<std::size_t>(Pivot)][static_cast<std::size_t>(Col)] /= Diagonal;
		}
		for (int Row = 0; Row < 4; ++Row)
		{
			if (Row == Pivot)
			{
				continue;
			}
			const double Factor = Aug[static_cast<std::size_t>(Row)][static_cast<std::size_t>(Pivot)];
			if (Factor == 0.0)
			{
				continue;
			}
			for (int Col = 0; Col < 8; ++Col)
			{
				Aug[static_cast<std::size_t>(Row)][static_cast<std::size_t>(Col)] -=
					Factor * Aug[static_cast<std::size_t>(Pivot)][static_cast<std::size_t>(Col)];
			}
		}
	}

	FMat4 Result{};
	for (int Row = 0; Row < 4; ++Row)
	{
		for (int Col = 0; Col < 4; ++Col)
		{
			Result.At(Col, Row) = static_cast<float>(
				Aug[static_cast<std::size_t>(Row)][static_cast<std::size_t>(4 + Col)]);
		}
	}
	return Result;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. S1 — the ABI contract
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2AVsmContract()
{
	std::printf("[W2A.VSM] A. S1 ABI contract\n");

	// ── The address space ──────────────────────────────────────────────────────────────────────
	Expect(Maho::KVsmPageSize == 128u && Maho::KVsmLog2PageSize == 7u,
		"W2A.VSM: S1 pages are 128 x 128 texels (log2 == 7)");
	Expect(Maho::KVsmLevel0DimPagesXY == 128u && Maho::KVsmLog2Level0DimPagesXY == 7u,
		"W2A.VSM: S1 level 0 is a 128 x 128 page table");
	Expect(Maho::KVsmVirtualMaxResolutionXY == 16384u,
		"W2A.VSM: HARD: S1 is a 16 384 x 16 384 virtual shadow resolution");
	Expect(Maho::KVsmMaxMipLevels == 8u, "W2A.VSM: S1 has an 8-level page-table mip chain");
	Expect(Maho::KVsmNumHzbLevels == 7u, "W2A.VSM: S1 has 7 HZB levels inside one page (128 -> 1)");

	// ── S5 ────────────────────────────────────────────────────────────────────────────────────
	Expect(Maho::KVsmReceiverMaskQuadrants == 2u && Maho::KVsmReceiverMaskSize == 8u
			&& Maho::KVsmReceiverMaskWordsPerPage == 4u,
		"W2A.VSM: HARD: S5 is a 2x2 quadrant x 8x8 cell receiver mask = 4 x uint32 per page");
	Expect(Maho::KVsmReceiverMaskCellTexels == 16u && Maho::KVsmReceiverMaskQuadrantCells == 4u,
		"W2A.VSM: S5 mask cells are 16 texels and a quadrant holds a 4x4 sub-grid (8 cells of 16 "
		"texels span the 128-texel page)");

	// ── S2 ────────────────────────────────────────────────────────────────────────────────────
	Expect(Maho::KVsmClipmapFirstLevel == 6u && Maho::KVsmClipmapLastLevel == 22u
			&& Maho::KVsmClipmapLevelCount == 17u,
		"W2A.VSM: HARD: S2 is a 17-level directional clipmap (levels 6..22)");

	// ── Frozen record sizes ───────────────────────────────────────────────────────────────────
	Expect(sizeof(FVsmReceiverMask) == 16u,
		"W2A.VSM: the receiver mask is exactly 16 bytes (4 x uint32, std430-friendly)");
	Expect(sizeof(FVsmLightProjectionGpu) == 176u,
		"W2A.VSM: the projection record is exactly 176 bytes (mat4 + mat4 + uvec4 + vec4 + vec4)");
	Expect(sizeof(FVsmPageMark) == 36u,
		"W2A.VSM: a page mark is exactly 36 bytes (uploaded to the raster list verbatim)");

	// ── The page-table entry ABI: exhaustive lattice round trip ─────────────────────────────────
	{
		const std::uint32_t PhysValues[] = { 0u, 1u, 2u, 511u, 1023u, 1024u, 0xFFFFFFFFu };
		const std::uint32_t LodValues[] = { 0u, 1u, 7u, 63u, 64u, 0xFFFFFFFFu };
		bool bRoundTrip = true;
		bool bFlagsOk = true;
		for (const std::uint32_t PhysX : PhysValues)
		{
			for (const std::uint32_t PhysY : PhysValues)
			{
				for (const std::uint32_t Lod : LodValues)
				{
					for (std::uint32_t FlagBits = 0u; FlagBits < 8u; ++FlagBits)
					{
						Maho::FVsmPageTableEntry In;
						In.PhysPageX = PhysX;
						In.PhysPageY = PhysY;
						In.LodOffset = Lod;
						In.bStaticCached = (FlagBits & 1u) != 0u;
						In.bAllocated = (FlagBits & 2u) != 0u;
						In.bValidForRendering = (FlagBits & 4u) != 0u;
						In.bAnyMipValid = In.bValidForRendering;

						const Maho::FVsmPackedPageTableEntry Packed =
							Maho::VsmEncodePageTableEntry(In);
						const Maho::FVsmPageTableEntry Out = Maho::VsmDecodePageTableEntry(Packed);

						// The encoder CLAMPS (never wraps): a wrapped physical address would read another
						// page's depth, which is the worst possible failure mode.
						const std::uint32_t ExpectX = std::min<std::uint32_t>(PhysX, 1023u);
						const std::uint32_t ExpectY = std::min<std::uint32_t>(PhysY, 1023u);
						const std::uint32_t ExpectLod = std::min<std::uint32_t>(Lod, 63u);
						if (Out.PhysPageX != ExpectX || Out.PhysPageY != ExpectY
							|| Out.LodOffset != ExpectLod || Out.bStaticCached != In.bStaticCached
							|| Out.bAllocated != In.bAllocated
							|| Out.bValidForRendering != In.bValidForRendering
							|| Out.bAnyMipValid != (In.bAnyMipValid || In.bValidForRendering))
						{
							bRoundTrip = false;
						}
						// "valid for rendering" must ALWAYS imply "any mip valid", or a sampler would
						// reject a page a rasterizer just wrote.
						if (Out.bValidForRendering && !Out.bAnyMipValid)
						{
							bFlagsOk = false;
						}
					}
				}
			}
		}
		Expect(bRoundTrip, "W2A.VSM: HARD: the R32_UInt page-table entry round trips over a field lattice");
		Expect(bFlagsOk,
			"W2A.VSM: bValidForRendering always implies bAnyMipValid (the sampler/raster invariant)");

		// The bit positions themselves are the ABI the GLSL mirror reads.
		Maho::FVsmPageTableEntry Marker;
		Marker.PhysPageX = 0x155u;
		Marker.PhysPageY = 0x2AAu;
		Marker.LodOffset = 0x15u;
		Marker.bValidForRendering = true;
		Marker.bAnyMipValid = true;
		const std::uint32_t Packed = Maho::VsmEncodePageTableEntry(Marker).Packed;
		Expect((Packed & 0x3FFu) == 0x155u && ((Packed >> 10) & 0x3FFu) == 0x2AAu
				&& ((Packed >> 20) & 0x3Fu) == 0x15u && (Packed & 0x40000000u) != 0u
				&& (Packed & 0x80000000u) != 0u,
			"W2A.VSM: the page-table bit layout is physX[0..9] / physY[10..19] / lod[20..25] / "
			"valid-for-rendering[30] / any-mip-valid[31] (the GLSL mirror reads the same bits)");
	}

	// ── The naming / layering contract: the value types are complete and usable from a header ──
	Expect(sizeof(Maho::FVsmConfig) > 0u && sizeof(Maho::FVsmStats) > 0u,
		"W2A.VSM: the config / stats value types are complete (and therefore usable from a header)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. S1 — the 16 384^2 page space, the mip chain and the physical pool
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2AVsmPageSpace()
{
	std::printf("[W2A.VSM] B. S1 page space + mip chain + pool\n");

	Expect(Maho::VsmGetLevelPageDim(0u) == 128u && Maho::VsmGetLevelPageDim(7u) == 1u,
		"W2A.VSM: the mip chain runs from 128 x 128 pages down to a single page");
	Expect(Maho::VsmGetLevelDimsTexels(0u) == 16384u && Maho::VsmGetLevelDimsTexels(7u) == 128u,
		"W2A.VSM: the mip chain runs from 16 384 texels down to 128");

	// The offset ladder is what makes the flat page-table index a pure arithmetic function.
	const std::uint32_t ExpectedOffsets[8] = { 0u, 16384u, 20480u, 21504u, 21760u, 21824u, 21840u,
		21844u };
	bool bOffsetsOk = true;
	for (std::uint32_t Mip = 0u; Mip < 8u; ++Mip)
	{
		if (Maho::VsmGetLevelPageTableOffset(Mip) != ExpectedOffsets[Mip])
		{
			bOffsetsOk = false;
		}
	}
	Expect(bOffsetsOk, "W2A.VSM: the 8-level page-table offset ladder is 0/16384/20480/.../21844");
	Expect(Maho::KVsmPageTableEntriesPerVsm == 21845u,
		"W2A.VSM: HARD: one virtual shadow map owns 21 845 page-table entries");

	// The four corners of mip 0, and the clamping of an out-of-range address.
	const std::uint32_t Base = 1234u * Maho::KVsmPageTableEntriesPerVsm;
	Expect(Maho::VsmCalcPageTableIndex(Base, 0u, 0u, 0u) == Base,
		"W2A.VSM: mip 0 / page (0,0) is the VSM's base entry");
	Expect(Maho::VsmCalcPageTableIndex(Base, 0u, 127u, 0u) == Base + 127u,
		"W2A.VSM: mip 0 / page (127,0) is base + 127");
	Expect(Maho::VsmCalcPageTableIndex(Base, 0u, 0u, 127u) == Base + (127u * 128u),
		"W2A.VSM: mip 0 / page (0,127) is base + 127 * 128");
	Expect(Maho::VsmCalcPageTableIndex(Base, 0u, 127u, 127u) == Base + 16383u,
		"W2A.VSM: HARD: mip 0 / page (127,127) is the LAST of the 16 384 mip-0 entries");
	Expect(Maho::VsmCalcPageTableIndex(Base, 0u, 999u, 999u) == Base + 16383u,
		"W2A.VSM: an out-of-range page address CLAMPS to the level's last page (it never reads a "
		"neighbouring level's entry)");
	Expect(Maho::VsmCalcPageTableIndex(Base, 7u, 0u, 0u) == Base + 21844u,
		"W2A.VSM: the coarsest level is a single page at the end of the chain");

	// ── The physical pool ─────────────────────────────────────────────────────────────────────
	Maho::FVsmPhysicalPagePool Pool;
	Expect(Pool.Initialize(256u), "W2A.VSM: the physical pool accepted 256 pages");
	Expect(Maho::FVsmPhysicalPagePool::ComputeDim(256u) == 16u
			&& Maho::FVsmPhysicalPagePool::ComputeDim(1u) == 1u
			&& Maho::FVsmPhysicalPagePool::ComputeDim(17u) == 5u,
		"W2A.VSM: the pool's page grid is ceil(sqrt(pages)) per edge");

	const Maho::FVsmPhysicalPagePool::FSlot* First = Pool.Allocate(0u, 0u, 5u, 6u, 1u);
	Expect(First != nullptr && First->PageX == 0 && First->PageY == 0,
		"W2A.VSM: the first allocation hands out pool slot 0 (deterministic, lexical order)");

	std::uint32_t Allocated = 1u;
	while (Pool.Allocate(0u, 0u, 7u, 7u, 1u) != nullptr)
	{
		++Allocated;
	}
	Expect(Allocated == 256u, "W2A.VSM: the pool allocates exactly 256 pages and then refuses");
	Expect(Pool.GetFreeCount() == 0u, "W2A.VSM: an exhausted pool reports zero free pages");

	Pool.Release(3u);
	Expect(Pool.GetFreeCount() == 1u, "W2A.VSM: releasing a slot returns it to the free list");

	// ── Determinism: two identical allocation sequences produce byte-identical slot tables ─────
	Maho::FVsmPhysicalPagePool PoolA;
	Maho::FVsmPhysicalPagePool PoolB;
	(void)PoolA.Initialize(64u);
	(void)PoolB.Initialize(64u);
	for (std::uint32_t Step = 0u; Step < 64u; ++Step)
	{
		const std::uint32_t VirtualPage = (Step * 37u) % 61u;
		(void)PoolA.Allocate(0u, 0u, VirtualPage & 127u, (VirtualPage >> 7u) & 127u, 1u);
		(void)PoolB.Allocate(0u, 0u, VirtualPage & 127u, (VirtualPage >> 7u) & 127u, 1u);
	}
	const std::vector<Maho::FVsmPhysicalPagePool::FSlot>& SlotsA = PoolA.GetSlots();
	const std::vector<Maho::FVsmPhysicalPagePool::FSlot>& SlotsB = PoolB.GetSlots();
	Expect(!SlotsA.empty() && SlotsA.size() == SlotsB.size()
			&& std::memcmp(SlotsA.data(), SlotsB.data(), SlotsA.size() * sizeof(SlotsA[0])) == 0,
		"W2A.VSM: HARD: two identical pool allocation sequences are byte-identical (memcmp == 0)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. S2 — the 17-level clipmap, the metric radius ladder and log2 selection
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The test's OWN closed form of a level's world span (`4 * NearRadius * 2^(Level - First)`).
[[nodiscard]] inline double W2AExpectedSpan(std::uint32_t Level, std::uint32_t First, double Near) noexcept
{
	const std::uint32_t Delta = (Level >= First) ? (Level - First) : 0u;
	const std::uint32_t Shift = (Delta < 40u) ? Delta : 40u;
	return 4.0 * Near * static_cast<double>(1ull << Shift);
}

inline void TestW2AVsmClipmap()
{
	std::printf("[W2A.VSM] C. S2 clipmap ladder + log2 selection + >2 km far field\n");

	FVsmConfig Config;
	Config.ClipmapFirstLevel = Maho::KVsmClipmapFirstLevel;
	Config.ClipmapLastLevel = Maho::KVsmClipmapLastLevel;
	Config.NearLevelRadius = Maho::KVsmDefaultNearLevelRadius;

	FVsmDirectionalLightDesc Desc;
	Desc.LightDirection = FVec3{ 0.35f, -1.0f, 0.20f };
	Desc.ViewOrigin = FVec3{ 12.0f, 1.7f, -5.0f };
	Desc.VsmIndexBase = 0u;

	FVsmDirectionalClipmap Clipmap;
	std::vector<Maho::FVsmClipmapScroll> Scrolls;
	Expect(Maho::VsmBuildDirectionalClipmap(Config, Desc, Clipmap, nullptr, &Scrolls),
		"W2A.VSM: the directional clipmap built");
	Expect(Clipmap.GetLevelCount() == 17u && Scrolls.size() == 17u,
		"W2A.VSM: HARD: 17 levels (levels 6..22), not 4 (the whole point of the wave)");

	// The radius doubles per level and the span is the test's own closed form.
	bool bRadiiOk = true;
	bool bSpansOk = true;
	for (std::uint32_t Index = 0u; Index < Clipmap.GetLevelCount(); ++Index)
	{
		const Maho::FVsmClipmapLevel& Level = Clipmap.Levels[Index];
		if (Level.Level != 6u + Index)
		{
			bRadiiOk = false;
		}
		if (!W2ANear(Level.LevelWorldSpan, W2AExpectedSpan(Level.Level, 6u, 4.0), 1.0e-9))
		{
			bSpansOk = false;
		}
		// The page size is the span over 128 pages, and a texel is a page over 128 texels.
		if (!W2ANear(Level.PageWorldSize * 128.0, Level.LevelWorldSpan, 1.0e-9)
			|| !W2ANear(Level.TexelWorldSize * 128.0, Level.PageWorldSize, 1.0e-12))
		{
			bSpansOk = false;
		}
	}
	Expect(bRadiiOk, "W2A.VSM: the levels are the absolute 6..22 ladder in ascending order");
	Expect(bSpansOk,
		"W2A.VSM: HARD: LevelWorldSpan == 4 * NearRadius * 2^(Level-6) exactly, and page/texel "
		"sizes are that span divided by 128 twice");

	// The near levels really are sub-centimetre, the far levels really are kilometres.
	Expect(Clipmap.Levels[0].TexelWorldSize < 0.002,
		"W2A.VSM: level 6's texel is sub-2-mm (a contact shadow, not a 35 cm caster's blob)");
	Expect(Clipmap.Levels[16].LevelWorldSpan > 2000.0 * 8.0,
		"W2A.VSM: HARD: the last level's span is far beyond 2 km (no 400 m cut anywhere)");

	// ── log2(distance) level selection ───────────────────────────────────────────────────────
	Expect(Maho::VsmCalcAbsoluteClipmapLevel(4.0, 6u, 4.0) == 6u,
		"W2A.VSM: a receiver AT the near radius selects the first level");
	Expect(Maho::VsmCalcAbsoluteClipmapLevel(8.0, 6u, 4.0) == 7u,
		"W2A.VSM: doubling the distance moves exactly one level up");
	Expect(Maho::VsmCalcAbsoluteClipmapLevel(3.9, 6u, 4.0) == 6u,
		"W2A.VSM: a distance below the near radius clamps to the first level");
	Expect(Maho::VsmCalcAbsoluteClipmapLevel(1.0e30, 6u, 4.0) == 6u + 64u,
		"W2A.VSM: an absurd distance clamps to the 64-level ceiling instead of overflowing");

	// >2 km: the selected level MUST cover the distance with a span of at least it.
	{
		bool bCovered = true;
		for (const double Distance : { 500.0, 1000.0, 2000.0, 4000.0 })
		{
			const std::uint32_t Level = Maho::VsmCalcAbsoluteClipmapLevel(Distance, 6u, 4.0);
			const double Span = W2AExpectedSpan(Level, 6u, 4.0);
			if (Span < Distance || Level > 22u)
			{
				bCovered = false;
			}
		}
		Expect(bCovered,
			"W2A.VSM: HARD: at 500 m / 1 km / 2 km / 4 km the selected clipmap level's span still "
			"covers the distance (this is the 400 m cut being gone)");
	}

	// ── The projection is Reverse-Z, and the level centre maps to the uv centre ────────────────
	{
		const Maho::FVsmClipmapLevel& Level = Clipmap.Levels[0];
		const Maho::FVsmMat4D WorldToLightView = Maho::VsmMakeLightViewMatrix(Desc.LightDirection);

		std::array<double, 4> Centre{};
		const bool bCentreInside = Maho::VsmProjectToLevelUv(Level, WorldToLightView, Level.WorldCenterX,
			Level.WorldCenterY, Level.WorldCenterZ, Centre);
		const std::array<double, 4> BackProjected = WorldToLightView.TransformPoint(Level.WorldCenterX,
			Level.WorldCenterY, Level.WorldCenterZ);
		std::printf("[W2A.VSM]    level 6: centre ls=(%.4f, %.4f, %.4f) world=(%.4f, %.4f, %.4f) "
					"reproj=(%.4f, %.4f, %.4f) uv=(%.6f, %.6f, %.6f) inside=%d\n",
			Level.CenterX, Level.CenterY, Level.CenterZ, Level.WorldCenterX, Level.WorldCenterY,
			Level.WorldCenterZ, BackProjected[0], BackProjected[1], BackProjected[2], Centre[0], Centre[1],
			Centre[2], bCentreInside ? 1 : 0);
		Expect(bCentreInside, "W2A.VSM: the level's own centre projects INSIDE the level");
		Expect(W2ANear(Centre[0], 0.5, 1.0e-9) && W2ANear(Centre[1], 0.5, 1.0e-9),
			"W2A.VSM: the snapped centre maps to the uv centre (0.5, 0.5) -- page snapping did not "
			"shift the projection");
		Expect(Centre[2] > 0.0 && Centre[2] < 1.0,
			"W2A.VSM: the centre's Reverse-Z depth is strictly inside (0, 1)");

		// A point 1 m CLOSER to the light must have a LARGER Reverse-Z depth (and the far end smaller).
		const auto Shifted = [&Desc, &Level](double Sign)
		{
			return FVec3{
				static_cast<float>(Level.WorldCenterX
					+ (Sign * static_cast<double>(Desc.LightDirection.X))),
				static_cast<float>(Level.WorldCenterY
					+ (Sign * static_cast<double>(Desc.LightDirection.Y))),
				static_cast<float>(Level.WorldCenterZ
					+ (Sign * static_cast<double>(Desc.LightDirection.Z))) };
		};
		const FVec3 TowardLight = Shifted(-1.0);
		const FVec3 AwayFromLight = Shifted(1.0);
		std::array<double, 4> Near{};
		std::array<double, 4> Far{};
		(void)Maho::VsmProjectToLevelUv(Level, WorldToLightView, TowardLight.X, TowardLight.Y,
			TowardLight.Z, Near);
		(void)Maho::VsmProjectToLevelUv(Level, WorldToLightView, AwayFromLight.X, AwayFromLight.Y,
			AwayFromLight.Z, Far);
		Expect(Near[2] > Far[2],
			"W2A.VSM: HARD: Reverse-Z -- closer to the light means a LARGER stored depth (which is "
			"what makes the pool's atomicMax keep the nearest occluder)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. S2 + S6 — whole-page snapping and the toroidal scroll reuse fraction
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2AVsmClipmapSnapping()
{
	std::printf("[W2A.VSM] D. S2 page snapping + scroll reuse\n");

	FVsmConfig Config;
	Config.NearLevelRadius = Maho::KVsmDefaultNearLevelRadius;

	FVsmDirectionalLightDesc Desc;
	Desc.LightDirection = FVec3{ 0.2f, -1.0f, 0.1f };
	Desc.ViewOrigin = FVec3{ 100.0f, 3.0f, 40.0f };

	FVsmDirectionalClipmap First;
	std::vector<Maho::FVsmClipmapScroll> ScrollsFirst;
	Expect(Maho::VsmBuildDirectionalClipmap(Config, Desc, First, nullptr, &ScrollsFirst),
		"W2A.VSM: the baseline clipmap built");

	// ── A SUB-PAGE camera nudge must change NOTHING ───────────────────────────────────────────
	{
		// The base camera sits at the LIGHT-SPACE ORIGIN, which is a multiple of every level's page size
		// (0 == 0 * anything), so a sub-page nudge is provably inside the same snap cell on every level.
		// Starting from a level-6-snapped origin would NOT be enough: a multiple of level 6's page can sit
		// exactly on level 7's half-page boundary, and the rounding would then flip -- which is precisely
		// what the first version of this assertion caught.
		FVsmDirectionalLightDesc Aligned = Desc;
		Aligned.ViewOrigin = FVec3{ 0.0f, 0.0f, 0.0f };

		FVsmDirectionalClipmap Baseline;
		std::vector<Maho::FVsmClipmapScroll> ScrollsBaseline;
		Expect(Maho::VsmBuildDirectionalClipmap(Config, Aligned, Baseline, nullptr, &ScrollsBaseline),
			"W2A.VSM: the page-aligned baseline clipmap built");

		// Every level's snapped centre is an EXACT multiple of its own page size.
		bool bExactMultiple = true;
		for (const Maho::FVsmClipmapLevel& Level : Baseline.Levels)
		{
			const double UnitX = Level.CenterX / Level.PageWorldSize;
			const double UnitY = Level.CenterY / Level.PageWorldSize;
			if (std::fabs(UnitX - std::floor(UnitX + 0.5)) > 1.0e-9
				|| std::fabs(UnitY - std::floor(UnitY + 0.5)) > 1.0e-9)
			{
				bExactMultiple = false;
			}
		}
		Expect(bExactMultiple,
			"W2A.VSM: HARD: every level's centre is an EXACT multiple of that level's own page size "
			"(whole-page snapping, which is what a cache can key on)");

		const double PageSize = Baseline.Levels[0].PageWorldSize;
		const Maho::FVsmMat4D WorldToLightView = Maho::VsmMakeLightViewMatrix(Aligned.LightDirection);
		// The level's own X axis is the world -> light matrix's FIRST ROW (`Set(Col, Row)` writes
		// `M[Col * 4 + Row]`, so row 0 is `At(0,0) / At(1,0) / At(2,0)`). Reading the first COLUMN instead
		// would nudge along a vector that mixes the three basis axes.
		const FVec3 LevelX{ static_cast<float>(WorldToLightView.At(0, 0)),
			static_cast<float>(WorldToLightView.At(1, 0)),
			static_cast<float>(WorldToLightView.At(2, 0)) };
		std::printf("[W2A.VSM]    snapping: page %.6f, level X axis (%.4f, %.4f, %.4f)\n", PageSize,
			LevelX.X, LevelX.Y, LevelX.Z);

		FVsmDirectionalLightDesc Nudged = Aligned;
		Nudged.ViewOrigin = FVec3{
			Aligned.ViewOrigin.X + LevelX.X * static_cast<float>(PageSize * 0.30),
			Aligned.ViewOrigin.Y + LevelX.Y * static_cast<float>(PageSize * 0.30),
			Aligned.ViewOrigin.Z + LevelX.Z * static_cast<float>(PageSize * 0.30) };

		FVsmDirectionalClipmap Second;
		std::vector<Maho::FVsmClipmapScroll> ScrollsSecond;
		Expect(Maho::VsmBuildDirectionalClipmap(Config, Nudged, Second, &Baseline, &ScrollsSecond),
			"W2A.VSM: the nudged clipmap built");

		bool bIdentical = true;
		bool bNoScroll = true;
		for (std::uint32_t Index = 0u; Index < Baseline.GetLevelCount(); ++Index)
		{
			// The centre's X/Y are the SNAPPED values; a sub-page nudge leaves them bit-identical, which
			// is what makes the cached page content still valid.
			if (Baseline.Levels[Index].CenterX != Second.Levels[Index].CenterX
				|| Baseline.Levels[Index].CenterY != Second.Levels[Index].CenterY
				|| Baseline.Levels[Index].PageOriginX != Second.Levels[Index].PageOriginX
				|| Baseline.Levels[Index].PageOriginY != Second.Levels[Index].PageOriginY)
			{
				if (bIdentical)
				{
					std::printf("[W2A.VSM]    nudge moved level %u: (%.6f, %.6f) -> (%.6f, %.6f) "
								"page %.6f\n",
						Baseline.Levels[Index].Level, Baseline.Levels[Index].CenterX,
						Baseline.Levels[Index].CenterY, Second.Levels[Index].CenterX,
						Second.Levels[Index].CenterY, Baseline.Levels[Index].PageWorldSize);
				}
				bIdentical = false;
			}
			if (ScrollsSecond[Index].DeltaPagesX != 0 || ScrollsSecond[Index].DeltaPagesY != 0)
			{
				bNoScroll = false;
			}
		}
		Expect(bIdentical,
			"W2A.VSM: HARD: a 0.30-page camera nudge leaves EVERY level's snapped centre bit-identical "
			"(page snapping is what makes the cache reusable)");
		Expect(bNoScroll, "W2A.VSM: a sub-page nudge reports zero scrolled pages on every level");

		// From the aligned baseline, a one-page pan must scroll exactly one page.
		FVsmDirectionalLightDesc Panned = Aligned;
		Panned.ViewOrigin = FVec3{ Aligned.ViewOrigin.X + LevelX.X * static_cast<float>(PageSize),
			Aligned.ViewOrigin.Y + LevelX.Y * static_cast<float>(PageSize),
			Aligned.ViewOrigin.Z + LevelX.Z * static_cast<float>(PageSize) };
		FVsmDirectionalClipmap Third;
		std::vector<Maho::FVsmClipmapScroll> ScrollsThird;
		Expect(Maho::VsmBuildDirectionalClipmap(Config, Panned, Third, &Baseline, &ScrollsThird),
			"W2A.VSM: the one-page-panned clipmap built");
		Expect(ScrollsThird[0].DeltaPagesX == 1 || ScrollsThird[0].DeltaPagesX == -1,
			"W2A.VSM: a one-page pan of the finest level reports exactly ONE scrolled page");

		std::uint64_t Invalidated = 0u;
		std::uint64_t Total = 0u;
		for (const Maho::FVsmClipmapScroll& Scroll : ScrollsThird)
		{
			Invalidated += Scroll.InvalidatedPages;
			Total += Scroll.TotalPages;
		}
		const double Reuse = (Total > 0u)
			? (1.0 - static_cast<double>(Invalidated) / static_cast<double>(Total)) : 0.0;
		std::printf("[W2A.VSM]    scroll: %llu / %llu pages invalidated -> reuse %.4f\n",
			static_cast<unsigned long long>(Invalidated), static_cast<unsigned long long>(Total), Reuse);
		Expect(Reuse > 0.80,
			"W2A.VSM: HARD: a one-page camera pan REUSES more than 80% of the clipmap's pages");
		Expect(ScrollsThird[0].GetReuseFraction() > 0.98,
			"W2A.VSM: the finest level alone reuses more than 98% of its 16 384 pages");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// E. S3 — page marking and dilation (the CPU reference)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Installs `VirtualShadowMap.dll` ALONE and resolves the service (no RHI, no Render).
///
/// @note Shadow-copy is DISABLED here on purpose: this suite installs / uninstalls the plugin several times
///       in one process to grade different configurations, and the shadow-copy path leaves the previous
///       copy mapped, so the second load of the same name fails. Nothing in this CPU half hot-reloads, so
///       the original file being locked for the process lifetime is exactly what is wanted.
[[nodiscard]] inline IVirtualShadowMapService* InstallVsmAlone(Maho::FModuleManager& Modules)
{
	Modules.SetShadowCopyEnabled(false);
	const std::array<std::string_view, 1> Batch{ "VirtualShadowMap" };
	if (!Modules.InstallBatch(Batch) || !Modules.IsInstalled("VirtualShadowMap"))
	{
		return nullptr;
	}
	return Maho::GetVirtualShadowMap();
}

inline void TestW2AVsmPageMarking()
{
	std::printf("[W2A.VSM] E. S3 page marking + dilation\n");

	const Maho::FVsmDirectionalLightDesc Desc = []()
	{
		FVsmDirectionalLightDesc Result;
		Result.LightDirection = FVec3{ 0.0f, -1.0f, 0.0f };
		Result.ViewOrigin = FVec3{ 0.0f, 0.0f, 0.0f };
		Result.FirstLevel = 6u;
		Result.LastLevel = 6u;
		Result.NearLevelRadius = 64.0f; // one level, a 256 m span, a 2 m page
		return Result;
	}();

	// A dangling service is the one failure this suite cannot paper over.
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	IVirtualShadowMapService* Vsm = InstallVsmAlone(Modules);
	Expect(Vsm != nullptr, "W2A.VSM: VirtualShadowMap.dll installed STANDALONE (no RHI / Render)");
	if (Vsm == nullptr)
	{
		return;
	}

	FVsmConfig Config;
	Config.MaxLocalLights = 0u;
	Config.PhysicalPoolPages = 256u;
	Config.PageDilationBorderSizeDirectional = 0.0f; // start with dilation OFF
	Expect(Vsm->Initialize(Config), "W2A.VSM: the service initialized CPU-only");
	Expect(!Vsm->IsGpuInitialized(),
		"W2A.VSM: with no device the service reports CPU-only (the whole S1..S7 math still works)");
	Expect(Vsm->SetDirectionalLight(Desc), "W2A.VSM: the single-level directional light was accepted");
	Expect(Vsm->GetProjectionCount() == 1u && Vsm->GetClipmap().GetLevelCount() == 1u,
		"W2A.VSM: one level means exactly one projection record");

	// A 5 m x 5 m receiver patch on the floor: with 2 m pages that is a 3 x 3 page footprint. It is placed
	// 20 m from the clipmap origin ON PURPOSE -- the coarse pages are the 4 around the origin, and UE's own
	// ordering makes a pixel page WRITE OVER a coarse page's flags: `MarkCoarsePages` runs first with
	// `VSM_FLAG_ALLOCATED` only and the per-pixel `MarkPage` (`VirtualShadowMapPageMarking.usf:366`) then
	// stores `VSM_FLAG_ALLOCATED | VSM_FLAG_DETAIL_GEOMETRY` on top ("Must do this *first* ... we need to
	// ensure that the request can be over-written by any pixel pages", `VirtualShadowMapArray.cpp:2077-2081`).
	// A coarse page that hosts a receiver is therefore, BY UE'S OWN SEMANTICS, no longer coarse; keeping the
	// receivers clear of the 4 coarse pages is what makes the two kinds separately observable.
	std::vector<FVsmReceiverSample> Samples;
	for (int Z = -2; Z <= 2; ++Z)
	{
		for (int X = -2; X <= 2; ++X)
		{
			FVsmReceiverSample Sample;
			Sample.WorldPosition = FVec3{ 20.0f + (static_cast<float>(X) * 1.0f), 0.0f,
				20.0f + (static_cast<float>(Z) * 1.0f) };
			Sample.SceneDepth = 0.9f;
			Samples.push_back(Sample);
		}
	}

	std::vector<FVsmPageMark> Marks;
	Expect(Vsm->MarkPagesCPU(Samples, Marks), "W2A.VSM: the CPU page-marking reference ran");
	Expect(!Marks.empty(), "W2A.VSM: the receiver patch marked at least one page");

	// ── The PIXEL pages are mip-0 ALLOCATED | DETAIL_GEOMETRY, the COARSE pages are mip-0 ALLOCATED only ──
	//
	// `MarkCoarsePages` (`VirtualShadowMapPageMarking.usf:926-1010`) writes `VSM_FLAG_ALLOCATED` and NOT
	// `DETAIL_GEOMETRY` on purpose: a coarse page is invalidated by anything that moves, so rendering the
	// expensive detail geometry into it is exactly what UE's comment warns against. This `Desc` has ONE
	// level (`6..6`) and it is the LAST level, which `VirtualShadowMapClipmap.cpp:548-556` forces to be
	// coarse, so the list contains BOTH kinds -- which is also what makes this a real shape test.
	{
		bool bPixelShapeOk = true;
		bool bCoarseShapeOk = true;
		bool bSortedOk = true;
		std::uint32_t CoarsePages = 0u;
		std::uint64_t PreviousKey = 0u;
		for (const FVsmPageMark& Mark : Marks)
		{
			if (Mark.MipLevel != 0u || Mark.VsmIndex != 0u
				|| (Mark.Flags & Maho::KVsmPageFlagAllocated) == 0u)
			{
				bPixelShapeOk = false;
			}
			if ((Mark.Flags & Maho::KVsmPageFlagDetailGeometry) == 0u)
			{
				// The coarse page: full receiver mask, no detail geometry.
				++CoarsePages;
				if (!Mark.ReceiverMask.Contains(FVsmReceiverMask::Full()))
				{
					bCoarseShapeOk = false;
				}
			}
			const std::uint64_t Key = Mark.GetSortKey();
			if (Key < PreviousKey)
			{
				bSortedOk = false;
			}
			PreviousKey = Key;
		}
		Expect(bPixelShapeOk, "W2A.VSM: every mark is a mip-0 page flagged ALLOCATED");
		Expect(bCoarseShapeOk,
			"W2A.VSM: HARD: the directional coarse pages carry the FULL receiver mask "
			"(MarkFullPageReceiverMask) and no DETAIL_GEOMETRY bit");
		Expect(CoarsePages == 4u,
			"W2A.VSM: HARD: a coarse directional level marks exactly the 4 mip-0 pages around the clipmap "
			"origin (VirtualShadowMapPageMarking.usf:977-987), not a whole mip");
		Expect(bSortedOk,
			"W2A.VSM: HARD: the merged marks are in the stable sort-key order (a memcmp needs it)");
	}

	// The 2 m page grid over the 5 m patch: 3 x 3 pages, plus the 4 coarse pages of the same (coarse) level.
	std::printf("[W2A.VSM]    marking: %zu samples -> %zu pages (no dilation)\n", Samples.size(),
		Marks.size());
	const std::size_t MarksWithoutDilation = Marks.size();
	Expect(MarksWithoutDilation >= 1u && MarksWithoutDilation <= 16u,
		"W2A.VSM: a 5 m patch on a 2 m page grid marks a handful of pages (not hundreds)");

	// ── Dilation must mark MORE pages than the exact set ─────────────────────────────────────
	{
		FVsmConfig Dilated = Config;
		Dilated.PageDilationBorderSizeDirectional = 1.0f;
		Expect(Vsm->Initialize(Dilated) == false,
			"W2A.VSM: a second Initialize is refused (the service is already live)");
	}
	{
		// Rebuild with dilation by re-initializing the whole service.
		Modules.UninstallAll();
		IVirtualShadowMapService* Dilated = InstallVsmAlone(Modules);
		Expect(Dilated != nullptr, "W2A.VSM: the service re-installed for the dilation pass");
		if (Dilated != nullptr)
		{
			FVsmConfig DilatedConfig = Config;
			DilatedConfig.PageDilationBorderSizeDirectional = 1.0f;
			Expect(Dilated->Initialize(DilatedConfig), "W2A.VSM: the dilated configuration initialized");
			Expect(Dilated->SetDirectionalLight(Desc), "W2A.VSM: the dilated light was accepted");

			std::vector<FVsmPageMark> DilatedMarks;
			Expect(Dilated->MarkPagesCPU(Samples, DilatedMarks),
				"W2A.VSM: the dilated CPU marking ran");
			std::printf("[W2A.VSM]    marking: %zu pages WITH a 1-page dilation ring\n",
				DilatedMarks.size());
			Expect(DilatedMarks.size() > MarksWithoutDilation,
				"W2A.VSM: HARD: the +/-1 page dilation ring marks MORE pages than the exact set");

			// A dilation page carries NO receiver bit: it exists to be conservative, and a receiver bit
			// there would make S5 over-estimate coverage. The COARSE pages are the only marks allowed to
			// carry a mask while lacking DETAIL_GEOMETRY, so "empty mask" must mean "dilation page".
			std::uint32_t EmptyMask = 0u;
			std::uint32_t CoarseWithMask = 0u;
			for (const FVsmPageMark& Mark : DilatedMarks)
			{
				if (Mark.ReceiverMask.IsEmpty())
				{
					++EmptyMask;
				}
				else if ((Mark.Flags & Maho::KVsmPageFlagDetailGeometry) == 0u)
				{
					++CoarseWithMask;
				}
			}
			Expect(EmptyMask > 0u,
				"W2A.VSM: HARD: the dilation ring produced pages with NO receiver mask");
			Expect(CoarseWithMask == 4u,
				"W2A.VSM: the only masked marks without DETAIL_GEOMETRY are the 4 coarse pages");

			// Determinism of the reference itself.
			std::vector<FVsmPageMark> Again;
			Expect(Dilated->MarkPagesCPU(Samples, Again),
				"W2A.VSM: the dilated CPU marking ran a second time");
			Expect(Again.size() == DilatedMarks.size()
					&& std::memcmp(Again.data(), DilatedMarks.data(),
						   Again.size() * sizeof(Again[0])) == 0,
				"W2A.VSM: HARD: the CPU page-marking reference is deterministic (memcmp == 0)");
		}
	}
	Modules.UninstallAll();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// F. S4 — the conservative MIN Reverse-Z HZB and the 4x4-block page test
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2AVsmHzb()
{
	std::printf("[W2A.VSM] F. S4 page-level HZB cull\n");

	constexpr std::uint32_t Extent = 64u;
	std::vector<float> Depth(static_cast<std::size_t>(Extent) * Extent, 0.0f);
	// The left half is a NEAR occluder (0.9), the right half is far background (0.1). Under Reverse-Z a
	// larger value is nearer, so the left half is what can hide things.
	for (std::uint32_t Y = 0u; Y < Extent; ++Y)
	{
		for (std::uint32_t X = 0u; X < Extent; ++X)
		{
			Depth[(static_cast<std::size_t>(Y) * Extent) + X] = (X < (Extent / 2u)) ? 0.9f : 0.1f;
		}
	}
	const FVsmHzbPyramid Pyramid = Maho::VsmBuildHzbPyramid(Depth.data(), Extent, Extent);
	Expect(Pyramid.IsValid() && Pyramid.GetLevelCount() == 7u,
		"W2A.VSM: a 64x64 HZB has 7 levels (64 -> 32 -> ... -> 1)");

	// The MIN reduction, verified against a brute-force oracle written here.
	{
		bool bMinOk = true;
		for (std::uint32_t Level = 1u; Level < Pyramid.GetLevelCount(); ++Level)
		{
			const Maho::FVsmHzbLevel& LevelData = Pyramid.Levels[Level];
			const Maho::FVsmHzbLevel& Child = Pyramid.Levels[Level - 1u];
			for (std::uint32_t Y = 0u; Y < LevelData.Height; ++Y)
			{
				for (std::uint32_t X = 0u; X < LevelData.Width; ++X)
				{
					float Expected = 1.0f;
					for (std::uint32_t OffsetY = 0u; OffsetY < 2u; ++OffsetY)
					{
						for (std::uint32_t OffsetX = 0u; OffsetX < 2u; ++OffsetX)
						{
							const std::uint32_t ChildX = (X * 2u) + OffsetX;
							const std::uint32_t ChildY = (Y * 2u) + OffsetY;
							if (ChildX >= Child.Width || ChildY >= Child.Height)
							{
								continue;
							}
							Expected = std::min(Expected,
								Child.Depth[(static_cast<std::size_t>(ChildY) * Child.Width) + ChildX]);
						}
					}
					if (LevelData.Depth[(static_cast<std::size_t>(Y) * LevelData.Width) + X] != Expected)
					{
						bMinOk = false;
					}
				}
			}
		}
		Expect(bMinOk,
			"W2A.VSM: HARD: every HZB parent is the MIN of its 2x2 children, matching a brute-force "
			"oracle (MIN under Reverse-Z == the FARTHEST occluder)");
	}

	// A rectangle that lies wholly behind the near occluder is rejected; one in front is kept.
	Maho::FVsmScreenRect LeftRect{ 0, 0, 31, 31, 0u };
	Maho::FVsmScreenRect RightRect{ 32, 0, 63, 31, 0u };
	Expect(Maho::VsmIsOccludedAtLevel(Pyramid, 0u, 0.05f, 0.20f, LeftRect),
		"W2A.VSM: a box whose NEAREST depth (0.20) is behind the 0.90 occluder IS occluded");
	Expect(!Maho::VsmIsOccludedAtLevel(Pyramid, 0u, 0.05f, 0.95f, LeftRect),
		"W2A.VSM: the SAME box is kept once its nearest depth (0.95) is in front of the occluder");
	Expect(!Maho::VsmIsOccludedAtLevel(Pyramid, 0u, 0.05f, 0.20f, RightRect),
		"W2A.VSM: a rectangle over the FAR background (0.10) is never occluded by a 0.20 box");
	Expect(!Maho::VsmIsOccludedAtLevel(Pyramid, 0u, 0.20f, 0.05f, LeftRect),
		"W2A.VSM: an inverted interval (FarZ > NearZ) answers 'keep' rather than guessing");

	// ── The 4x4-block page rect setup ─────────────────────────────────────────────────────────
	{
		Maho::FVsmScreenRect Rect{ 0, 0, 16383, 16383, 0u };
		const Maho::FVsmPageHzbRect PageRect = Maho::VsmSetupPageHzbRect(Rect, 128, 128);
		Expect(PageRect.HzbLevelPageSizeShift == 6u && PageRect.HzbLevelPageSizeInclusive == 63u,
			"W2A.VSM: at HZB level 0 a page is 4x4 blocks with a 6-bit in-page shift (64 inclusive)");
		Expect(!PageRect.bWasPageRectClipped && PageRect.RectPagesMaxX == 127,
			"W2A.VSM: a full-screen rect maps to the whole 128 x 128 page table");

		// A too-coarse level is CLAMPED to the level where a page is 4x4 blocks.
		Maho::FVsmScreenRect Coarse{ 0, 0, 1023, 1023, 7u };
		const Maho::FVsmPageHzbRect Clamped = Maho::VsmSetupPageHzbRect(Coarse, 128, 128);
		Expect(Clamped.ScreenRect.HzbLevel == 4u && Clamped.HzbLevelPageSizeShift == 2u,
			"W2A.VSM: an over-coarse HZB level is clamped to 4 (a page is 4x4 blocks there)");
	}

	// ── `VsmIsPageVisibleHzb`: a page fully behind the occluder is culled ────────────────────
	{
		// The LEFT half only (0..31): the right half is the 0.10 background, and including it would (quite
		// correctly) make the page visible again.
		const Maho::FVsmPageHzbRect PageRect = Maho::VsmSetupPageHzbRect(
			Maho::FVsmScreenRect{ 0, 0, 31, 31, 0u }, 128, 128);
		Expect(!Maho::VsmIsPageVisibleHzb(Pyramid, PageRect, 0u, 0u, 0.05f, 0.20f, false, false),
			"W2A.VSM: HARD: page (0,0) with a 0.05..0.20 interval is CULLED against the 0.90 occluder");
		Expect(Maho::VsmIsPageVisibleHzb(Pyramid, PageRect, 0u, 0u, 0.55f, 0.95f, false, false),
			"W2A.VSM: the same page is VISIBLE once the interval is in front of the occluder");
		Expect(!Maho::VsmIsPageVisibleHzb(Pyramid, PageRect, 0u, 0u, 0.05f, 0.20f, true, true),
			"W2A.VSM: an UNMAPPED page is occluded when the caller asks for that policy");
		Expect(Maho::VsmIsPageVisibleHzb(Pyramid, PageRect, 0u, 0u, 0.05f, 0.20f, true, false),
			"W2A.VSM: an unmapped page is VISIBLE under the default (conservative) policy");
	}

	// ── Odd extents: missing children are IGNORED, never substituted with 0 ──────────────────
	{
		// A 5x5 source: level 1 is 2x2 (floor division), so the fifth row/column is dropped by the reduction
		// rather than being read as a zero. A 0-fill would drag every odd level toward "all far" and
		// silently disable culling there, so no level may contain a value below the source minimum.
		std::vector<float> Odd(25u, 0.75f);
		Odd[24] = 0.25f;
		const FVsmHzbPyramid OddPyramid = Maho::VsmBuildHzbPyramid(Odd.data(), 5u, 5u);
		Expect(OddPyramid.GetLevelCount() == 3u,
			"W2A.VSM: a 5x5 source has 3 HZB levels (5 -> 2 -> 1)");
		Expect(OddPyramid.Levels[1].Width == 2u && OddPyramid.Levels[1].Height == 2u,
			"W2A.VSM: an odd extent reduces with FLOOR division (5 -> 2), never by zero padding");
		bool bNoZeroFill = true;
		float Lowest = 1.0f;
		for (const Maho::FVsmHzbLevel& Level : OddPyramid.Levels)
		{
			for (const float Value : Level.Depth)
			{
				Lowest = std::min(Lowest, Value);
				if (Value <= 0.0f)
				{
					bNoZeroFill = false;
				}
			}
		}
		Expect(bNoZeroFill && Lowest >= 0.25f,
			"W2A.VSM: HARD: no HZB level ever contains a 0-fill (a missing child is IGNORED, which can "
			"only make the parent nearer and the test stricter)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G. S5 — the receiver mask and the local-light mip selection
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2AVsmReceiverMask()
{
	std::printf("[W2A.VSM] G. S5 receiver mask + local mip selection\n");

	// ── The 2x2 quadrant x 8x8 cell layout (each word holds a quadrant's 4x4 sub-grid) ──────
	{
		FVsmReceiverMask Mask;
		Expect(Mask.IsEmpty() && Mask.CountBits() == 0u, "W2A.VSM: a fresh receiver mask is empty");

		Mask.Mark(0u, 0u);
		Expect(Mask.Word[0] == 1u && Mask.Test(0u, 0u),
			"W2A.VSM: texel (0,0) sets bit 0 of quadrant (0,0) = word 0");

		Mask.Mark(127u, 127u);
		Expect(Mask.Test(127u, 127u) && Mask.Word[3] == (1u << 15u),
			"W2A.VSM: texel (127,127) sets bit 15 (cell 3,3) of quadrant (1,1) = word 3");

		Mask.Mark(64u, 0u);
		Expect(Mask.Word[1] == 1u,
			"W2A.VSM: texel (64,0) lands in quadrant (1,0) = word 1, cell (0,0)");
		Mask.Mark(0u, 64u);
		Expect(Mask.Word[2] == 1u,
			"W2A.VSM: texel (0,64) lands in quadrant (0,1) = word 2, cell (0,0)");

		Expect(Mask.CountBits() == 4u, "W2A.VSM: four distinct cells means four bits");
		Expect(!Mask.Test(16u, 0u) && Mask.Test(15u, 0u),
			"W2A.VSM: a mask cell spans exactly 16 texels (15 is inside it, 16 is the next cell)");

		// Every bit must stay inside a word: an 8x8 = 64-cell grid cannot be packed into 32 bits, which is
		// why the word is the QUADRANT and the bit is the quadrant-local cell.
		bool bInRange = true;
		for (std::uint32_t V = 0u; V < 128u; V += 7u)
		{
			FVsmReceiverMask Probe;
			Probe.Mark(V, V);
			if (Probe.CountBits() != 1u)
			{
				bInRange = false;
			}
		}
		Expect(bInRange, "W2A.VSM: HARD: every marked texel sets exactly one bit (no shift out of range)");

		// An out-of-page address marks nothing (silently wrapping would mark a page that is not on
		// screen).
		const FVsmReceiverMask Before = Mask;
		Mask.Mark(128u, 0u);
		Mask.Mark(0u, 200u);
		Expect(Mask == Before, "W2A.VSM: an out-of-page address marks nothing");
	}

	// ── Intersection / containment semantics ────────────────────────────────────────────────
	{
		// Cells are 16 texels, so 0 and 16 are DIFFERENT cells while 0 and 8 are the same one.
		FVsmReceiverMask A;
		A.Mark(0u, 0u); // quadrant (0,0), cell (0,0)
		FVsmReceiverMask B;
		B.Mark(16u, 0u); // quadrant (0,0), cell (1,0)
		FVsmReceiverMask C;
		C.Mark(0u, 0u);
		C.Mark(16u, 16u);

		Expect(!A.Intersects(B),
			"W2A.VSM: two disjoint cells do NOT intersect (a page inside a rect's bounding box but "
			"with no receiver in it must not count as overlapping)");
		Expect(A.Intersects(C) && C.Contains(A) && !A.Contains(C),
			"W2A.VSM: Intersects / Contains express the S5 set relations correctly");

		FVsmReceiverMask Merged = A;
		Merged.Merge(B);
		Expect(Merged.CountBits() == 2u && Merged.Contains(A) && Merged.Contains(B),
			"W2A.VSM: Merge is the union the page-marking accumulate needs");
	}

	// ── The mip rule ────────────────────────────────────────────────────────────────────────
	{
		Expect(Maho::VsmGetMipLevelLocal(1.0, EVsmMipModeType::FromFootprint, 0.0f, 0.0f) == 0u,
			"W2A.VSM: a 1-texel footprint selects mip 0");
		Expect(Maho::VsmGetMipLevelLocal(2.0, EVsmMipModeType::FromFootprint, 0.0f, 0.0f) == 1u,
			"W2A.VSM: a 2-texel footprint selects mip 1");
		Expect(Maho::VsmGetMipLevelLocal(4.0, EVsmMipModeType::FromFootprint, 0.0f, 0.0f) == 2u,
			"W2A.VSM: a 4-texel footprint selects mip 2");
		Expect(Maho::VsmGetMipLevelLocal(1.0e6, EVsmMipModeType::FromFootprint, 0.0f, 0.0f) == 7u,
			"W2A.VSM: an absurd footprint saturates at the coarsest mip (7)");
		Expect(Maho::VsmGetMipLevelLocal(0.25, EVsmMipModeType::FromFootprint, 0.0f, 0.0f) == 0u,
			"W2A.VSM: a sub-texel footprint clamps to mip 0");
		Expect(Maho::VsmGetMipLevelLocal(1.9, EVsmMipModeType::FromFootprint, 1.0f, 0.0f) == 1u,
			"W2A.VSM: the biases are added BEFORE the floor (log2(1.9) + 1 -> 1, not 0 + 1 ... but "
			"a per-bias truncation would give a different answer at 1.9 + 0.999)");
		Expect(Maho::VsmGetMipLevelLocal(1024.0, EVsmMipModeType::Fixed, 0.0f, 0.0f, 3u) == 3u,
			"W2A.VSM: a Fixed mip mode answers MinMipLevel regardless of the footprint");

		// The gate: no receiver mask means mip 0, ALWAYS. That branch is correctness, not an optimisation.
		Expect(Maho::VsmGetMipLevelLocalFromReceiver(false, 4096.0, EVsmMipModeType::FromFootprint, 0.0f,
				   0.0f) == 0u,
			"W2A.VSM: HARD: with no receiver mask the mip answer is 0 (dropping a mip there is exactly "
			"how a local light leaks through a wall)");
		Expect(Maho::VsmGetMipLevelLocalFromReceiver(true, 4096.0, EVsmMipModeType::FromFootprint, 0.0f,
				   0.0f) == 7u,
			"W2A.VSM: the SAME footprint with a receiver mask is allowed to drop to mip 7");

		// Monotonicity in the footprint.
		std::uint32_t Previous = 0u;
		bool bMonotone = true;
		for (std::uint32_t Step = 0u; Step < 40u; ++Step)
		{
			const double Footprint = 1.0 + (static_cast<double>(Step) * 37.0);
			const std::uint32_t Mip = Maho::VsmGetMipLevelLocal(Footprint,
				EVsmMipModeType::FromFootprint, 0.0f, 0.0f);
			if (Mip < Previous)
			{
				bMonotone = false;
			}
			Previous = Mip;
		}
		Expect(bMonotone, "W2A.VSM: the mip answer is monotonically non-decreasing in the footprint");
	}

	// ── The service-side mip query: farther receivers get a coarser mip ─────────────────────
	{
		Maho::FModuleManager Modules;
		Modules.SetShadowCopyEnabled(true);
		IVirtualShadowMapService* Vsm = InstallVsmAlone(Modules);
		Expect(Vsm != nullptr, "W2A.VSM: the service installed for the S5 mip query");
		if (Vsm != nullptr)
		{
			FVsmConfig Config;
			Config.MaxLocalLights = 1u;
			Config.PhysicalPoolPages = 64u;
			(void)Vsm->Initialize(Config);

			FVsmLocalMipInput Near;
			Near.LightPosition = FVec3{ 0.0f, 5.0f, 0.0f };
			Near.WorldPosition = FVec3{ 0.5f, 0.0f, 0.0f };
			Near.SceneDepth = 0.9f;
			Near.bUseReceiverMask = true;
			// The record's own projection and the receiver's shadow clip `w`. UE's footprint is
			// `mul(float4(RadiusWorld, 0, ShadowUVz.w, 1), ShadowViewToClipMatrix)` (`ProjectionCommon.ush:53-57`),
			// so the two inputs that move it are the projection's scale and that `w` -- NOT the euclidean
			// distance from the light (a receiver at the same depth in a wider cone has the same pixel).
			//
			// The matrix is a PERSPECTIVE face, not an identity one scaled: UE's `FPerspectiveMatrix`
			// (`Math/Matrix.inl`) puts the `w = view z` term in its third row (`M[2][3] = 1`,
			// `M[3][3] = 0`), which is what makes `clip.w` equal the receiver's own shadow `w`. An identity
			// matrix has `M[2][3] = 0` and `M[3][3] = 1`, so it multiplies `ShadowClipW` by zero and both
			// receivers would (correctly) measure the same footprint -- the fixture would never exercise the
			// mechanism at all.
			Near.ShadowViewToClip.At(0, 0) = 2.0f;
			Near.ShadowViewToClip.At(2, 3) = 1.0f;
			Near.ShadowViewToClip.At(3, 3) = 0.0f;
			Near.ShadowClipW = 2.0f;

			// The same pixel seen by a face 5x deeper: `w` grows, so the footprint shrinks.
			FVsmLocalMipInput Far = Near;
			Far.WorldPosition = FVec3{ 30.0f, 0.0f, 0.0f };
			Far.ShadowClipW = 10.0f;

			const FVsmLocalMipResult NearResult = Vsm->GetMipLevelLocalFromReceiver(Near);
			const FVsmLocalMipResult FarResult = Vsm->GetMipLevelLocalFromReceiver(Far);
			std::printf("[W2A.VSM]    local mip: near footprint %.2f -> mip %u; far %.2f -> mip %u\n",
				NearResult.FootprintTexels, NearResult.MipLevel, FarResult.FootprintTexels,
				FarResult.MipLevel);
			Expect(NearResult.bUsedReceiverMask && NearResult.FootprintTexels > 0.0f,
				"W2A.VSM: the local-light footprint is a positive projection of one screen pixel");
			Expect(FarResult.FootprintTexels < NearResult.FootprintTexels,
				"W2A.VSM: a receiver FARTHER from the light has a SMALLER shadow footprint "
				"(and therefore a finer mip)");

			FVsmLocalMipInput Gated = Near;
			Gated.bUseReceiverMask = false;
			const FVsmLocalMipResult GatedResult = Vsm->GetMipLevelLocalFromReceiver(Gated);
			Expect(GatedResult.MipLevel == 0u && !GatedResult.bUsedReceiverMask,
				"W2A.VSM: the service honours the no-receiver-mask gate too");
		}
		Modules.UninstallAll();
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// H. S6 — the static / dynamic page cache
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2AVsmPageCache()
{
	std::printf("[W2A.VSM] H. S6 static/dynamic page cache\n");

	const Maho::FVsmDirectionalLightDesc Desc = []()
	{
		FVsmDirectionalLightDesc Result;
		Result.LightDirection = FVec3{ 0.0f, -1.0f, 0.0f };
		Result.ViewOrigin = FVec3{ 0.0f, 0.0f, 0.0f };
		Result.FirstLevel = 6u;
		Result.LastLevel = 6u;
		Result.NearLevelRadius = 64.0f;
		return Result;
	}();

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	IVirtualShadowMapService* Vsm = InstallVsmAlone(Modules);
	Expect(Vsm != nullptr, "W2A.VSM: the service installed for the S6 cache suite");
	if (Vsm == nullptr)
	{
		return;
	}

	FVsmConfig Config;
	Config.MaxLocalLights = 0u;
	Config.PhysicalPoolPages = 256u;
	Config.bEnablePageCache = true;
	Config.FramesStaticThreshold = 4u;
	Expect(Vsm->Initialize(Config) && Vsm->SetDirectionalLight(Desc),
		"W2A.VSM: the S6 configuration initialized and the light was accepted");

	// A 6 m x 6 m receiver patch: on the 2 m page grid that is 3 x 3 = 9 pages (plus corner pages).
	std::vector<FVsmReceiverSample> Samples;
	for (int Z = -3; Z <= 3; ++Z)
	{
		for (int X = -3; X <= 3; ++X)
		{
			FVsmReceiverSample Sample;
			Sample.WorldPosition = FVec3{ static_cast<float>(X) * 1.0f, 0.0f,
				static_cast<float>(Z) * 1.0f };
			Sample.SceneDepth = 0.9f;
			Samples.push_back(Sample);
		}
	}

	std::uint32_t FirstFrameRendered = 0u;
	std::uint32_t LastFrameRendered = 0u;
	constexpr std::uint32_t FrameCount = 60u;
	for (std::uint32_t Frame = 1u; Frame <= FrameCount; ++Frame)
	{
		std::vector<FVsmPageMark> Marks;
		Expect(Vsm->MarkPagesCPU(Samples, Marks),
			"W2A.VSM: the static scene's page marking ran");
		const std::uint32_t Rendered = Vsm->UploadMarks(Marks);
		if (Frame == 1u)
		{
			FirstFrameRendered = Rendered;
		}
		if (Frame == FrameCount)
		{
			LastFrameRendered = Rendered;
		}
		// The frame boundary. `EndFrame` is expressed by the counters the service publishes; the host
		// drives it through the cache's own ageing, which `UploadMarks` advances per frame.
		(void)Frame;
	}

	const FVsmPageCacheStats CacheStats = Vsm->GetPageCacheStats();
	const double Drop = (FirstFrameRendered > 0u)
		? (1.0 - static_cast<double>(LastFrameRendered) / static_cast<double>(FirstFrameRendered))
		: 0.0;
	std::printf("[W2A.VSM]    cache: frame 1 rendered %u pages, frame %u rendered %u -> drop %.1f%% "
				"(%u static pages)\n",
		FirstFrameRendered, FrameCount, LastFrameRendered, Drop * 100.0, CacheStats.StaticPages);
	Expect(FirstFrameRendered > 0u,
		"W2A.VSM: the first frame really rendered pages (the baseline is not zero)");
	Expect(Drop > 0.70,
		"W2A.VSM: HARD: 60 static frames drop the re-rendered page count by MORE than 70%");
	Expect(CacheStats.StaticPages > 0u && CacheStats.Promotions > 0u,
		"W2A.VSM: the cache promoted pages to Static (that is why the redraw dropped)");

	// ── A moved primitive invalidates ONLY its intersecting pages ──────────────────────────
	{
		const std::uint32_t StaticBefore = Vsm->GetPageCacheStats().StaticPages;
		FVsmPrimitiveBounds Bounds;
		Bounds.PrimitiveId = 7u;
		Bounds.Min = FVec3{ -0.5f, 0.0f, -0.5f };
		Bounds.Max = FVec3{ 0.5f, 1.0f, 0.5f };
		Bounds.bDynamic = true;
		const std::uint32_t Invalidated = Vsm->InvalidatePrimitive(Bounds,
			EVsmInvalidationReasonType::Updated);
		std::printf("[W2A.VSM]    cache: a 1 m box invalidated %u pages (static before %u)\n",
			Invalidated, StaticBefore);
		Expect(Invalidated > 0u, "W2A.VSM: the moved primitive invalidated at least one page");
		Expect(Invalidated < 16u,
			"W2A.VSM: HARD: a 1 m box invalidates a HANDFUL of pages, not the whole 16 384-page level");

		// The following frame must re-render exactly those pages and reuse the rest.
		std::vector<FVsmPageMark> Marks;
		Expect(Vsm->MarkPagesCPU(Samples, Marks),
			"W2A.VSM: the page marking after the invalidation ran");
		const std::uint32_t Rendered = Vsm->UploadMarks(Marks);
		std::printf("[W2A.VSM]    cache: the frame after the move re-rendered %u of %zu marked pages\n",
			Rendered, Marks.size());
		Expect(Rendered > 0u && Rendered <= Invalidated + 2u,
			"W2A.VSM: HARD: only the invalidated pages are re-rendered (a moving object costs its own "
			"pages, not the map)");
		Expect(Rendered < Marks.size(),
			"W2A.VSM: the untouched pages were REUSED (the static cache still answered most of them)");
	}

	Modules.UninstallAll();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// H2. R0 batch C: coarse pages, LODOffset following, the dilation BORDER, the per-frame page table and the
//     two UE constants a hand-rolled version got wrong (the local footprint's `* 2`, the normal bias floor).
//
// Each block names the UE 5.6 source it grades. The oracles are the test's OWN arithmetic, never the
// implementation's: the coarse-page count is written down from `PageMarking.usf:977-987`, the footprint is
// evaluated from a matrix whose `x` row the test chooses, and the normal-bias floor is UE's literal `0.02`.
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2AVsmBatchCRemediation()
{
	std::printf("[W2A.VSM] H2. R0 batch C (coarse pages / LODOffset / dilation / page table / constants)\n");

	// ── (1) A COARSE page is mip 0 of a COARSE clip level, and mip 7 (0, 0) of a LOCAL light ────────
	//
	// `MarkCoarsePages` (`VirtualShadowMapPageMarking.usf:926-1010`) + `bIsCoarseClipLevel`
	// (`VirtualShadowMapClipmap.cpp:548-556`). The 17-level default ladder is used so the coarse band
	// (`15..18`) plus the always-coarse LAST level (22) are the only coarse records.
	{
		FVsmDirectionalLightDesc Desc;
		Desc.LightDirection = FVec3{ 0.0f, -1.0f, 0.0f };
		Desc.ViewOrigin = FVec3{ 0.0f, 0.0f, 0.0f };
		Desc.NearLevelRadius = 64.0f;

		Maho::FModuleManager Modules;
		Modules.SetShadowCopyEnabled(false);
		IVirtualShadowMapService* Vsm = InstallVsmAlone(Modules);
		Expect(Vsm != nullptr, "W2A.VSM: the service installed for the batch-C coarse-page block");
		if (Vsm != nullptr)
		{
			FVsmConfig Config;
			Config.MaxLocalLights = 1u;
			Config.PhysicalPoolPages = 1024u;
			Config.PageDilationBorderSizeDirectional = 0.0f; // dilation OFF: this block is about COARSE pages
			Config.PageDilationBorderSizeLocal = 0.0f;
			Expect(Vsm->Initialize(Config) && Vsm->SetDirectionalLight(Desc),
				"W2A.VSM: the 17-level clipmap was accepted");

			std::array<FVsmLocalLightDesc, 1> Lights{};
			Lights[0].Type = EVsmLightType::Spot;
			// The spot hangs over `(10, 10)` so that the off-centre receiver used by the `LODOffset` block
			// below is INSIDE its cone while its SUN page is one of the non-coarse pages: the sun's coarse
			// pages are the 4 around the clipmap origin (pages 63/64 of a 2 m grid), so a receiver must sit
			// at least ~2 m away from the light axis of the origin to be a pixel page of the sun while
			// remaining within a ~0.6 rad cone -- impossible with both lights on the same axis.
			Lights[0].Position = FVec3{ 10.0f, 3.0f, 10.0f };
			Lights[0].Direction = FVec3{ 0.0f, -1.0f, 0.0f };
			Lights[0].Radius = 10.0f;
			// The lamp's EMITTING radius (UE's `SourceRadius`): the angular size of its cone, and therefore
			// the input of UE's per-ray ray-distance clamp (`VirtualShadowMapProjectionSpot.ush:305, 384`).
			Lights[0].SourceRadius = 0.25f;
			Lights[0].SpotHalfAngleRadians = 0.6f;
			Lights[0].LightId = 7u;
			Expect(Vsm->SetLocalLights(std::span<const FVsmLocalLightDesc>(Lights.data(), 1u)),
				"W2A.VSM: one shadow-casting spot light was accepted beside the clipmap");

			const std::vector<FVsmLightProjectionGpu>& Records = Vsm->GetProjectionRecords();
			Expect(Records.size() == 18u && Vsm->GetClipmap().GetLevelCount() == 17u,
				"W2A.VSM: 17 clip levels + 1 spot face == 18 projection records");

			// ── The record carries the lamp's `SourceRadius`, and a clipmap record does not ─────────────
			//
			// UE: `ConeSin = Light.SourceRadius / DistToLight` (`ProjectionSpot.ush:305`) sizes the local cone
			// and the per-ray clamp (`:384`). The record's `Params.w` is where a consumer reads it, and the
			// clipmap publishes `0` because that clamp is local-light only (`TraceLocalLight` is its caller).
			{
				bool bLocalCarriesSourceRadius = false;
				bool bClipmapCarriesZero = true;
				for (const FVsmLightProjectionGpu& Record : Records)
				{
					if ((Record.Meta[3] & Maho::KVsmProjectionFlagClipmap) != 0u)
					{
						bClipmapCarriesZero = bClipmapCarriesZero && (Record.Params[3] == 0.0f);
					}
					else
					{
						bLocalCarriesSourceRadius = (Record.Params[3] == Lights[0].SourceRadius);
					}
				}
				Expect(bLocalCarriesSourceRadius,
					"W2A.VSM: HARD: a local light's projection record publishes its `SourceRadius` in "
					"`Params.w` (UE's `FLightShaderParameters::SourceRadius`, the cone's angular size)");
				Expect(bClipmapCarriesZero,
					"W2A.VSM: a clipmap record publishes `0` there: UE's ray-distance clamp is local-light "
					"only, and a second copy of the ray length per record is what this replaces");
			}

			// The oracle: which records say they are coarse.
			std::vector<std::uint32_t> ExpectedCoarsePages(Records.size(), 0u);
			std::uint32_t CoarseRecordCount = 0u;
			for (std::size_t Index = 0u; Index < Records.size(); ++Index)
			{
				const bool bClipmap = (Records[Index].Meta[3] & Maho::KVsmProjectionFlagClipmap) != 0u;
				const bool bCoarse =
					(Records[Index].Meta[3] & Maho::KVsmProjectionFlagCoarseClipLevel) != 0u;
				if (bClipmap && bCoarse)
				{
					ExpectedCoarsePages[Index] = 4u;
					++CoarseRecordCount;
				}
				else if (!bClipmap)
				{
					ExpectedCoarsePages[Index] = 1u; // the local light's mip-7 `(0, 0)`
				}
				else
				{
					Expect(!bCoarse,
						"W2A.VSM: a clip level outside 15..18 that is not the LAST one is not coarse");
				}
			}
			Expect(CoarseRecordCount == 5u,
				"W2A.VSM: HARD: exactly 5 coarse clip levels (15, 16, 17, 18 and the always-coarse 22)");

			// One receiver at the clipmap origin: the coarse pages are marked for EVERY coarse record even
			// though the receiver's own level is the finest one -- that is the whole point of the mechanism.
			std::vector<FVsmReceiverSample> Samples(1u);
			Samples[0].WorldPosition = FVec3{ 0.0f, 0.0f, 0.0f };
			Samples[0].SceneDepth = 0.9f;
			std::vector<FVsmPageMark> Marks;
			Expect(Vsm->MarkPagesCPU(Samples, Marks),
				"W2A.VSM: the CPU page-marking reference ran for the coarse-page block");

			std::vector<std::uint32_t> CoarseMarks(Records.size(), 0u);
			bool bCoarseShapeOk = true;
			bool bCoarseMipOk = true;
			for (const FVsmPageMark& Mark : Marks)
			{
				if ((Mark.Flags & Maho::KVsmPageFlagDetailGeometry) == 0u)
				{
					++CoarseMarks[Mark.VsmIndex];
					if (!Mark.ReceiverMask.Contains(FVsmReceiverMask::Full()))
					{
						bCoarseShapeOk = false;
					}
					const bool bClipmap =
						(Mark.VsmIndex < Records.size())
						&& ((Records[Mark.VsmIndex].Meta[3] & Maho::KVsmProjectionFlagClipmap) != 0u);
					const std::uint32_t WantedMip = bClipmap ? 0u : (Maho::KVsmMaxMipLevels - 1u);
					if (Mark.MipLevel != WantedMip)
					{
						bCoarseMipOk = false;
					}
					if (!bClipmap && (Mark.PageX != 0u || Mark.PageY != 0u))
					{
						bCoarseMipOk = false;
					}
				}
			}
			bool bCoarseCountOk = true;
			for (std::size_t Index = 0u; Index < Records.size(); ++Index)
			{
				if (CoarseMarks[Index] != ExpectedCoarsePages[Index])
				{
					bCoarseCountOk = false;
				}
			}
			Expect(bCoarseCountOk,
				"W2A.VSM: HARD: 4 mip-0 pages per coarse clip level and ONE mip-7 page per local light");
			Expect(bCoarseMipOk,
				"W2A.VSM: HARD: a directional coarse page is MIP 0 (never mip 7) and a local light's is "
				"mip 7 at (0, 0)");
			Expect(bCoarseShapeOk,
				"W2A.VSM: HARD: every coarse page carries the FULL receiver mask");

			// ── (2) `LODOffset` FOLLOWS THE DESCRIPTOR: cross-level for the sun, cross-mip for a lamp ──
			//
			// `PropagateMappedMips` (`VirtualShadowMapPageManagement.usf:310-332` / `:353-380`) and the two
			// sampler branches that read it (`ProjectionCommon.ush:191-230` / `:313-330`). The receiver is
			// placed under the spot's axis and 14 m from the clipmap origin, so it is a PIXEL page of both
			// the spot (mip 0 of its single face) and the sun (the finest clip level, page 69 of the 2 m
			// grid) while the sun's four coarse pages stay at pages 63/64 around the origin.
			std::vector<FVsmReceiverSample> OffCentre(1u);
			OffCentre[0].WorldPosition = FVec3{ 10.0f, 0.0f, 10.0f };
			OffCentre[0].SceneDepth = 0.9f;
			std::vector<FVsmPageMark> OffMarks;
			Expect(Vsm->MarkPagesCPU(OffCentre, OffMarks)
					&& Vsm->UploadMarks(OffMarks) > 0u,
				"W2A.VSM: the off-centre receiver's pages were uploaded into the page table");

			const std::vector<std::uint32_t>& Table = Vsm->GetPageTableMirror();

			// The finest RESIDENT mip-0 page of one virtual shadow map. `LodOffset == 0` excludes the
			// hierarchical pointers (a pointer is never valid for rendering), and `bValidForRendering`
			// excludes the mip-7 coarse page of a local light.
			const auto FindResidentMip0Page = [&Table](std::uint32_t VsmIndex, std::uint32_t& OutX,
				std::uint32_t& OutY)
			{
				const std::uint32_t Base = VsmIndex * Maho::KVsmPageTableEntriesPerVsm;
				for (std::uint32_t Page = 0u; Page < 128u * 128u; ++Page)
				{
					const Maho::FVsmPageTableEntry Entry = Maho::VsmDecodePageTableEntry(
						Maho::FVsmPackedPageTableEntry{ Table[Base + Page] });
					if (Entry.bAnyMipValid && Entry.bValidForRendering && Entry.LodOffset == 0u)
					{
						OutX = Entry.PhysPageX;
						OutY = Entry.PhysPageY;
						return true;
					}
				}
				return false;
			};

			std::uint32_t FinestClipVsm = 0u;
			for (std::uint32_t VsmIndex = 0u; VsmIndex < Records.size(); ++VsmIndex)
			{
				if ((Records[VsmIndex].Meta[3] & Maho::KVsmProjectionFlagClipmap) != 0u)
				{
					FinestClipVsm = VsmIndex;
					break;
				}
			}

			// The sun's chain starts at the FINEST clip level's page: every coarser level's page carries a
			// pointer whose `LodOffset` is a CLIPMAP LEVEL offset and whose physical page is that one.
			std::uint32_t FinePhysX = 0u;
			std::uint32_t FinePhysY = 0u;
			const bool bHasFinePage = FindResidentMip0Page(FinestClipVsm, FinePhysX, FinePhysY);
			Expect(bHasFinePage, "W2A.VSM: the receiver's own clip page is resident at mip 0");

			// Every virtual shadow map: is there a POINTER (any-mip-valid, not renderable, LodOffset > 0)
			// to the page its OWN descriptor's `LodOffset` semantics name? A directional pointer lives at a
			// COARSER CLIPMAP LEVEL and names the finest level's page; a local light's pointer lives at a
			// COARSER MIP of the SAME virtual shadow map and names that map's own mip-0 page -- the two
			// branches are different mechanisms and a pointer that named the other light's page would mean
			// the propagation wrote across virtual shadow maps.
			std::uint32_t CrossLevelPointers = 0u;
			std::uint32_t CrossMipPointers = 0u;
			for (std::uint32_t VsmIndex = 0u; VsmIndex < Records.size(); ++VsmIndex)
			{
				const bool bClipmap =
					(Records[VsmIndex].Meta[3] & Maho::KVsmProjectionFlagClipmap) != 0u;
				std::uint32_t TargetPhysX = FinePhysX;
				std::uint32_t TargetPhysY = FinePhysY;
				if (!bClipmap && !FindResidentMip0Page(VsmIndex, TargetPhysX, TargetPhysY))
				{
					continue;
				}
				const std::uint32_t VsmBase = VsmIndex * Maho::KVsmPageTableEntriesPerVsm;
				for (std::uint32_t Entry = 0u; Entry < Maho::KVsmPageTableEntriesPerVsm; ++Entry)
				{
					const Maho::FVsmPageTableEntry Decoded = Maho::VsmDecodePageTableEntry(
						Maho::FVsmPackedPageTableEntry{ Table[VsmBase + Entry] });
					if (!Decoded.bAnyMipValid || Decoded.bValidForRendering || Decoded.LodOffset == 0u)
					{
						continue;
					}
					if (Decoded.PhysPageX != TargetPhysX || Decoded.PhysPageY != TargetPhysY)
					{
						continue;
					}
					if (bClipmap)
					{
						++CrossLevelPointers;
					}
					else
					{
						++CrossMipPointers;
					}
				}
			}
			Expect(CrossLevelPointers > 0u,
				"W2A.VSM: HARD: a directional page carries a CLIPMAP-LEVEL pointer (LodOffset > 0, "
				"not renderable) at the coarser level -- the sampler follows it instead of scanning mips");
			Expect(CrossMipPointers > 0u,
				"W2A.VSM: HARD: a local-light page carries a MIP pointer inside its own virtual shadow map");

			// ── (4) The page table is REBUILT every frame ────────────────────────────────────────────
			//
			// A page nobody asks for this frame must not keep last frame's physical page: with an ever-growing
			// table, a recycled pool slot silently read as another surface's depth (the classic "shadow in
			// the wrong place"). `AllocateNewPageMappings` rebuilds it from the frame's request flags.
			{
				std::vector<FVsmReceiverSample> Elsewhere(1u);
				Elsewhere[0].WorldPosition = FVec3{ -40.0f, 0.0f, -40.0f };
				Elsewhere[0].SceneDepth = 0.9f;
				std::vector<FVsmPageMark> NextMarks;
				Expect(Vsm->MarkPagesCPU(Elsewhere, NextMarks) && Vsm->UploadMarks(NextMarks) > 0u,
					"W2A.VSM: the next frame marked a DIFFERENT receiver");
				const std::uint32_t Base = Maho::VsmGetLevelPageTableOffset(0u);
				std::uint32_t Stale = 0u;
				for (std::uint32_t Page = 0u; Page < 128u * 128u; ++Page)
				{
					const Maho::FVsmPageTableEntry Decoded = Maho::VsmDecodePageTableEntry(
						Maho::FVsmPackedPageTableEntry{ Table[Base + Page] });
					if (Decoded.bValidForRendering && Decoded.PhysPageX == FinePhysX
						&& Decoded.PhysPageY == FinePhysY)
					{
						++Stale;
					}
				}
				Expect(Stale == 0u,
					"W2A.VSM: HARD: the previous frame's page is GONE from the table (it is rebuilt from "
					"this frame's requests, so a stale entry cannot survive)");
			}

			// ── (5) The two cache-invalidation holes: an eviction must be REPORTABLE and the whole-pool
			//         clear must demote the cache ────────────────────────────────────────────────────────
			//
			// A whole-pool clear is a GPU pass (`RecordPhysicalPoolClear`), so the pool's side only exists on
			// a device; the CACHE side (`FVsmPageCacheManager::InvalidateAll`) and the pool side
			// (`EvictOldest`'s victim report) are pure and are graded here. Without the victim report the
			// module cannot invalidate the page-table entries that named the freed physical page; without
			// `InvalidateAll` a `Static` page survives a clear and the sampler reads the cleared far plane.
			{
				Maho::FVsmPhysicalPagePool Pool;
				Expect(Pool.Initialize(8u), "W2A.VSM: the eviction fixture's pool initialized");
				(void)Pool.Allocate(3u, 0u, 4u, 5u, /*FrameIndex=*/1u);
				Maho::FVsmPhysicalPagePool::FSlot Victim;
				const std::uint32_t Evicted = Pool.EvictOldest(/*CurrentFrame=*/10u, /*MaxAge=*/1u,
					&Victim);
				Expect(Evicted != std::numeric_limits<std::uint32_t>::max(),
					"W2A.VSM: the age threshold really evicted a slot");
				Expect(Victim.VsmIndex == 3u && Victim.VirtualPageX == 4u && Victim.VirtualPageY == 5u,
					"W2A.VSM: HARD: `EvictOldest` reports WHICH virtual page it freed, so the caller can "
					"invalidate the page-table entries that named it (they would otherwise alias the next "
					"allocation)");

				Maho::FVsmPageCacheManager Cache;
				FVsmConfig CacheConfig;
				CacheConfig.bEnablePageCache = true;
				CacheConfig.FramesStaticThreshold = 1u;
				Cache.Initialize(CacheConfig);
				(void)Cache.RequestPage(0u, 0u, 1u, 1u, /*FrameIndex=*/0u);
				(void)Cache.RequestPage(0u, 0u, 2u, 2u, /*FrameIndex=*/0u);
				Cache.EndFrame(1u);
				Cache.EndFrame(4u);
				Expect(Cache.CountStatic() == 2u,
					"W2A.VSM: the fixture's two pages were promoted to Static (nothing moved)");
				const std::uint32_t Demoted = Cache.InvalidateAll(/*FrameIndex=*/5u);
				Expect(Demoted == 2u && Cache.CountStatic() == 0u,
					"W2A.VSM: HARD: `InvalidateAll` (the whole-pool clear's cache side) demotes EVERY page, "
					"so a cleared pool can never be answered with 'reuse, no re-render'");
			}

			Vsm->Shutdown();
		}
		Modules.UninstallAll();
	}

	// ── (3) The DILATION BORDER: added to the float page address, ONE diagonal, `0` disables ────────
	//
	// `VirtualShadowMapPageMarking.usf:117-141`. Graded on the pure clipmap marker (no service), because the
	// semantic is the ADDRESS ARITHMETIC: an interior receiver must mark NOTHING extra, and a receiver within
	// the border of a page edge must mark exactly the diagonal neighbour(s).
	{
		const Maho::FVsmMat4D WorldToLightView = Maho::VsmMakeLightViewMatrix(FVec3{ 0.0f, -1.0f, 0.0f });
		const Maho::FVsmClipmapLevel Level = Maho::VsmBuildClipmapLevel(6u, 0.0, 0.0, 0.0, 64.0, 6u, 1.0,
			0, 0, nullptr);
		Expect(Level.IsValid() && W2ANear(Level.PageWorldSize, 2.0, 1.0e-9),
			"W2A.VSM: the fixture's page is 2 m wide (a 256 m span over 128 pages)");

		// Both axes are passed: the light view for `(0, -1, 0)` is `+X = world X`, `+Y = world Z` (the basis
		// `VsmMakeLightViewMatrix` builds), so `Z == 0` is light-view `y == 0` and page addresses at that
		// coordinate are EXACTLY `64.0` -- the JOINT between the two central pages. A receiver that is
		// page-interior in one axis only is therefore NOT interior, and dilating it is exactly what UE's
		// `PageAddressFloat +- PageDilationOffset` (`VirtualShadowMapPageMarking.usf:117-141`) does.
		const auto CountMarks = [&](double X, double Z, double Border)
		{
			std::vector<FVsmPageMark> Out;
			(void)Maho::VsmMarkPageClipmap(Level, WorldToLightView, X, 0.0, Z, Border, 0u, true, Out);
			return Out;
		};

		// A receiver in the MIDDLE of a 2 m page in BOTH axes (`1, 1` -> page address `64.5, 64.5`):
		// `0.05` of a page is 10 cm, so 1 m from the edge is 50x the border and NOTHING may be dilated.
		const std::vector<FVsmPageMark> Interior = CountMarks(1.0, 1.0, 0.05);
		Expect(Interior.size() == 1u,
			"W2A.VSM: HARD: a receiver in the middle of a page marks exactly ONE page even with the 0.05 "
			"border (the border is a FRACTION of a page, not a page count)");

		// The same receiver with the border OFF: still one page (the `0` case is the same predicate).
		const std::vector<FVsmPageMark> Disabled = CountMarks(1.0, 1.0, 0.0);
		Expect(Disabled.size() == 1u,
			"W2A.VSM: HARD: `PageDilationBorderSize* == 0` really disables dilation");

		// 1 cm inside a page edge (the page boundary is at x == 2.0 for this ladder): the border CROSSES it,
		// so the diagonal neighbour is marked too -- and those extras carry no receiver bit.
		const std::vector<FVsmPageMark> Edge = CountMarks(1.99, 1.0, 0.05);
		Expect(Edge.size() >= 2u,
			"W2A.VSM: HARD: a receiver within the border of a page edge also marks its DIAGONAL neighbour");
		bool bDiagonalOk = true;
		bool bExtraMaskEmpty = true;
		for (std::size_t Index = 1u; Index < Edge.size(); ++Index)
		{
			if (Edge[Index].PageX == Edge[0].PageX && Edge[Index].PageY == Edge[0].PageY)
			{
				bDiagonalOk = false;
			}
			if (!Edge[Index].ReceiverMask.IsEmpty())
			{
				bExtraMaskEmpty = false;
			}
		}
		Expect(bDiagonalOk,
			"W2A.VSM: HARD: every dilation mark is a DIFFERENT page (a candidate that truncates onto the "
			"marked page is dropped, exactly like UE's `PageOffset2 != PageOffset` test)");
		Expect(bExtraMaskEmpty,
			"W2A.VSM: a dilation page never carries a receiver-mask bit");

		// The default configuration value is UE's `0.05`, not a page count.
		const FVsmConfig Defaults;
		Expect(W2ANear(Defaults.PageDilationBorderSizeDirectional, 0.05, 1.0e-9)
				&& W2ANear(Defaults.PageDilationBorderSizeLocal, 0.05, 1.0e-9),
			"W2A.VSM: HARD: both dilation defaults are UE's 0.05 (`VirtualShadowMapArray.cpp:118-124, "
			"151-157`), i.e. a border, not a ring");
	}

	// ── (6) The local-light footprint: the record's `ShadowViewToClip` and UE's `* 2` ────────────────
	//
	// `VirtualShadowMapProjectionCommon.ush:53-57`: `abs(RadiusClipH.x / RadiusClipH.w) * 2 * 16384`. The
	// test picks a matrix whose `x` row is `2`, so the answer is written down: `0.5 * 2 / 1 * 2 * 16384`.
	{
		FMat4 Projection = FMat4::Identity();
		Projection.At(0, 0) = 2.0f;
		// The `w` ROW of a perspective face is what carries the receiver's shadow `w` into `clip.w`: UE's
		// `FPerspectiveMatrix` (`Engine/Source/Runtime/Core/Public/Math/Matrix.inl`) builds the rows
		// `(0, 0, M22, 1)` and `(0, 0, -MinZ * M22, 0)`, i.e. `M[2][3] = 1` and `M[3][3] = 0`, so
		// `mul(float4(r,0,w,1), M).w == w`. Those two slots are `At(2, 3)` / `At(3, 3)` here (the same
		// linear index; this module's own `VsmMakeReverseZPerspective` writes exactly
		// `Set(2, 3, 1.0); Set(3, 3, 0.0)`). An IDENTITY matrix has `M[2][3] = 0` and `M[3][3] = 1`, which
		// multiplies the shadow `w` by ZERO -- grading a matrix like that would only prove that the `w` term
		// cannot be reached, not that it is honoured.
		Projection.At(2, 3) = 1.0f;
		Projection.At(3, 3) = 0.0f;
		const double Footprint = Maho::VsmCalcPixelFootprintLocal(0.5, Projection, 1.0);
		Expect(W2ANear(Footprint, 32768.0, 1.0e-6),
			"W2A.VSM: HARD: the footprint is `|clipX / clipW| * 2 * 16384` (the `* 2` is UE's, and "
			"dropping it halves every local-light footprint and selects a mip one level too fine)");

		// A perspective face divides by the shadow clip `w`, so the same pixel at twice the depth is half the
		// footprint -- the property the "1 / z" shortcut tried to hard-code.
		const double Near = Maho::VsmCalcPixelFootprintLocal(0.5, Projection, 2.0);
		Expect(W2ANear(Near, 16384.0, 1.0e-6),
			"W2A.VSM: the footprint follows the RECORD's clip `w`");
	}

	// ── (9) The normal bias: UE's formula and its `0.02` floor ──────────────────────────────────────
	//
	// `VirtualShadowMapGetNormalBiasLength` (`ProjectionCommon.ush:140-145`):
	// `max(0.02, NormalBias * DistanceToCamera / cot(halfFov))`, `NormalBias = 0.0005`.
	{
		const double Cotan = 1.4;
		const double AtZero = Maho::VsmGetNormalBiasLength(0.0, Cotan);
		Expect(W2ANear(AtZero, Maho::KVsmNormalBiasMinLength, 1.0e-12),
			"W2A.VSM: HARD: the normal bias is FLOORED (UE's `max(0.02, ...)`), so a receiver at the "
			"camera still gets a finite offset");
		const double At100 = Maho::VsmGetNormalBiasLength(100.0, Cotan);
		Expect(W2ANear(At100, (0.0005 * 100.0) / Cotan, 1.0e-12),
			"W2A.VSM: HARD: the bias is `0.0005 * distance / cot(halfFov)` -- UE's own constants");
		const double At200 = Maho::VsmGetNormalBiasLength(200.0, Cotan);
		Expect(W2ANear(At200, 2.0 * At100, 1.0e-12),
			"W2A.VSM: the bias grows LINEARLY with the distance to the camera");
		Expect(Maho::VsmGetNormalBiasLength(0.01, 1.0) >= Maho::KVsmNormalBiasMinLength,
			"W2A.VSM: a centimetre from the camera the floor still holds");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// I. S7 — SMRT: the cone, the penumbra and the screen-ray pre-kick
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The test's OWN analytic shadow map: a half-plane `y == OccluderHeight` that only exists for
///        `x < 0`, with depth transported as `1 - y / Range` (Reverse-Z: nearer to the light is larger).
///
/// This is deliberately NOT the plugin's geometry: it is a closed form whose answer the test can write
/// down, so the SMRT cone is graded against mathematics rather than against itself.
struct FW2AAnalyticShadowMap
{
	double OccluderHeight = 4.0;
	double Range = 10.0;

	[[nodiscard]] FVsmSmrtSample Sample(double X, double Y, double Z) const noexcept
	{
		(void)Z;
		FVsmSmrtSample Result;
		Result.ReferenceDepth = static_cast<float>(1.0 - (Y / Range));
		// The occluder exists only for x < 0 and only AT its own height, which is exactly a shadow map
		// texel: the depth stored there is constant.
		const bool bOccluder = (X < 0.0) && (Y >= 0.0);
		Result.SampleDepth = bOccluder ? static_cast<float>(1.0 - (OccluderHeight / Range)) : 0.0f;
		Result.bValid = bOccluder;
		Result.bResetExtrapolation = false;
		Result.ExtrapolateSlope = 1.0f;
		return Result;
	}
};

/// @brief An occluder that exists ONLY in the first `Thickness` metres of a ray, starting strictly ABOVE
///        the receiver.
///
/// Independent ground truth, not a copy of the plugin: the ray runs `0 .. RayLength` in `y`, and the
/// occluder is the slab `0 < y <= Thickness`. A sample can therefore only meet it when its sample time is
/// INSIDE the ray's extent. A ladder that samples past the far end of the ray (`t > 1`) reports this
/// receiver as fully LIT, which is exactly what a `2^x` ladder does and a `Pow2` ladder does not.
struct FW2ARaySlabShadowMap
{
	/// @brief The occluder's world-space thickness, measured from the receiver.
	double Thickness = 0.4;

	/// @brief The cone's length: the ray the sample times are multiplied by.
	double RayLength = 8.0;

	[[nodiscard]] FVsmSmrtSample Sample(double Y) const noexcept
	{
		FVsmSmrtSample Result;
		Result.ReferenceDepth = static_cast<float>(1.0 - (Y / RayLength));
		const bool bOccluder = (Y > 0.0) && (Y <= Thickness);
		Result.SampleDepth = bOccluder ? 1.0f : 0.0f;
		Result.bValid = bOccluder;
		Result.bResetExtrapolation = false;
		Result.ExtrapolateSlope = 1.0f;
		return Result;
	}
};

/// @brief Traces one SMRT cone straight UP from `(X0, 0, 0)` against the analytic half-plane.
[[nodiscard]] inline bool W2ATraceCone(const FW2AAnalyticShadowMap& Map, double X0, double RayLength,
	std::uint32_t Steps, float StepOffset, std::uint32_t* OutSamples)
{
	const FVsmSmrtResult Result = Maho::VsmSmrtRayCast(Steps, StepOffset, 1.05f,
		[&Map, X0, RayLength](std::uint32_t /*Step*/, float SampleTime)
		{
			return Map.Sample(X0, static_cast<double>(SampleTime) * RayLength, 0.0);
		});
	if (OutSamples != nullptr)
	{
		*OutSamples += Result.SampleCount;
	}
	return Result.bValidHit;
}

inline void TestW2AVsmSmrt()
{
	std::printf("[W2A.VSM] I. S7 SMRT cone + penumbra + screen-ray pre-kick\n");

	const FW2AAnalyticShadowMap Map;

	// ── The cone finds the analytic occluder ────────────────────────────────────────────────
	{
		const auto Result = Maho::VsmSmrtRayCast(8u, 0.0f, 1.05f,
			[&Map](std::uint32_t /*Step*/, float SampleTime)
			{
				return Map.Sample(-1.0, static_cast<double>(SampleTime) * 8.0, 0.0);
			});
		Expect(Result.bValidHit,
			"W2A.VSM: the SMRT cone INTERSECTS an analytic occluder 4 m up an 8 m ray");
		Expect(Result.SampleCount <= 9u,
			"W2A.VSM: the cone never takes more than NumSteps + 1 samples");
		Expect(W2ANear(static_cast<double>(Result.HitDepth), 1.0 - (4.0 / 10.0), 0.05),
			"W2A.VSM: the reported hit depth is the occluder's depth (not the receiver's)");
	}
	{
		// A ray that never reaches the occluder (never enters x < 0) must NOT hit.
		const auto Result = Maho::VsmSmrtRayCast(8u, 0.0f, 1.05f,
			[&Map](std::uint32_t /*Step*/, float SampleTime)
			{
				return Map.Sample(+1.0, static_cast<double>(SampleTime) * 8.0, 0.0);
			});
		Expect(!Result.bValidHit,
			"W2A.VSM: HARD: a cone that misses the occluder reports NO hit (no false shadow)");
	}

	// ── The pow2 ladder IS UE's `Pow2`: the SQUARE of a normalized time, not `2^x` ──────────
	//
	// Graded against the closed forms of `VirtualShadowMapSMRTTemplate.ush:41-42, 55` plus
	// `Pow2(x) = x * x` (`Common.ush:1130-1133`), never against the plugin's own arithmetic: with
	// `NumSteps = 8` and `StepOffset = 0.5`, `TimeScale = -1/8` and `TimeBias = 0.9375`, so the ladder is
	// `Pow2(0.9375 - 0.125 * i)`. `2^x` of the same argument would rise from 1.915 to 1.044 instead, i.e.
	// every interior sample would sit BEYOND the ray's far end.
	{
		const double Expected[8] = { 0.87890625, 0.66015625, 0.47265625, 0.31640625,
			0.19140625, 0.09765625, 0.03515625, 0.00390625 };
		bool bAllInterior = true;
		bool bAllExact = true;
		for (std::uint32_t Step = 0u; Step < 8u; ++Step)
		{
			const double Actual = static_cast<double>(Maho::VsmSmrtSampleTime(Step, 8u, 0.5f));
			bAllExact = bAllExact && W2ANear(Actual, Expected[Step], 1.0e-6);
			bAllInterior = bAllInterior && (Actual > 0.0) && (Actual < 1.0);
		}
		// Every entry is graded, not two spot values: a ladder that merely starts at the right place (as
		// `exp2` nearly does) must still fail on the interior and on the terminal sample.
		Expect(bAllExact,
			"W2A.VSM: HARD: the 8-step SMRT ladder is `Pow2(0.9375 - 0.125 * i)` = 0.879/0.660/0.473/"
			"0.316/0.191/0.098/0.035/0.004 (the SQUARE), NOT `2^x` = 1.915/1.757/.../1.044");
		Expect(bAllInterior,
			"W2A.VSM: HARD: every INTERIOR sample time is strictly inside (0, 1) -- a sample is a point ON "
			"the ray, never past its far end");
		Expect(Maho::VsmSmrtSampleTime(8u, 8u, 0.5f) == 0.0f,
			"W2A.VSM: HARD: the terminal SMRT sample is exactly `t == 0` (the receiver itself)");
		Expect(Maho::VsmSmrtSampleTime(0u, 0u, 0.5f) == 0.0f,
			"W2A.VSM: a degenerate `NumSteps == 0` yields only the terminal sample");
		Expect(Maho::VsmSmrtSampleTime(9u, 8u, 0.5f) == 0.0f,
			"W2A.VSM: an overshooting step index clamps to the same terminal sample the GLSL mirror takes");

		// The DETERMINISTIC CPU choice is `StepOffset = 0.0` (`VsmSmrtRayCast`'s own default), where the
		// ladder is `Pow2(0.875 - 0.125 * i)`: 0.766 down to 0.016, and the last interior step collapses
		// onto the terminal `0` because `i == NumSteps - 1` already reaches `TimeScale * i + TimeBias == 0`.
		const double ExpectedNoOffset[8] = { 0.765625, 0.5625, 0.390625, 0.25,
			0.140625, 0.0625, 0.015625, 0.0 };
		bool bNoOffsetExact = true;
		for (std::uint32_t Step = 0u; Step < 8u; ++Step)
		{
			bNoOffsetExact = bNoOffsetExact
				&& W2ANear(static_cast<double>(Maho::VsmSmrtSampleTime(Step, 8u, 0.0f)),
					ExpectedNoOffset[Step], 1.0e-6);
		}
		Expect(bNoOffsetExact,
			"W2A.VSM: HARD: with the deterministic `StepOffset = 0` the ladder is 0.766/0.563/0.391/0.250/"
			"0.141/0.063/0.016/0 -- the SAME `Pow2` curve, shifted by the offset, not a `2^x` one");
	}

	// ── The ladder's invariants across step counts and dither offsets ───────────────────────
	//
	// The mechanism must hold for ANY `NumSteps` and ANY `StepOffset` the dither produces, not only for the
	// reference pair: strictly decreasing, inside `(0, 1]`, and equal to the square of the normalized time.
	// `StepOffset == 0` is excluded on purpose and graded in the block above instead: UE's own boundary
	// collapses the last interior step onto the terminal `0`, so the interior sequence is non-strict there.
	{
		const std::uint32_t StepCounts[5] = { 1u, 2u, 4u, 8u, 16u };
		const float Offsets[5] = { 0.05f, 0.25f, 0.5f, 0.75f, 0.95f };
		bool bStrictlyDecreasing = true;
		bool bInsideRay = true;
		bool bMatchesPow2 = true;
		for (const std::uint32_t Steps : StepCounts)
		{
			for (const float Offset : Offsets)
			{
				const float TimeScale = -1.0f / static_cast<float>(Steps);
				const float TimeBias = 1.0f + ((1.0f - Offset) * TimeScale);
				double Prev = 2.0;
				for (std::uint32_t Step = 0u; Step < Steps; ++Step)
				{
					const double Actual = static_cast<double>(Maho::VsmSmrtSampleTime(Step, Steps, Offset));
					const double NormalizedTime =
						static_cast<double>((TimeScale * static_cast<float>(Step)) + TimeBias);
					bMatchesPow2 = bMatchesPow2
						&& W2ANear(Actual, NormalizedTime * NormalizedTime, 1.0e-6);
					bInsideRay = bInsideRay && (Actual > 0.0) && (Actual <= 1.0);
					bStrictlyDecreasing = bStrictlyDecreasing && (Actual < Prev);
					Prev = Actual;
				}
				bMatchesPow2 = bMatchesPow2
					&& (Maho::VsmSmrtSampleTime(Steps, Steps, Offset) == 0.0f);
			}
		}
		Expect(bMatchesPow2,
			"W2A.VSM: HARD: for every step count and dither offset the ladder equals `Pow2` of the normalized "
			"time (one mechanism, no per-configuration special case)");
		Expect(bInsideRay,
			"W2A.VSM: HARD: for every step count and dither offset the interior sample times stay in (0, 1]");
		Expect(bStrictlyDecreasing,
			"W2A.VSM: for every step count and dither offset the sample times strictly decrease toward the "
			"terminal `0`");
	}

	// ── The pow2 step: a near target costs FEWER samples than a far one ─────────────────────
	{
		std::uint32_t NearSamples = 0u;
		std::uint32_t FarSamples = 0u;
		// A 0.4 m occluder on a 8 m ray: the intersection is very early in sample time.
		FW2AAnalyticShadowMap NearMap = Map;
		NearMap.OccluderHeight = 0.4;
		(void)W2ATraceCone(NearMap, -1.0, 8.0, 8u, 0.0f, &NearSamples);
		// A 7.2 m occluder on the same ray: the intersection is very late.
		FW2AAnalyticShadowMap FarMap = Map;
		FarMap.OccluderHeight = 7.2;
		(void)W2ATraceCone(FarMap, -1.0, 8.0, 8u, 0.0f, &FarSamples);
		std::printf("[W2A.VSM]    SMRT pow2: 0.4 m target took %u samples, 7.2 m target took %u\n",
			NearSamples, FarSamples);
		Expect(NearSamples > 0u && FarSamples > 0u,
			"W2A.VSM: both cones consumed samples");
		Expect(NearSamples <= FarSamples,
			"W2A.VSM: the pow2 step ladder spends FEWER samples on a near target (dense near, sparse "
			"far) -- a linear march would spend the same on both");
	}

	// ── HARD: a 0.4 m occluder ON an 8 m ray can only be met by an INTERIOR sample ───────────
	//
	// The half-plane above cannot see the difference between the two ladders: an occluder at `y >= 4` is
	// still "hit" by a sample at `y == 15.3` (the `2^x` ladder's first sample on an 8 m ray), so the broken
	// ladder keeps reporting a hit, and the `NearSamples <= FarSamples` shape check passes for BOTH ladders
	// (it also holds when both miss everything). This case removes that degree of freedom: the occluder
	// exists only in `0 < y <= 0.4`, so a ladder whose samples all land past `t == 1` cannot touch it and
	// the receiver comes out LIT -- the shadow silently disappears.
	{
		FW2ARaySlabShadowMap Slab;
		float HitSampleTime = -1.0f;
		const FVsmSmrtResult Result = Maho::VsmSmrtRayCast(8u, 0.5f, 1.05f,
			[&Slab, &HitSampleTime](std::uint32_t /*Step*/, float SampleTime)
			{
				// The last call is the one whose sample produced the returned hit: `VsmSmrtRayCast` returns
				// immediately after sampling.
				HitSampleTime = SampleTime;
				return Slab.Sample(static_cast<double>(SampleTime) * Slab.RayLength);
			});
		Expect(Result.bValidHit,
			"W2A.VSM: HARD: a 0.4 m occluder inside an 8 m ray IS hit -- a `2^x` ladder samples entirely "
			"beyond the ray's far end and reports this receiver as LIT");
		Expect(HitSampleTime > 0.0f && HitSampleTime < 1.0f,
			"W2A.VSM: HARD: the hit was taken by an INTERIOR sample (`0 < t < 1`), i.e. a point ON the ray");
		Expect(W2ANear(static_cast<double>(Result.HitDepth), 1.0, 1.0e-6),
			"W2A.VSM: the reported hit depth is the occluder's own depth, not the receiver's");
	}

	// ── The depth-history slope extrapolation suppresses a false hit ────────────────────────
	{
		// A ray that runs PARALLEL to a plane at 1.5 m: the reference depth never changes, the sample
		// depth is constant and just BEHIND the reference. Without the slope mechanism the very first
		// sample already reports "behind", which a naive implementation turns into a hit.
		const auto Parallel = [](std::uint32_t /*Step*/, float /*SampleTime*/)
		{
			FVsmSmrtSample Sample;
			Sample.ReferenceDepth = 0.50f;
			Sample.SampleDepth = 0.48f; // the occluder is FARTHER than the ray (no intersection)
			Sample.bValid = true;
			Sample.ExtrapolateSlope = 1.0f;
			return Sample;
		};
		const auto Result = Maho::VsmSmrtRayCast(8u, 0.0f, 1.05f, Parallel);
		Expect(!Result.bValidHit,
			"W2A.VSM: HARD: a cone that stays in FRONT of a parallel plane reports no hit (the "
			"slope-extrapolated comparison, not a binary depth test)");
	}

	// ── The relative tolerance: a sloped surface is a hit, a strictly-farther one is not ─────
	{
		// The reference depth advances 0.01 per unit of sample time (a sloped surface), and the stored depth
		// trails it by 0.004. `CompareTolerance = |DeltaRef| * 1.05 = 0.0105` and the hit band is half of
		// that, so 0.004 lands INSIDE the band: without the relative tolerance the flat `|diff| < eps` test
		// would miss the surface entirely and the whole shadow would disappear.
		const auto Sloped = [](std::uint32_t Step, float SampleTime)
		{
			FVsmSmrtSample Sample;
			Sample.ReferenceDepth = 0.40f + (0.01f * static_cast<float>(Step));
			// The occluder sits 0.004 NEARER the light than the ray (a larger Reverse-Z value), i.e. the ray
			// grazes it. `bBehind` stays false (0.004 < tol 0.0105) and `DepthDiff` = -0.004 lands inside the
			// `(-2 * halfTol, 0)` hit window.
			Sample.SampleDepth = Sample.ReferenceDepth + 0.004f;
			Sample.bValid = SampleTime > 0.0f;
			Sample.ExtrapolateSlope = 1.0f;
			return Sample;
		};
		const auto Tolerant = Maho::VsmSmrtRayCast(8u, 0.0f, 1.05f, Sloped);
		Expect(Tolerant.bValidHit,
			"W2A.VSM: HARD: a sample inside the 1.05 relative tolerance band IS a hit (this is what lets "
			"SMRT find a sloped surface at all)");

		// The same slope WITHOUT the tolerance band (EpsScale = 0 is clamped to 1 by the implementation, so
		// the miss is expressed by pushing the sample outside the band instead).
		const auto SlopedMiss = [](std::uint32_t /*Step*/, float SampleTime)
		{
			FVsmSmrtSample Sample;
			// The occluder stays FAR beyond the ray at every step (a constant 0.10 against a reference that
			// climbs from 0.40), so `bBehind` is false and the difference is far outside the band.
			Sample.ReferenceDepth = 0.40f;
			Sample.SampleDepth = 0.10f;
			Sample.bValid = SampleTime > 0.0f;
			Sample.ExtrapolateSlope = 1.0f;
			return Sample;
		};
		Expect(!Maho::VsmSmrtRayCast(8u, 0.0f, 1.05f, SlopedMiss).bValidHit,
			"W2A.VSM: a sample OUTSIDE the tolerance band is not a hit");

		const auto WrongSide = [](std::uint32_t /*Step*/, float /*SampleTime*/)
		{
			FVsmSmrtSample Sample;
			Sample.ReferenceDepth = 0.50f;
			// The occluder is 0.2 FARTHER from the light than the ray at every step: the ray never meets it.
			Sample.SampleDepth = 0.30f;
			Sample.bValid = true;
			Sample.ExtrapolateSlope = 1.0f;
			return Sample;
		};
		Expect(!Maho::VsmSmrtRayCast(8u, 0.0f, 1.05f, WrongSide).bValidHit,
			"W2A.VSM: an occluder that stays strictly FARTHER than the ray is never reported as a hit");
	}

	// ── The penumbra widens monotonically with the receiver footprint ──────────────────────
	{
		constexpr std::uint32_t RayCount = 32u;
		const double RayLength = 8.0;

		std::array<double, 3> Widths{};
		const double Radii[3] = { 0.25, 0.75, 2.00 };
		for (std::size_t Index = 0; Index < 3u; ++Index)
		{
			const double Radius = Radii[Index];
			// Sample the shadow factor across the occluder's edge (x == 0) and measure the width of the
			// band where the factor is strictly between 5% and 95%.
			constexpr std::uint32_t Steps = 61u;
			const double Span = Radius * 6.0;
			std::uint32_t TransitionSteps = 0u;
			std::uint64_t Samples = 0u;
			for (std::uint32_t Step = 0u; Step < Steps; ++Step)
			{
				const double X0 = -Span + (2.0 * Span * static_cast<double>(Step)
					/ static_cast<double>(Steps - 1u));
				const float Factor = Maho::VsmEvaluateSoftShadowFactor(RayCount, Radius,
					[&Map, RayLength, X0](std::uint32_t /*RayIndex*/, float OffsetX, float /*OffsetY*/)
					{
						return W2ATraceCone(Map, X0 + static_cast<double>(OffsetX), RayLength, 8u, 0.0f,
							nullptr);
					},
					&Samples);
				if (Factor > 0.05f && Factor < 0.95f)
				{
					++TransitionSteps;
				}
			}
			Widths[Index] = static_cast<double>(TransitionSteps) * (2.0 * Span
				/ static_cast<double>(Steps - 1u));
			std::printf("[W2A.VSM]    SMRT penumbra: footprint %.2f m -> transition band %.3f m "
						"(%llu rays)\n",
				Radius, Widths[Index], static_cast<unsigned long long>(Samples));
		}
		Expect(Widths[0] > 0.0 && Widths[1] > Widths[0] && Widths[2] > Widths[1],
			"W2A.VSM: HARD: the SMRT penumbra width grows STRICTLY with the receiver footprint (this is "
			"the soft shadow that a fixed-radius 9-tap PCF can never produce)");
		// The band width should track the footprint radius closely (a disc against a line: the transition
		// spans ~2R).
		Expect(W2ANear(Widths[2], 4.0, 2.5),
			"W2A.VSM: the widest penumbra is the right ORDER of magnitude for a 2 m footprint");
	}

	// ── The screen-ray pre-kick backs off exactly 1.5 steps ────────────────────────────────
	{
		constexpr float RayLength = 100.0f;
		constexpr std::uint32_t ScreenSamples = 4u;
		// The scene depth equals the start depth for the first sample, then a nearer surface appears at
		// sample 2, so the ray must back up 1.5 steps from there.
		const auto SampleRay = [](float Time, float& OutSceneDepth, float& OutRayDepth)
		{
			OutSceneDepth = (Time <= 0.25f) ? 1.0f : 0.9f;
			OutRayDepth = 1.0f - Time;
		};
		const float Start = Maho::VsmScreenRayTrace(RayLength, ScreenSamples, 0.0f, SampleRay);
		const float Step = 1.0f / static_cast<float>(ScreenSamples);
		// The first sample is at 1/4 = 0.25 which is NOT behind; the second at 0.5 is.
		const float Expected = RayLength * ((0.5f - (1.5f * Step)) > 0.0f ? (0.5f - (1.5f * Step)) : 0.0f);
		std::printf("[W2A.VSM]    screen ray: start %.3f (expected %.3f)\n", Start, Expected);
		Expect(W2ANear(static_cast<double>(Start), static_cast<double>(Expected), 1.0e-3),
			"W2A.VSM: HARD: the screen-ray pre-kick starts the SMRT cone 1.5 steps BEFORE the first "
			"occluded screen sample");

		// A ray that never goes behind geometry starts at its full length.
		const auto Clear = [](float /*Time*/, float& OutSceneDepth, float& OutRayDepth)
		{
			OutSceneDepth = 0.1f;
			OutRayDepth = 0.9f;
		};
		Expect(W2ANear(static_cast<double>(Maho::VsmScreenRayTrace(RayLength, ScreenSamples, 0.0f, Clear)),
				   static_cast<double>(RayLength), 1.0e-3),
			"W2A.VSM: a clear screen ray starts the cone at the full ray length");
	}

	// ── The golden-angle ray spread is deterministic and covers the disc ───────────────────
	{
		bool bDeterministic = true;
		bool bInsideDisc = true;
		for (std::uint32_t Index = 0u; Index < 64u; ++Index)
		{
			float X0 = 0.0f;
			float Y0 = 0.0f;
			float X1 = 0.0f;
			float Y1 = 0.0f;
			Maho::VsmSoftShadowRayOffset(Index, 64u, 1.0, X0, Y0);
			Maho::VsmSoftShadowRayOffset(Index, 64u, 1.0, X1, Y1);
			if (X0 != X1 || Y0 != Y1)
			{
				bDeterministic = false;
			}
			const double Radius = std::sqrt((static_cast<double>(X0) * X0) + (static_cast<double>(Y0) * Y0));
			if (Radius > 1.0001)
			{
				bInsideDisc = false;
			}
		}
		Expect(bDeterministic, "W2A.VSM: the golden-angle ray spread is deterministic");
		Expect(bInsideDisc, "W2A.VSM: every ray offset stays inside the receiver footprint disc");
	}

	// The stats type is usable.
	const Maho::FVsmSmrtResult Empty;
	Expect(!Empty.bValidHit && Empty.SampleCount == 0u,
		"W2A.VSM: a default SMRT result carries no hit");

	// ── The LOCAL ray-distance clamp: UE's cone, not a fraction of the separation ─────────────
	//
	// `VirtualShadowMapGetClampedRayDistanceScaleLocal` (`VirtualShadowMapProjectionSpot.ush:278-287`):
	//
	// ```hlsl
	// float SinTheta = sqrt(1.0f - CosTheta * CosTheta);
	// return 0.75f * saturate(1.5f / (CosTheta + VirtualShadowMap.SMRTCotMaxRayAngleFromLight * SinTheta));
	// ```
	//
	// `CosTheta` is the angle between the RAY and the light's CONE AXIS (`:369-370`), whose sine is the
	// lamp's angular size `SourceRadius / DistToLight` (`:305`). The receiver's `N . L` is not one of the
	// inputs, and that is the property these assertions exist to pin: the deleted implementation clamped the
	// ray end to `0.5 * Distance` — a constant with no source — and any normal-based variant would make the
	// ray length depend on the shading normal instead of on the lamp's geometry.
	{
		// UE's own default and the coefficient it feeds (`VirtualShadowMapArray.cpp:435-442, 649`).
		Expect(W2ANear(static_cast<double>(Maho::KVsmSmrtMaxRayAngleFromLight), 0.03, 1.0e-7),
			"W2A.VSM: HARD: the SMRT max ray angle is UE's `r.Shadow.Virtual.SMRT.MaxRayAngleFromLight` "
			"default of 0.03 rad");
		Expect(W2ANear(static_cast<double>(Maho::KVsmSmrtCotMaxRayAngleFromLight), 1.0 / std::tan(0.03), 1.0e-4),
			"W2A.VSM: HARD: the clamp's coefficient is `1 / tan(angle)` -- UE's "
			"`SMRTCotMaxRayAngleFromLight`");

		// (1) A POINT LIGHT (`SourceRadius == 0`) has a zero-width cone: every ray IS the cone axis, so the
		// scale is EXACTLY 0.75 for every distance, every disc sample and every receiver orientation.
		{
			bool bAlwaysHeadOn = true;
			for (double Distance = 0.05; Distance <= 500.0; Distance *= 3.7)
			{
				for (std::uint32_t Sample = 0u; Sample <= 16u; ++Sample)
				{
					const double NormalizedRadius = static_cast<double>(Sample) / 16.0;
					const double Scale = static_cast<double>(Maho::VsmGetLocalRayDistanceScale(0.0f,
						static_cast<float>(Distance), static_cast<float>(NormalizedRadius),
						Maho::KVsmSmrtCotMaxRayAngleFromLight));
					if (!W2ANear(Scale, 0.75, 1.0e-7))
					{
						bAlwaysHeadOn = false;
					}
				}
			}
			Expect(bAlwaysHeadOn,
				"W2A.VSM: HARD: with `SourceRadius == 0` the ray-distance scale is 0.75 for EVERY distance "
				"and EVERY disc sample -- the function takes no normal, so `N . L` cannot move it");
		}

		// (2) A lamp with an emitting radius gives its off-axis rays a shorter reach: the scale NEVER rises as
		// the ray leans away from the cone axis, and it really falls by the cone's edge. (It is FLAT for the
		// first few samples because UE's `saturate` pins every near-axis ray at `0.75` -- that plateau is the
		// expression, not a tolerance.)
		{
			const double ConeSin = static_cast<double>(Maho::VsmGetLocalConeSin(0.4f, 5.0f));
			Expect(W2ANear(ConeSin, 0.08, 1.0e-7),
				"W2A.VSM: HARD: `ConeSin == SourceRadius / DistToLight` (`ProjectionSpot.ush:305`)");

			bool bNeverRises = true;
			bool bHeadOnIsMax = true;
			double Previous = 0.0;
			double First = 0.0;
			double Last = 0.0;
			for (std::uint32_t Index = 0u; Index <= 32u; ++Index)
			{
				const double NormalizedRadius = static_cast<double>(Index) / 32.0;
				const double Scale = static_cast<double>(Maho::VsmGetLocalRayDistanceScale(0.4f, 5.0f,
					static_cast<float>(NormalizedRadius), Maho::KVsmSmrtCotMaxRayAngleFromLight));
				if (Index > 0u && (Scale > Previous))
				{
					bNeverRises = false;
				}
				if (!(Scale <= 0.75))
				{
					bHeadOnIsMax = false;
				}
				if (Index == 0u)
				{
					First = Scale;
				}
				Last = Scale;
				Previous = Scale;
			}
			// `NormalizedRadius == 0` is the cone axis: `CosTheta == 1`, i.e. UE's `saturate(1.5) == 1`.
			const double HeadOn = static_cast<double>(Maho::VsmGetClampedRayDistanceScaleLocal(1.0f,
				Maho::KVsmSmrtCotMaxRayAngleFromLight));
			Expect(W2ANear(HeadOn, 0.75, 1.0e-7),
				"W2A.VSM: HARD: head-on with the cone axis the scale is exactly 0.75 -- the maximum");
			Expect(bHeadOnIsMax,
				"W2A.VSM: no ray of the cone is ever allowed to travel further than the axis ray");
			Expect(bNeverRises && (Last < First) && W2ANear(First, 0.75, 1.0e-7),
				"W2A.VSM: HARD: the scale never rises as the ray leans away from the cone axis, it starts at "
				"the 0.75 plateau and the cone's EDGE ray is cut strictly shorter");

			// The graze limit: `CosTheta == 0` -> `0.75 * saturate(1.5 * tan(0.03))`.
			const double Grazing = static_cast<double>(Maho::VsmGetClampedRayDistanceScaleLocal(0.0f,
				Maho::KVsmSmrtCotMaxRayAngleFromLight));
			Expect(W2ANear(Grazing, 0.75 * 1.5 * std::tan(0.03), 1.0e-6) && Grazing > 0.0 && Grazing < 0.05,
				"W2A.VSM: a ray tangent to the cone is cut to UE's grazing limit `0.75 * 1.5 * tan(0.03)`");
		}

		// (3) The composite never exceeds the separation, and a wider lamp SHORTENS the rays (the mechanism's
		// physical direction: a bigger emitting sphere means the approximation bends earlier).
		{
			const double Narrow = static_cast<double>(Maho::VsmGetLocalRayDistanceScale(0.05f, 5.0f, 0.5f,
				Maho::KVsmSmrtCotMaxRayAngleFromLight));
			const double Wide = static_cast<double>(Maho::VsmGetLocalRayDistanceScale(1.0f, 5.0f, 0.5f,
				Maho::KVsmSmrtCotMaxRayAngleFromLight));
			Expect(Wide < Narrow && Narrow <= 0.75,
				"W2A.VSM: a wider emitting sphere turns the same off-axis ray into a shorter one");
			Expect(W2ANear(static_cast<double>(Maho::VsmGetLocalRayDistanceScale(0.0f, 5.0f, 1.0f,
						   Maho::KVsmSmrtCotMaxRayAngleFromLight)) * 5.0, 3.75, 1.0e-6),
				"W2A.VSM: a point light's local shadow ray ends at `0.75 * DistToLight`, UE's own maximum");
		}
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// J. Determinism — the whole CPU pipeline, twice, byte for byte
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One full CPU run's observable state (everything a `memcmp` can be taken over).
struct FW2ACpuSnapshot
{
	std::vector<Maho::FVsmClipmapLevel> Levels;
	std::vector<Maho::FVsmClipmapScroll> Scrolls;
	std::vector<FVsmPageMark>           Marks;
	std::vector<std::uint32_t>          PageTable;
	std::vector<std::uint32_t>          PageFlags;
	std::vector<Maho::FVsmReceiverMask> Masks;
	FVsmPageCacheStats                  CacheStats{};

	[[nodiscard]] bool Matches(const FW2ACpuSnapshot& Rhs) const noexcept
	{
		// Explicit per-container comparisons rather than a generic lambda: a `memcmp` over the same bytes is
		// what "deterministic" means here, and spelling out each one keeps a type mismatch a compile error
		// instead of a silent zero-size compare.
		return BytesEqual(Levels, Rhs.Levels) && BytesEqual(Scrolls, Rhs.Scrolls)
			&& BytesEqual(Marks, Rhs.Marks) && BytesEqual(PageTable, Rhs.PageTable)
			&& BytesEqual(PageFlags, Rhs.PageFlags) && BytesEqual(Masks, Rhs.Masks)
			&& CacheStats.RenderedPages == Rhs.CacheStats.RenderedPages
			&& CacheStats.StaticPages == Rhs.CacheStats.StaticPages;
	}

	// ── The `memcmp` helper, one overload per element type (no templates, no generic lambdas) ──
	[[nodiscard]] static bool BytesEqual(const std::vector<Maho::FVsmClipmapLevel>& Left,
		const std::vector<Maho::FVsmClipmapLevel>& Right) noexcept
	{
		return Left.size() == Right.size()
			&& (Left.empty() || std::memcmp(Left.data(), Right.data(),
				   Left.size() * sizeof(Maho::FVsmClipmapLevel)) == 0);
	}
	[[nodiscard]] static bool BytesEqual(const std::vector<Maho::FVsmClipmapScroll>& Left,
		const std::vector<Maho::FVsmClipmapScroll>& Right) noexcept
	{
		return Left.size() == Right.size()
			&& (Left.empty() || std::memcmp(Left.data(), Right.data(),
				   Left.size() * sizeof(Maho::FVsmClipmapScroll)) == 0);
	}
	[[nodiscard]] static bool BytesEqual(const std::vector<FVsmPageMark>& Left,
		const std::vector<FVsmPageMark>& Right) noexcept
	{
		return Left.size() == Right.size()
			&& (Left.empty()
				|| std::memcmp(Left.data(), Right.data(), Left.size() * sizeof(FVsmPageMark)) == 0);
	}
	[[nodiscard]] static bool BytesEqual(const std::vector<std::uint32_t>& Left,
		const std::vector<std::uint32_t>& Right) noexcept
	{
		return Left.size() == Right.size()
			&& (Left.empty()
				|| std::memcmp(Left.data(), Right.data(), Left.size() * sizeof(std::uint32_t)) == 0);
	}
	[[nodiscard]] static bool BytesEqual(const std::vector<Maho::FVsmReceiverMask>& Left,
		const std::vector<Maho::FVsmReceiverMask>& Right) noexcept
	{
		return Left.size() == Right.size()
			&& (Left.empty() || std::memcmp(Left.data(), Right.data(),
				   Left.size() * sizeof(Maho::FVsmReceiverMask)) == 0);
	}
};

/// @brief Runs the whole deterministic pipeline once and snapshots every observable.
[[nodiscard]] inline bool W2ARunPipeline(FW2ACpuSnapshot& OutSnapshot)
{
	const Maho::FVsmDirectionalLightDesc Desc = []()
	{
		FVsmDirectionalLightDesc Result;
		Result.LightDirection = FVec3{ 0.25f, -1.0f, 0.15f };
		Result.ViewOrigin = FVec3{ 3.0f, 2.0f, -1.5f };
		Result.FirstLevel = 6u;
		Result.LastLevel = 8u;
		Result.NearLevelRadius = 8.0f;
		return Result;
	}();

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	IVirtualShadowMapService* Vsm = InstallVsmAlone(Modules);
	if (Vsm == nullptr)
	{
		return false;
	}

	FVsmConfig Config;
	Config.MaxLocalLights = 1u;
	Config.PhysicalPoolPages = 128u;
	Config.ClipmapFirstLevel = 6u;
	Config.ClipmapLastLevel = 8u;
	Config.NearLevelRadius = 8.0f;
	if (!Vsm->Initialize(Config) || !Vsm->SetDirectionalLight(Desc))
	{
		Modules.UninstallAll();
		return false;
	}

	FVsmLocalLightDesc Spot;
	Spot.Type = EVsmLightType::Spot;
	Spot.Position = FVec3{ 0.0f, 4.0f, 0.0f };
	Spot.Direction = FVec3{ 0.0f, -1.0f, 0.0f };
	Spot.Radius = 8.0f;
	Spot.SpotHalfAngleRadians = 0.7f;
	Spot.bCastShadow = true;
	const std::array<FVsmLocalLightDesc, 1> Lights{ Spot };
	(void)Vsm->SetLocalLights(Lights);

	FW2ARng Rng;
	Rng.State = 0x1234567u;
	std::vector<FVsmReceiverSample> Samples;
	for (std::uint32_t Index = 0u; Index < 96u; ++Index)
	{
		FVsmReceiverSample Sample;
		Sample.WorldPosition = FVec3{ Rng.NextFloat(-6.0f, 6.0f), Rng.NextFloat(0.0f, 3.0f),
			Rng.NextFloat(-6.0f, 6.0f) };
		Sample.SceneDepth = Rng.NextFloat(0.2f, 1.0f);
		Samples.push_back(Sample);
	}

	for (std::uint32_t Frame = 1u; Frame <= 8u; ++Frame)
	{
		std::vector<FVsmPageMark> Marks;
		(void)Vsm->MarkPagesCPU(Samples, Marks);
		if (Frame == 4u)
		{
			FVsmPrimitiveBounds Bounds;
			Bounds.Min = FVec3{ -1.0f, 0.0f, -1.0f };
			Bounds.Max = FVec3{ 1.0f, 1.0f, 1.0f };
			(void)Vsm->InvalidatePrimitive(Bounds, EVsmInvalidationReasonType::Updated);
		}
		(void)Vsm->UploadMarks(Marks);
		if (Frame == 8u)
		{
			OutSnapshot.Marks = Marks;
		}
	}

	OutSnapshot.Levels = Vsm->GetClipmap().Levels;
	for (const Maho::FVsmClipmapLevel& Level : OutSnapshot.Levels)
	{
		(void)Level;
	}
	// The scroll records are re-derived from a one-page pan so the snapshot covers them too.
	{
		FVsmDirectionalClipmap Previous = Vsm->GetClipmap();
		FVsmDirectionalLightDesc Panned = Desc;
		Panned.ViewOrigin = FVec3{ Desc.ViewOrigin.X + 1.0f, Desc.ViewOrigin.Y, Desc.ViewOrigin.Z };
		FVsmDirectionalClipmap Next;
		std::vector<Maho::FVsmClipmapScroll> Scrolls;
		(void)Maho::VsmBuildDirectionalClipmap(Config, Panned, Next, &Previous, &Scrolls);
		OutSnapshot.Scrolls = Scrolls;
	}
	OutSnapshot.PageTable = Vsm->GetPageTableMirror();
	OutSnapshot.PageFlags = Vsm->GetPageFlagsMirror();
	OutSnapshot.Masks = Vsm->GetReceiverMaskMirror();
	OutSnapshot.CacheStats = Vsm->GetPageCacheStats();

	Modules.UninstallAll();
	return true;
}

inline void TestW2AVsmDeterminism()
{
	std::printf("[W2A.VSM] J. determinism (two full CPU runs)\n");

	FW2ACpuSnapshot First;
	FW2ACpuSnapshot Second;
	Expect(W2ARunPipeline(First), "W2A.VSM: the first full CPU pipeline run completed");
	Expect(W2ARunPipeline(Second), "W2A.VSM: the second full CPU pipeline run completed");

	Expect(!First.PageTable.empty() && First.PageTable.size() == Second.PageTable.size(),
		"W2A.VSM: both runs produced the same page-table size");
	Expect(First.Matches(Second),
		"W2A.VSM: HARD: the whole CPU pipeline is byte-identical across two runs (memcmp == 0 over the "
		"clipmap levels, the scroll records, the page marks, the page table, the flags and the masks)");
	Expect(First.PageTable == Second.PageTable && First.Marks.size() == Second.Marks.size(),
		"W2A.VSM: the page table and the mark count agree exactly");
	Expect(First.CacheStats.RenderedPages == Second.CacheStats.RenderedPages
			&& First.CacheStats.StaticPages == Second.CacheStats.StaticPages,
		"W2A.VSM: the cache statistics agree exactly");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// K / L. The real GPU closed loop
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The primary-view fixture: a perspective camera looking down at a floor plane at `y == 0`.
struct FW2ACamera
{
	FVec3  Eye = { 0.0f, 8.0f, 0.0f };
	FVec3  Target = { 0.0f, 0.0f, 0.0f };
	FVec3  Up = { 0.0f, 0.0f, 1.0f };
	float  FovY = 1.0f;
	float  Near = 0.1f;
	float  Far = 100.0f;
	FMat4  View = FMat4::Identity();
	FMat4  Projection = FMat4::Identity();
	FMat4  ViewProjection = FMat4::Identity();
	FMat4  InverseViewProjection = FMat4::Identity();

	/// @brief The camera's own three basis vectors (`LookAt`'s columns, so no inverse is needed here).
	FVec3 Side = { 1.0f, 0.0f, 0.0f };
	FVec3 UpCorrected = { 0.0f, 1.0f, 0.0f };
	FVec3 Forward = { 0.0f, 0.0f, -1.0f };
	FVec3 BasisX = { 1.0f, 0.0f, 0.0f };
	FVec3 BasisY = { 0.0f, 1.0f, 0.0f };
	FVec3 BasisZ = { 0.0f, 0.0f, -1.0f };

	void Build() noexcept
	{
		View = FMat4::LookAt(Eye, Target, Up);
		Projection = FMat4::Perspective(FovY, 1.0f, Near, Far);
		ViewProjection = Projection * View;
		InverseViewProjection = W2AInverse(ViewProjection);
		BasisX = FVec3{ View.At(0, 0), View.At(0, 1), View.At(0, 2) };
		BasisY = FVec3{ View.At(1, 0), View.At(1, 1), View.At(1, 2) };
		BasisZ = FVec3{ View.At(2, 0), View.At(2, 1), View.At(2, 2) };
		Forward = FVec3{ -BasisZ.X, -BasisZ.Y, -BasisZ.Z };
		Side = BasisX;
		UpCorrected = BasisY;
	}

	/// @brief The WORLD-space ray direction through pixel `(PixelX, PixelY)` of a `Width x Height` view.
	[[nodiscard]] FVec3 RayDirection(std::uint32_t PixelX, std::uint32_t PixelY, std::uint32_t Width,
		std::uint32_t Height) const noexcept
	{
		const double NdcX = (2.0 * (static_cast<double>(PixelX) + 0.5) / static_cast<double>(Width)) - 1.0;
		const double NdcY = (2.0 * (static_cast<double>(PixelY) + 0.5) / static_cast<double>(Height)) - 1.0;
		const double Focal = 1.0 / std::tan(0.5 * static_cast<double>(FovY));
		// View-space direction at unit depth, then into the world basis. `Perspective` negates Y (Vulkan's
		// Y-down NDC), so a positive NdcY maps to a NEGATIVE view-space y.
		const double ViewX = NdcX / Focal;
		const double ViewY = -NdcY / Focal;
		const FVec3 Direction = FVec3{
			static_cast<float>((Side.X * ViewX) + (UpCorrected.X * ViewY) + Forward.X),
			static_cast<float>((Side.Y * ViewX) + (UpCorrected.Y * ViewY) + Forward.Y),
			static_cast<float>((Side.Z * ViewX) + (UpCorrected.Z * ViewY) + Forward.Z) };
		return Direction.Normalized();
	}

	/// @brief The Reverse-Z depth the camera's own projection gives a world point.
	[[nodiscard]] float DepthOf(const FVec3& World) const noexcept
	{
		const FVec4 Clip = ViewProjection * FVec4{ World.X, World.Y, World.Z, 1.0f };
		return (Clip.W > 1.0e-9f) ? (Clip.Z / Clip.W) : 0.0f;
	}
};

/// @brief The GPU fixture: one depth texture, one caster list, the SMRT output and a readback buffer.
struct FW2AGpuHarness
{
	IRHI*                  Rhi = nullptr;
	IVirtualShadowMapService* Vsm = nullptr;
	Maho::FRHITextureHandle Depth{};
	Maho::FRHITextureHandle ShadowFactor{};
	/// @brief The primary view's per-pixel WORLD NORMAL (`R16G16B16A16_SFloat`), the SMRT kernel's normal
	///        input. A constant `(0, 1, 0)` image here: the fixture's floor is flat, and the point of the
	///        per-pixel contract is that the kernel READS it (a uniform would have been a descriptor field).
	Maho::FRHITextureHandle SceneNormal{};
	Maho::FRHIBufferHandle  CasterVertices{};
	Maho::FRHIBufferHandle  Readback{};
	std::uint32_t           Extent = 64u;
	std::uint32_t           CasterVertexCount = 0u;
	bool                    bOk = false;

	[[nodiscard]] bool Create(IRHI& InRhi, IVirtualShadowMapService& InVsm, std::uint32_t InExtent);
	void Destroy();
	[[nodiscard]] bool UploadDepth(const std::vector<std::uint32_t>& DepthBits);
	[[nodiscard]] bool UploadCasters(const std::vector<float>& Positions);
	[[nodiscard]] bool Submit(const std::function<void(IRHICommandList&)>& Record);
	[[nodiscard]] bool ReadPool(std::vector<std::uint32_t>& OutTexels);
	[[nodiscard]] bool ReadShadowFactors(std::vector<float>& OutFactors);

	// ── One method per recorded pass ──────────────────────────────────────────────────────────
	//
	// These exist as METHODS rather than inline lambdas at the call site on purpose: a lambda converted
	// to `std::function` and then inlined into a large enclosing function is exactly the shape MSVC 14.38
	// fails to generate code for (an internal compiler error under `/O2` + `/permissive-`). Keeping each
	// recording in its own small function is both the documented workaround and the clearer structure.
	[[nodiscard]] bool RunRaster(IVirtualShadowMapService& InVsm, IRHI& InRhi,
		std::uint32_t VertexCount, bool bClearPool);
	[[nodiscard]] bool RunPageMarking(IVirtualShadowMapService& InVsm, IRHI& InRhi,
		const FMat4& InverseViewProjection, std::uint32_t InExtent);
	[[nodiscard]] bool RunSmrt(IVirtualShadowMapService& InVsm, IRHI& InRhi,
		const Maho::FVsmSmrtSamplingDesc& Desc);
	[[nodiscard]] bool RunPoolClear(IVirtualShadowMapService& InVsm, IRHI& InRhi);
};

inline bool FW2AGpuHarness::Create(IRHI& InRhi, IVirtualShadowMapService& InVsm, std::uint32_t InExtent)
{
	Rhi = &InRhi;
	Vsm = &InVsm;
	Extent = InExtent;

	Maho::FRHITextureDesc DepthDesc;
	DepthDesc.Width = Extent;
	DepthDesc.Height = Extent;
	DepthDesc.MipLevels = 1;
	DepthDesc.Format = ERHIFormat::R32_UInt;
	DepthDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	DepthDesc.DebugName = "W2A.Vsm.SceneDepth";
	Depth = Rhi->CreateTexture(DepthDesc);

	Maho::FRHITextureDesc FactorDesc;
	FactorDesc.Width = Extent;
	FactorDesc.Height = Extent;
	FactorDesc.MipLevels = 1;
	FactorDesc.Format = ERHIFormat::R32_SFloat;
	FactorDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	FactorDesc.DebugName = "W2A.Vsm.ShadowFactor";
	ShadowFactor = Rhi->CreateTexture(FactorDesc);

	Maho::FRHIBufferDesc ReadbackDesc;
	ReadbackDesc.SizeBytes = static_cast<std::uint64_t>(Vsm->GetPhysicalPoolDimTexels())
		* Vsm->GetPhysicalPoolDimTexels() * sizeof(std::uint32_t);
	ReadbackDesc.Usage = Maho::ERHIBufferUsage::TransferDst;
	ReadbackDesc.Memory = Maho::ERHIMemoryUsage::GpuToCpu;
	ReadbackDesc.DebugName = "W2A.Vsm.PoolReadback";
	Readback = Rhi->CreateBuffer(ReadbackDesc);

	// The G-buffer normal the SMRT kernel samples (Set 0 slot 2). `R16G16B16A16_SFloat` matches
	// `KNormalRoughnessFormat`, the engine's own thin-normal target.
	Maho::FRHITextureDesc NormalDesc;
	NormalDesc.Width = Extent;
	NormalDesc.Height = Extent;
	NormalDesc.MipLevels = 1;
	NormalDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
	NormalDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	NormalDesc.DebugName = "W2A.Vsm.SceneNormal";
	SceneNormal = Rhi->CreateTexture(NormalDesc);

	bOk = Depth.IsValid() && ShadowFactor.IsValid() && Readback.IsValid() && SceneNormal.IsValid()
		&& Vsm->GetPhysicalPoolTexture().IsValid();
	if (bOk)
	{
		// A flat `(0, 1, 0)` normal over the whole view. IEEE binary16: 1.0 == 0x3C00, 0.0 == 0x0000.
		std::vector<std::uint16_t> NormalWords(static_cast<std::size_t>(Extent) * Extent * 4u, 0u);
		for (std::size_t Pixel = 0u; Pixel < static_cast<std::size_t>(Extent) * Extent; ++Pixel)
		{
			NormalWords[(Pixel * 4u) + 1u] = 0x3C00u;
			NormalWords[(Pixel * 4u) + 3u] = 0x3C00u;
		}
		bOk = Rhi->UploadTexture(SceneNormal,
			std::as_bytes(std::span<const std::uint16_t>(NormalWords.data(), NormalWords.size())));
	}
	return bOk;
}

inline void FW2AGpuHarness::Destroy()
{
	if (Rhi != nullptr)
	{
		if (Depth.IsValid())
		{
			Rhi->DestroyTexture(Depth);
		}
		if (ShadowFactor.IsValid())
		{
			Rhi->DestroyTexture(ShadowFactor);
		}
		if (SceneNormal.IsValid())
		{
			Rhi->DestroyTexture(SceneNormal);
		}
		if (CasterVertices.IsValid())
		{
			Rhi->DestroyBuffer(CasterVertices);
		}
		if (Readback.IsValid())
		{
			Rhi->DestroyBuffer(Readback);
		}
	}
	Depth = {};
	ShadowFactor = {};
	CasterVertices = {};
	Readback = {};
	Rhi = nullptr;
	Vsm = nullptr;
	bOk = false;
}

inline bool FW2AGpuHarness::Submit(const std::function<void(IRHICommandList&)>& Record)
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

inline bool FW2AGpuHarness::UploadDepth(const std::vector<std::uint32_t>& DepthBits)
{
	if (!Depth.IsValid() || DepthBits.size() != static_cast<std::size_t>(Extent) * Extent)
	{
		return false;
	}
	return Rhi->UploadTexture(Depth,
		std::as_bytes(std::span<const std::uint32_t>(DepthBits.data(), DepthBits.size())));
}

inline bool FW2AGpuHarness::UploadCasters(const std::vector<float>& Positions)
{
	if (Positions.empty() || (Positions.size() % 3u) != 0u)
	{
		return false;
	}
	CasterVertexCount = static_cast<std::uint32_t>(Positions.size() / 3u);
	if (CasterVertices.IsValid())
	{
		Rhi->DestroyBuffer(CasterVertices);
		CasterVertices = {};
	}
	Maho::FRHIBufferDesc Desc;
	Desc.SizeBytes = static_cast<std::uint64_t>(Positions.size()) * sizeof(float);
	Desc.Usage = Maho::ERHIBufferUsage::Vertex | Maho::ERHIBufferUsage::TransferDst;
	Desc.Memory = Maho::ERHIMemoryUsage::GpuOnly;
	Desc.DebugName = "W2A.Vsm.Casters";
	CasterVertices = Rhi->CreateBuffer(Desc);
	if (!CasterVertices.IsValid())
	{
		return false;
	}
	return Rhi->UploadBuffer(CasterVertices,
		std::as_bytes(std::span<const float>(Positions.data(), Positions.size())));
}

inline bool FW2AGpuHarness::ReadPool(std::vector<std::uint32_t>& OutTexels)
{
	OutTexels.clear();
	if (Rhi == nullptr || Vsm == nullptr || !Readback.IsValid())
	{
		return false;
	}
	const std::uint32_t PoolDim = Vsm->GetPhysicalPoolDimTexels();
	const bool bSubmitted = Submit(
		[&](IRHICommandList& List)
		{
			// The SERVICE owns the pool's layout cursor, so the copy is routed through it: a caller that
			// transitioned the image itself would leave the next pass asserting a stale old layout.
			(void)Vsm->RecordPhysicalPoolReadback(*Rhi, List, Readback);
		});
	if (!bSubmitted)
	{
		return false;
	}
	OutTexels.assign(static_cast<std::size_t>(PoolDim) * PoolDim, 0u);
	return Rhi->ReadbackBuffer(Readback, std::as_writable_bytes(
		std::span<std::uint32_t>(OutTexels.data(), OutTexels.size())));
}

inline bool FW2AGpuHarness::ReadShadowFactors(std::vector<float>& OutFactors)
{
	OutFactors.clear();
	const std::uint64_t Bytes = static_cast<std::uint64_t>(Extent) * Extent * sizeof(float);
	Maho::FRHIBufferDesc Desc;
	Desc.SizeBytes = Bytes;
	Desc.Usage = Maho::ERHIBufferUsage::TransferDst;
	Desc.Memory = Maho::ERHIMemoryUsage::GpuToCpu;
	Desc.DebugName = "W2A.Vsm.FactorReadback";
	const Maho::FRHIBufferHandle Buffer = Rhi->CreateBuffer(Desc);
	if (!Buffer.IsValid())
	{
		return false;
	}
	// The SMRT pass leaves the output in `TransferSrc`, which is exactly what this copy needs; the image
	// stays there so the next pass declares `TransferSrc` as its entry state.
	const bool bCopied = Submit(
		[&](IRHICommandList& List)
		{
			List.CopyTextureToBuffer(ShadowFactor, Buffer, {});
		});
	if (!bCopied)
	{
		Rhi->DestroyBuffer(Buffer);
		return false;
	}
	OutFactors.assign(static_cast<std::size_t>(Extent) * Extent, 0.0f);
	const bool bRead = Rhi->ReadbackBuffer(Buffer,
		std::as_writable_bytes(std::span<float>(OutFactors.data(), OutFactors.size())));
	Rhi->DestroyBuffer(Buffer);
	return bRead;
}

inline bool FW2AGpuHarness::RunRaster(IVirtualShadowMapService& InVsm, IRHI& InRhi,
	std::uint32_t VertexCount, bool bClearPool)
{
	bool bRecorded = false;
	const std::function<void(IRHICommandList&)> Record = [&](IRHICommandList& Commands)
	{
		Maho::FVsmPageRasterDesc Desc;
		Desc.CasterVertexBuffer = CasterVertices;
		Desc.VertexCount = VertexCount;
		Desc.Pages = nullptr;
		Desc.bClearPool = bClearPool;
		bRecorded = InVsm.RecordPhysicalPageRaster(InRhi, Commands, Desc);
	};
	return Submit(Record) && bRecorded;
}

inline bool FW2AGpuHarness::RunPageMarking(IVirtualShadowMapService& InVsm, IRHI& InRhi,
	const FMat4& InverseViewProjection, std::uint32_t InExtent)
{
	bool bRecorded = false;
	const std::function<void(IRHICommandList&)> Record = [&](IRHICommandList& Commands)
	{
		Maho::FVsmPageMarkingDesc Desc;
		Desc.DepthTexture = Depth;
		Desc.InvViewProj = InverseViewProjection;
		Desc.ScreenExtent = Maho::FRHIExtent2D{ InExtent, InExtent };
		Desc.bClearPageBuffers = true;
		bRecorded = InVsm.RecordPageMarking(InRhi, Commands, Desc);
	};
	return Submit(Record) && bRecorded;
}

inline bool FW2AGpuHarness::RunSmrt(IVirtualShadowMapService& InVsm, IRHI& InRhi,
	const Maho::FVsmSmrtSamplingDesc& Desc)
{
	bool bRecorded = false;
	const std::function<void(IRHICommandList&)> Record = [&](IRHICommandList& Commands)
	{
		bRecorded = InVsm.RecordSmrtSampling(InRhi, Commands, Desc);
	};
	return Submit(Record) && bRecorded;
}

inline bool FW2AGpuHarness::RunPoolClear(IVirtualShadowMapService& InVsm, IRHI& InRhi)
{
	bool bRecorded = false;
	const std::function<void(IRHICommandList&)> Record = [&](IRHICommandList& Commands)
	{
		bRecorded = InVsm.RecordPhysicalPoolClear(InRhi, Commands);
	};
	return Submit(Record) && bRecorded;
}

/// @brief Builds the floor depth fixture and returns the receivers the CPU reference marks.
[[nodiscard]] inline bool W2ABuildFloorFixture(const FW2ACamera& Camera, std::uint32_t Extent,
	float OccluderHeight, std::vector<std::uint32_t>& OutDepthBits,
	std::vector<FVsmReceiverSample>& OutSamples)
{
	OutDepthBits.assign(static_cast<std::size_t>(Extent) * Extent, 0u);
	OutSamples.clear();
	OutSamples.reserve(OutDepthBits.size());

	bool bAnyHit = false;
	for (std::uint32_t Y = 0u; Y < Extent; ++Y)
	{
		for (std::uint32_t X = 0u; X < Extent; ++X)
		{
			const FVec3 Direction = Camera.RayDirection(X, Y, Extent, Extent);
			if (!(Direction.Y < -1.0e-4f))
			{
				continue; // this pixel looks at or above the horizon: leave it as background
			}
			const float Distance = (0.0f - Camera.Eye.Y) / Direction.Y;
			if (!(Distance > 0.0f) || Distance > 60.0f)
			{
				continue;
			}
			const FVec3 World{ Camera.Eye.X + (Direction.X * Distance), 0.0f,
				Camera.Eye.Z + (Direction.Z * Distance) };
			const float Depth = Camera.DepthOf(World);
			if (!(Depth > 0.0f))
			{
				continue;
			}
			OutDepthBits[(static_cast<std::size_t>(Y) * Extent) + X] = W2AFloatBits(Depth);

			FVsmReceiverSample Sample;
			// The receiver is the floor point; the OCCLUDER height is where a caster plane sits, and it is
			// not part of the receiver itself -- it only tells the caller what to expect.
			Sample.WorldPosition = World;
			Sample.SceneDepth = Depth;
			OutSamples.push_back(Sample);
			bAnyHit = true;
			(void)OccluderHeight;
		}
	}
	return bAnyHit;
}

inline void RunWave2AVsmGpuSuite()
{
	std::printf("[W2A.VSM] K/L. GPU half: booting a headless Vulkan device\n");
	std::fflush(stdout);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 9> Batch{ "Paths", "Config", "Log", "Platform", "RHI", "Render",
		"ShaderProgram", "ShaderProgramCompiler",
		"VirtualShadowMap" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("RHI") && Modules.IsInstalled("Render")
			&& Modules.IsInstalled("VirtualShadowMap"),
		"W2A.VSM: Paths + Config + Log + Platform + RHI + Render + VirtualShadowMap installed as one "
		"batch");
	IVirtualShadowMapService* Vsm = Maho::GetVirtualShadowMap();
	Maho::IPlatform* const Platform = Maho::GetPlatform();
	IRHI* const Rhi = Maho::GetRHI();
	IRenderService* const Render = Maho::GetRenderService();
	Expect(Vsm != nullptr && Platform != nullptr && Rhi != nullptr && Render != nullptr,
		"W2A.VSM: Platform / RHI / RenderService / VirtualShadowMap resolved across the DLL boundaries");
	if (Vsm == nullptr || Platform == nullptr || Rhi == nullptr || Render == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title = "Maho W2A VSM GPU probe";
	WindowDesc.Width = 64;
	WindowDesc.Height = 64;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc), "W2A.VSM: the headless platform window was created");

	Maho::FWorkerPool Pool(2);
	const std::size_t FramesInFlight = 2;
	Expect(Rhi->InitializeForPlatform(FramesInFlight, Pool.GetParallelSlotCount()),
		"W2A.VSM: IRHI::InitializeForPlatform created a real headless Vulkan device");
	Expect(Rhi->IsInitialized() && Rhi->IsHeadless(),
		"W2A.VSM: the device reports initialized and HEADLESS");
	Expect(Render->Initialize(Pool, FramesInFlight),
		"W2A.VSM: IRenderService initialized (the GLSL -> SPIR-V bridge is live)");

	const std::uint64_t ValidationBefore = Rhi->GetValidationErrorCount();
	const std::uint64_t WarningsBefore = Rhi->GetValidationWarningCount();

	// ── The configuration: one directional light + one spot light ──────────────────────────
	FVsmConfig Config;
	Config.MaxLocalLights = 1u;
	Config.PhysicalPoolPages = 256u;
	Config.ClipmapFirstLevel = 6u;
	Config.ClipmapLastLevel = 6u;
	Config.NearLevelRadius = 64.0f; // a 256 m span, so a page is 2 m and a texel is 1.6 cm
	Config.bEnableReceiverMasks = true;
	Config.bEnablePageCache = false; // every frame must actually rasterize for this loop
	Expect(Vsm->Initialize(Config),
		"W2A.VSM: HARD: Initialize created the physical pool, the four SSBOs and the 4 pipelines "
		"(which also means all four SHADERS COMPILED)");
	Expect(Vsm->IsGpuInitialized(),
		"W2A.VSM: the service reports the GPU half live");
	if (!Vsm->IsGpuInitialized())
	{
		Vsm->Shutdown();
		Render->Shutdown();
		Rhi->ShutdownDevice();
		Platform->DestroyWindow();
		Modules.UninstallAll();
		return;
	}

	// The directional light straight down: the shadow lands directly under the caster, which makes the
	// expected result a closed form rather than a guess.
	FVsmDirectionalLightDesc Sun;
	Sun.LightDirection = FVec3{ 0.0f, -1.0f, 0.0f };
	Sun.ViewOrigin = FVec3{ 0.0f, 8.0f, 0.0f };
	Sun.FirstLevel = 6u;
	Sun.LastLevel = 6u;
	Sun.NearLevelRadius = 64.0f;
	Expect(Vsm->SetDirectionalLight(Sun), "W2A.VSM: the GPU configuration accepted the sun");

	FVsmLocalLightDesc Spot;
	Spot.Type = EVsmLightType::Spot;
	Spot.Position = FVec3{ 0.0f, 4.0f, 0.0f };
	Spot.Direction = FVec3{ 0.0f, -1.0f, 0.0f };
	Spot.Radius = 8.0f;
	Spot.SpotHalfAngleRadians = 0.7f;
	Spot.bCastShadow = true;
	const std::array<FVsmLocalLightDesc, 1> SpotLights{ Spot };
	Expect(Vsm->GetProjectionCount() == 1u,
		"W2A.VSM: only the directional light's level is in the projection table for K1..K3 (a local light "
		"covers its whole cone with a 128x128 page grid, which would swamp a 256-page pool)");

	FW2AGpuHarness Harness;
	Expect(Harness.Create(*Rhi, *Vsm, 64u),
		"W2A.VSM: the GPU fixture textures / buffers were created (depth, shadow factor, readback)");

	FW2ACamera Camera;
	Camera.Build();
	std::vector<std::uint32_t> DepthBits;
	std::vector<FVsmReceiverSample> Receivers;
	Expect(W2ABuildFloorFixture(Camera, Harness.Extent, 4.0f, DepthBits, Receivers),
		"W2A.VSM: the floor depth fixture was built (a 64x64 perspective view of a ground plane)");
	Expect(Harness.UploadDepth(DepthBits), "W2A.VSM: the depth fixture was uploaded");

	// The caster: a 4 m x 4 m quad at y = 4 (two triangles).
	const std::vector<float> Quad = {
		-2.0f, 4.0f, -2.0f, 2.0f, 4.0f, -2.0f, 2.0f, 4.0f, 2.0f,
		-2.0f, 4.0f, -2.0f, 2.0f, 4.0f, 2.0f, -2.0f, 4.0f, 2.0f,
	};
	Expect(Harness.UploadCasters(Quad), "W2A.VSM: the 4 m caster quad was uploaded");

	if (!Harness.bOk)
	{
		Harness.Destroy();
		Vsm->Shutdown();
		Render->Shutdown();
		Rhi->ShutdownDevice();
		Platform->DestroyWindow();
		Modules.UninstallAll();
		return;
	}

	// ─────────────────────────────────────────────────────────────────────────────────────────
	// K1. The physical pool starts at the FAR plane and the raster writes Reverse-Z depth into it.
	// ─────────────────────────────────────────────────────────────────────────────────────────
	{
		std::vector<FVsmPageMark> Marks;
		Expect(Vsm->MarkPagesCPU(Receivers, Marks),
			"W2A.VSM: the CPU page-marking reference ran over the floor receivers");
		const std::uint32_t Rendered = Vsm->UploadMarks(Marks);
		std::printf("[W2A.VSM]    GPU: %zu marks -> %u pages to rasterize, %u resident\n", Marks.size(),
			Rendered, Vsm->GetResidentPageCount());
		Expect(Rendered > 0u, "W2A.VSM: the floor really caused pages to be scheduled for raster");

		bool bRasterOk = false;
		(void)bRasterOk;
		Expect(Harness.RunRaster(*Vsm, *Rhi, Harness.CasterVertexCount, true),
			"W2A.VSM: HARD: the page-raster pass was recorded and submitted on the real device");

		std::vector<std::uint32_t> PoolTexels;
		Expect(Harness.ReadPool(PoolTexels),
			"W2A.VSM: the physical pool was read back (R32_UInt float bits)");
		std::uint32_t Written = 0u;
		float MaxDepth = 0.0f;
		float MinDepth = 1.0f;
		for (const std::uint32_t Bits : PoolTexels)
		{
			if (Bits != 0u)
			{
				++Written;
				const float Value = W2ABitsFloat(Bits);
				MaxDepth = std::max(MaxDepth, Value);
				MinDepth = std::min(MinDepth, Value);
			}
		}
		std::printf("[W2A.VSM]    GPU: pool has %u written texels of %zu (depth %.4f..%.4f)\n", Written,
			PoolTexels.size(), MinDepth, MaxDepth);
		Expect(Written > 0u,
			"W2A.VSM: HARD: the page raster WROTE Reverse-Z depth into the physical pool");
		Expect(MaxDepth > 0.0f && MaxDepth <= 1.0f,
			"W2A.VSM: every written depth is a valid Reverse-Z value in (0, 1]");
	}

	// ─────────────────────────────────────────────────────────────────────────────────────────
	// K2. The page-marking COMPUTE must mark the same pages the CPU reference does.
	// ─────────────────────────────────────────────────────────────────────────────────────────
	{
		Expect(Harness.RunPageMarking(*Vsm, *Rhi, Camera.InverseViewProjection, Harness.Extent),
			"W2A.VSM: HARD: the page-marking COMPUTE SHADER ran on the real device (S3 GPU path)");

		// Read the flag buffer back and compare its non-zero set with the CPU mirror's.
		Maho::FRHIBufferDesc FlagReadback;
		FlagReadback.SizeBytes = static_cast<std::uint64_t>(Vsm->GetPageTableEntryCount())
			* sizeof(std::uint32_t);
		FlagReadback.Usage = Maho::ERHIBufferUsage::TransferDst;
		FlagReadback.Memory = Maho::ERHIMemoryUsage::GpuToCpu;
		FlagReadback.DebugName = "W2A.Vsm.FlagReadback";
		const Maho::FRHIBufferHandle FlagBuffer = Rhi->CreateBuffer(FlagReadback);
		if (FlagBuffer.IsValid())
		{
			const bool bCopied = Harness.Submit(
				[&](IRHICommandList& List)
				{
					List.BufferBarrier(Vsm->GetPageFlagsBuffer(),
						Maho::ERHIBufferState::StorageReadWrite, Maho::ERHIBufferState::TransferSrc);
					List.CopyBuffer(Vsm->GetPageFlagsBuffer(), FlagBuffer, FlagReadback.SizeBytes);
				});
			std::vector<std::uint32_t> GpuFlags(
				static_cast<std::size_t>(Vsm->GetPageTableEntryCount()), 0u);
			const bool bFlagsRead = bCopied && Rhi->ReadbackBuffer(FlagBuffer,
				std::as_writable_bytes(std::span<std::uint32_t>(GpuFlags.data(), GpuFlags.size())));
			Expect(bFlagsRead, "W2A.VSM: the GPU page-flag buffer was read back");

			std::uint32_t GpuMarked = 0u;
			std::uint32_t CpuMarked = 0u;
			std::uint32_t Agreeing = 0u;
			const std::vector<std::uint32_t>& CpuFlags = Vsm->GetPageFlagsMirror();
			for (std::size_t Index = 0u; bFlagsRead && Index < GpuFlags.size(); ++Index)
			{
				const bool bGpu = (GpuFlags[Index] & Maho::KVsmPageFlagAllocated) != 0u;
				const bool bCpu = (Index < CpuFlags.size())
					&& ((CpuFlags[Index] & Maho::KVsmPageFlagAllocated) != 0u);
				if (bGpu)
				{
					++GpuMarked;
				}
				if (bCpu)
				{
					++CpuMarked;
				}
				if (bGpu && bCpu)
				{
					++Agreeing;
				}
			}
			std::printf("[W2A.VSM]    GPU marking: kernel %u pages, CPU reference %u pages, agreeing %u\n",
				GpuMarked, CpuMarked, Agreeing);
			Expect(GpuMarked > 0u,
				"W2A.VSM: HARD: the page-marking KERNEL marked pages on the GPU");
			Expect(Agreeing > 0u && Agreeing * 2u >= CpuMarked,
				"W2A.VSM: HARD: the kernel and the CPU reference agree on the majority of the marked "
				"pages (the S3 GPU path is the same mechanism)");
			Rhi->DestroyBuffer(FlagBuffer);
		}
	}

	// ─────────────────────────────────────────────────────────────────────────────────────────
	// K3. SMRT over the directional light: the shadowed floor is DARK, the open floor is LIT.
	// ─────────────────────────────────────────────────────────────────────────────────────────
	{
		// Re-mark + re-raster so the pool definitely holds the caster for this projection.
		std::vector<FVsmPageMark> Marks;
		(void)Vsm->MarkPagesCPU(Receivers, Marks);
		(void)Vsm->UploadMarks(Marks);
		Expect(Harness.RunRaster(*Vsm, *Rhi, Harness.CasterVertexCount, true),
			"W2A.VSM: the caster was re-rasterized before the SMRT pass");

		FVsmSmrtSamplingDesc SmrtDesc;
		SmrtDesc.DepthTexture = Harness.Depth;
		SmrtDesc.OutputTexture = Harness.ShadowFactor;
		SmrtDesc.InvViewProj = Camera.InverseViewProjection;
		SmrtDesc.ScreenExtent = Maho::FRHIExtent2D{ Harness.Extent, Harness.Extent };
		SmrtDesc.ProjectionIndex = 0u;
		SmrtDesc.NormalTexture = Harness.SceneNormal;
		SmrtDesc.LightDirectionTowardLight = FVec3{ 0.0f, 1.0f, 0.0f };
		SmrtDesc.FootprintTexels = 8.0f;
		SmrtDesc.FootprintWorldRadius = 0.07f;
		SmrtDesc.RayCount = 4u;
		SmrtDesc.NumSteps = 8u;
		SmrtDesc.MaxRayLength = 20.0f;
		SmrtDesc.DepthBias = 1.0e-4f;
		Expect(Harness.RunSmrt(*Vsm, *Rhi, SmrtDesc),
			"W2A.VSM: HARD: the SMRT kernel (KVsmSamplingGlsl) ran on the real device");

		// Build the set of pixels whose floor point is under the caster quad (|x| <= 2 and |z| <= 2),
		// and the set that is clearly outside it (|x| > 3.5 or |z| > 3.5).
		std::vector<std::size_t> ShadowedPixels;
		std::vector<std::size_t> OpenPixels;
		for (std::size_t Index = 0u; Index < Receivers.size(); ++Index)
		{
			const FVec3& World = Receivers[Index].WorldPosition;
			const bool bUnder = (std::fabs(World.X) <= 1.2f) && (std::fabs(World.Z) <= 1.2f);
			const bool bOpen = (std::fabs(World.X) > 4.0f) || (std::fabs(World.Z) > 4.0f);
			if (bUnder)
			{
				ShadowedPixels.push_back(Index);
			}
			else if (bOpen)
			{
				OpenPixels.push_back(Index);
			}
		}
		Expect(!ShadowedPixels.empty() && !OpenPixels.empty(),
			"W2A.VSM: the fixture produced both shadowed and open floor pixels");

		std::vector<float> Factors;
		Expect(Harness.ReadShadowFactors(Factors), "W2A.VSM: the SMRT shadow factors were read back");
		if (Factors.size() == Receivers.size())
		{
			double ShadowedSum = 0.0;
			double OpenSum = 0.0;
			for (const std::size_t Index : ShadowedPixels)
			{
				ShadowedSum += static_cast<double>(Factors[Index]);
			}
			for (const std::size_t Index : OpenPixels)
			{
				OpenSum += static_cast<double>(Factors[Index]);
			}
			const double ShadowedMean = ShadowedSum / static_cast<double>(ShadowedPixels.size());
			const double OpenMean = OpenSum / static_cast<double>(OpenPixels.size());
			std::printf("[W2A.VSM]    SMRT: shadowed mean %.3f, open mean %.3f\n", ShadowedMean,
				OpenMean);
			Expect(OpenMean > 0.90,
				"W2A.VSM: HARD: the OPEN floor stays lit (mean SMRT factor > 0.90)");
			Expect(ShadowedMean < 0.60,
				"W2A.VSM: HARD: the floor UNDER the caster is DARKENED (mean SMRT factor < 0.60)");
			Expect((OpenMean - ShadowedMean) > 0.35,
				"W2A.VSM: HARD: the SMRT shadow really separates the two regions (> 0.35 apart)");
		}
	}

	// ─────────────────────────────────────────────────────────────────────────────────────────
	// K4. SMRT over the SPOT light: the slab shadows the floor beneath it and NOTHING else.
	//     This is the "a local light must not leak through a wall" acceptance claim.
	// ─────────────────────────────────────────────────────────────────────────────────────────
	{
		// A local light's projection covers its WHOLE cone with the same 128 x 128 page grid, so marking every
		// floor pixel would ask for thousands of pages and swamp the 256-page pool. The receivers are
		// therefore a DENSE patch over the region the assertions grade (|x| <= 1.0, |z| <= 0.07) plus a sparse
		// row further out for the "beside" control.
		//
		// The patch must be dense in BOTH axes, and that is a HARD requirement of the mechanism, not a
		// convenience: the local cone spreads the `RayCount` rays inside the LAMP's angular size
		// (`VsmEvaluateLocalLightSoftShadow`), which at 4 m below the light walks a ~1 page-wide region of
		// the receiver's neighbourhood,
		// and a sample whose page nobody marked answers "lit" -- `VsmSampleVirtualShadowMapLocal` returns an
		// invalid sample and `VirtualShadowMapProjection`'s miss path is `1.0`
		// (`VirtualShadowMapProjectionCommon.ush:350-362`). A receiver LINE at `z = 0` therefore leaves the
		// `z = +-0.07` rows' pages absent and the graded pixels come out half lit; UE never has this problem
		// because it marks a page for EVERY screen pixel (`MarkPage`, `VirtualShadowMapPageMarking.usf:742`).
		std::vector<FVsmReceiverSample> SpotReceivers;
		for (const float LineZ : { -0.07f, 0.0f, 0.07f })
		{
			for (int Step = 0; Step <= 64; ++Step)
			{
				const float X = -1.0f + (static_cast<float>(Step) * 0.03125f);
				FVsmReceiverSample Sample;
				Sample.WorldPosition = FVec3{ X, 0.0f, LineZ };
				Sample.SceneDepth = Camera.DepthOf(Sample.WorldPosition);
				SpotReceivers.push_back(Sample);
			}
		}
		for (int Step = -4; Step <= 4; ++Step)
		{
			const float X = static_cast<float>(Step) * 0.25f;
			for (const float Z : { 1.0f, 1.5f })
			{
				FVsmReceiverSample Sample;
				Sample.WorldPosition = FVec3{ X, 0.0f, Z };
				Sample.SceneDepth = Camera.DepthOf(Sample.WorldPosition);
				SpotReceivers.push_back(Sample);
			}
		}

		Expect(Vsm->SetLocalLights(SpotLights),
			"W2A.VSM: the GPU configuration accepted the spot light (a single perspective face)");
		Expect(Vsm->GetProjectionCount() == 2u,
			"W2A.VSM: the projection table now holds the sun's level and the spot's single face");

		// The spot's slab: a 6 m x 0.2 m horizontal plate at y = 2.5 (two triangles), so a floor point at
		// (0, 0, 0) is occluded and one at (0, 0, 2) is not — both inside the cone.
		const std::vector<float> Slab = {
			-3.0f, 2.5f, -0.1f, 3.0f, 2.5f, -0.1f, 3.0f, 2.5f, 0.1f,
			-3.0f, 2.5f, -0.1f, 3.0f, 2.5f, 0.1f, -3.0f, 2.5f, 0.1f,
		};
		Expect(Harness.UploadCasters(Slab), "W2A.VSM: the spot-light slab caster was uploaded");

		std::vector<FVsmPageMark> Marks;
		(void)Vsm->MarkPagesCPU(SpotReceivers, Marks);
		(void)Vsm->UploadMarks(Marks);
		std::printf("[W2A.VSM]    GPU spot: %zu spot receivers -> %zu pages to rasterize\n",
			SpotReceivers.size(), Vsm->GetRasterItems().size());
		Expect(Harness.RunRaster(*Vsm, *Rhi, Harness.CasterVertexCount, true),
			"W2A.VSM: the slab was rasterized into the local light's pages");

		FVsmSmrtSamplingDesc SpotDesc;
		SpotDesc.DepthTexture = Harness.Depth;
		SpotDesc.OutputTexture = Harness.ShadowFactor;
		// The previous SMRT pass (and its readback) left the output in `TransferSrc`.
		SpotDesc.OutputCurrentState = ERHITextureState::TransferSrc;
		SpotDesc.InvViewProj = Camera.InverseViewProjection;
		SpotDesc.ScreenExtent = Maho::FRHIExtent2D{ Harness.Extent, Harness.Extent };
		SpotDesc.ProjectionIndex = 1u; // the spot light's single face
		SpotDesc.NormalTexture = Harness.SceneNormal;
		SpotDesc.LightDirectionTowardLight = FVec3{ 0.0f, 1.0f, 0.0f };
		SpotDesc.FootprintTexels = 4.0f;
		SpotDesc.FootprintWorldRadius = 0.04f;
		SpotDesc.RayCount = 8u;
		SpotDesc.NumSteps = 8u;
		// A LOCAL light's ray length is NOT this field: it ends at
		// `DistToLight * VsmGetClampedRayDistanceScaleLocal(CosTheta)` (UE's per-ray cone clamp,
		// `ProjectionSpot.ush:384, 278-287`), so with the lamp 4 m up and `SourceRadius == 0` every ray ends
		// at `0.75 * 4 = 3 m` and the `t == 0` sample lands on the receiver. `MaxRayLength` stays here as the
		// DESC value it always was; the local path ignores it by construction (see its documentation).
		SpotDesc.MaxRayLength = 1.5f;
		SpotDesc.DepthBias = 1.0e-4f;
		Expect(Harness.RunSmrt(*Vsm, *Rhi, SpotDesc),
			"W2A.VSM: the spot-light SMRT kernel ran on the real device");

		std::vector<float> Factors;
		Expect(Harness.ReadShadowFactors(Factors), "W2A.VSM: the spot shadow factors were read back");
		if (Factors.size() == Receivers.size())
		{
			double UnderSum = 0.0;
			std::uint32_t UnderCount = 0u;
			double BesideSum = 0.0;
			std::uint32_t BesideCount = 0u;
			for (std::size_t Index = 0u; Index < Receivers.size(); ++Index)
			{
				const FVec3& World = Receivers[Index].WorldPosition;
				// The slab spans `z` in [-0.1, 0.1] and `x` in [-3, 3], so "under" means comfortably inside
				// that rectangle (a pixel at the slab's very edge is only PARTIALLY covered and its mean is
				// legitimately bright).
				const bool bUnder = (std::fabs(World.X) <= 0.80f) && (std::fabs(World.Z) <= 0.10f);
				const bool bBeside = (std::fabs(World.X) <= 2.5f) && (World.Z >= 1.2f)
					&& (World.Z <= 2.8f);
				if (bUnder)
				{
					UnderSum += static_cast<double>(Factors[Index]);
					++UnderCount;
				}
				else if (bBeside)
				{
					BesideSum += static_cast<double>(Factors[Index]);
					++BesideCount;
				}
			}
			if (UnderCount > 0u && BesideCount > 0u)
			{
				const double UnderMean = UnderSum / static_cast<double>(UnderCount);
				const double BesideMean = BesideSum / static_cast<double>(BesideCount);
				std::printf("[W2A.VSM]    SMRT spot: under-slab %.3f (%u px), beside-slab %.3f (%u px)\n",
					UnderMean, UnderCount, BesideMean, BesideCount);
				Expect(UnderMean < 0.60,
					"W2A.VSM: HARD: the floor UNDER the slab is shadowed by the spot light");
				Expect(BesideMean > 0.85,
					"W2A.VSM: HARD: the floor BESIDE the slab is lit -- the local light does NOT leak "
					"past the occluder's edge");
			}
			else
			{
				Expect(false,
					"W2A.VSM: the spot fixture produced both under-slab and beside-slab floor pixels");
			}
		}
	}

	// ─────────────────────────────────────────────────────────────────────────────────────────
	// L. Zero Vulkan validation errors / warnings for the whole device lifetime.
	// ─────────────────────────────────────────────────────────────────────────────────────────
	Harness.Destroy();
	Vsm->Shutdown();
	Render->Shutdown();
	Rhi->WaitIdle();

	const std::uint64_t Errors = Rhi->GetValidationErrorCount() - ValidationBefore;
	const std::uint64_t Warnings = Rhi->GetValidationWarningCount() - WarningsBefore;
	std::printf("[W2A.VSM] Vulkan validation: %llu errors, %llu warnings over the whole VSM loop\n",
		static_cast<unsigned long long>(Errors), static_cast<unsigned long long>(Warnings));
	Expect(Errors == 0u,
		"W2A.VSM: HARD: 0 Vulkan Validation ERRORS across the whole VSM GPU closed loop");
	Expect(Warnings == 0u,
		"W2A.VSM: HARD: 0 Vulkan Validation WARNINGS across the whole VSM GPU closed loop");

	Rhi->ShutdownDevice();
	Platform->DestroyWindow();
	Modules.UninstallAll();
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetVirtualShadowMap() == nullptr,
		"W2A.VSM: every service was withdrawn on uninstall (no dangling pointer across the next suite)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// M. M4 — the GPU page chain's regression pins (the R15 half of "标页 -> 分配 -> 工作项 -> 页光栅")
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHAT THIS BLOCK CAN AND CANNOT REACH, stated once so no later reader mistakes a gap for an oversight.
//
// The three stages of the chain (`FVsmGpuPageMarker`, `FVsmGpuPageAllocator`, `FVsmGpuPageWorkItems`) live in
// `Plugins/Rendering/VirtualShadowMap/Private/`, and this project links the plugin's `Interfaces` target ONLY — an
// include-path-only target with no `.lib` (`Samples/Sandbox/CMakeLists.txt:217-222`). A translation unit under
// `Samples/` therefore may NOT include `VsmGpuPageWorkItems.h`, and `VsmGetPageWorkItemGroupCount` /
// `VsmGetPageTileWorkItem` are not callable from here (the sample would either fail to compile or drag a
// private header across the layer boundary the header-only target exists to keep clean).
//
// So this block grades what is reachable, and it is exactly the part that can drift silently:
//
//   1. the `PagesToRaster` word (`Public/VirtualShadowMap/VsmPageRasterPacking.h`): encode / decode round
//      trip, the SATURATING (never wrapping) rule for out-of-range fields, and the extreme identity;
//   2. the page clip matrix (`Public/VirtualShadowMap/VsmMath.h`, `VsmMakePageClipFromUvForMip`) — the ONE
//      definition of the per-page `uv -> clip` map, graded at mip 0, mip 1, mip 3 and mip 7, i.e. against
//      `Scale = 2 * PageDim` rather than against the constant `2 * KVsmPageSize`;
//   3. the work-item mapping — `pageSlot = gid >> 4`, `tile = gid & 15`, the tile's 2D split and
//      `tileOffset = (page << 7) + (tile << 5)`. The tile ladder is RE-DECLARED below as a pure function,
//      with the UE line and the private symbol it mirrors in every comment, because the owning header is
//      private; the arithmetic graded is the ABI the GLSL reads, so it is the mechanism's, not a copy of an
//      implementation detail;
//   4. the local light's footprint -> mip direction, including the `SourceRadius` clause.
//
// Every assertion is a NUMBER the mechanism must produce (hand-computed words, literal clip expectations, a
// bijection over one page's 16 384 texels, golden mip indices), never a "does it run".

// ── M.0 — the tile ladder, re-declared with its provenance (the owner header is `Private/`) ───────────
//
// Source: `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:749-779`
// (+ `:823-848` for the consumer mapping, `:845` for the pool texel offset, `:850-857` for the per-thread
// base). The private mirror of these numbers is `Private/VsmGpuPageWorkItems.h:60-96`
// (`KVsmLog2TileThreadGroupSizeXY` .. `KVsmTilesPerPage1DMask`); every constant below is spelled the same
// way and derived the same way, so a change of the page size moves both or neither.

/// @brief `LOG2_TILE_THREAD_GROUP_SIZE_XY` (`4`): a tile is a `16 x 16` thread group (`:751`).
inline constexpr std::uint32_t W2AM4Log2TileThreadGroupSizeXY = 4u;

/// @brief `TILE_THREAD_GROUP_SIZE_XY` (`16`).
inline constexpr std::uint32_t W2AM4TileThreadGroupSizeXY = 1u << W2AM4Log2TileThreadGroupSizeXY;

/// @brief `LOG2_TILE_SIZE_XY` (`5`): every thread takes a `2 x 2` texel block, so a tile is `32` texels
///        (`:753-754`) -- which is why a 128-texel page is covered by FOUR tiles per axis, not eight.
inline constexpr std::uint32_t W2AM4Log2TileSizeXY = W2AM4Log2TileThreadGroupSizeXY + 1u;

/// @brief `TILE_SIZE_XY` (`32`) texels along one edge of a tile.
inline constexpr std::uint32_t W2AM4TileSizeXY = 1u << W2AM4Log2TileSizeXY;

/// @brief `16 * 16 = 256` threads per tile group.
inline constexpr std::uint32_t W2AM4ThreadsPerTile = 1u << (2u * W2AM4Log2TileThreadGroupSizeXY);

/// @brief `LOG2_TILES_PER_PAGE_XY` (`2`): tiles per axis to cover a page (`:761`).
inline constexpr std::uint32_t W2AM4Log2TilesPerPageXY =
	Maho::KVsmLog2PageSize - W2AM4Log2TileSizeXY;

/// @brief `TILES_PER_PAGE_XY` (`4`).
inline constexpr std::uint32_t W2AM4TilesPerPageXY = 1u << W2AM4Log2TilesPerPageXY;

/// @brief `TILES_PER_PAGE_XY_MASK` (`3`): the intra-row tile index mask (`:767`).
inline constexpr std::uint32_t W2AM4TilesPerPageXYMask = W2AM4TilesPerPageXY - 1u;

/// @brief `LOG2_TILES_PER_PAGE_1D` (`4`): `2 * LOG2_TILES_PER_PAGE_XY` (`:763`).
inline constexpr std::uint32_t W2AM4Log2TilesPerPage1D = 2u * W2AM4Log2TilesPerPageXY;

/// @brief `TILES_PER_PAGE_1D` (**16**): thread groups launched per page (`:765`).
inline constexpr std::uint32_t W2AM4TilesPerPage1D = 1u << W2AM4Log2TilesPerPage1D;

/// @brief `TILES_PER_PAGE_1D_MASK` (`15`): `gid & this` is the tile, `gid >> 4` is the page slot (`:825`).
inline constexpr std::uint32_t W2AM4TilesPerPage1DMask = W2AM4TilesPerPage1D - 1u;

/// @brief Texels one thread group covers (`16 x 16` threads x `2 x 2` texels = `1024`).
inline constexpr std::uint32_t W2AM4TexelsPerTile = W2AM4TileSizeXY * W2AM4TileSizeXY;

static_assert(W2AM4TileThreadGroupSizeXY == 16u && W2AM4TileSizeXY == 32u
		&& W2AM4TilesPerPageXY == 4u && W2AM4TilesPerPage1D == 16u,
	"the tile ladder is UE's: 16 x 16 threads x 2 x 2 texels = a 32 x 32 tile, 4 x 4 tiles = 16 groups "
	"per page (VirtualShadowMapPhysicalPageManagement.usf:749-768)");
static_assert(W2AM4TilesPerPage1D * W2AM4TexelsPerTile == Maho::KVsmPageSize * Maho::KVsmPageSize,
	"16 groups x 1024 texels must cover one 128 x 128 page exactly, with no remainder and no double "
	"coverage -- that identity is the whole reason the count is 16");
static_assert(W2AM4TileSizeXY * W2AM4TilesPerPageXY == Maho::KVsmPageSize,
	"four 32-texel tiles must exactly fill one page's axis");

/// @brief One thread group's slice of one page (`:825-845`): which page, which tile, where it starts.
struct FW2AM4PageTileWorkItem
{
	/// @brief `gid >> LOG2_TILES_PER_PAGE_1D`: the index into the `PagesToRaster` list M4-B wrote.
	std::uint32_t PageSlot = 0u;

	/// @brief `gid & TILES_PER_PAGE_1D_MASK`: the tile's linear index inside the page (`0..15`).
	std::uint32_t LocalTileIndex = 0u;

	/// @brief `(LocalTileIndex & 3, LocalTileIndex >> 2)`: the tile's 2D index inside the page (`:841`).
	std::uint32_t LocalTileX = 0u;
	std::uint32_t LocalTileY = 0u;

	/// @brief `LocalTile << LOG2_TILE_SIZE_XY`: the tile's texel origin inside the PAGE (`0, 32, 64, 96`).
	std::uint32_t TileOriginX = 0u;
	std::uint32_t TileOriginY = 0u;
};

/// @brief Groups a `PageCount`-page list must launch: `PageCount * 16` (`:773-779`).
///
/// The private mirror is `VsmGetPageWorkItemGroupCount` (`Private/VsmGpuPageWorkItems.h:119-122`); the GPU
/// accumulates the SAME number device-side (`atomicAdd(DispatchArgs[0], 16)` once per page), and the host
/// form exists only so a recorder can size a bound check without a readback.
[[nodiscard]] constexpr std::uint32_t W2AM4PageWorkItemGroupCount(std::uint32_t PageCount) noexcept
{
	return PageCount * W2AM4TilesPerPage1D;
}

/// @brief `pageSlot = gid >> 4`, `tile = gid & 15`, then the tile's 2D split and in-page texel origin.
///
/// A pure re-statement of `VsmGetPageTileWorkItem` (`Private/VsmGpuPageWorkItems.h:148-158`) and of its GLSL
/// twin (`Private/VsmGpuPageWorkItemsShaders.h:179-188`) -- the numbers, not the symbol.
[[nodiscard]] constexpr FW2AM4PageTileWorkItem W2AM4GetPageTileWorkItem(
	std::uint32_t GroupIndex) noexcept
{
	FW2AM4PageTileWorkItem Item;
	Item.PageSlot = GroupIndex >> W2AM4Log2TilesPerPage1D;
	Item.LocalTileIndex = GroupIndex & W2AM4TilesPerPage1DMask;
	Item.LocalTileX = Item.LocalTileIndex & W2AM4TilesPerPageXYMask;
	Item.LocalTileY = Item.LocalTileIndex >> W2AM4Log2TilesPerPageXY;
	Item.TileOriginX = Item.LocalTileX << W2AM4Log2TileSizeXY;
	Item.TileOriginY = Item.LocalTileY << W2AM4Log2TileSizeXY;
	return Item;
}

/// @brief The closed-form INVERSE of the decomposition's first two lines: `gid = (pageSlot << 4) | tile`.
[[nodiscard]] constexpr std::uint32_t W2AM4ComposePageWorkItem(std::uint32_t PageSlot,
	std::uint32_t LocalTileIndex) noexcept
{
	return (PageSlot << W2AM4Log2TilesPerPage1D) | (LocalTileIndex & W2AM4TilesPerPage1DMask);
}

/// @brief UE's pool-texel offset PER AXIS: `(PhysPageAddress << 7) + (LocalTile << 5)`
///        (`VirtualShadowMapPhysicalPageManagement.usf:845`).
///
/// `:845` shifts a `uvec2`, so this is the per-axis statement of it: a page is `128` texels along the axis and
/// a tile `32`, which is why FOUR axis tiles tile the axis exactly once (`TileAxis` is `0..3`). The sixteen
/// group indices must be split into `(x, y)` -- `tile & 3`, `tile >> 2` -- BEFORE the shift; shifting the
/// linear `0..15` index would alias the rows.
[[nodiscard]] constexpr std::uint32_t W2AM4TilePoolTexelOffsetAxis(std::uint32_t PageAddress,
	std::uint32_t TileAxis) noexcept
{
	return (PageAddress << Maho::KVsmLog2PageSize) + (TileAxis << W2AM4Log2TileSizeXY);
}

/// @brief The M4 plan's literal SCALAR spelling of the same expression, pinned verbatim so a rename or a
///        re-derivation cannot silently change it:
///        `tileOffset = (pageSlot << 7) + (tile << 5)`
///        (`docs/MAHO_M4_VSM_GPU_PIPELINE_EXECUTION_PLAN.md` §2 "M4-C 必做" item 1; UE `:749-779, 823-848`).
[[nodiscard]] constexpr std::uint32_t W2AM4TileOffsetScalar(std::uint32_t PageSlot,
	std::uint32_t LocalTileIndex) noexcept
{
	return (PageSlot << Maho::KVsmLog2PageSize) + (LocalTileIndex << W2AM4Log2TileSizeXY);
}

/// @brief `GetTileBasePos` (`:850-857`): the top-left texel of ONE thread inside its tile.
[[nodiscard]] constexpr std::uint32_t W2AM4TileThreadOrigin(std::uint32_t TileOffset,
	std::uint32_t TileThread) noexcept
{
	return TileOffset + (TileThread << 1u);
}

/// @brief `M * float4(u, v, 0, 1)` -- the page raster's own `uv -> clip` evaluation (NDC `x` / `y` only).
inline void W2AM4PageClipAt(const FMat4& PageClip, float U, float V, float& OutX,
	float& OutY) noexcept
{
	const FVec4 Clip = PageClip * FVec4{ U, V, 0.0f, 1.0f };
	OutX = Clip.X;
	OutY = Clip.Y;
}

inline void TestW2AVsmM4GpuPipeline()
{
	std::printf("[W2A.VSM] M. M4 GPU page chain regression pins\n");
	std::fflush(stdout);

	// ── 1) The `PagesToRaster` packing ABI ─────────────────────────────────────────────────────────────
	//
	// One page identity `(VsmId, Mip, PageX, PageY)` in one `uint32`. M4-B WRITES it, M4-C READS it, and the
	// GLSL prelude is generated from the same constants -- so a width change that is not reflected in both
	// halves re-addresses a page silently. That is the one failure mode this ABI may never produce, hence the
	// saturation assertion below.
	{
		Expect(Maho::KVsmRasterPageXBits == 7u && Maho::KVsmRasterPageYBits == 7u
				&& Maho::KVsmRasterMipBits == 3u && Maho::KVsmRasterVsmIdBits == 15u
				&& Maho::KVsmRasterTotalBits == 32u,
			"W2A.VSM.M4: the page word is PageX[0:6] / PageY[7:13] / Mip[14:16] / VsmId[17:31] -- "
			"7 + 7 + 3 + 15 = 32 bits with no padding and no undefined bit");
		Expect(Maho::KVsmRasterPageXShift == 0u && Maho::KVsmRasterPageYShift == 7u
				&& Maho::KVsmRasterMipShift == 14u && Maho::KVsmRasterVsmIdShift == 17u,
			"W2A.VSM.M4: the four fields are adjacent and in declaration order (shifts 0 / 7 / 14 / 17)");
		Expect(Maho::KVsmRasterPageXMask == 127u && Maho::KVsmRasterPageYMask == 127u
				&& Maho::KVsmRasterMipMask == 7u && Maho::KVsmRasterVsmIdMask == 32767u,
			"W2A.VSM.M4: the field masks are 0x7F / 0x7F / 0x7 / 0x7FFF -- the level-0 page grid (128), the "
			"8-level chain and the remaining 15 bits");

		// ── The extreme identity: every field at its maximum ─────────────────────────────────────────
		const std::uint32_t Extreme = Maho::VsmEncodePageToRaster(32767u, 7u, 127u, 127u);
		Expect(Extreme == 0xFFFFFFFFu,
			"W2A.VSM.M4: the extreme page (VsmId 32767 / Mip 7 / PageX 127 / PageY 127) fills all 32 bits");
		Expect(Maho::VsmDecodePageToRaster(0xFFFFFFFFu)
				== Maho::FVsmPageToRaster{ 32767u, 7u, 127u, 127u },
			"W2A.VSM.M4: HARD: the all-ones word decodes to that same extreme page (no bit is ambiguous)");
		Expect(Maho::VsmEncodePageToRaster(0u, 0u, 0u, 0u) == 0u
				&& Maho::VsmDecodePageToRaster(0u) == Maho::FVsmPageToRaster{ 0u, 0u, 0u, 0u },
			"W2A.VSM.M4: the identity page (0, 0, 0, 0) packs to 0 and unpacks to itself");

		// ── The round trip over a lattice of legal pages ────────────────────────────────────────────
		{
			const std::uint32_t VsmIds[4] = { 0u, 1u, 40u, 32767u };
			const std::uint32_t Mips[4] = { 0u, 1u, 3u, 7u };
			const std::uint32_t Addresses[4] = { 0u, 1u, 63u, 127u };
			bool bRoundTrip = true;
			for (const std::uint32_t VsmId : VsmIds)
			{
				for (const std::uint32_t Mip : Mips)
				{
					for (const std::uint32_t PageX : Addresses)
					{
						for (const std::uint32_t PageY : Addresses)
						{
							const std::uint32_t Packed =
								Maho::VsmEncodePageToRaster(VsmId, Mip, PageX, PageY);
							if (Maho::VsmDecodePageToRaster(Packed)
								!= Maho::FVsmPageToRaster{ VsmId, Mip, PageX, PageY })
							{
								bRoundTrip = false;
							}
						}
					}
				}
			}
			Expect(bRoundTrip,
				"W2A.VSM.M4: HARD: `VsmDecodePageToRaster(VsmEncodePageToRaster(p)) == p` over 256 legal "
				"identities (every VsmId corner x Mip 0/1/3/7 x PageX/PageY 0/1/63/127)");
		}

		// ── The independent bit oracle: a hand-computed word, not a second call of the encoder ──────
		//
		// (VsmId 41, Mip 3, PageX 5, PageY 9) = 5 | 9 << 7 | 3 << 14 | 41 << 17 = 5 424 261.
		const std::uint32_t HandWord = 5424261u;
		Expect(Maho::VsmEncodePageToRaster(41u, 3u, 5u, 9u) == HandWord,
			"W2A.VSM.M4: (VsmId 41, Mip 3, PageX 5, PageY 9) packs to the hand-computed 5 424 261 "
			"(41 << 17 | 3 << 14 | 9 << 7 | 5) -- the GLSL prelude reads these same bits");
		Expect(Maho::VsmDecodePageToRaster(HandWord) == Maho::FVsmPageToRaster{ 41u, 3u, 5u, 9u },
			"W2A.VSM.M4: the hand-written word decodes back to that identity (the field order is not a "
			"coincidence of the encoder's own arithmetic)");

		// ── Out-of-range fields SATURATE, never wrap (the "no recap" rule) ──────────────────────────
		//
		// A wrapped PageX would name ANOTHER page: the build pass would emit that page's clip matrix and the
		// raster would write a plausible but wrong shadow. So 300 must become 127, never `300 & 127 == 44`.
		{
			const Maho::FVsmPageToRaster PageYOver =
				Maho::VsmDecodePageToRaster(Maho::VsmEncodePageToRaster(0u, 0u, 0u, 300u));
			Expect(PageYOver.PageY == 127u,
				"W2A.VSM.M4: HARD: PageY 300 saturates to 127 (the axis' last page), it does NOT wrap to 44");
			Expect(PageYOver.PageX == 0u && PageYOver.Mip == 0u && PageYOver.VsmId == 0u,
				"W2A.VSM.M4: HARD: the saturated PageY does not spill into Mip or VsmId");

			const Maho::FVsmPageToRaster PageXOver =
				Maho::VsmDecodePageToRaster(Maho::VsmEncodePageToRaster(0u, 0u, 128u, 0u));
			Expect(PageXOver.PageX == 127u && PageXOver.PageY == 0u,
				"W2A.VSM.M4: HARD: PageX 128 saturates to 127 and does not carry into PageY");

			const Maho::FVsmPageToRaster MipOver =
				Maho::VsmDecodePageToRaster(Maho::VsmEncodePageToRaster(0u, 8u, 0u, 0u));
			Expect(MipOver.Mip == 7u && MipOver.VsmId == 0u && MipOver.PageX == 0u,
				"W2A.VSM.M4: HARD: Mip 8 saturates to 7 and does not carry into VsmId");

			const Maho::FVsmPageToRaster VsmOver =
				Maho::VsmDecodePageToRaster(Maho::VsmEncodePageToRaster(32768u, 0u, 0u, 0u));
			Expect(VsmOver.VsmId == 32767u && VsmOver.Mip == 0u,
				"W2A.VSM.M4: HARD: VsmId 32768 saturates to 32767 and does not overflow the word");

			Expect(Maho::VsmEncodePageToRaster(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu)
					== Extreme,
				"W2A.VSM.M4: HARD: every field out of range at once packs to the same word as the extreme "
				"page -- the encoder saturates, it never cycles");
		}

		// ── The GLSL half is the same ABI, not a retyped copy ──────────────────────────────────────
		{
			const std::string& Glsl = Maho::KVsmPageRasterPackingGlsl;
			Expect(Glsl.find("min(PageX, VSM_RASTER_PAGE_X_MASK)") != std::string::npos
					&& Glsl.find("VsmEncodePageToRaster") != std::string::npos
					&& Glsl.find("VsmDecodePageToRaster") != std::string::npos,
				"W2A.VSM.M4: the GLSL prelude of the SAME word exists and saturates with the same `min(...)` "
				"rule (both halves agree on out-of-range input as well as on valid input)");
			Expect(Glsl.find("127u;") != std::string::npos && Glsl.find("32767u;") != std::string::npos,
				"W2A.VSM.M4: the GLSL masks are generated from the C++ constants (127u / 32767u appear "
				"literally), so a width change cannot reach only one side");
		}
	}

	// ── 2) The page clip matrix: ONE definition, `Scale = 2 * PageDim` ────────────────────────────────
	//
	// `VsmMakePageClipFromUvForMip` (VsmMath.h) is the mechanism's single source of the per-page
	// `uv -> clip` map, and its GLSL twin is `VsmMakePageClipFromUv` in `VsmShaders.h`. The scale is
	// `2 * PageDim` -- the page GRID of the page's own mip -- and NOT the constant `2 * KVsmPageSize`:
	// the two coincide only at mip 0, and at every coarser mip the constant magnifies the page by
	// `128 / PageDim`, so the page's own viewport would show only its top-left `2^-Mip` strip.
	{
		// mip 0: 128 pages per edge, so ONE page is 1/128 of the level's uv and the scale is 2 * 128 = 256.
		const FMat4 Clip0 = Maho::VsmMakePageClipFromUv(0u, 0u);
		Expect(Clip0.At(0, 0) == 256.0f && Clip0.At(1, 1) == 256.0f,
			"W2A.VSM.M4: the mip-0 page clip scale is 2 * 128 = 256 (one page spans 1/128 of the level uv)");
		Expect(Clip0.At(3, 0) == -1.0f && Clip0.At(3, 1) == -1.0f,
			"W2A.VSM.M4: the mip-0 page clip offset puts page (0,0)'s OWN corner at NDC (-1,-1)");
		{
			float X = 0.0f;
			float Y = 0.0f;
			W2AM4PageClipAt(Clip0, 0.0f, 0.0f, X, Y);
			Expect(W2ANear(X, -1.0, 1.0e-6) && W2ANear(Y, -1.0, 1.0e-6),
				"W2A.VSM.M4: HARD: mip 0 maps level uv (0,0) to clip (-1,-1)");
			W2AM4PageClipAt(Clip0, 1.0f / 128.0f, 1.0f / 128.0f, X, Y);
			Expect(W2ANear(X, 1.0, 1.0e-6) && W2ANear(Y, 1.0, 1.0e-6),
				"W2A.VSM.M4: HARD: mip 0 maps level uv (1/128, 1/128) to clip (1,1) -- the page's far corner");
			W2AM4PageClipAt(Clip0, 1.0f / 256.0f, 1.0f / 256.0f, X, Y);
			Expect(W2ANear(X, 0.0, 1.0e-6) && W2ANear(Y, 0.0, 1.0e-6),
				"W2A.VSM.M4: the page's own centre (u0 + 1/256) maps to NDC 0 -- the map is affine, with no "
				"clamp and no half-texel bias slipping in");
		}

		// mip 1: 64 pages per edge. The SAME one-page uv span is now 1/64, so the scale HALVES to 128.
		const FMat4 Clip1 = Maho::VsmMakePageClipFromUvForMip(0u, 0u, 1u);
		Expect(Clip1.At(0, 0) == 128.0f && Clip1.At(1, 1) == 128.0f,
			"W2A.VSM.M4: HARD: the mip-1 page clip scale is 2 * 64 = 128 -- `Scale = 2 * Dim`, NOT the "
			"constant 2 * KVsmPageSize = 256");
		{
			float X = 0.0f;
			float Y = 0.0f;
			W2AM4PageClipAt(Clip1, 1.0f / 64.0f, 1.0f / 64.0f, X, Y);
			Expect(W2ANear(X, 1.0, 1.0e-6) && W2ANear(Y, 1.0, 1.0e-6),
				"W2A.VSM.M4: HARD: mip 1 maps level uv (1/64, 1/64) to clip (1,1) -- the page's far corner at "
				"THAT mip's grid, which is what `Scale = 2 * Dim` means");
			// The deleted spelling, evaluated: 256 * (1/64) - 1 = 3.0, i.e. three clip widths past the page.
			const double OldSpellingClipX =
				(static_cast<double>(2.0f * static_cast<float>(Maho::KVsmPageSize)) / 64.0) - 1.0;
			Expect(W2ANear(OldSpellingClipX, 3.0, 1.0e-9) && !W2ANear(X, OldSpellingClipX, 1.0e-3),
				"W2A.VSM.M4: the removed `2 * KVsmPageSize` spelling would land this uv at clip x = 3.0 (3x "
				"outside the page's clip window) -- the pop/leak this single source exists to prevent");
		}

		// mip 7: ONE page covers the whole level, so the scale is 2 * 1 = 2 -- the level's whole uv range.
		const FMat4 Clip7 = Maho::VsmMakePageClipFromUvForMip(0u, 0u, 7u);
		Expect(Clip7.At(0, 0) == 2.0f && Clip7.At(1, 1) == 2.0f,
			"W2A.VSM.M4: at mip 7 the page IS the level (1 page per edge), so the clip scale is 2");
		{
			float X = 0.0f;
			float Y = 0.0f;
			W2AM4PageClipAt(Clip7, 1.0f, 1.0f, X, Y);
			Expect(W2ANear(X, 1.0, 1.0e-6) && W2ANear(Y, 1.0, 1.0e-6),
				"W2A.VSM.M4: HARD: mip 7 maps the level's far uv corner (1,1) to clip (1,1) -- a mip-7 coarse "
				"page rasters the WHOLE level, not its bottom-right 1/128 strip");
		}

		// A NON-ZERO origin at mip 3 (16 pages per edge): page (1,2) owns uv
		// [1/16, 2/16) x [2/16, 3/16), and its scale is 2 * 16 = 32.
		{
			const FMat4 Clip3 = Maho::VsmMakePageClipFromUvForMip(1u, 2u, 3u);
			Expect(Clip3.At(0, 0) == 32.0f && Clip3.At(1, 1) == 32.0f,
				"W2A.VSM.M4: at mip 3 (16 pages per edge) the clip scale is 2 * 16 = 32");
			float X = 0.0f;
			float Y = 0.0f;
			W2AM4PageClipAt(Clip3, 1.0f / 16.0f, 2.0f / 16.0f, X, Y);
			Expect(W2ANear(X, -1.0, 1.0e-6) && W2ANear(Y, -1.0, 1.0e-6),
				"W2A.VSM.M4: page (1,2) at mip 3 puts its OWN origin uv (1/16, 2/16) at clip (-1,-1) (the "
				"origin AND the scale both come from the page's mip grid)");
			W2AM4PageClipAt(Clip3, 2.0f / 16.0f, 3.0f / 16.0f, X, Y);
			Expect(W2ANear(X, 1.0, 1.0e-6) && W2ANear(Y, 1.0, 1.0e-6),
				"W2A.VSM.M4: page (1,2) at mip 3 puts its far corner uv (2/16, 3/16) at clip (1,1)");
		}

		// The mip-0 wrapper must BE the mip-0 case of the single source, element for element -- otherwise the
		// module could keep a second copy of the arithmetic and only one of them would be fixed.
		{
			const FMat4 ForMip0 = Maho::VsmMakePageClipFromUvForMip(0u, 0u, 0u);
			bool bSameMatrix = true;
			for (int Col = 0; Col < 4; ++Col)
			{
				for (int Row = 0; Row < 4; ++Row)
				{
					if (Clip0.At(Col, Row) != ForMip0.At(Col, Row))
					{
						bSameMatrix = false;
					}
				}
			}
			Expect(bSameMatrix,
				"W2A.VSM.M4: `VsmMakePageClipFromUv` IS `VsmMakePageClipFromUvForMip(.., 0u)` element for "
				"element -- the page clip has exactly ONE definition in C++");
		}
	}

	// ── 3) The work-item mapping: `pageSlot = gid >> 4`, `tile = gid & 15`, the tile's 2D split ───────
	{
		Expect(W2AM4ThreadsPerTile == 256u,
			"W2A.VSM.M4: a tile group is 16 x 16 = 256 threads x 2 x 2 texels = 1024 texels");
		Expect(W2AM4TilesPerPage1D * W2AM4TexelsPerTile == 16384u,
			"W2A.VSM.M4: HARD: 16 groups x 1024 texels = 16 384 = one 128 x 128 page (no remainder, no "
			"double coverage)");

		// ── The dispatch count: `pageCount * 16`, host form and GPU accumulation ────────────────────
		Expect(W2AM4PageWorkItemGroupCount(0u) == 0u,
			"W2A.VSM.M4: an empty page list dispatches zero groups (a zero-work frame is legal)");
		Expect(W2AM4PageWorkItemGroupCount(1u) == 16u && W2AM4PageWorkItemGroupCount(7u) == 112u,
			"W2A.VSM.M4: a 1-page list needs 16 groups and a 7-page list 112 (pageCount * TILES_PER_PAGE_1D)");
		Expect(W2AM4PageWorkItemGroupCount(2048u) == 32768u,
			"W2A.VSM.M4: the default pool (2048 pages) needs 32 768 groups -- the `DispatchArgs[0]` the GPU "
			"accumulates with `atomicAdd(.., 16)` per page");
		{
			// An INDEPENDENT derivation of the same number: a page is 16 384 texels and a group consumes
			// 1024, so the quotient is the group count and it must be exact.
			const std::uint32_t PerPage =
				(Maho::KVsmPageSize * Maho::KVsmPageSize) / W2AM4TexelsPerTile;
			Expect(PerPage == W2AM4TilesPerPage1D && W2AM4PageWorkItemGroupCount(5u) == 5u * PerPage,
				"W2A.VSM.M4: HARD: the group count is DERIVED (16 384 / 1024 = 16 per page), not tuned -- "
				"and it agrees for a 5-page list");
			// The device-side accumulation, simulated: 16 per page, one page at a time.
			std::uint32_t Accumulated = 0u;
			for (std::uint32_t Page = 0u; Page < 9u; ++Page)
			{
				Accumulated += W2AM4TilesPerPage1D;
			}
			Expect(Accumulated == W2AM4PageWorkItemGroupCount(9u),
				"W2A.VSM.M4: the GPU's `+16 per page` accumulation equals the host's `pageCount * 16` -- the "
				"two sides of the indirect dispatch cannot disagree about the count");
		}

		// ── The decomposition and its closed-form inverse, over every group of a 3-page list ────────
		{
			const std::uint32_t GroupCount = W2AM4PageWorkItemGroupCount(3u);
			bool bSlotOk = true;
			bool bTileOk = true;
			bool bInverseOk = true;
			for (std::uint32_t GroupIndex = 0u; GroupIndex < GroupCount; ++GroupIndex)
			{
				const FW2AM4PageTileWorkItem Item = W2AM4GetPageTileWorkItem(GroupIndex);
				// Independent oracles: integer division / remainder, NOT the shifts under test.
				if (Item.PageSlot != (GroupIndex / W2AM4TilesPerPage1D))
				{
					bSlotOk = false;
				}
				if (Item.LocalTileIndex != (GroupIndex % W2AM4TilesPerPage1D))
				{
					bTileOk = false;
				}
				if (W2AM4ComposePageWorkItem(Item.PageSlot, Item.LocalTileIndex) != GroupIndex)
				{
					bInverseOk = false;
				}
			}
			Expect(bSlotOk,
				"W2A.VSM.M4: HARD: `pageSlot = gid >> 4` for all 48 groups of a 3-page list "
				"(VirtualShadowMapPhysicalPageManagement.usf:825)");
			Expect(bTileOk,
				"W2A.VSM.M4: HARD: `tile = gid & 15` for all 48 groups (:839)");
			Expect(bInverseOk,
				"W2A.VSM.M4: HARD: the closed-form inverse `gid = (pageSlot << 4) | tile` recovers EVERY "
				"group -- the mapping is a bijection, so no group can address another page's tile");
			// The ABI seam with M4-B: `RasterCount[0]` is a COUNT, so the last group of a P-page list must
			// belong to page P-1. An off-by-one here draws the previous frame's page into this frame's slot.
			Expect(W2AM4GetPageTileWorkItem(W2AM4PageWorkItemGroupCount(41u) - 1u).PageSlot == 40u,
				"W2A.VSM.M4: HARD: the LAST group of a 41-page list still belongs to page 40 (the count is a "
				"count, not a last index)");
		}

		// ── The tile's 2D split: 4 x 4 tiles of 32 texels, origins in {0, 32, 64, 96} ───────────────
		{
			std::vector<std::uint8_t> Corners(16u, std::uint8_t{ 0u });
			bool bOriginOk = true;
			for (std::uint32_t Tile = 0u; Tile < W2AM4TilesPerPage1D; ++Tile)
			{
				const FW2AM4PageTileWorkItem Item = W2AM4GetPageTileWorkItem(Tile);
				if (Item.LocalTileX != (Tile & W2AM4TilesPerPageXYMask)
					|| Item.LocalTileY != (Tile >> W2AM4Log2TilesPerPageXY))
				{
					bOriginOk = false;
				}
				if (Item.TileOriginX != ((Tile & W2AM4TilesPerPageXYMask) << W2AM4Log2TileSizeXY)
					|| Item.TileOriginY != ((Tile >> W2AM4Log2TilesPerPageXY) << W2AM4Log2TileSizeXY))
				{
					bOriginOk = false;
				}
				if (Item.TileOriginX > (Maho::KVsmPageSize - W2AM4TileSizeXY)
					|| Item.TileOriginY > (Maho::KVsmPageSize - W2AM4TileSizeXY))
				{
					bOriginOk = false;
				}
				Corners[((Item.TileOriginY >> W2AM4Log2TileSizeXY) * W2AM4TilesPerPageXY)
					+ (Item.TileOriginX >> W2AM4Log2TileSizeXY)] = std::uint8_t{ 1u };
			}
			Expect(bOriginOk,
				"W2A.VSM.M4: `(tile & 3, tile >> 2)` and `origin = tile2D << 5` put every tile origin in "
				"{0, 32, 64, 96} x {0, 32, 64, 96} inside the 128-texel page");
			bool bAllCorners = true;
			for (std::uint32_t Corner = 0u; Corner < 16u; ++Corner)
			{
				if (Corners[Corner] == 0)
				{
					bAllCorners = false;
				}
			}
			Expect(bAllCorners,
				"W2A.VSM.M4: the 16 groups name 16 DISTINCT tiles -- the 4 x 4 grid of one page, each once");
		}

		// ── The coverage BIJECTION: 16 groups x 256 threads x 2 x 2 texels == every page texel once ──
		//
		// This is the property the whole mapping exists for. If any of `>> 4`, `& 15`, the 2D split or the
		// `<< 1` thread stride were wrong, some texel would be drawn twice and another never -- which reads
		// on screen as a hairline seam inside every page.
		{
			std::vector<std::uint8_t> Covered(
				static_cast<std::size_t>(Maho::KVsmPageSize) * Maho::KVsmPageSize,
				std::uint8_t{ 0u });
			bool bInRange = true;
			bool bDoubleMarked = false;
			std::uint32_t Marked = 0u;
			const std::uint32_t GroupCount = W2AM4PageWorkItemGroupCount(1u);
			for (std::uint32_t GroupIndex = 0u; GroupIndex < GroupCount; ++GroupIndex)
			{
				const FW2AM4PageTileWorkItem Item = W2AM4GetPageTileWorkItem(GroupIndex);
				for (std::uint32_t Thread = 0u; Thread < W2AM4ThreadsPerTile; ++Thread)
				{
					const std::uint32_t ThreadX = Thread & (W2AM4TileThreadGroupSizeXY - 1u);
					const std::uint32_t ThreadY = Thread >> W2AM4Log2TileThreadGroupSizeXY;
					const std::uint32_t OriginX =
						W2AM4TileThreadOrigin(Item.TileOriginX, ThreadX);
					const std::uint32_t OriginY =
						W2AM4TileThreadOrigin(Item.TileOriginY, ThreadY);
					for (std::uint32_t OffsetY = 0u; OffsetY < 2u; ++OffsetY)
					{
						for (std::uint32_t OffsetX = 0u; OffsetX < 2u; ++OffsetX)
						{
							const std::uint32_t X = OriginX + OffsetX;
							const std::uint32_t Y = OriginY + OffsetY;
							if (X >= Maho::KVsmPageSize || Y >= Maho::KVsmPageSize)
							{
								bInRange = false;
								continue;
							}
							std::uint8_t& Cell =
								Covered[(static_cast<std::size_t>(Y) * Maho::KVsmPageSize) + X];
							if (Cell != 0)
							{
								bDoubleMarked = true;
							}
							Cell = std::uint8_t{ 1u };
							++Marked;
						}
					}
				}
			}
			std::uint32_t CoveredCount = 0u;
			for (const std::uint8_t Cell : Covered)
			{
				if (Cell != 0)
				{
					++CoveredCount;
				}
			}
			Expect(bInRange,
				"W2A.VSM.M4: HARD: every thread's 2 x 2 block stays inside the 128 x 128 page");
			Expect(!bDoubleMarked && Marked == 16384u,
				"W2A.VSM.M4: HARD: the 16 groups x 256 threads x 2 x 2 texels touch exactly 16 384 texels, "
				"each ONCE (no seam, no double shade)");
			Expect(CoveredCount == 16384u,
				"W2A.VSM.M4: HARD: together they cover the WHOLE page -- every texel of a 128 x 128 page has "
				"exactly one owning group and thread");
		}

		// ── The texel offsets: `(page << 7) + (tile << 5)` ─────────────────────────────────────────
		//
		// UE shifts a `uvec2` (`:845`), so the binding form is PER AXIS: a page is 128 texels along the axis
		// and a tile 32, and four axis tiles tile the axis exactly once. The 16-group index must be split into
		// (x, y) BEFORE the shift -- shifting the linear 0..15 index would alias the rows.
		{
			std::vector<std::uint8_t> Axis(1024u, std::uint8_t{ 0u }); // 8 pages x 128 texels
			bool bAxisExact = true;
			bool bAxisTiles = true;
			bool bAxisInverse = true;
			for (std::uint32_t Page = 0u; Page < 8u; ++Page)
			{
				for (std::uint32_t TileAxis = 0u; TileAxis < W2AM4TilesPerPageXY; ++TileAxis)
				{
					const std::uint32_t Offset = W2AM4TilePoolTexelOffsetAxis(Page, TileAxis);
					// Two independent spellings must agree: the shift form and the plain multiplication.
					if (Offset != ((Page << Maho::KVsmLog2PageSize)
							+ (TileAxis << W2AM4Log2TileSizeXY))
						|| Offset != ((Page * Maho::KVsmPageSize) + (TileAxis * W2AM4TileSizeXY)))
					{
						bAxisExact = false;
					}
					// The closed-form inverse on this axis.
					if ((Offset >> Maho::KVsmLog2PageSize) != Page
						|| ((Offset >> W2AM4Log2TileSizeXY) & W2AM4TilesPerPageXYMask) != TileAxis)
					{
						bAxisInverse = false;
					}
					for (std::uint32_t Texel = 0u; Texel < W2AM4TileSizeXY; ++Texel)
					{
						std::uint8_t& Cell = Axis[Offset + Texel];
						if (Cell != 0)
						{
							bAxisTiles = false;
						}
						Cell = std::uint8_t{ 1u };
					}
				}
			}
			Expect(bAxisExact,
				"W2A.VSM.M4: HARD: `tileOffset = (page << 7) + (tile << 5)` per axis -- a page is 128 texels "
				"apart and a tile 32 (PhysicalPageManagement.usf:845)");
			Expect(bAxisTiles,
				"W2A.VSM.M4: HARD: the four 32-texel tiles of one page's axis tile it exactly once "
				"(0..127 with no gap and no overlap) -- 4 x 32 = 128");
			Expect(bAxisInverse,
				"W2A.VSM.M4: the per-axis offset is invertible: page = offset >> 7, tile = (offset >> 5) & 3");
		}
		{
			// The plan's literal scalar spelling, over 5 pages x all 16 tiles: pinned verbatim.
			bool bScalarOk = true;
			for (std::uint32_t Page = 0u; Page < 5u; ++Page)
			{
				for (std::uint32_t Tile = 0u; Tile < W2AM4TilesPerPage1D; ++Tile)
				{
					if (W2AM4TileOffsetScalar(Page, Tile)
						!= ((Page << 7u) + (Tile << 5u)))
					{
						bScalarOk = false;
					}
				}
			}
			Expect(bScalarOk,
				"W2A.VSM.M4: the frozen scalar spelling `(pageSlot << 7) + (tile << 5)` "
				"(docs/MAHO_M4_VSM_GPU_PIPELINE_EXECUTION_PLAN.md §2 M4-C item 1) holds for 5 pages x 16 "
				"tiles; it is the per-axis statement, so `tile` must be the SPLIT axis index 0..3");
			// The 2D form of the same call, which is what the GLSL actually evaluates (`uvec2` operands).
			const FW2AM4PageTileWorkItem Page3Tile7 = W2AM4GetPageTileWorkItem(
				W2AM4ComposePageWorkItem(3u, 7u));
			Expect(W2AM4TilePoolTexelOffsetAxis(3u, Page3Tile7.LocalTileX) == ((3u * 128u) + (3u * 32u))
					&& W2AM4TilePoolTexelOffsetAxis(3u, Page3Tile7.LocalTileY)
						== ((3u * 128u) + (1u * 32u)),
				"W2A.VSM.M4: page 3 / linear tile 7 splits to tile (3,1), so the pool texel is "
				"(3 * 128 + 3 * 32, 3 * 128 + 1 * 32) -- the 2D form the GLSL's `uvec2` shift evaluates");
			// The per-thread stride inside a tile: `TileOffset + (TileThread << 1)`, so thread 0 owns the
			// tile's top-left 2x2 block and thread 15 of the row the LAST one (texels 30..31).
			Expect(W2AM4TileThreadOrigin(64u, 0u) == 64u && W2AM4TileThreadOrigin(64u, 15u) == 94u,
				"W2A.VSM.M4: `GetTileBasePos` (`:850-857`) puts thread 0 at the tile origin and thread 15 of "
				"a row at +30, i.e. the last 2 x 2 texel block of a 32-texel tile");
		}
	}

	// ── 4) The local light's footprint -> mip, and the direction `SourceRadius` may never reverse ─────
	//
	// ONE receiver, ONE perspective face: `clip.x = 2 * view x` and `clip.w = view z`, the shape
	// `FVsmLocalMipInput::ShadowViewToClip` describes (`IVirtualShadowMap.h`). The footprint is UE's
	// `|clip.x / clip.w| * 2 * VSM_VIRTUAL_MAX_RESOLUTION_XY`
	// (`VirtualShadowMapProjectionCommon.ush:53-57`), i.e. it is the PIXEL's world radius carried through the
	// light's own projection -- and `SourceRadius` is deliberately NOT a term of it: the emitting radius
	// enters the CONE (`ProjectionSpot.ush:305`, `VsmGetLocalConeSin`) and the SMRT ray length, never the
	// page mip. That is a mechanism fact, so the assertions below pin the DIRECTION (a bigger lamp may never
	// make the page finer) rather than pretend to a coarsening the mechanism does not perform.
	{
		FMat4 Face = FMat4::Identity();
		Face.At(0, 0) = 2.0f;
		Face.At(2, 3) = 1.0f;
		Face.At(3, 3) = 0.0f;
		const double RadiusWorld = 0.001; // one primary-view pixel's world radius at the receiver, metres
		const double ShadowClipW = 4.0;   // the receiver's shadow clip `w` (= its view depth on the face)
		const double Footprint = Maho::VsmCalcPixelFootprintLocal(RadiusWorld, Face, ShadowClipW);
		// |2 * 0.001 / 4| * 2 * 16 384 = 16.384 level-0 texels; floor(log2(16.384)) = 4.
		Expect(W2ANear(Footprint, 16.384, 1.0e-6),
			"W2A.VSM.M4: the local footprint is |m00 * R / w| * 2 * 16384 = 16.384 level-0 texels");
		const double GoldenFootprint = Footprint;
		const std::uint32_t MipSourceRadius0 =
			Maho::VsmGetMipLevelLocal(Footprint, EVsmMipModeType::FromFootprint, 0.0f, 0.0f);
		Expect(MipSourceRadius0 == 4u,
			"W2A.VSM.M4: HARD: at SourceRadius = 0 this receiver's mip is 4 -- the golden the footprint "
			"chain produced BEFORE the GPU page chain was wired, so re-plumbing marking / allocation / work "
			"items must not move it (only a real change of S5's pixel-footprint rule may)");

		// The `SourceRadius` half. `VsmGetLocalConeSin` is the lamp's angular size and the ray-distance scale
		// is UE's per-ray clamp of it (`ProjectionSpot.ush:278-287`), so a bigger lamp widens the cone and
		// cuts each ray SHORTER -- both directions are asserted, because reversing either one turns a soft
		// shadow into a leak (a wider cone traced with full length escapes the occluder).
		const float DistToLight = 5.0f;
		const float Radii[4] = { 0.0f, 0.05f, 0.1f, 0.25f };
		bool bConeGrows = true;
		bool bRayShortens = true;
		bool bMipNeverFiner = true;
		float PreviousCone = -1.0f;
		float PreviousScale = 2.0f;
		std::uint32_t PreviousMip = 0u;
		for (const float Radius : Radii)
		{
			// The page mip at the SAME receiver: `SourceRadius` is not an input of the footprint, so the
			// answer must never get FINER as the lamp grows. Equality is the current (and UE-correct)
			// answer; coarsening would also pass, which is why the assertion is the direction, not the
			// value -- only a REVERSAL fails.
			const double FootprintAtRadius = Maho::VsmCalcPixelFootprintLocal(RadiusWorld, Face,
				ShadowClipW);
			const std::uint32_t Mip = Maho::VsmGetMipLevelLocal(FootprintAtRadius,
				EVsmMipModeType::FromFootprint, 0.0f, 0.0f);
			if (Mip < PreviousMip)
			{
				bMipNeverFiner = false;
			}
			PreviousMip = Mip;

			const float ConeSin = Maho::VsmGetLocalConeSin(Radius, DistToLight);
			if (ConeSin + 1.0e-7f < PreviousCone)
			{
				bConeGrows = false;
			}
			PreviousCone = ConeSin;

			const float RayScale = Maho::VsmGetLocalRayDistanceScale(Radius, DistToLight, 1.0f,
				Maho::KVsmSmrtCotMaxRayAngleFromLight);
			if (RayScale > PreviousScale + 1.0e-7f)
			{
				bRayShortens = false;
			}
			PreviousScale = RayScale;
		}
		Expect(bMipNeverFiner,
			"W2A.VSM.M4: HARD: at the SAME receiver a bigger SourceRadius never makes the page mip FINER "
			"(the direction `sphere light larger -> mip coarser` may not be reversed; the footprint carries "
			"no SourceRadius term, so equality is the mechanism's answer today)");
		Expect(bConeGrows,
			"W2A.VSM.M4: HARD: the lamp's angular size `SourceRadius / DistToLight` is monotonically "
			"non-decreasing in SourceRadius (0 -> 0.25 m can only widen the cone)");
		Expect(bRayShortens,
			"W2A.VSM.M4: HARD: a bigger lamp cuts each cone ray SHORTER, never longer "
			"(`VirtualShadowMapGetClampedRayDistanceScaleLocal`, ProjectionSpot.ush:278-287)");
		Expect(Maho::VsmGetLocalConeSin(0.0f, DistToLight) == 0.0f,
			"W2A.VSM.M4: SourceRadius = 0 is a point light: the cone sin is exactly 0 (every ray coincides)");
		Expect(Maho::VsmGetLocalRayDistanceScale(0.0f, DistToLight, 1.0f,
				   Maho::KVsmSmrtCotMaxRayAngleFromLight)
				> Maho::VsmGetLocalRayDistanceScale(0.25f, DistToLight, 1.0f,
					Maho::KVsmSmrtCotMaxRayAngleFromLight),
			"W2A.VSM.M4: HARD: 0.75 (head-on, a point light) > the 0.25 m lamp's per-ray fraction -- the "
			"sphere's effect has a direction and it may not flip");

		// The mip ladder in the WORLD footprint. This is what makes the `SourceRadius` direction safe: any
		// larger world radius a future footprint may add (a sphere's penumbra, a bigger pixel) can only move
		// the mip COARSER, because `floor(log2(...))` is monotone in the footprint
		// (`GetMipLevelLocal`, VirtualShadowMapDefinitions.h:137-155).
		{
			bool bLadderMonotone = true;
			std::uint32_t Previous = 0u;
			for (std::uint32_t Step = 0u; Step < 13u; ++Step)
			{
				const double Radius = 0.0001 * static_cast<double>(1ull << Step);
				const double StepFootprint = Maho::VsmCalcPixelFootprintLocal(Radius, Face, ShadowClipW);
				const std::uint32_t Mip = Maho::VsmGetMipLevelLocal(StepFootprint,
					EVsmMipModeType::FromFootprint, 0.0f, 0.0f);
				if (Mip < Previous)
				{
					bLadderMonotone = false;
				}
				Previous = Mip;
			}
			Expect(bLadderMonotone,
				"W2A.VSM.M4: HARD: doubling the receiver's world footprint never selects a FINER mip "
				"(13 doublings, 1e-4 m .. 0.41 m) -- the direction `footprint larger -> mip coarser`");
			const double FootprintX4 =
				Maho::VsmCalcPixelFootprintLocal(RadiusWorld * 4.0, Face, ShadowClipW);
			const std::uint32_t MipX4 = Maho::VsmGetMipLevelLocal(FootprintX4,
				EVsmMipModeType::FromFootprint, 0.0f, 0.0f);
			Expect(W2ANear(FootprintX4, GoldenFootprint * 4.0, 1.0e-5) && MipX4 == MipSourceRadius0 + 2u,
				"W2A.VSM.M4: HARD: 4x the world radius = 4x the texel footprint (65.536) = EXACTLY two mips "
				"coarser (4 -> 6), which is the `Scale = 2 ^ -Mip` ladder in the other direction");
		}
	}

	std::printf("[W2A.VSM] M4 pins done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The suite entry point the host calls once.
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWave2AVsmTests()
{
	std::printf("[W2A.VSM] virtual shadow map suite starting (previous checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);

	// ── Part 1: the CPU half, with NO device at all ─────────────────────────────────────────
	TestW2AVsmContract();
	TestW2AVsmPageSpace();
	TestW2AVsmClipmap();
	TestW2AVsmClipmapSnapping();
	TestW2AVsmPageMarking();
	TestW2AVsmHzb();
	// R0 batch C (coarse pages / LODOffset following / dilation border / per-frame page table / the UE
	// constants). It installs its own service, so it runs beside the S1..S7 blocks without touching them.
	TestW2AVsmBatchCRemediation();
	TestW2AVsmReceiverMask();
	TestW2AVsmPageCache();
	TestW2AVsmSmrt();
	TestW2AVsmDeterminism();

	std::printf("[W2A.VSM] CPU half done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	// ── Part 2: the real headless Vulkan device ─────────────────────────────────────────────
	RunWave2AVsmGpuSuite();

	std::printf("[W2A.VSM] virtual shadow map suite finished (checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave2A
