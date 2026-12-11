/// @file
/// @brief ACCEPTANCE SUITE for B1 / F1 -- the FRAME ORDER CONTRACT (docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md
///        G2, "乱序即失败").
///
/// Contract of this header (identical to every other `Wave*Tests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunB1FrameOrderContractTests()` once, near the end of `main()`.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. That is the point of the design
///      it grades -- the contract's validator (`IsFrameOrderLegal`) is a `constexpr` function over a
///      `std::span<const ERenderPassId>`, so the CI gate for "the frame's pass order is fixed" runs in a
///      process that never created a `VkDevice`. The real recording only happens on a real frame (and
///      only in `MAHO_DO_CHECK` builds); this suite proves the RULES the recording is judged by.
///   3. The ORACLE is independent: the sequences below are written from the frame the engine actually
///      records (`GPUDriven::SetupPassesForFrame`'s per-view loop, `RenderKit::SetupFrame`'s clears, the
///      `PostProcess` chain, the UI composite, the present pass), and the negative cases are derived from
///      it by ONE mutation each, so a rule that stopped firing shows up as a passing negative case rather
///      than as a silently weaker suite.
///   4. No `#pragma warning`, no helper that swallows a failure.
///
/// ## The defect this suite pins down
///
/// Before F1 the frame's pass order was a convention spread over `BuildFrame`'s call sequence and every
/// feature's `SetupPasses`. One rollback moved `SceneRenderer.VirtualShadowMap` from GPUDriven's `Draw`
/// stage hook back into `SetupPasses` and silently deleted `DepthPrepass -> VirtualShadowMap ->
/// ColourDraw`: the page marker then reprojected the PREVIOUS frame's `Scene3DDepth` (one frame of sun
/// lag), and NOTHING failed. The negative case `TestVsmRecordedFromSetupStage` below is exactly that
/// rollback expressed as a pass-id sequence, and it must be REJECTED.
///
/// What is graded (each numbered block below):
///   A. the TABLE: every `ERenderPassId` except `Unknown`/`Count` appears in `KFrameOrder` exactly once,
///      the groups are non-empty and ordered, and `FrameOrderRank` never contradicts the group index;
///   B. the DECLARATIVE statement the plan asks for: `DepthPrepass < VirtualShadowMap < ColourDraw` (and
///      the same three inside ONE group, which is what makes the explicit rules -- not table position --
///      the thing that enforces them);
///   C. LEGAL sequences are accepted: a VSM-armed frame, a four-cascade CSM frame, a frame salted with
///      untagged (`Unknown`) passes, an empty frame and an all-untagged frame;
///   D. ILLEGAL sequences are rejected WITH THE RIGHT REASON: the colour draw before the VSM pages, before
///      the prepass, two colour draws next to an armed VSM (the four CSM views still running), a VSM
///      recorded before its depth producer / before its cull, a `PostProcess` pass inside `Scene3D`, a
///      `Present` before the UI composite, and an id the table does not rank;
///   E. the constexpr/purity claim itself: the validator is usable in a `static_assert`, which is the
///      compile-time proof that it needs no device and no allocation.
#pragma once

#include <Render/IRender.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

