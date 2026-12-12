/// @file
/// @brief `Vsm.SunShadowContract` — the two virtual-shadow-map contracts the sun shadow depends on, graded
///        against the mechanism's own CPU reference (`VirtualShadowMap/VsmMath.h`) with no device at all.
///
/// WHY THESE TWO, AND WHY NOT THREE. The Round 7B execution order names three contracts. Two of them are
/// properties of pure arithmetic this file can state and check exactly:
///
///   1. **D2 — the local-light page MIP.** A page must be marked at the mip the receiver's own screen
///      footprint selects (`GetMipLevelLocal`, `Engine/Shaders/Private/VirtualShadowMaps/
///      VirtualShadowMapPageMarking.usf:55-62, 741-742`), and the sampler must resolve the SAME mip from the
///      SAME footprint. A marker at mip 0 and a sampler at mip `k` is not "a bit blurry": the sampler looks
///      up a page nobody rendered and answers "fully lit", which is a shadow that is simply absent.
///   2. **D3 — the clipmap propagation DIRECTION.** `PropagateMappedMips` writes the pointer into the
///      FINER table and points UPWARD at a COARSER resident page
///      (`.../VirtualShadowMapPageManagement.usf:298-333` for a directional light, `:337-380` for a local
///      one), and the sampler reads it as `SampledMip = MinMip + LodOffset`
///      (`.../VirtualShadowMapProjectionCommon.ush:203-229`). Writing the same offset into the COARSER table
///      inverts the chain: the sampler jumps one level PAST the page that exists.
///
/// The third — "level-0 page coverage >= 99% of the visible ground" — is a property of the page-MARKING
/// PRODUCER's sampling domain (one request per visible PIXEL), not of any arithmetic in this header. The CPU
/// path marks a fixed lattice of world points, so no assertion in this file could make that number true
/// without also making it meaningless; it is gated on the GPU per-pixel marking chain and is therefore not
/// asserted here. A contract that can only pass by measuring something else is worse than no contract.
#include "TestFramework.h"