namespace MahoSandboxB1
{

using Maho::CheckFrameOrder;
using Maho::ERenderPassId;
using Maho::EFrameOrderViolation;
using Maho::FFrameOrderCheck;
using Maho::FrameOrderGroupIndex;
using Maho::FrameOrderRank;
using Maho::IsFrameOrderLegal;
using Maho::IsFrameOrderTableConsistent;
using Maho::KFrameOrder;
using Maho::KFrameOrderGroupCount;
using Maho::KFrameOrderGroups;
using Maho::KRankedPassIdCount;
using Maho::KRenderedPassIdCount;
using Maho::ToString;

// ════════════════════════════════════════════════════════════════════════════════════════════════
// E. The purity claim, proven at COMPILE TIME
// ════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the validator is a PURE function: a call that
// needed a device, a service or an allocation could not appear here at all. These two sequences are also
// the contract in its smallest form -- "the frame draws depth, then pages, then colour" is legal, and
// "the frame draws colour, then pages" is not.

namespace Detail
{

/// @brief The contract's minimal legal triple, in the order the frame must record it.
inline constexpr ERenderPassId KMinimalLegalSequence[] = {
	ERenderPassId::DepthPrepass,
	ERenderPassId::VirtualShadowMap,
	ERenderPassId::ColourDraw,
};

/// @brief The same triple with the colour draw moved in front of the virtual shadow map.
inline constexpr ERenderPassId KMinimalIllegalSequence[] = {
	ERenderPassId::DepthPrepass,
	ERenderPassId::ColourDraw,
	ERenderPassId::VirtualShadowMap,
};

} // namespace Detail

static_assert(IsFrameOrderLegal(Detail::KMinimalLegalSequence),
	"B1: DepthPrepass -> VirtualShadowMap -> ColourDraw must be a legal frame sequence");
static_assert(!IsFrameOrderLegal(Detail::KMinimalIllegalSequence),
	"B1: ColourDraw before VirtualShadowMap must be rejected");

// ════════════════════════════════════════════════════════════════════════════════════════════════
// The frame sequences this suite reasons about
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The frame the DefaultGame records with the virtual shadow map ARMED (the shipped path).
///
/// The `Scene3D` half is `GPUDriven::SetupPassesForFrame`'s per-view loop for the ONE colour view
/// (`bVisRecording == false`): cull, depth prepass, the `Draw` stage hook (the VSM page chain), the
/// colour draw, then the occlusion chain (`HzbBuild`, a SECOND `Phase2Cull` of the same role, the
/// recovered `Draw2`), the thin-normal producer and the decal composite. The `Setup`/`PostProcess`/`UI`
/// halves are `RenderKit::SetupFrame`, `RenderKit::FHdrResolveFeature::SetupPasses` and `UIFeature`.
/// @note `VisibilityCull` intentionally appears twice: a cull is a per-view role, so the contract ranks
///       the ROLE, not the occurrence -- which is exactly why groups, not positions, carry the order.
[[nodiscard]] inline std::vector<ERenderPassId> MakeVsmArmedFrameSequence()
{
	return {
		// ── Setup stage ──
		ERenderPassId::SceneClear,
		ERenderPassId::ShadowAtlasClear,
		ERenderPassId::SurfaceCacheBake,
		ERenderPassId::VirtualTextureUpdate,
		ERenderPassId::AtmosphereLut,
		ERenderPassId::FroxelScatter,
		// ── Scene3D stage ──
		ERenderPassId::SceneUpload,
		ERenderPassId::LightGridCull,
		ERenderPassId::VisibilityCull,
		ERenderPassId::DepthPrepass,
		ERenderPassId::VirtualShadowMap,
		ERenderPassId::ColourDraw,
		ERenderPassId::OcclusionPyramid,
		ERenderPassId::VisibilityCull,
		ERenderPassId::ColourDrawPhase2,
		ERenderPassId::ThinNormalRoughness,
		ERenderPassId::Decals,
		// ── PostProcess stage ──
		ERenderPassId::AtmosphereSky,
		ERenderPassId::VolumetricFog,
		ERenderPassId::HdrPostProcess,
		ERenderPassId::HdrResolve,
		// ── UI stage + frame end ──
		ERenderPassId::UiComposite,
		ERenderPassId::Present,
	};
}

/// @brief The frame the engine records with the virtual shadow map OFF: four depth-only CSM caster views
///        (`bDepthOnly`, recorded FIRST by the view-order pass) and then the one colour view.
///
/// This is the frame the contract must NOT reject: with no VSM recorded, every VSM rule is vacuous, and
/// the four `CascadeShadowDraw` roles are a legal repetition inside the `Scene3D` group.
[[nodiscard]] inline std::vector<ERenderPassId> MakeCascadeShadowFrameSequence()
{
	std::vector<ERenderPassId> Sequence{ ERenderPassId::SceneClear, ERenderPassId::ShadowAtlasClear };
	for (int Cascade = 0; Cascade < 4; ++Cascade)
	{
		Sequence.push_back(ERenderPassId::VisibilityCull);
		Sequence.push_back(ERenderPassId::CascadeShadowDraw);
	}
	Sequence.push_back(ERenderPassId::VisibilityCull);
	Sequence.push_back(ERenderPassId::DepthPrepass);
	Sequence.push_back(ERenderPassId::ColourDraw);
	Sequence.push_back(ERenderPassId::Decals);
	Sequence.push_back(ERenderPassId::HdrPostProcess);
	Sequence.push_back(ERenderPassId::HdrResolve);
	Sequence.push_back(ERenderPassId::UiComposite);
	Sequence.push_back(ERenderPassId::Present);
	return Sequence;
}

/// @brief The check result for a sequence, for readable failure labels.
[[nodiscard]] inline FFrameOrderCheck CheckOf(const std::vector<ERenderPassId>& Sequence)
{
	return CheckFrameOrder(std::span<const ERenderPassId>(Sequence.data(), Sequence.size()));
}

/// @brief Asserts that `Sequence` is legal.
inline void ExpectLegal(const std::vector<ERenderPassId>& Sequence, const char* Label)
{
	const FFrameOrderCheck Check = CheckOf(Sequence);
	if (!Check.IsLegal())
	{
		std::printf("[B1] expected LEGAL, got %s (offender #%zu peer #%zu) -- %s\n", ToString(Check.Violation),
			Check.Offender, Check.Peer, Label);
	}
	Expect(Check.IsLegal(), Label);
}

/// @brief Asserts that `Sequence` is rejected with exactly `Expected`.
inline void ExpectIllegal(const std::vector<ERenderPassId>& Sequence, EFrameOrderViolation Expected,
	const char* Label)
{
	const FFrameOrderCheck Check = CheckOf(Sequence);
	if (Check.Violation != Expected)
	{
		std::printf("[B1] expected %s, got %s (offender #%zu peer #%zu) -- %s\n", ToString(Expected),
			ToString(Check.Violation), Check.Offender, Check.Peer, Label);
	}
	Expect(Check.Violation == Expected, Label);
	// A rejection is only useful when it is a rejection: the boolean form must agree with the diagnostic.
	Expect(!IsFrameOrderLegal(std::span<const ERenderPassId>(Sequence.data(), Sequence.size())), Label);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A. The table
// ════════════════════════════════════════════════════════════════════════════════════════════════

void TestB1OrderTable()
{
	// The table's own invariant is a `static_assert` in `IRender.h`; re-asserting it here is what turns
	// "the header says so" into a named acceptance check in the suite's output.
	Expect(IsFrameOrderTableConsistent(), "B1.A1: KFrameOrder ranks every role exactly once");
	Expect(KRenderedPassIdCount == static_cast<std::size_t>(ERenderPassId::Count),
		"B1.A1b: KRenderedPassIdCount is the enum's own Count sentinel");

	// Coverage: every id between `Unknown` and `Count` INCLUSIVE -- `Unknown` and `Count` excluded -- is
	// ranked. The upper bound is the sentinel itself, so `Count` really is visited.
	std::size_t Ranked = 0;
	std::size_t Ranks  = 0;
	const auto  RawEnd = static_cast<std::uint32_t>(ERenderPassId::Count) + 1u;
	for (std::uint32_t Raw = 0; Raw < RawEnd; ++Raw)
	{
		const ERenderPassId Id = static_cast<ERenderPassId>(Raw);
		if (Id == ERenderPassId::Unknown || Id == ERenderPassId::Count)
		{
			Expect(!Maho::IsFramePassRanked(Id), "B1.A2: Unknown / Count carry no rank");
			continue;
		}
		++Ranked;
		if (!Maho::IsFramePassRanked(Id))
		{
			std::printf("[B1] unranked role id %u ('%s')\n", Raw, ToString(Id));
		}
		Expect(Maho::IsFramePassRanked(Id), "B1.A3: every role id is ranked by KFrameOrder");

		// The rank must be unique per id, and it must be the id's own position in the flattened table.
		const std::size_t Rank = FrameOrderRank(Id);
		if (Rank < KFrameOrder.size() && KFrameOrder[Rank] == Id)
		{
			++Ranks;
		}
		Expect(ToString(Id) != nullptr, "B1.A4: ToString names the role");
	}
	Expect(Ranked == KRankedPassIdCount, "B1.A5: the enum and KRankedPassIdCount agree");
	Expect(Ranks == KRankedPassIdCount, "B1.A6: FrameOrderRank is the id's own table position");
	Expect(KFrameOrder.size() == KRankedPassIdCount, "B1.A7: the flattened table has one entry per role");

	// Groups are non-empty and ordered, and the flattened table never contradicts them: a rank that is
	// smaller must never sit in a LATER group (that would make the human-readable table a lie).
	bool bGroupsNonEmpty = true;
	for (std::size_t Group = 0; Group < KFrameOrderGroupCount; ++Group)
	{
		bGroupsNonEmpty = bGroupsNonEmpty && !KFrameOrderGroups[Group].Passes.empty();
	}
	Expect(bGroupsNonEmpty, "B1.A8: no order group is empty");
	Expect(KFrameOrderGroupCount == 5, "B1.A9: five contract groups (prepare / scene3d / post / ui / end)");

	bool bRankMatchesGroup = true;
	for (const ERenderPassId Outer : KFrameOrder)
	{
		for (const ERenderPassId Inner : KFrameOrder)
		{
			if (FrameOrderRank(Outer) < FrameOrderRank(Inner))
			{
				bRankMatchesGroup = bRankMatchesGroup
					&& (FrameOrderGroupIndex(Outer) <= FrameOrderGroupIndex(Inner));
			}
		}
	}
	Expect(bRankMatchesGroup, "B1.A10: FrameOrderRank never contradicts FrameOrderGroupIndex");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// B. The declarative statement: DepthPrepass < VirtualShadowMap < ColourDraw
// ════════════════════════════════════════════════════════════════════════════════════════════════

void TestB1DeclarativeTriple()
{
	Expect(FrameOrderRank(ERenderPassId::DepthPrepass) < FrameOrderRank(ERenderPassId::VirtualShadowMap),
		"B1.B1: DepthPrepass is declared before VirtualShadowMap");
	Expect(FrameOrderRank(ERenderPassId::VirtualShadowMap) < FrameOrderRank(ERenderPassId::ColourDraw),
		"B1.B2: VirtualShadowMap is declared before ColourDraw");

	// All three live in the SAME group, and that is deliberate: the per-view loop re-appends roles (a
	// second `VisibilityCull`, a `ColourDrawPhase2`) and two `Scene3D` features run in registration order,
	// so a strict position-based order over `Scene3D` roles would assert something the engine does not
	// do. The triple is therefore enforced by `CheckFrameOrder`'s EXPLICIT rules (C/D/E/F), not by table
	// position -- asserted here so the design decision cannot be "simplified" into a total order later.
	Expect(FrameOrderGroupIndex(ERenderPassId::DepthPrepass) == FrameOrderGroupIndex(ERenderPassId::VirtualShadowMap)
			&& FrameOrderGroupIndex(ERenderPassId::VirtualShadowMap)
				== FrameOrderGroupIndex(ERenderPassId::ColourDraw),
		"B1.B3: the triple shares one group; the explicit rules enforce it");

	// Stage order is what the table DOES enforce, and it is `KRenderStageOrder`'s statement.
	Expect(FrameOrderGroupIndex(ERenderPassId::SceneClear) < FrameOrderGroupIndex(ERenderPassId::DepthPrepass),
		"B1.B4: frame preparation precedes Scene3D");
	Expect(FrameOrderGroupIndex(ERenderPassId::ColourDraw)
			< FrameOrderGroupIndex(ERenderPassId::HdrPostProcess),
		"B1.B5: Scene3D precedes post-process");
	Expect(FrameOrderGroupIndex(ERenderPassId::HdrResolve) < FrameOrderGroupIndex(ERenderPassId::UiComposite),
		"B1.B6: post-process precedes UI");
	Expect(FrameOrderGroupIndex(ERenderPassId::UiComposite) < FrameOrderGroupIndex(ERenderPassId::Present),
		"B1.B7: the UI composite precedes the present pass");
	Expect(FrameOrderRank(ERenderPassId::Present) == KFrameOrder.size() - 1u,
		"B1.B8: Present is the LAST declared role");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// C. Legal sequences
// ════════════════════════════════════════════════════════════════════════════════════════════════

void TestB1LegalFrames()
{
	ExpectLegal(MakeVsmArmedFrameSequence(),
		"B1.C1: the shipped VSM-armed frame is legal");

	ExpectLegal(MakeCascadeShadowFrameSequence(),
		"B1.C2: the four-cascade CSM frame is legal (no VSM recorded, so every VSM rule is vacuous)");

	// Untagged passes are TRANSPARENT, which is what lets the contract be adopted one call site at a time:
	// every plugin that still passes the `Unknown` default keeps recording exactly what it recorded before.
	{
		std::vector<ERenderPassId> Salted;
		Salted.push_back(ERenderPassId::Unknown);
		for (const ERenderPassId Id : MakeVsmArmedFrameSequence())
		{
			Salted.push_back(Id);
			Salted.push_back(ERenderPassId::Unknown);
		}
		ExpectLegal(Salted, "B1.C3: untagged (Unknown) passes are transparent to the contract");
	}

	ExpectLegal({}, "B1.C4: an empty frame is legal (nothing recorded, nothing violated)");
	ExpectLegal({ ERenderPassId::Unknown, ERenderPassId::Unknown },
		"B1.C5: an all-untagged frame is legal");

	// The nodegraph's own minimal triple again, through the vector path.
	ExpectLegal({ ERenderPassId::DepthPrepass, ERenderPassId::VirtualShadowMap, ERenderPassId::ColourDraw },
		"B1.C6: the minimal triple alone is legal");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// D. Illegal sequences -- one mutation each, with the exact reason
// ════════════════════════════════════════════════════════════════════════════════════════════════

void TestB1IllegalFrames()
{
	// D1: the colour draw moved in front of the virtual shadow map (the plan's own negative case).
	ExpectIllegal(
		{ ERenderPassId::SceneUpload, ERenderPassId::VisibilityCull, ERenderPassId::DepthPrepass,
			ERenderPassId::ColourDraw, ERenderPassId::VirtualShadowMap },
		EFrameOrderViolation::ColourDrawBeforeVirtualShadowMap,
		"B1.D1: ColourDraw before VirtualShadowMap is rejected");

	// D2: a VSM-armed frame that still records a SECOND colour draw -- the four CSM cascade views are
	//     running next to the virtual shadow map, i.e. `ColourDraw.0` and `ColourDraw.1..4` both exist.
	ExpectIllegal(
		{ ERenderPassId::VisibilityCull, ERenderPassId::DepthPrepass, ERenderPassId::VirtualShadowMap,
			ERenderPassId::ColourDraw, ERenderPassId::ColourDraw },
		EFrameOrderViolation::CsmColourDrawWhileVsmArmed,
		"B1.D2: an armed VSM with ColourDraw.1..4 recorded is rejected");

	// D3: THE ROLLBACK THE CONTRACT EXISTS FOR -- `SceneRenderer.VirtualShadowMap` recorded from
	//     `SetupPasses` (or any point before the prepass) instead of GPUDriven's `Draw` stage hook. The
	//     page marker would then reproject the previous frame's depth; here the sequence says so.
	ExpectIllegal(
		{ ERenderPassId::SceneUpload, ERenderPassId::VisibilityCull, ERenderPassId::VirtualShadowMap,
			ERenderPassId::DepthPrepass, ERenderPassId::ColourDraw },
		EFrameOrderViolation::VirtualShadowMapBeforeDepthPrepass,
		"B1.D3: VSM recorded before the depth prepass it reprojects is rejected");

	// D4: the VSM before the view cull that produced its visible set.
	ExpectIllegal(
		{ ERenderPassId::SceneUpload, ERenderPassId::DepthPrepass, ERenderPassId::VirtualShadowMap,
			ERenderPassId::VisibilityCull, ERenderPassId::ColourDraw },
		EFrameOrderViolation::VirtualShadowMapBeforeVisibilityCull,
		"B1.D4: VSM recorded before the view cull is rejected");

	// D5: the colour draw moved in front of the depth prepass it re-tests against.
	ExpectIllegal(
		{ ERenderPassId::SceneUpload, ERenderPassId::VisibilityCull, ERenderPassId::ColourDraw,
			ERenderPassId::DepthPrepass, ERenderPassId::VirtualShadowMap },
		EFrameOrderViolation::ColourDrawBeforeDepthPrepass,
		"B1.D5: ColourDraw before the depth prepass is rejected");

	// D6: a post-process pass recorded inside the 3D stage (a `SetupPasses` that added its chain too early).
	ExpectIllegal(
		{ ERenderPassId::SceneClear, ERenderPassId::HdrPostProcess, ERenderPassId::ColourDraw },
		EFrameOrderViolation::StageRegression,
		"B1.D6: a PostProcess pass before a Scene3D pass is rejected");

	// D7: the present pass recorded before the UI composite (a feature that named its own present source
	//     and added it ahead of the UI stage).
	ExpectIllegal({ ERenderPassId::Present, ERenderPassId::UiComposite },
		EFrameOrderViolation::StageRegression, "B1.D7: Present before the UI composite is rejected");

	// D8: a `Scene3D` pass before the frame's own clear (the 3D image would be drawn into the previous
	//     frame's backplate).
	ExpectIllegal({ ERenderPassId::ColourDraw, ERenderPassId::SceneClear },
		EFrameOrderViolation::StageRegression, "B1.D8: a Scene3D pass before the Setup stage is rejected");

	// D9: an id the table does not rank. This cannot happen through `ERenderPassId`'s own enumerators --
	//     `IsFrameOrderTableConsistent()` is a `static_assert` -- so the case exists to prove the validator
	//     reports a TABLE bug instead of silently ignoring it.
	ExpectIllegal({ static_cast<ERenderPassId>(0xFFu) }, EFrameOrderViolation::UnrankedPass,
		"B1.D9: an unranked id is reported as a table bug, never skipped");

	// D10: the control that proves D3 is not passing for an unrelated reason -- put the prepass back in
	//      front of the VSM and the very same sequence becomes legal.
	ExpectLegal({ ERenderPassId::SceneUpload, ERenderPassId::VisibilityCull, ERenderPassId::DepthPrepass,
					ERenderPassId::VirtualShadowMap, ERenderPassId::ColourDraw },
		"B1.D10: control -- the same sequence with the prepass first is legal");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B1 / F1 frame-order contract suite (pure CPU: no device, no plugin, no window).
inline void RunB1FrameOrderContractTests()
{
	TestB1OrderTable();
	TestB1DeclarativeTriple();
	TestB1LegalFrames();
	TestB1IllegalFrames();
}

} // namespace MahoSandboxB1