#include <VirtualShadowMap/VsmMath.h>
#include <VirtualShadowMap/VsmTypes.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace
{

using Maho::EVsmMipModeType;
using Maho::FVsmClipmapLevel;
using Maho::FVsmDirectionalClipmap;
using Maho::FVsmDirectionalLightDesc;
using Maho::FVsmMappedPageChain;
using Maho::FVsmMappedPagePointer;
using Maho::FVsmMat4D;
using Maho::FVsmPageMarkAddress;
using Maho::FVec3;
using Maho::FMat4;
using Maho::KVsmLevel0DimPagesXY;
using Maho::KVsmMaxMipLevels;
using Maho::KVsmPageSize;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The synthetic residency set both propagation contracts are graded against
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The pages a synthetic "frame" rendered: `(VsmIndex, Mip, PageX, PageY) -> physical slot`.
///
/// It stands in for the real page table so the chain builders can be graded with NO service, NO pool and NO
/// device: the only thing the builders ask is "is this page resident, and where" — which is exactly the one
/// question this type answers.
struct FResidencyMap
{
	struct FEntry
	{
		std::uint32_t VsmIndex = 0;
		std::uint32_t MipLevel = 0;
		std::uint32_t PageX    = 0;
		std::uint32_t PageY    = 0;
		std::uint32_t PhysPageX = 0;
		std::uint32_t PhysPageY = 0;
	};

	std::vector<FEntry> Entries;

	void Add(std::uint32_t VsmIndex, std::uint32_t MipLevel, std::uint32_t PageX, std::uint32_t PageY,
		std::uint32_t PhysPageX, std::uint32_t PhysPageY)
	{
		Entries.push_back(FEntry{ VsmIndex, MipLevel, PageX, PageY, PhysPageX, PhysPageY });
	}

	[[nodiscard]] const FEntry* Find(std::uint32_t VsmIndex, std::uint32_t MipLevel, std::uint32_t PageX,
		std::uint32_t PageY) const noexcept
	{
		for (const FEntry& Entry : Entries)
		{
			if (Entry.VsmIndex == VsmIndex && Entry.MipLevel == MipLevel && Entry.PageX == PageX
				&& Entry.PageY == PageY)
			{
				return &Entry;
			}
		}
		return nullptr;
	}
};

/// @brief The `FVsmPageResidentFn` trampoline over an `FResidencyMap`.
bool ResidencyThunk(const void* Context, std::uint32_t VsmIndex, std::uint32_t MipLevel,
	std::uint32_t PageX, std::uint32_t PageY, std::uint32_t& OutPhysPageX, std::uint32_t& OutPhysPageY)
{
	const auto* const Map = static_cast<const FResidencyMap*>(Context);
	if (Map == nullptr)
	{
		return false;
	}
	const FResidencyMap::FEntry* const Entry = Map->Find(VsmIndex, MipLevel, PageX, PageY);
	if (Entry == nullptr)
	{
		return false;
	}
	OutPhysPageX = Entry->PhysPageX;
	OutPhysPageY = Entry->PhysPageY;
	return true;
}

/// @brief A clipmap the test builds once: five levels of the real construction, not a hand-made table.
struct FTestClipmap
{
	FVsmDirectionalClipmap  Clipmap;
	FVsmMat4D               WorldToLightView;
	FVec3                   LightDirection{ 0.0f, -1.0f, 0.0f };
};

/// @brief Builds `LevelCount` real clipmap levels around `ViewOrigin` (the shipped builder, so the page
///        grids, the snapping and the depth range are the mechanism's own).
[[nodiscard]] FTestClipmap MakeTestClipmap(std::uint32_t LevelCount, float NearLevelRadius,
	const FVec3& ViewOrigin, std::uint32_t VsmIndexBase)
{
	FTestClipmap Result;
	Result.LightDirection = FVec3{ 0.0f, -1.0f, 0.0f };
	Maho::FVsmConfig Config;
	// The level RANGE comes from the config (the shipped builder treats `Desc.FirstLevel == 0` as "use the
	// config", so a fixture that sets only the desc would silently build a one-level clipmap).
	Config.ClipmapFirstLevel = 0u;
	Config.ClipmapLastLevel  = (LevelCount > 0u) ? (LevelCount - 1u) : 0u;
	Config.NearLevelRadius   = NearLevelRadius;
	FVsmDirectionalLightDesc Desc;
	Desc.LightDirection   = Result.LightDirection;
	Desc.ViewOrigin       = ViewOrigin;
	Desc.VsmIndexBase     = VsmIndexBase;
	Desc.ZRangeScale      = 1.0f;
	(void)Maho::VsmBuildDirectionalClipmap(Config, Desc, Result.Clipmap, nullptr, nullptr);
	Result.WorldToLightView = Maho::VsmMakeLightViewMatrix(Desc.LightDirection);
	return Result;
}

/// @brief The PAGE a world point falls in, at one level, derived from the LEVEL'S OWN projection.
///
/// Deliberately NOT `VsmCalcClipmapFallbackPage`: that is the function under test. This goes through
/// `VsmProjectToLevelUv`, which is the same transformation the page MARKER uses, so the two sides of the
/// contract (where the marker put the page / where the propagation points from) are independent code paths
/// reading the same level matrices.
[[nodiscard]] bool WorldPointToPage(const FTestClipmap& Test, const FVsmClipmapLevel& Level,
	const FVec3& World, std::uint32_t& OutPageX, std::uint32_t& OutPageY)
{
	std::array<double, 4> Uv{};
	if (!Maho::VsmProjectToLevelUv(Level, Test.WorldToLightView, static_cast<double>(World.X),
			static_cast<double>(World.Y), static_cast<double>(World.Z), Uv))
	{
		return false;
	}
	const double MaxPage = static_cast<double>(KVsmLevel0DimPagesXY - 1u);
	OutPageX = static_cast<std::uint32_t>(std::clamp(Uv[0] * static_cast<double>(KVsmLevel0DimPagesXY),
		0.0, MaxPage));
	OutPageY = static_cast<std::uint32_t>(std::clamp(Uv[1] * static_cast<double>(KVsmLevel0DimPagesXY),
		0.0, MaxPage));
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Contract 1 — the local-light page mip (D2)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Grades `VsmSelectLocalPageMip` against UE's `GetMipLevelLocal` + the S5 gate.
void CheckLocalMipRule(Maho::Test::FCaseContext& Context)
{
	// ── 1. `floor(log2(footprint))`, exactly, at every power of two the mip range can hold ────────
	//
	// `ShadowViewToClip = Identity` and `ShadowClipW = 1` make `VsmCalcPixelFootprintLocal` reduce to
	// `RadiusWorld * 2 * VSM_VIRTUAL_MAX_RESOLUTION_XY == RadiusWorld * 32768` (`ProjectionCommon.ush:50-52`),
	// so a radius of `2^k / 32768` selects footprint `2^k` and therefore mip `k` with no rounding anywhere.
	const FMat4 Identity = FMat4::Identity();
	for (std::uint32_t Mip = 0u; Mip < KVsmMaxMipLevels; ++Mip)
	{
		const double Exponent = static_cast<double>(Mip) - 15.0; // 32768 == 2^15
		const double Radius = std::ldexp(1.0, static_cast<int>(Exponent));
		const std::uint32_t Selected = Maho::VsmSelectLocalPageMip(true, Radius, Identity, 1.0,
			EVsmMipModeType::FromFootprint, 0.0f, 0.0f);
		MAHO_TEST_CHECK_MSG(Context, Selected == Mip,
			"footprint 2^" + std::to_string(Mip) + " must select mip " + std::to_string(Mip) + ", got "
				+ std::to_string(Selected));
	}

	// ── 2. Saturation: a footprint larger than the chain clamps to the LAST mip, never wraps ───────
	MAHO_TEST_CHECK(Context, Maho::VsmSelectLocalPageMip(true, 1.0e6, Identity, 1.0,
		EVsmMipModeType::FromFootprint, 0.0f, 0.0f) == (KVsmMaxMipLevels - 1u));

	// ── 3. Monotonic: a bigger receiver never selects a FINER page ────────────────────────────────
	//
	// This is the property that makes the mip a level of detail rather than a lottery: two receivers one
	// metre apart must not land on pages of wildly different resolution, or the seam between them shows as a
	// shadow edge that moves with the camera.
	std::uint32_t Previous = 0u;
	bool bMonotonic = true;
	for (std::int32_t Step = -18; Step <= 20; ++Step)
	{
		const double Radius = std::ldexp(1.0, Step);
		const std::uint32_t Selected = Maho::VsmSelectLocalPageMip(true, Radius, Identity, 1.0,
			EVsmMipModeType::FromFootprint, 0.0f, 0.0f);
		if (Selected < Previous)
		{
			bMonotonic = false;
			break;
		}
		Previous = Selected;
	}
	MAHO_TEST_CHECK(Context, bMonotonic);

	// ── 4. The S5 gate: no receiver mask means mip 0, unconditionally ─────────────────────────────
	//
	// `ProjectionCommon.ush:63-71`: a coarser page covers texels the primary view never saw, so sampling one
	// without a mask reads another surface's depth -- how a local light leaks through a wall.
	MAHO_TEST_CHECK(Context, Maho::VsmSelectLocalPageMip(false, 1.0e6, Identity, 1.0,
		EVsmMipModeType::FromFootprint, 0.0f, 0.0f) == 0u);

	// ── 5. `MinMipLevel` is a FLOOR, and `Fixed` mode answers it verbatim ──────────────────────────
	MAHO_TEST_CHECK(Context, Maho::VsmSelectLocalPageMip(true, 1.0e-9, Identity, 1.0,
		EVsmMipModeType::FromFootprint, 0.0f, 0.0f, 3u) == 3u);
	MAHO_TEST_CHECK(Context, Maho::VsmSelectLocalPageMip(true, 1.0e6, Identity, 1.0,
		EVsmMipModeType::Fixed, 0.0f, 0.0f, 2u) == 2u);

	// ── 6. ONE rule, two entry points: the marker's selection == the sampler's gate ────────────────
	//
	// `VsmSelectLocalPageMip` is the producer half (it starts from the world radius the receiver carries) and
	// `VsmGetMipLevelLocalFromReceiver` is the gate the sampling side is specified against. They must answer
	// the same mip for the same footprint, or the page a receiver MARKS is not the page it SAMPLES.
	bool bSameRule = true;
	for (std::int32_t Step = -6; Step <= 12; ++Step)
	{
		const double Radius = std::ldexp(1.0, Step);
		const double Footprint = Maho::VsmCalcPixelFootprintLocal(Radius, Identity, 1.0);
		const std::uint32_t FromMarker = Maho::VsmSelectLocalPageMip(true, Radius, Identity, 1.0,
			EVsmMipModeType::FromFootprint, 0.0f, 0.0f);
		const std::uint32_t FromGate = Maho::VsmGetMipLevelLocalFromReceiver(true, Footprint,
			EVsmMipModeType::FromFootprint, 0.0f, 0.0f);
		if (FromMarker != FromGate)
		{
			bSameRule = false;
			break;
		}
	}
	MAHO_TEST_CHECK(Context, bSameRule);

	// ── 7. The page ADDRESS is taken at the selected mip, not at mip 0 ─────────────────────────────
	//
	// `CalcLevelDimsTexels(MipLevel)` (`VirtualShadowMapPageMarking.usf:111-114`). At mip `k` the page grid
	// is `128 >> k` pages per edge, so uv `0.5` (the centre) must land on page `64 >> k` and inside texel
	// `(64 >> k) * 128`. Computing the address at mip 0 and storing it under a mip-`k` entry would put a
	// quarter of the map's pages outside the mip-`k` grid entirely.
	bool bAddressAtMip = true;
	for (std::uint32_t Mip = 0u; Mip < KVsmMaxMipLevels; ++Mip)
	{
		const FVsmPageMarkAddress Address = Maho::VsmCalcPageMarkAddress(Mip, 0.5, 0.5);
		const std::uint32_t ExpectedPage = (KVsmLevel0DimPagesXY / 2u) >> Mip;
		const std::uint32_t PageDim = KVsmLevel0DimPagesXY >> Mip;
		if (Address.PageX != ExpectedPage || Address.PageY != ExpectedPage || Address.PageX >= PageDim
			|| Address.PageY >= PageDim
			|| Address.TexelX != ((Address.PageX * KVsmPageSize) + Address.GetInPageX())
			|| Address.TexelY != ((Address.PageY * KVsmPageSize) + Address.GetInPageY())
			|| Address.GetInPageX() >= KVsmPageSize || Address.GetInPageY() >= KVsmPageSize)
		{
			bAddressAtMip = false;
			break;
		}
	}
	MAHO_TEST_CHECK(Context, bAddressAtMip);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Contract 2 — the clipmap / mip propagation direction (D3)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Grades `VsmBuildClipmapPointerChain`: the pointer lives in the RECEIVER's table and points up.
void CheckClipmapPropagationDirection(Maho::Test::FCaseContext& Context)
{
	constexpr std::uint32_t LevelCount = 5u;
	constexpr std::uint32_t VsmIndexBase = 7u; // deliberately non-zero: the offset arithmetic must carry it
	const FVec3 ViewOrigin{ 3.7f, 2.2f, -1.3f }; // off the page grid on purpose, so the snapping is exercised
	const FTestClipmap Test = MakeTestClipmap(LevelCount, 8.0f, ViewOrigin, VsmIndexBase);
	MAHO_TEST_REQUIRE_MSG(Context, Test.Clipmap.IsValid() && Test.Clipmap.GetLevelCount() == LevelCount,
		"the shipped clipmap builder must produce the levels the contract is graded on");

	// One receiver inside level 0's own extent. It is inside every coarser level too (the levels are
	// concentric and each doubles its radius), which is what makes the fallback search well-defined.
	const FVec3 Receiver{ ViewOrigin.X + 1.3f, ViewOrigin.Y, ViewOrigin.Z - 0.9f };
	std::array<std::uint32_t, LevelCount> PageX{};
	std::array<std::uint32_t, LevelCount> PageY{};
	for (std::uint32_t Level = 0u; Level < LevelCount; ++Level)
	{
		MAHO_TEST_REQUIRE_MSG(Context, WorldPointToPage(Test, Test.Clipmap.Levels[Level], Receiver,
			PageX[Level], PageY[Level]),
			"the receiver must fall inside clipmap level " + std::to_string(Level));
	}

	// ── 1. Residency at level 3 only: the chain fills levels 0, 1 and 2 ──────────────────────────
	{
		FResidencyMap Resident;
		Resident.Add(VsmIndexBase + 3u, 0u, PageX[3], PageY[3], 51u, 17u);
		const FVsmMappedPageChain Chain = Maho::VsmBuildClipmapPointerChain(Test.Clipmap, 0u, PageX[0],
			PageY[0], &Resident, &ResidencyThunk);

		MAHO_TEST_REQUIRE_MSG(Context, Chain.Count == 3u,
			"a resident page at level 3 must produce three pointers (levels 0,1,2), got "
				+ std::to_string(Chain.Count));
		for (std::uint32_t Index = 0u; Index < Chain.Count; ++Index)
		{
			const FVsmMappedPagePointer& Pointer = Chain.Pointers[Index];
			// (a) The entry is written into the FINE table, never into the resident one.
			MAHO_TEST_CHECK_MSG(Context, Pointer.VsmIndex == VsmIndexBase + Index,
				"pointer " + std::to_string(Index) + " must live in level " + std::to_string(Index)
					+ "'s table, got vSM " + std::to_string(Pointer.VsmIndex));
			// (b) The offset is the POSITIVE jump the sampler adds: `Level + LodOffset == 3`.
			MAHO_TEST_CHECK_MSG(Context, Pointer.LodOffset == (3u - Index),
				"pointer " + std::to_string(Index) + " must jump " + std::to_string(3u - Index)
					+ " level(s) up, got " + std::to_string(Pointer.LodOffset));
			MAHO_TEST_CHECK(Context, (Pointer.VsmIndex - VsmIndexBase) + Pointer.LodOffset == 3u);
			// (c) The page it is stored at is the page the receiver re-projects into AT ITS OWN LEVEL. This
			//     is the clause that makes the pointer findable: a pointer one page off is never read.
			MAHO_TEST_CHECK_MSG(Context,
				Pointer.PageX == PageX[Index] && Pointer.PageY == PageY[Index],
				"pointer " + std::to_string(Index) + " must sit on the receiver's own page at that level");
			// (d) Following it reaches the SAME physical page (`PhysPage` is the resident one).
			const FResidencyMap::FEntry* const Target = Resident.Find(
				VsmIndexBase + Index + Pointer.LodOffset, 0u, PageX[3], PageY[3]);
			MAHO_TEST_REQUIRE(Context, Target != nullptr);
			MAHO_TEST_CHECK_MSG(Context,
				Pointer.PhysPageX == Target->PhysPageX && Pointer.PhysPageY == Target->PhysPageY,
				"pointer " + std::to_string(Index) + " must name the resident page's physical slot");
		}
		// (e) The COARSER level's own table receives nothing: that is the inversion this contract forbids.
		for (std::uint32_t Index = 0u; Index < Chain.Count; ++Index)
		{
			MAHO_TEST_CHECK(Context, Chain.Pointers[Index].VsmIndex != (VsmIndexBase + 3u));
		}
	}

	// ── 2. The NEAREST resident level wins (a page further away must not shadow a closer one) ─────
	{
		FResidencyMap Resident;
		Resident.Add(VsmIndexBase + 1u, 0u, PageX[1], PageY[1], 8u, 9u);
		Resident.Add(VsmIndexBase + 3u, 0u, PageX[3], PageY[3], 51u, 17u);
		const FVsmMappedPageChain Chain = Maho::VsmBuildClipmapPointerChain(Test.Clipmap, 0u, PageX[0],
			PageY[0], &Resident, &ResidencyThunk);
		MAHO_TEST_REQUIRE_MSG(Context, Chain.Count == 1u,
			"with levels 1 and 3 resident the chain must stop at level 1, got "
				+ std::to_string(Chain.Count) + " pointer(s)");
		MAHO_TEST_CHECK(Context, Chain.Pointers[0].LodOffset == 1u);
		MAHO_TEST_CHECK(Context, Chain.Pointers[0].PhysPageX == 8u && Chain.Pointers[0].PhysPageY == 9u);
	}

	// ── 3. Nothing resident anywhere coarser: NO pointer, i.e. the documented "lit" miss ──────────
	//
	// Not a fallback and not a guess: UE encodes no entry at all and the sample is invalid
	// (`ProjectionCommon.ush:232-244`), which the caller turns into "fully lit". Naming an arbitrary page
	// here would be a shadow in the wrong place, which is strictly worse than a missing one.
	{
		FResidencyMap Resident;
		Resident.Add(VsmIndexBase, 0u, PageX[0], PageY[0], 1u, 1u); // only the receiver's OWN level
		const FVsmMappedPageChain Chain = Maho::VsmBuildClipmapPointerChain(Test.Clipmap, 0u, PageX[0],
			PageY[0], &Resident, &ResidencyThunk);
		MAHO_TEST_CHECK_MSG(Context, Chain.IsEmpty(),
			"a receiver's own resident page must not produce a pointer at all");
	}

	// ── 4. A receiver at the LAST level has nowhere to fall back to ───────────────────────────────
	{
		FResidencyMap Resident;
		Resident.Add(VsmIndexBase + (LevelCount - 1u), 0u, PageX[LevelCount - 1u],
			PageY[LevelCount - 1u], 3u, 4u);
		const FVsmMappedPageChain Chain = Maho::VsmBuildClipmapPointerChain(Test.Clipmap,
			LevelCount - 1u, PageX[LevelCount - 1u], PageY[LevelCount - 1u], &Resident, &ResidencyThunk);
		MAHO_TEST_CHECK(Context, Chain.IsEmpty());
	}
}

/// @brief Grades `VsmBuildLocalMipPointerChain` (the same direction rule inside ONE virtual shadow map).
void CheckLocalMipPropagationDirection(Maho::Test::FCaseContext& Context)
{
	constexpr std::uint32_t VsmIndex = 2u;
	const std::uint32_t PageX = 91u; // odd on purpose: the page must be COARSENED by >>, not rounded
	const std::uint32_t PageY = 37u;

	// Residency at mip 3 only: mips 0, 1 and 2 get a pointer, each jumping to mip 3.
	FResidencyMap Resident;
	Resident.Add(VsmIndex, 3u, PageX >> 3u, PageY >> 3u, 12u, 34u);
	const FVsmMappedPageChain Chain = Maho::VsmBuildLocalMipPointerChain(VsmIndex, 0u, PageX, PageY,
		&Resident, &ResidencyThunk);
	MAHO_TEST_REQUIRE_MSG(Context, Chain.Count == 3u,
		"a page resident at mip 3 must produce pointers at mips 0,1,2, got "
			+ std::to_string(Chain.Count));

	for (std::uint32_t Index = 0u; Index < Chain.Count; ++Index)
	{
		const FVsmMappedPagePointer& Pointer = Chain.Pointers[Index];
		MAHO_TEST_CHECK(Context, Pointer.VsmIndex == VsmIndex); // never crosses into another map
		MAHO_TEST_CHECK_MSG(Context, Pointer.MipLevel == Index,
			"pointer " + std::to_string(Index) + " must live at mip " + std::to_string(Index));
		MAHO_TEST_CHECK(Context, Pointer.LodOffset == (3u - Index));
		// The sampler's own arithmetic: `SampledMip = MinMip + LodOffset` must reach the resident mip.
		MAHO_TEST_CHECK(Context, (Pointer.MipLevel + Pointer.LodOffset) == 3u);
		// The stored page is the receiver's page at THAT mip (`vPage = MinLevelPage >> LevelDelta`).
		MAHO_TEST_CHECK_MSG(Context, Pointer.PageX == (PageX >> Index) && Pointer.PageY == (PageY >> Index),
			"pointer " + std::to_string(Index) + " must sit on the coarsened page at its own mip");
		// …and following it reaches the SAME physical page.
		MAHO_TEST_CHECK(Context, Pointer.PhysPageX == 12u && Pointer.PhysPageY == 34u);
	}

	// A resident page at the FINEST mip needs no pointer anywhere: the same-mip lookup already answers.
	{
		FResidencyMap Own;
		Own.Add(VsmIndex, 0u, PageX, PageY, 5u, 6u);
		const FVsmMappedPageChain Empty = Maho::VsmBuildLocalMipPointerChain(VsmIndex, 0u, PageX, PageY,
			&Own, &ResidencyThunk);
		MAHO_TEST_CHECK(Context, Empty.IsEmpty());
	}

	// Nothing coarser resident: no pointer (the sample is invalid, i.e. "lit").
	{
		FResidencyMap Nothing;
		const FVsmMappedPageChain Empty = Maho::VsmBuildLocalMipPointerChain(VsmIndex, 0u, PageX, PageY,
			&Nothing, &ResidencyThunk);
		MAHO_TEST_CHECK(Context, Empty.IsEmpty());
	}

	// The chain from a FINER requested mip must not reach BELOW that mip: a mip-2 lookup never answers with
	// a pointer stored at mip 0, which is what the inverted implementation produced.
	{
		FResidencyMap Resident3;
		Resident3.Add(VsmIndex, 3u, PageX >> 3u, PageY >> 3u, 12u, 34u);
		const FVsmMappedPageChain FromMip2 = Maho::VsmBuildLocalMipPointerChain(VsmIndex, 2u, PageX >> 2u,
			PageY >> 2u, &Resident3, &ResidencyThunk);
		MAHO_TEST_REQUIRE(Context, FromMip2.Count == 1u);
		MAHO_TEST_CHECK(Context, FromMip2.Pointers[0].MipLevel == 2u);
		MAHO_TEST_CHECK(Context, FromMip2.Pointers[0].LodOffset == 1u);
	}
}

/// @brief `Vsm.SunShadowContract` — the two graded contracts, in the order the execution order names them.
void VsmSunShadowContract(Maho::Test::FCaseContext& Context)
{
	CheckLocalMipRule(Context);
	CheckClipmapPropagationDirection(Context);
	CheckLocalMipPropagationDirection(Context);
}

} // namespace

MAHO_TEST_CASE("Vsm.SunShadowContract", VsmSunShadowContract)
