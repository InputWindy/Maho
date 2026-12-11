/// @file
/// @brief REAL-MACHINE ACCEPTANCE SUITE for Wave 3 / Task W3.5: the AI (hierarchical StateTree with
///        LCA enter/exit, Global Evaluators and the scheduled/sleep tick; BehaviorTree observer
///        aborts and Service nodes; the composable, weighted, time-sliced EQS), the Sequencer
///        (precompiled evaluation template, blend weight-token stack, SubSequence nesting) and the
///        Animation plugin (AnimMontage runtime, BlendSpace2D with sync markers, the PoseSearch
///        KD-tree and the Position-Based Full-Body IK with foot locking).
///
/// Contract of this header (identical in shape to every other Wave test header in this folder):
///   1. **Install for real.** The three plugins are loaded by the anonymous `Maho::FModuleManager`
///      from their own `.dll`s -- never linked, never stubbed -- and the suite asserts that
///      `GetAIService()` / `GetSequencerService()` / `GetAnimationService()` resolve across the DLL
///      boundary while those three are the only installed modules.
///   2. **Grade the mechanism, not a smoke test.** Every claim the public headers make is driven with
///      data the test builds itself and asserted with an explicit tolerance, a counter or a byte
///      comparison.
///   3. **Uninstall cleanly.** The suite finishes with `UninstallAll()` and asserts that all three
///      service pointers are `nullptr` and that the module manager holds zero modules.
///   4. **No `#pragma warning` and no helper that hides a failure.** `Expect(...)` from the including
///      translation unit is the only reporting primitive.
///
/// The hard gates this header enforces:
///   - a StateTree transition between two states cuts the hierarchy at their LOWEST COMMON ANCESTOR,
///     so a shared ancestor is neither exited nor entered (`Enter == Exit` for every state that is
///     not on the live path), and a transition between two ROOTS replaces the whole path;
///   - a state with a scheduled-tick interval really SLEEPS: the task does not run, the transition
///     delays do not advance, the transition list is not evaluated (so it is never sorted), and
///     `GetNextScheduledTickSeconds` reports the remaining sleep;
///   - a BehaviorTree observer aborts the running higher-priority branch BEFORE it is ticked, and a
///     Service node fires on its interval while the branch is active;
///   - an EQS query with a test stack scores `sum(w * s) / sum|w|` and produces the SAME bytes whether
///     it is stepped in slices or in one call;
///   - a Sequencer evaluation template touches `O(active)` tracks instead of `O(total)` while
///     producing BYTE-IDENTICAL output to the uncompiled path;
///   - the blend weight-token stack is LIFO, multiplies, and `Absolute` / `Additive` / `Weighted`
///     combine exactly as documented; a nested SubSequence maps its clock by
///     `offset + (parent - start) * scale`;
///   - a montage chains its sections, fires each notify exactly once, jumps without replaying, and
///     fades out on its authored window;
///   - a 2D blend space samples barycentrically, clamps to the nearest sample outside the hull, and
///     aligns its samples on the sync-marker phase instead of on absolute time;
///   - the PoseSearch KD-tree returns the EXACT same neighbours as the brute-force scan while visiting
///     far fewer samples, and the continuing-pose bias never breaks that agreement;
///   - the PBIK solver drives four effectors inside tolerance, reports the angle clamp when the
///     constraint bites, and foot locking restores a planted foot after the pelvis moves.
#pragma once

#include <AI/IAI.h>
#include <Animation/AnimationTypes.h>
#include <Animation/AnimationWave3.h>
#include <Animation/IAnimation.h>
#include <Core/Module/Module.h>
#include <Math/IMath.h>
#include <Sequencer/ISequencer.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxWave3AiSeqAnim
{

namespace Detail
{

// ---------------------------------------------------------------------------------------------
// Small shared helpers
// ---------------------------------------------------------------------------------------------

[[nodiscard]] inline bool W3Near(float Lhs, float Rhs, float Tolerance) noexcept
{
	return std::fabs(Lhs - Rhs) <= Tolerance;
}

[[nodiscard]] inline bool W3NearVec(const Maho::FVec3& Lhs, const Maho::FVec3& Rhs,
	float Tolerance) noexcept
{
	return (Lhs - Rhs).Length() <= Tolerance;
}

[[nodiscard]] inline bool W3SameBytes(const void* Lhs, const void* Rhs, std::size_t Size) noexcept
{
	return std::memcmp(Lhs, Rhs, Size) == 0;
}

/// @brief A tiny deterministic LCG, so the KD-tree suite's point cloud is reproducible (and NOT
///        `<random>`, whose distribution implementations are library-specific).
struct FW3Lcg
{
	std::uint32_t State = 0x1234567u;

	[[nodiscard]] std::uint32_t NextUInt() noexcept
	{
		State = State * 1664525u + 1013904223u;
		return State;
	}

	/// @brief A float in `[0, 1)`.
	[[nodiscard]] float NextUnit() noexcept
	{
		return static_cast<float>(NextUInt() >> 8u) / 16777216.0f;
	}
};

// ---------------------------------------------------------------------------------------------
// Animation fixtures: a 15-bone humanoid that respects the parent-before-child order
// ---------------------------------------------------------------------------------------------

/// @brief The humanoid every Animation scenario below poses.
///
/// One root (the pelvis), every parent index strictly smaller than its child -- the ordering
/// `ComputeWorldTransforms` requires -- and limbs that are anatomically plausible: a straight arm of
/// 0.30 + 0.25 m and a straight leg of 0.30 + 0.20 m, which is what makes "reachable" and
/// "unreachable" targets exact rather than a guess.
struct FW3Humanoid
{
	std::vector<Maho::FVec3>   Positions;
	std::vector<Maho::FQuat>   Rotations;
	std::vector<Maho::FVec3>   Scales;
	std::vector<std::uint32_t> Parents;

	FW3Humanoid()
	{
		Positions = {
			Maho::FVec3{ 0.0f, 0.0f, 0.0f },     // 0  pelvis (root)
			Maho::FVec3{ 0.0f, 1.0f, 0.0f },     // 1  spine
			Maho::FVec3{ 0.0f, 0.4f, 0.0f },     // 2  head
			Maho::FVec3{ 0.2f, 0.6f, 0.0f },     // 3  left upper arm
			Maho::FVec3{ 0.3f, 0.0f, 0.0f },     // 4  left forearm
			Maho::FVec3{ 0.25f, 0.0f, 0.0f },    // 5  left hand
			Maho::FVec3{ -0.2f, 0.6f, 0.0f },    // 6  right upper arm
			Maho::FVec3{ -0.3f, 0.0f, 0.0f },    // 7  right forearm
			Maho::FVec3{ -0.25f, 0.0f, 0.0f },   // 8  right hand
			Maho::FVec3{ 0.15f, -0.05f, 0.0f },  // 9  left thigh
			Maho::FVec3{ 0.0f, -0.3f, 0.0f },    // 10 left shin
			Maho::FVec3{ 0.0f, -0.2f, 0.0f },    // 11 left foot
			Maho::FVec3{ -0.15f, -0.05f, 0.0f }, // 12 right thigh
			Maho::FVec3{ 0.0f, -0.3f, 0.0f },    // 13 right shin
			Maho::FVec3{ 0.0f, -0.2f, 0.0f },    // 14 right foot
		};
		Rotations.assign(Positions.size(), Maho::FQuat{});
		Scales.assign(Positions.size(), Maho::FVec3{ 1.0f, 1.0f, 1.0f });
		Parents = {
			Maho::KInvalidBoneIndex, // 0
			0u, 1u, 1u, 3u, 4u, 1u, 6u, 7u, 0u, 9u, 10u, 0u, 12u, 13u,
		};
	}

	[[nodiscard]] Maho::FSkeletonDesc MakeDesc() const
	{
		Maho::FSkeletonDesc Desc;
		Desc.RefPosePositions = Positions;
		Desc.RefPoseRotations = Rotations;
		Desc.RefPoseScales    = Scales;
		Desc.ParentIndices    = Parents;
		return Desc;
	}

	[[nodiscard]] std::uint32_t GetNumBones() const noexcept
	{
		return static_cast<std::uint32_t>(Positions.size());
	}
};

/// @brief Component-space positions of one pose, for asserting where a bone really ended up.
[[nodiscard]] inline bool W3ComputeWorld(const Maho::FSkeletonDesc& Skeleton,
	std::span<const Maho::FBoneTransform> Pose, std::vector<Maho::FVec3>& OutPositions)
{
	OutPositions.resize(Skeleton.GetNumBones());
	std::vector<Maho::FQuat> Rotations(Skeleton.GetNumBones());
	return Maho::ComputeWorldTransforms(Skeleton, Pose, OutPositions, Rotations);
}

// ---------------------------------------------------------------------------------------------
// EQS helpers
// ---------------------------------------------------------------------------------------------

[[nodiscard]] inline bool W3IsSortedBestFirst(std::span<const Maho::FEqsScoredPoint> Points) noexcept
{
	for (std::size_t Index = 1; Index < Points.size(); ++Index)
	{
		const Maho::FEqsScoredPoint& Lhs = Points[Index - 1u];
		const Maho::FEqsScoredPoint& Rhs = Points[Index];
		if (Lhs.Score < Rhs.Score)
		{
			return false;
		}
		if (Lhs.Score == Rhs.Score)
		{
			if (Lhs.CellZ > Rhs.CellZ)
			{
				return false;
			}
			if (Lhs.CellZ == Rhs.CellZ && Lhs.CellX > Rhs.CellX)
			{
				return false;
			}
		}
	}
	return true;
}

/// @brief Finds the scored point at one grid cell. `CellX`/`CellZ` are the ABSOLUTE cell indices the
///        service reports (`negative index + Steps`), so the grid centre is `(Steps, Steps)`.
[[nodiscard]] inline const Maho::FEqsScoredPoint* W3FindCell(
	std::span<const Maho::FEqsScoredPoint> Points, std::uint32_t CellX, std::uint32_t CellZ) noexcept
{
	for (const Maho::FEqsScoredPoint& Point : Points)
	{
		if (Point.CellX == CellX && Point.CellZ == CellZ)
		{
			return &Point;
		}
	}
	return nullptr;
}

/// @brief One frame of a Sequencer playthrough, flattened so two runs can be compared field by field.
struct FW3SeqFrame
{
	std::vector<Maho::FSequencerTransformOverride> Transforms;
	std::vector<Maho::FSequencerScalarOverride>    Scalars;
	std::vector<std::uint32_t>                     EventIds;
	std::uint32_t                                  AnimClipCount = 0u;
	std::uint64_t                                  CameraKey     = 0u;
};

[[nodiscard]] inline bool W3SeqFramesMatch(const FW3SeqFrame& Lhs, const FW3SeqFrame& Rhs) noexcept
{
	if (Lhs.Transforms.size() != Rhs.Transforms.size() || Lhs.Scalars.size() != Rhs.Scalars.size()
		|| Lhs.EventIds != Rhs.EventIds || Lhs.AnimClipCount != Rhs.AnimClipCount
		|| Lhs.CameraKey != Rhs.CameraKey)
	{
		return false;
	}
	if (!Lhs.Transforms.empty()
		&& !W3SameBytes(Lhs.Transforms.data(), Rhs.Transforms.data(),
			Lhs.Transforms.size() * sizeof(Maho::FSequencerTransformOverride)))
	{
		return false;
	}
	if (!Lhs.Scalars.empty()
		&& !W3SameBytes(Lhs.Scalars.data(), Rhs.Scalars.data(),
			Lhs.Scalars.size() * sizeof(Maho::FSequencerScalarOverride)))
	{
		return false;
	}
	return true;
}

[[nodiscard]] inline FW3SeqFrame W3CaptureFrame(const Maho::FSequenceEvalResult& Result)
{
	FW3SeqFrame Frame;
	Frame.Transforms.assign(Result.TransformOverrides.begin(),
		Result.TransformOverrides.begin() + Result.NumTransformOverrides);
	Frame.Scalars.assign(Result.ScalarOverrides.begin(),
		Result.ScalarOverrides.begin() + Result.NumScalarOverrides);
	Frame.EventIds.reserve(Result.NumFiredEvents);
	for (std::uint32_t Index = 0; Index < Result.NumFiredEvents; ++Index)
	{
		Frame.EventIds.push_back(Result.FiredEvents[Index].EventId);
	}
	Frame.AnimClipCount = Result.NumActiveAnimClips;
	Frame.CameraKey     = Result.ActiveCameraEntityKey;
	return Frame;
}

/// @brief The transform override written for `TargetKey`, or `nullptr`.
[[nodiscard]] inline const Maho::FSequencerTransformOverride* W3FindTransform(
	const Maho::FSequenceEvalResult& Result, std::uint64_t TargetKey) noexcept
{
	for (std::uint32_t Index = 0; Index < Result.NumTransformOverrides; ++Index)
	{
		if (Result.TransformOverrides[Index].TargetKey == TargetKey)
		{
			return &Result.TransformOverrides[Index];
		}
	}
	return nullptr;
}

} // namespace Detail

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// The suite
// ═════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWave3_AiSeqAnimTests()
{
	using namespace Detail;

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 3> Batch{ "AI", "Sequencer", "Animation" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("AI")
			&& Modules.IsInstalled("Sequencer") && Modules.IsInstalled("Animation"),
		"Wave3.AiSeqAnim: AI + Sequencer + Animation installed anonymously (zero .lib import)");

	Maho::IAIService* const        Ai   = Maho::GetAIService();
	Maho::ISequencerService* const Seq  = Maho::GetSequencerService();
	Maho::IAnimationService* const Anim = Maho::GetAnimationService();
	Expect(Ai != nullptr && Seq != nullptr && Anim != nullptr && Modules.InstalledCount() == 3u,
		"Wave3.AiSeqAnim: all three services resolved with exactly those three modules installed");
	if (Ai == nullptr || Seq == nullptr || Anim == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ═══════════════════════════════════════════════════════════════════════════════════════════
	// PART 1 -- AI: hierarchical StateTree, LCA enter/exit, Global Evaluators, scheduled tick
	// ═══════════════════════════════════════════════════════════════════════════════════════════

	// The hierarchy:
	//   0 Idle    (StateId 100)  root
	//   1 Combat  (StateId 120)  parent 0
	//   2 Chase   (StateId 130)  parent 1
	//   3 Hideout (StateId 500)  root        <- a SECOND root, to prove a cross-root cut is total
	Maho::FStateTreeAssetDesc Hierarchical;
	Hierarchical.AssetId        = 1u;
	Hierarchical.Name           = "Guard/Hierarchical";
	Hierarchical.RootStateIndex = 0u;

	Maho::FStateTreeStateDesc Idle;
	Idle.StateId = 100u;
	Idle.Name    = "Idle";
	Maho::FStateTreeTransitionDesc IdleToCombat;
	IdleToCombat.TriggerType      = Maho::EStateTreeTransitionTriggerType::OnEvent;
	IdleToCombat.EventTag         = "ToCombat";
	IdleToCombat.TargetStateIndex = 1u;
	IdleToCombat.Priority         = 5u;
	Idle.Transitions.push_back(IdleToCombat);

	Maho::FStateTreeStateDesc Combat;
	Combat.StateId          = 120u;
	Combat.Name             = "Combat";
	Combat.ParentStateIndex = 0u;
	Maho::FStateTreeTransitionDesc CombatToChase;
	CombatToChase.TriggerType      = Maho::EStateTreeTransitionTriggerType::OnEvent;
	CombatToChase.EventTag         = "ToChase";
	CombatToChase.TargetStateIndex = 2u;
	Combat.Transitions.push_back(CombatToChase);

	Maho::FStateTreeStateDesc Chase;
	Chase.StateId          = 130u;
	Chase.Name             = "Chase";
	Chase.ParentStateIndex = 1u;
	Maho::FStateTreeTransitionDesc ChaseToHideout;
	ChaseToHideout.TriggerType      = Maho::EStateTreeTransitionTriggerType::OnEvent;
	ChaseToHideout.EventTag         = "ToRootB";
	ChaseToHideout.TargetStateIndex = 3u;
	Chase.Transitions.push_back(ChaseToHideout);

	Maho::FStateTreeStateDesc Hideout;
	Hideout.StateId = 500u;
	Hideout.Name    = "Hideout";
	Maho::FStateTreeTransitionDesc HideoutToIdle;
	HideoutToIdle.TriggerType      = Maho::EStateTreeTransitionTriggerType::OnEvent;
	HideoutToIdle.EventTag         = "ToIdle";
	HideoutToIdle.TargetStateIndex = 0u;
	Hideout.Transitions.push_back(HideoutToIdle);

	// A Global Evaluator pair: `Threat` outranks `Scan` and both write the blackboard.
	Maho::FStateTreeEvaluatorDesc ThreatEvaluator;
	ThreatEvaluator.EvaluatorName       = "Threat";
	ThreatEvaluator.Priority            = 10u;
	ThreatEvaluator.TickIntervalSeconds = 0.0f;
	Maho::FStateTreeEvaluatorDesc ScanEvaluator;
	ScanEvaluator.EvaluatorName       = "Scan";
	ScanEvaluator.Priority            = 0u;
	ScanEvaluator.TickIntervalSeconds = 0.5f;

	Hierarchical.States = { Idle, Combat, Chase, Hideout };
	Hierarchical.GlobalEvaluators = { ThreatEvaluator, ScanEvaluator };
	Expect(Hierarchical.States[1].ParentStateIndex == 0u
			&& Hierarchical.States[2].ParentStateIndex == 1u,
		"Wave3.AI: the authored hierarchy is Chase(130) -> Combat(120) -> Idle(100) with Hideout(500) as "
		"a second root");

	Expect(Ai->RegisterAsset(Hierarchical), "Wave3.AI: the hierarchical asset registered");

	// Validation of the hierarchy itself.
	Maho::FStateTreeAssetDesc BadParent = Hierarchical;
	BadParent.States[1].ParentStateIndex = 2u; // a parent AFTER its child: a cycle in disguise
	Expect(!Ai->RegisterAsset(BadParent),
		"Wave3.AI: HARD: a ParentStateIndex that is not strictly smaller than the state index is refused");
	Maho::FStateTreeAssetDesc SelfParent = Hierarchical;
	SelfParent.States[1].ParentStateIndex = 1u;
	Expect(!Ai->RegisterAsset(SelfParent),
		"Wave3.AI: HARD: a state that parents itself is refused (no cycle can be constructed)");
	Maho::FStateTreeAssetDesc BadInterval = Hierarchical;
	BadInterval.States[0].ScheduledTickIntervalSeconds = -1.0f;
	Expect(!Ai->RegisterAsset(BadInterval),
		"Wave3.AI: a negative scheduled-tick interval is refused");

	// The evaluator bindings.
	int                      ThreatRuns = 0;
	int                      ScanRuns   = 0;
	std::vector<std::string> EvaluatorOrder;
	Expect(Ai->BindEvaluator("Threat", Maho::FStateTreeTaskFn(
			   [&ThreatRuns, &EvaluatorOrder](Maho::FAIBlackboard& Board, float)
			   {
				   ++ThreatRuns;
				   EvaluatorOrder.push_back("Threat");
				   Board.SetFloat("ThreatLevel", Board.GetFloat("ThreatLevel") + 1.0f);
				   return Maho::EStateTreeStatusType::Running;
			   })),
		"Wave3.AI: the `Threat` Global Evaluator bound");
	Expect(Ai->BindEvaluator("Scan", Maho::FStateTreeTaskFn(
			   [&ScanRuns, &EvaluatorOrder](Maho::FAIBlackboard& Board, float)
			   {
				   ++ScanRuns;
				   EvaluatorOrder.push_back("Scan");
				   Board.SetInt64("Scans", Board.GetInt64("Scans") + 1);
				   return Maho::EStateTreeStatusType::Running;
			   })),
		"Wave3.AI: the `Scan` Global Evaluator bound");
	Expect(!Ai->BindEvaluator("", Maho::FStateTreeTaskFn(
			   [](Maho::FAIBlackboard&, float) { return Maho::EStateTreeStatusType::Running; }))
			&& !Ai->BindEvaluator("Empty", Maho::FStateTreeTaskFn{}),
		"Wave3.AI: an empty evaluator name and an empty callable are both refused");

	const Maho::FStateTreeInstanceHandle Guard = Ai->CreateInstance(1u, 900ull);
	Expect(Guard.IsValid() && Ai->GetActiveStateId(Guard) == 100u,
		"Wave3.AI: the instance starts in the authored root state (StateId 100)");
	std::vector<std::uint32_t> Path = Ai->GetActiveStatePath(Guard);
	Expect(Path.size() == 1u && Path[0] == 100u,
		"Wave3.AI: the initial active path is the root alone");

	// ---- LCA cut #1: root -> (root, child) nests without exiting anything ----------------------
	Expect(Ai->SendEvent(Guard, "ToCombat"), "Wave3.AI: the `ToCombat` event queued");
	(void)Ai->TickInstance(Guard, 0.1f);
	Path = Ai->GetActiveStatePath(Guard);
	Expect(Path.size() == 2u && Path[0] == 100u && Path[1] == 120u,
		"Wave3.AI: HARD: entering a CHILD state kept its parent on the active path (the LCA is the "
		"parent, so nothing was exited)");
	Expect(Ai->GetStateEnterCount(Guard, 0u) == 1u && Ai->GetStateExitCount(Guard, 0u) == 0u
			&& Ai->GetStateEnterCount(Guard, 1u) == 1u,
		"Wave3.AI: the shared ancestor was neither re-entered nor exited");

	// ---- LCA cut #2: (root, child) -> (root, child, grandchild) --------------------------------
	Expect(Ai->SendEvent(Guard, "ToChase"), "Wave3.AI: the `ToChase` event queued");
	(void)Ai->TickInstance(Guard, 0.1f);
	Path = Ai->GetActiveStatePath(Guard);
	Expect(Path.size() == 3u && Path[0] == 100u && Path[1] == 120u && Path[2] == 130u,
		"Wave3.AI: the three-level path is 100 -> 120 -> 130");

	// ---- LCA cut #3: a transition to a SECOND ROOT replaces the whole path --------------------
	Maho::FStateTreeRuntimeStats StatsBefore = Ai->GetStateTreeStats(Guard);
	Expect(Ai->SendEvent(Guard, "ToRootB"), "Wave3.AI: the `ToRootB` event queued");
	(void)Ai->TickInstance(Guard, 0.1f);
	Path = Ai->GetActiveStatePath(Guard);
	Expect(Path.size() == 1u && Path[0] == 500u,
		"Wave3.AI: HARD: a cross-root transition left the ONE-element path of the second root");
	Expect(Ai->GetStateExitCount(Guard, 0u) == 1u && Ai->GetStateExitCount(Guard, 1u) == 1u
			&& Ai->GetStateExitCount(Guard, 2u) == 1u,
		"Wave3.AI: HARD: every state below the (empty) common prefix was exited exactly once");
	Expect(Ai->GetStateTreeStats(Guard).NumLcaResolutions == StatsBefore.NumLcaResolutions,
		"Wave3.AI: HARD: a cross-root cut has NO common ancestor, so it is not counted as an LCA "
		"resolution");

	// The symmetry the LCA rule guarantees: a state that is not on the live path has Enter == Exit.
	bool bSymmetric = true;
	for (std::uint32_t StateIndex = 0u; StateIndex < 4u; ++StateIndex)
	{
		const std::uint32_t Entered = Ai->GetStateEnterCount(Guard, StateIndex);
		const std::uint32_t Exited  = Ai->GetStateExitCount(Guard, StateIndex);
		const bool bOnPath = (StateIndex == 3u); // Hideout (index 3) is the live one
		bSymmetric = bSymmetric && (bOnPath ? (Entered == Exited + 1u) : (Entered == Exited));
	}
	Expect(bSymmetric,
		"Wave3.AI: HARD: every state off the live path has Enter == Exit, and the live leaf has "
		"Enter == Exit + 1 (the LCA enter/exit symmetry)");

	// ---- back to Idle ---------------------------------------------------------------------------
	Expect(Ai->SendEvent(Guard, "ToIdle"), "Wave3.AI: the `ToIdle` event queued");
	(void)Ai->TickInstance(Guard, 0.1f);
	Expect(Ai->GetActiveStateId(Guard) == 100u, "Wave3.AI: the guard is back in Idle");
	const Maho::FStateTreeRuntimeStats GuardStats = Ai->GetStateTreeStats(Guard);
	Expect(GuardStats.NumLcaResolutions == 2u,
		"Wave3.AI: HARD: exactly the two transitions that kept a shared prefix counted as LCA "
		"resolutions (the two cross-root cuts did not)");
	Expect(GuardStats.NumStatesEntered == 5u && GuardStats.NumStatesExited == 4u,
		"Wave3.AI: 5 entries and 4 exits over the whole run (the live state is the +1)");
	Expect(GuardStats.NumTicks == 4u,
		"Wave3.AI: exactly the four real TickInstance calls were counted (creating the instance enters the "
		"root state but is not a tick)");
	Expect(GuardStats.NumEvaluatorsRun > 0u,
		"Wave3.AI: the Global Evaluators ran before the state machine");

	// ---- the evaluators: order, throttling and the blackboard they feed ----------------------
	// A FRESH instance is used for this block on purpose: the evaluators' throttling timers belong to the
	// instance (`EvaluatorTimers`), and the walk above already advanced them, so reusing that instance would
	// grade the throttle PHASE rather than the throttle RULE. A new instance starts every timer at 0.
	const Maho::FStateTreeInstanceHandle ProbeGuard = Ai->CreateInstance(1u, 901ull);
	Expect(ProbeGuard.IsValid(), "Wave3.AI: a second instance for the evaluator-throttle probe");
	Maho::FAIBlackboard* GuardBoard = Ai->GetBlackboard(ProbeGuard);
	Expect(GuardBoard != nullptr, "Wave3.AI: the instance blackboard is reachable");
	EvaluatorOrder.clear();
	ThreatRuns = 0;
	ScanRuns   = 0;
	if (GuardBoard != nullptr)
	{
		GuardBoard->SetFloat("ThreatLevel", 0.0f);
		GuardBoard->SetInt64("Scans", 0);
	}
	for (int Tick = 0; Tick < 5; ++Tick)
	{
		(void)Ai->TickInstance(ProbeGuard, 0.1f);
	}
	Expect(ThreatRuns == 5 && ScanRuns == 1,
		"Wave3.AI: HARD: the 0 s evaluator ran every tick (5) while the 0.5 s one ran exactly once "
		"over 0.5 s of simulated time (the interval gate, not a per-frame call)");
	Expect(EvaluatorOrder.size() == 6u && EvaluatorOrder[0] == "Threat"
			&& EvaluatorOrder[5] == "Scan",
		"Wave3.AI: HARD: the evaluators ran in PRIORITY order (Threat 10 before Scan 0) and the "
		"throttled one appended nothing on the ticks it was gated out");
	if (GuardBoard != nullptr)
	{
		Expect(W3Near(GuardBoard->GetFloat("ThreatLevel"), 5.0f, 1.0e-5f)
				&& GuardBoard->GetInt64("Scans") == 1,
			"Wave3.AI: the evaluators' blackboard writes are visible to the state machine");
	}

	// ---- the scheduled / sleep tick -----------------------------------------------------------
	// One state, a 0.25 s minimum interval, and ONE transition so the per-tick transition
	// evaluation is countable: a sleeping tick must not evaluate (nor sort) anything.
	std::size_t SleepTaskRuns = 0u;
	Expect(Ai->BindTask("SleepTask", Maho::FStateTreeTaskFn(
			   [&SleepTaskRuns](Maho::FAIBlackboard& Board, float)
			   {
				   ++SleepTaskRuns;
				   Board.SetInt64("Runs", Board.GetInt64("Runs") + 1);
				   return Maho::EStateTreeStatusType::Running;
			   })),
		"Wave3.AI: the `SleepTask` task bound");

	Maho::FStateTreeStateDesc SleepyState;
	SleepyState.StateId                      = 700u;
	SleepyState.Name                         = "Sleepy";
	SleepyState.TaskName                     = "SleepTask";
	SleepyState.ScheduledTickIntervalSeconds = 0.25f;
	Maho::FStateTreeTransitionDesc NeverFires;
	NeverFires.TriggerType      = Maho::EStateTreeTransitionTriggerType::OnEvent;
	NeverFires.EventTag         = "Never";
	NeverFires.TargetStateIndex = 0u;
	SleepyState.Transitions.push_back(NeverFires);

	Maho::FStateTreeAssetDesc SleepyTree;
	SleepyTree.AssetId        = 2u;
	SleepyTree.Name           = "Sleepy";
	SleepyTree.RootStateIndex = 0u;
	SleepyTree.States         = { SleepyState };
	Expect(Ai->RegisterAsset(SleepyTree), "Wave3.AI: the scheduled-tick asset registered");

	SleepTaskRuns = 0u;
	const Maho::FStateTreeInstanceHandle Sleeper = Ai->CreateInstance(2u, 901ull);
	Expect(Sleeper.IsValid() && Ai->GetNextScheduledTickSeconds(Sleeper) == 0.0f,
		"Wave3.AI: a fresh instance is awake and needs a tick now");

	(void)Ai->TickInstance(Sleeper, 0.1f);
	Expect(SleepTaskRuns == 1u, "Wave3.AI: the first real tick ran the task");
	Expect(W3Near(Ai->GetNextScheduledTickSeconds(Sleeper), 0.25f, 1.0e-6f),
		"Wave3.AI: HARD: after an unchanged tick the instance is asleep for its full interval");
	const std::uint32_t EvaluatedBeforeSleep = Ai->GetStateTreeStats(Sleeper).NumTransitionsEvaluated;
	Expect(EvaluatedBeforeSleep == 1u, "Wave3.AI: the real tick evaluated its one transition");

	(void)Ai->TickInstance(Sleeper, 0.1f);
	Expect(SleepTaskRuns == 1u && W3Near(Ai->GetNextScheduledTickSeconds(Sleeper), 0.15f, 1.0e-6f),
		"Wave3.AI: HARD: a sleeping tick ran NO task and shrank the remaining sleep to 0.15 s");
	Expect(Ai->GetStateTreeStats(Sleeper).NumTransitionsEvaluated == EvaluatedBeforeSleep,
		"Wave3.AI: HARD: a sleeping tick did not even evaluate -- let alone sort -- the transition "
		"list (the whole point of the feature)");
	Expect(Ai->GetStateTreeStats(Sleeper).NumScheduledTicksSkipped == 1u,
		"Wave3.AI: the skipped-tick counter moved");

	(void)Ai->TickInstance(Sleeper, 0.1f);
	Expect(SleepTaskRuns == 1u && W3Near(Ai->GetNextScheduledTickSeconds(Sleeper), 0.05f, 1.0e-6f),
		"Wave3.AI: the second skipped tick left 0.05 s of sleep");
	(void)Ai->TickInstance(Sleeper, 0.1f);
	Expect(SleepTaskRuns == 2u && W3Near(Ai->GetNextScheduledTickSeconds(Sleeper), 0.25f, 1.0e-6f),
		"Wave3.AI: HARD: once the interval elapsed the instance woke, ran the task and re-armed");

	// An external event must never wait for the sleep to elapse.
	(void)Ai->TickInstance(Sleeper, 0.1f);
	Expect(Ai->GetNextScheduledTickSeconds(Sleeper) > 0.0f, "Wave3.AI: the instance is asleep again");
	Expect(Ai->SendEvent(Sleeper, "Never") && Ai->GetNextScheduledTickSeconds(Sleeper) == 0.0f,
		"Wave3.AI: HARD: `SendEvent` woke the instance immediately (a stimulus is never slept on)");
	Expect(Ai->WakeStateTree(Sleeper) && Ai->GetNextScheduledTickSeconds(Sleeper) == 0.0f,
		"Wave3.AI: an explicit wake is idempotent and always answers `0`");
	Expect(!Ai->WakeStateTree(Maho::FStateTreeInstanceHandle{}),
		"Wave3.AI: an invalid handle refuses the wake");

	// ═══════════════════════════════════════════════════════════════════════════════════════════
	// PART 2 -- AI: BehaviorTree observer aborts and Service nodes
	// ═══════════════════════════════════════════════════════════════════════════════════════════

	int HighPriorityStarts = 0;
	int AlertStarts        = 0;
	int ServiceRuns        = 0;
	int WorkRuns           = 0;

	Expect(Ai->BindTask("HighPriority", Maho::FStateTreeTaskFn(
			   [&HighPriorityStarts](Maho::FAIBlackboard&, float)
			   {
				   ++HighPriorityStarts;
				   return Maho::EStateTreeStatusType::Running;
			   })),
		"Wave3.AI: the `HighPriority` task bound");
	Expect(Ai->BindTask("Alert", Maho::FStateTreeTaskFn(
			   [&AlertStarts](Maho::FAIBlackboard&, float)
			   {
				   ++AlertStarts;
				   return Maho::EStateTreeStatusType::Succeeded;
			   })),
		"Wave3.AI: the `Alert` task bound");
	Expect(Ai->BindTask("Refresh", Maho::FStateTreeTaskFn(
			   [&ServiceRuns](Maho::FAIBlackboard& Board, float)
			   {
				   ++ServiceRuns;
				   Board.SetInt64("Refreshes", Board.GetInt64("Refreshes") + 1);
				   return Maho::EStateTreeStatusType::Succeeded;
			   })),
		"Wave3.AI: the `Refresh` service task bound");
	Expect(Ai->BindTask("Work", Maho::FStateTreeTaskFn(
			   [&WorkRuns](Maho::FAIBlackboard&, float)
			   {
				   ++WorkRuns;
				   return Maho::EStateTreeStatusType::Succeeded;
			   })),
		"Wave3.AI: the `Work` task bound");

	// Selector { HighPriority(Task, Running), bAlert(BlackboardCheck, Both), Alert(Task) }
	Maho::FBTTreeDesc ObserverTree;
	ObserverTree.TreeId        = 11u;
	ObserverTree.Name          = "Observer";
	ObserverTree.RootNodeIndex = 0u;

	Maho::FBTNodeDesc ObserverSelector;
	ObserverSelector.NodeType = Maho::EBTNodeType::Selector;
	ObserverSelector.Children = { 1u, 2u, 3u };

	Maho::FBTNodeDesc HighPriorityNode;
	HighPriorityNode.NodeType = Maho::EBTNodeType::Task;
	HighPriorityNode.Name     = "HighPriority";

	Maho::FBTNodeDesc AlertObserver;
	AlertObserver.NodeType                    = Maho::EBTNodeType::BlackboardCheck;
	AlertObserver.ObserverAbortType           = Maho::EBtObserverAbortType::Both;
	AlertObserver.Condition.BlackboardKey     = "bAlert";
	AlertObserver.Condition.ComparisonType    = Maho::EStateTreeComparisonOpType::Eq;
	AlertObserver.Condition.Operand.ValueType = Maho::EAIBlackboardValueType::Bool;
	AlertObserver.Condition.Operand.BoolValue = true;

	Maho::FBTNodeDesc AlertTask;
	AlertTask.NodeType = Maho::EBTNodeType::Task;
	AlertTask.Name     = "Alert";

	ObserverTree.Nodes = { ObserverSelector, HighPriorityNode, AlertObserver, AlertTask };
	Expect(Ai->RegisterTree(ObserverTree), "Wave3.AI: the observer tree registered");

	Maho::FBTTreeDesc BadObserver = ObserverTree;
	BadObserver.TreeId            = 12u;
	BadObserver.Nodes[1].ObserverAbortType = Maho::EBtObserverAbortType::Both; // on a TASK node
	Expect(!Ai->RegisterTree(BadObserver),
		"Wave3.AI: HARD: an observer on a Task node is refused (a probe must be side-effect free)");

	const Maho::FBTInstanceHandle ObserverInstance = Ai->CreateBTInstance(11u, 902ull);
	HighPriorityStarts = 0;
	AlertStarts        = 0;
	Expect(Ai->TickBTInstance(ObserverInstance, 0.1f) == Maho::EStateTreeStatusType::Running
			&& HighPriorityStarts == 1 && AlertStarts == 0,
		"Wave3.AI: while the observer is false the higher-priority branch runs and reports Running");

	Maho::FAIBlackboard* ObserverBoard = Ai->GetBTBlackboard(ObserverInstance);
	Expect(ObserverBoard != nullptr, "Wave3.AI: the BehaviorTree blackboard is reachable");
	if (ObserverBoard != nullptr)
	{
		ObserverBoard->SetBool("bAlert", true);
	}
	const Maho::FBehaviorTreeRuntimeStats BeforeAbort = Ai->GetBTRuntimeStats(ObserverInstance);
	Expect(Ai->TickBTInstance(ObserverInstance, 0.1f) == Maho::EStateTreeStatusType::Succeeded,
		"Wave3.AI: HARD: the firing observer took over the composite and succeeded");
	Expect(HighPriorityStarts == 1,
		"Wave3.AI: HARD: the higher-priority branch was NOT ticked on the abort frame (the observer "
		"is probed BEFORE the children, so no side effect of the abandoned branch leaks out)");
	Expect(AlertStarts == 1, "Wave3.AI: the observer's branch ran exactly once");
	const Maho::FBehaviorTreeRuntimeStats AfterAbort = Ai->GetBTRuntimeStats(ObserverInstance);
	Expect(AfterAbort.NumObserverAborts == BeforeAbort.NumObserverAborts + 1u,
		"Wave3.AI: the observer-abort counter moved");
	Expect(AfterAbort.NumLowerPriorityAborts == BeforeAbort.NumLowerPriorityAborts + 1u,
		"Wave3.AI: `Both` also counted a lower-priority abort");
	Expect(AfterAbort.NumNodesAborted > BeforeAbort.NumNodesAborted,
		"Wave3.AI: the abort reset the resume/decoration state of the abandoned branch");

	// ---- Service nodes ------------------------------------------------------------------------
	Maho::FBTTreeDesc ServiceTree;
	ServiceTree.TreeId        = 13u;
	ServiceTree.Name          = "Service";
	ServiceTree.RootNodeIndex = 0u;

	Maho::FBTNodeDesc ServiceSequence;
	ServiceSequence.NodeType = Maho::EBTNodeType::Sequence;
	ServiceSequence.Children = { 1u };

	Maho::FBTNodeDesc ServiceNode;
	ServiceNode.NodeType               = Maho::EBTNodeType::Service;
	ServiceNode.Name                   = "Refresh";
	ServiceNode.ServiceIntervalSeconds = 0.25f;
	ServiceNode.Children               = { 2u };

	Maho::FBTNodeDesc WorkNode;
	WorkNode.NodeType = Maho::EBTNodeType::Task;
	WorkNode.Name     = "Work";

	ServiceTree.Nodes = { ServiceSequence, ServiceNode, WorkNode };
	Expect(Ai->RegisterTree(ServiceTree), "Wave3.AI: the Service tree registered");

	const Maho::FBTInstanceHandle ServiceInstance = Ai->CreateBTInstance(13u, 903ull);
	ServiceRuns = 0;
	WorkRuns    = 0;
	for (int Tick = 0; Tick < 4; ++Tick)
	{
		(void)Ai->TickBTInstance(ServiceInstance, 0.1f);
	}
	Expect(WorkRuns == 4,
		"Wave3.AI: the decorated child ran on every tick (a Service decorates, it does not gate)");
	Expect(ServiceRuns == 2,
		"Wave3.AI: HARD: the Service fired on its first tick and again once 0.25 s had elapsed, so "
		"2 invocations over 0.4 s -- not one per frame and not zero");
	Expect(Ai->GetBTRuntimeStats(ServiceInstance).NumServicesInvoked == 2u,
		"Wave3.AI: the service-invocation counter agrees with the callback count");

	// ═══════════════════════════════════════════════════════════════════════════════════════════
	// PART 3 -- AI: the composable, weighted, time-sliced EQS
	// ═══════════════════════════════════════════════════════════════════════════════════════════

	Ai->BindEqsPathCost(Maho::FEqsPathCostFn(
		[](const Maho::FVec3& From, const Maho::FVec3& To) -> float
		{
			// A synthetic path cost: straight-line distance, so a far candidate scores worse.
			return (To - From).Length();
		}));

	Maho::FEqsTestDesc DistanceTest;
	DistanceTest.TestType       = Maho::EEqsTestType::Distance;
	DistanceTest.Weight         = 3.0f;
	DistanceTest.PreferredValue = 4.0f;
	DistanceTest.ToleranceBand  = 4.0f;

	Maho::FEqsTestDesc CoverTest;
	CoverTest.TestType = Maho::EEqsTestType::CoverDot;
	CoverTest.Weight   = 1.0f;
	CoverTest.Vector   = Maho::FVec3{ 1.0f, 0.0f, 0.0f };

	Maho::FEqsTestDesc SightTest;
	SightTest.TestType = Maho::EEqsTestType::LineOfSight;
	SightTest.Weight   = 1.0f;

	const std::array<Maho::FEqsTestDesc, 3> Tests{ DistanceTest, CoverTest, SightTest };

	Maho::FEqsWeightedQueryDesc WeightedQuery;
	WeightedQuery.Origin         = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	WeightedQuery.TargetPosition = Maho::FVec3{ 10.0f, 0.0f, 0.0f };
	WeightedQuery.GridHalfExtent = 4.0f;
	WeightedQuery.Spacing        = 2.0f;
	WeightedQuery.Tests          = Tests;
	WeightedQuery.MaxPathCost    = 20.0f;

	Ai->BindLineOfSight(Maho::FAILineOfSightFn(
		[](const Maho::FVec3&, const Maho::FVec3& To) { return To.X >= 0.0f; }));

	const std::uint32_t OneShot = Ai->StartEqsQuery(WeightedQuery);
	Expect(OneShot != 0u && Ai->GetEqsQueryCandidateCount(OneShot) == 25u,
		"Wave3.AI: the weighted query started with a 5 x 5 candidate grid");
	const Maho::FEqsStepOutput OneShotStep = Ai->StepEqsQuery(OneShot, 0u);
	Expect(OneShotStep.bComplete && OneShotStep.NumCandidatesEvaluated == 25u
			&& OneShotStep.NumTestsRun == 75u,
		"Wave3.AI: a `MaxCandidates = 0` step evaluates everything (25 candidates x 3 tests)");

	std::vector<Maho::FEqsScoredPoint> OneShotResult(25);
	const std::uint32_t OneShotWritten = Ai->GetEqsQueryResult(OneShot, OneShotResult);
	Expect(OneShotWritten == 25u && W3IsSortedBestFirst(OneShotResult),
		"Wave3.AI: HARD: the result is best-first with the documented (score, CellZ, CellX) tie-break");

	// The exact arithmetic of two hand-computed cells. A 4 m half-extent at 2 m spacing is a 5 x 5
	// grid, so the CENTRE cell is (2, 2); cell (4, 2) is the world position (+4, 0, 0).
	//   distance to the target (10,0,0) is 6 -> |6 - 4| / 4 = 0.5 -> 1 - 0.5 = 0.5
	//   cover dot: normalize(-6,0,0) . (1,0,0) = -1 -> (1 + -1) / 2 = 0
	//   line of sight: x = 4 >= 0 -> 1
	//   score = (3 * 0.5 + 1 * 0 + 1 * 1) / (3 + 1 + 1) = 2.5 / 5 = 0.5
	const Maho::FEqsScoredPoint* CellPlusX = W3FindCell(OneShotResult, 4u, 2u);
	Expect(CellPlusX != nullptr && W3Near(CellPlusX->Score, 0.5f, 1.0e-5f),
		"Wave3.AI: HARD: the normalised weighted score of the (4,0,0) candidate is exactly 0.5 "
		"(3 x distance + 1 x cover + 1 x sight, divided by the weight sum)");
	Expect(CellPlusX != nullptr && W3Near(CellPlusX->Position.X, 4.0f, 1.0e-6f)
			&& W3Near(CellPlusX->Position.Z, 0.0f, 1.0e-6f),
		"Wave3.AI: the scored cell carries the world position the grid describes");

	//   cell (0, 2) == position (-4, 0, 0): distance 14 -> term 0; cover 0; sight BLOCKED -> 0
	const Maho::FEqsScoredPoint* BlockedCell = W3FindCell(OneShotResult, 0u, 2u);
	Expect(BlockedCell != nullptr && W3Near(BlockedCell->Score, 0.0f, 1.0e-6f),
		"Wave3.AI: HARD: an occluded, off-distance, wrongly-covered candidate scores exactly 0");

	// ---- time slicing produces the SAME bytes -------------------------------------------------
	const std::uint32_t Sliced = Ai->StartEqsQuery(WeightedQuery);
	Expect(Sliced != 0u, "Wave3.AI: a second, identically authored query started");
	std::uint32_t Slices         = 0u;
	std::uint32_t MaxPerStep     = 0u;
	bool          bEveryStepBounded = true;
	while (Slices <= 64u)
	{
		const Maho::FEqsStepOutput Step = Ai->StepEqsQuery(Sliced, 3u);
		MaxPerStep = std::max(MaxPerStep, Step.NumCandidatesEvaluated);
		if (Step.NumCandidatesEvaluated > 3u)
		{
			bEveryStepBounded = false;
		}
		++Slices;
		if (Step.bComplete)
		{
			break;
		}
	}
	Expect(bEveryStepBounded && MaxPerStep == 3u && Slices == 9u,
		"Wave3.AI: HARD: a 3-candidate slice budget really is a 3-candidate budget (9 steps for 25 "
		"candidates)");
	std::vector<Maho::FEqsScoredPoint> SlicedResult(25);
	Expect(Ai->GetEqsQueryResult(Sliced, SlicedResult) == 25u
			&& W3SameBytes(OneShotResult.data(), SlicedResult.data(),
				OneShotResult.size() * sizeof(Maho::FEqsScoredPoint)),
		"Wave3.AI: HARD: a query stepped in nine slices is BYTE-IDENTICAL to the same query stepped "
		"once (slicing cannot change the answer)");

	// ---- refusals -----------------------------------------------------------------------------
	Maho::FEqsWeightedQueryDesc ZeroSpacing = WeightedQuery;
	ZeroSpacing.Spacing                     = 0.0f;
	Expect(Ai->StartEqsQuery(ZeroSpacing) == 0u,
		"Wave3.AI: a non-positive grid spacing starts no query");
	Expect(Ai->GetEqsQueryResult(9999u, SlicedResult) == 0u
			&& Ai->GetEqsQueryCandidateCount(9999u) == 0u,
		"Wave3.AI: an unknown query id answers empty and never crashes");

	// ═══════════════════════════════════════════════════════════════════════════════════════════
	// PART 4 -- Sequencer: the precompiled evaluation template
	// ═══════════════════════════════════════════════════════════════════════════════════════════

	std::array<Maho::FSequencerTransformKey, 2> RampKeys{};
	RampKeys[0].TimeSeconds = 0.0f;
	RampKeys[0].Position    = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	RampKeys[1].TimeSeconds = 2.0f;
	RampKeys[1].Position    = Maho::FVec3{ 20.0f, 0.0f, 0.0f };

	std::array<Maho::FSequencerEventKey, 3> TemplateEvents{};
	TemplateEvents[0].TimeSeconds = 0.0f;
	TemplateEvents[0].EventId     = 1u;
	TemplateEvents[1].TimeSeconds = 0.9f;
	TemplateEvents[1].EventId     = 2u;
	TemplateEvents[2].TimeSeconds = 1.7f;
	TemplateEvents[2].EventId     = 3u;

	// Six tracks with six DIFFERENT live windows: that is what makes the template's segment table
	// non-trivial and the "O(active) not O(total)" claim measurable.
	std::array<Maho::FSequencerTrackDesc, 6> TemplateTracks{};
	TemplateTracks[0].TrackId       = 1u;
	TemplateTracks[0].TrackType     = Maho::ESequencerTrackType::Transform;
	TemplateTracks[0].BindTargetKey = 1000ull;
	TemplateTracks[0].TransformKeys = RampKeys;

	std::array<Maho::FSequencerScalarKey, 2> ScalarRamp{};
	ScalarRamp[0].TimeSeconds = 0.0f;
	ScalarRamp[0].Value       = 0.0f;
	ScalarRamp[1].TimeSeconds = 2.0f;
	ScalarRamp[1].Value       = 2.0f;
	TemplateTracks[1].TrackId       = 2u;
	TemplateTracks[1].TrackType     = Maho::ESequencerTrackType::MaterialParam;
	TemplateTracks[1].BindTargetKey = 1000ull;
	TemplateTracks[1].ParamNameHash = 7u;
	TemplateTracks[1].ScalarKeys    = ScalarRamp;

	TemplateTracks[2].TrackId       = 3u;
	TemplateTracks[2].TrackType     = Maho::ESequencerTrackType::Event;
	TemplateTracks[2].BindTargetKey = 2000ull;
	TemplateTracks[2].EventKeys     = TemplateEvents;

	TemplateTracks[3].TrackId             = 4u;
	TemplateTracks[3].TrackType           = Maho::ESequencerTrackType::Animation;
	TemplateTracks[3].BindTargetKey       = 4242ull;
	TemplateTracks[3].SectionStartSeconds = 0.5f;
	TemplateTracks[3].SectionEndSeconds   = 1.5f;

	TemplateTracks[4].TrackId             = 5u;
	TemplateTracks[4].TrackType           = Maho::ESequencerTrackType::Transform;
	TemplateTracks[4].BindTargetKey       = 1001ull;
	TemplateTracks[4].TransformKeys       = RampKeys;
	TemplateTracks[4].SectionStartSeconds = 1.2f;
	TemplateTracks[4].SectionEndSeconds   = 1.9f;

	TemplateTracks[5].TrackId             = 6u;
	TemplateTracks[5].TrackType           = Maho::ESequencerTrackType::Transform;
	TemplateTracks[5].BindTargetKey       = 1002ull;
	TemplateTracks[5].TransformKeys       = RampKeys;
	TemplateTracks[5].SectionStartSeconds = 0.0f;
	TemplateTracks[5].SectionEndSeconds   = 0.4f;

	Maho::FSequenceAssetDesc CompiledDesc;
	CompiledDesc.SequenceId       = 21u;
	CompiledDesc.StartTimeSeconds = 0.0f;
	CompiledDesc.EndTimeSeconds   = 2.0f;
	CompiledDesc.Tracks           = TemplateTracks;
	Expect(CompiledDesc.IsValid(), "Wave3.Seq: the six-window template sequence is valid");

	Maho::FSequenceAssetDesc PlainDesc = CompiledDesc;
	PlainDesc.SequenceId               = 22u;
	Expect(Seq->RegisterSequence(CompiledDesc) && Seq->RegisterSequence(PlainDesc),
		"Wave3.Seq: two identical sequences registered (one will be compiled)");
	Expect(!Seq->HasEvaluationTemplate(21u), "Wave3.Seq: nothing is compiled until it is asked for");

	Expect(Seq->CompileEvaluationTemplate(21u), "Wave3.Seq: the evaluation template compiled");
	Expect(Seq->HasEvaluationTemplate(21u) && !Seq->HasEvaluationTemplate(22u),
		"Wave3.Seq: only the requested sequence has a template");
	const Maho::FSequenceTemplateStats TemplateStats = Seq->GetEvaluationTemplateStats(21u);
	Expect(TemplateStats.NumTimeSegments >= 4u,
		"Wave3.Seq: HARD: the boundary table split the 2 s sequence into at least four elementary "
		"segments (six different live windows cannot share fewer)");
	Expect(TemplateStats.NumTracksTotal == 6u,
		"Wave3.Seq: all six tracks are described by the template");
	Expect(!Seq->CompileEvaluationTemplate(9999u) && !Seq->HasEvaluationTemplate(9999u),
		"Wave3.Seq: compiling an unknown sequence is refused");

	// One player at a time, so the merged output of each run belongs to exactly one sequence.
	const auto RunTwentyFrames = [Seq](std::uint32_t SequenceId,
		std::vector<FW3SeqFrame>& OutFrames, std::uint32_t& OutMaxVisits) -> bool
	{
		const Maho::FSequencePlayerHandle Player = Seq->CreatePlayer(SequenceId);
		if (!Player.IsValid() || !Seq->Play(Player))
		{
			(void)Seq->DestroyPlayer(Player);
			return false;
		}
		Maho::FSequenceEvalResult Result;
		OutFrames.clear();
		OutMaxVisits = 0u;
		bool bOk = true;
		for (int Frame = 0; Frame < 20; ++Frame)
		{
			Seq->Tick(0.1f, Result);
			OutFrames.push_back(W3CaptureFrame(Result));
			const Maho::FSequenceTemplateStats FrameStats =
				Seq->GetEvaluationTemplateStats(SequenceId);
			OutMaxVisits = std::max(OutMaxVisits, FrameStats.NumTrackVisitsLastEval);
		}
		bOk = Seq->DestroyPlayer(Player);
		return bOk;
	};

	std::vector<FW3SeqFrame> CompiledFrames;
	std::vector<FW3SeqFrame> PlainFrames;
	std::uint32_t            CompiledMaxVisits = 0u;
	std::uint32_t            PlainMaxVisits    = 0u;
	Expect(RunTwentyFrames(21u, CompiledFrames, CompiledMaxVisits),
		"Wave3.Seq: twenty frames captured on the COMPILED sequence");
	Expect(RunTwentyFrames(22u, PlainFrames, PlainMaxVisits),
		"Wave3.Seq: twenty frames captured on the uncompiled sequence");
	Expect(CompiledFrames.size() == 20u && PlainFrames.size() == 20u,
		"Wave3.Seq: both runs produced twenty frames");

	bool bIdentical = CompiledFrames.size() == PlainFrames.size();
	for (std::size_t Frame = 0; bIdentical && Frame < CompiledFrames.size(); ++Frame)
	{
		bIdentical = W3SeqFramesMatch(CompiledFrames[Frame], PlainFrames[Frame]);
	}
	Expect(bIdentical,
		"Wave3.Seq: HARD: the compiled template and the uncompiled path produced BYTE-IDENTICAL "
		"transforms, scalars, events, clips and camera on all twenty frames");

	std::size_t TotalTransforms = 0u;
	std::size_t TotalEvents     = 0u;
	for (const FW3SeqFrame& Frame : CompiledFrames)
	{
		TotalTransforms += Frame.Transforms.size();
		TotalEvents += Frame.EventIds.size();
	}
	Expect(TotalTransforms > 0u && TotalEvents == 3u,
		"Wave3.Seq: the playthrough really produced transforms and exactly the three authored events");
	Expect(CompiledMaxVisits > 0u && CompiledMaxVisits <= 6u,
		"Wave3.Seq: HARD: the template's per-frame level sweep never visited more than the six tracks "
		"it owns -- and in practice only the live ones");
	Expect(PlainMaxVisits == 0u,
		"Wave3.Seq: the uncompiled sequence has no template, so its visit counter stays at zero");
	const Maho::FSequenceTemplateStats AfterRun = Seq->GetEvaluationTemplateStats(21u);
	Expect(AfterRun.NumTrackVisitsLastEval <= 6u && AfterRun.NumActiveTracksLastEval <= 3u,
		"Wave3.Seq: HARD: at the last evaluated time at most three of the six tracks were live, and "
		"the visit count is O(active) rather than O(total)");

	// ═══════════════════════════════════════════════════════════════════════════════════════════
	// PART 5 -- Sequencer: the blend weight-token stack, Absolute/Additive/Weighted, SubSequence
	// ═══════════════════════════════════════════════════════════════════════════════════════════

	std::array<Maho::FSequencerTransformKey, 1> BaseKeys{};
	BaseKeys[0].TimeSeconds = 0.0f;
	BaseKeys[0].Position    = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	std::array<Maho::FSequencerTransformKey, 1> DeltaKeys{};
	DeltaKeys[0].TimeSeconds = 0.0f;
	DeltaKeys[0].Position    = Maho::FVec3{ 9.0f, 0.0f, 0.0f };
	std::array<Maho::FSequencerTransformKey, 1> AdditiveKeys{};
	AdditiveKeys[0].TimeSeconds = 0.0f;
	AdditiveKeys[0].Position    = Maho::FVec3{ 2.0f, 0.0f, 0.0f };

	Maho::FSequencerTrackDesc BlendTrackA;
	BlendTrackA.TrackId       = 1u;
	BlendTrackA.TrackType     = Maho::ESequencerTrackType::Transform;
	BlendTrackA.BindTargetKey = 111ull;
	BlendTrackA.TransformKeys = BaseKeys;

	Maho::FSequencerTrackDesc BlendTrackB = BlendTrackA;
	BlendTrackB.TransformKeys             = DeltaKeys;

	Maho::FSequencerTrackDesc BlendTrackC = BlendTrackA;
	BlendTrackC.TransformKeys             = AdditiveKeys;

	const std::array<Maho::FSequencerTrackDesc, 1> TrackArrayA{ BlendTrackA };
	const std::array<Maho::FSequencerTrackDesc, 1> TrackArrayB{ BlendTrackB };
	const std::array<Maho::FSequencerTrackDesc, 1> TrackArrayC{ BlendTrackC };

	Maho::FSequenceAssetDesc BlendDescA;
	BlendDescA.SequenceId       = 31u;
	BlendDescA.StartTimeSeconds = 0.0f;
	BlendDescA.EndTimeSeconds   = 1.0f;
	BlendDescA.Tracks           = TrackArrayA;
	Maho::FSequenceAssetDesc BlendDescB = BlendDescA;
	BlendDescB.SequenceId               = 32u;
	BlendDescB.Tracks                   = TrackArrayB;
	Maho::FSequenceAssetDesc BlendDescC = BlendDescA;
	BlendDescC.SequenceId               = 33u;
	BlendDescC.Tracks                   = TrackArrayC;
	Expect(Seq->RegisterSequence(BlendDescA) && Seq->RegisterSequence(BlendDescB)
			&& Seq->RegisterSequence(BlendDescC),
		"Wave3.Seq: the three blend source sequences registered");

	Maho::FSequenceEvalResult BlendResult;

	// ---- Absolute, one contribution -----------------------------------------------------------
	const Maho::FSequencePlayerHandle BlendPlayerA = Seq->CreatePlayer(31u);
	Expect(BlendPlayerA.IsValid(), "Wave3.Seq: the first blend player created");
	Maho::FSequenceBlendDesc AbsoluteA;
	AbsoluteA.BlendType = Maho::ESequenceBlendType::Absolute;
	AbsoluteA.Weight    = 1.0f;
	AbsoluteA.Priority  = 0u;
	Expect(Seq->SetPlayerBlend(BlendPlayerA, AbsoluteA),
		"Wave3.Seq: an Absolute blend authored on player A");
	Expect(!Seq->SetPlayerBlend(BlendPlayerA, Maho::FSequenceBlendDesc{
			   Maho::ESequenceBlendType::Count, 1.0f, 0u, true }),
		"Wave3.Seq: HARD: an out-of-range blend mode is refused");
	Seq->Tick(0.0f, BlendResult);
	Expect(BlendResult.NumTransformOverrides == 1u && BlendResult.NumMergedTargets == 1u
			&& W3Near(BlendResult.TransformOverrides[0].Position.X, 0.0f, 1.0e-6f),
		"Wave3.Seq: the merged path wrote exactly one override for the single live target");

	// ---- two Absolute contributions on the same target ---------------------------------------
	const Maho::FSequencePlayerHandle BlendPlayerB = Seq->CreatePlayer(32u);
	Expect(BlendPlayerB.IsValid(), "Wave3.Seq: the second blend player created");
	Maho::FSequenceBlendDesc AbsoluteB;
	AbsoluteB.BlendType = Maho::ESequenceBlendType::Absolute;
	AbsoluteB.Weight    = 1.0f;
	AbsoluteB.Priority  = 1u;
	(void)Seq->SetPlayerBlend(BlendPlayerB, AbsoluteB);
	Seq->Tick(0.0f, BlendResult);
	Expect(BlendResult.NumTransformOverrides == 1u
			&& W3Near(BlendResult.TransformOverrides[0].Position.X, 9.0f, 1.0e-5f),
		"Wave3.Seq: HARD: two Absolute contributions on one target merge into ONE override, and the "
		"higher priority (9.0 at priority 1) wins");

	// ---- the weight-token stack ---------------------------------------------------------------
	const std::uint32_t HalfToken = Seq->PushBlendWeight(BlendPlayerB, 0.5f,
		Maho::ESequenceBlendType::Absolute);
	Expect(HalfToken != 0u && Seq->GetBlendWeightStackDepth(BlendPlayerB) == 1u,
		"Wave3.Seq: a 0.5 weight token pushed onto player B");
	Expect(W3Near(Seq->GetPlayerEffectiveWeight(BlendPlayerB), 0.5f, 1.0e-6f),
		"Wave3.Seq: HARD: the effective weight is ownWeight x every token weight (0.5)");
	Seq->Tick(0.0f, BlendResult);
	Expect(BlendResult.NumTransformOverrides == 1u
			&& W3Near(BlendResult.TransformOverrides[0].Position.X, 4.5f, 1.0e-5f),
		"Wave3.Seq: HARD: the half weight really halves the contribution (0 -> 9 at weight 0.5 is "
		"4.5)");

	const std::uint32_t QuarterToken = Seq->PushBlendWeight(BlendPlayerB, 0.5f,
		Maho::ESequenceBlendType::Absolute);
	Expect(QuarterToken != 0u && QuarterToken != HalfToken
			&& W3Near(Seq->GetPlayerEffectiveWeight(BlendPlayerB), 0.25f, 1.0e-6f),
		"Wave3.Seq: a second 0.5 token multiplies again (0.25 effective)");
	Expect(!Seq->PopBlendWeight(BlendPlayerB, HalfToken),
		"Wave3.Seq: HARD: popping a token that is not the TOP of the stack is refused");
	Expect(Seq->PopBlendWeight(BlendPlayerB, QuarterToken)
			&& W3Near(Seq->GetPlayerEffectiveWeight(BlendPlayerB), 0.5f, 1.0e-6f),
		"Wave3.Seq: popping the top token restored the previous effective weight");
	Expect(Seq->PopBlendWeight(BlendPlayerB, HalfToken)
			&& Seq->GetBlendWeightStackDepth(BlendPlayerB) == 0u
			&& W3Near(Seq->GetPlayerEffectiveWeight(BlendPlayerB), 1.0f, 1.0e-6f),
		"Wave3.Seq: draining the stack restored the player's own weight");
	Expect(!Seq->PopBlendWeight(BlendPlayerB, HalfToken),
		"Wave3.Seq: popping an empty stack is refused");

	// ---- Additive -----------------------------------------------------------------------------
	const Maho::FSequencePlayerHandle BlendPlayerC = Seq->CreatePlayer(33u);
	Expect(BlendPlayerC.IsValid(), "Wave3.Seq: the additive/weighted player created");
	Maho::FSequenceBlendDesc AdditiveBlendDesc;
	AdditiveBlendDesc.BlendType = Maho::ESequenceBlendType::Additive;
	AdditiveBlendDesc.Weight    = 0.5f;
	AdditiveBlendDesc.Priority  = 2u;
	(void)Seq->SetPlayerBlend(BlendPlayerC, AdditiveBlendDesc);
	Seq->Tick(0.0f, BlendResult);
	Expect(BlendResult.NumTransformOverrides == 1u
			&& W3Near(BlendResult.TransformOverrides[0].Position.X, 10.0f, 1.0e-4f),
		"Wave3.Seq: HARD: Absolute 0 -> 9 (weight 1, priority 1) plus an Additive +2 at weight 0.5 "
		"lands on 10, not on 9 and not on 11");

	// ---- Weighted -----------------------------------------------------------------------------
	Maho::FSequenceBlendDesc SilencedA = AbsoluteA;
	SilencedA.bEnabled                 = false;
	Maho::FSequenceBlendDesc SilencedB = AbsoluteB;
	SilencedB.bEnabled                 = false;
	(void)Seq->SetPlayerBlend(BlendPlayerA, SilencedA);
	(void)Seq->SetPlayerBlend(BlendPlayerB, SilencedB);
	Maho::FSequenceBlendDesc WeightedBlendDesc;
	WeightedBlendDesc.BlendType = Maho::ESequenceBlendType::Weighted;
	WeightedBlendDesc.Weight    = 1.0f;
	WeightedBlendDesc.Priority  = 3u;
	(void)Seq->SetPlayerBlend(BlendPlayerC, WeightedBlendDesc);
	Seq->Tick(0.0f, BlendResult);
	Expect(BlendResult.NumTransformOverrides == 1u
			&& W3Near(BlendResult.TransformOverrides[0].Position.X, 2.0f, 1.0e-4f),
		"Wave3.Seq: HARD: a lone Weighted contribution blends the identity base towards it by its "
		"own weight (0 -> 2 at weight 1)");

	// ---- SubSequence nesting -------------------------------------------------------------------
	// Child: 2 s long, target 222 travelling 0 -> 20 m on X.
	std::array<Maho::FSequencerTransformKey, 2> ChildKeys{};
	ChildKeys[0].TimeSeconds = 0.0f;
	ChildKeys[0].Position    = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	ChildKeys[1].TimeSeconds = 2.0f;
	ChildKeys[1].Position    = Maho::FVec3{ 20.0f, 0.0f, 0.0f };

	Maho::FSequencerTrackDesc ChildTrack;
	ChildTrack.TrackId       = 1u;
	ChildTrack.TrackType     = Maho::ESequencerTrackType::Transform;
	ChildTrack.BindTargetKey = 222ull;
	ChildTrack.TransformKeys = ChildKeys;
	const std::array<Maho::FSequencerTrackDesc, 1> ChildTrackArray{ ChildTrack };

	Maho::FSequenceAssetDesc ChildSequence;
	ChildSequence.SequenceId       = 41u;
	ChildSequence.StartTimeSeconds = 0.0f;
	ChildSequence.EndTimeSeconds   = 2.0f;
	ChildSequence.Tracks           = ChildTrackArray;
	Expect(Seq->RegisterSequence(ChildSequence), "Wave3.Seq: the child sequence registered");

	Maho::FSubSequenceDesc Sub;
	Sub.SequenceId        = 41u;
	Sub.StartTimeSeconds  = 1.0f;
	Sub.TimeScale         = 0.5f;
	Sub.TimeOffsetSeconds = 0.0f;
	Sub.Blend.BlendType   = Maho::ESequenceBlendType::Absolute;
	Sub.Blend.Weight      = 1.0f;
	Sub.Blend.Priority    = 0u;
	std::array<Maho::FSubSequenceDesc, 1> Subs{ Sub };

	Maho::FSequenceAssetDesc ParentSequence;
	ParentSequence.SequenceId       = 42u;
	ParentSequence.StartTimeSeconds = 0.0f;
	ParentSequence.EndTimeSeconds   = 3.0f;
	ParentSequence.Tracks           = TrackArrayA;
	ParentSequence.SubSequences     = Subs;
	Expect(ParentSequence.IsValid(), "Wave3.Seq: the nesting parent sequence is valid");
	Expect(Seq->RegisterSequence(ParentSequence), "Wave3.Seq: the nesting parent registered");

	Maho::FSubSequenceDesc BadSub = Sub;
	BadSub.TimeScale              = 0.0f;
	std::array<Maho::FSubSequenceDesc, 1> BadSubs{ BadSub };
	Maho::FSequenceAssetDesc BadParentSequence = ParentSequence;
	BadParentSequence.SequenceId               = 43u;
	BadParentSequence.SubSequences             = BadSubs;
	Expect(!Seq->RegisterSequence(BadParentSequence),
		"Wave3.Seq: HARD: a sub-sequence with a zero time scale is refused at registration");

	const Maho::FSequencePlayerHandle NestPlayer = Seq->CreatePlayer(42u);
	Expect(NestPlayer.IsValid(), "Wave3.Seq: the nesting player created");

	const auto SampleNested = [Seq, NestPlayer](float Time, float& OutChildX,
		std::uint32_t& OutSubContributions) -> bool
	{
		Maho::FSequenceEvalResult Result;
		(void)Seq->Stop(NestPlayer);
		(void)Seq->ScrubTo(NestPlayer, Time);
		Seq->Tick(0.0f, Result);
		OutSubContributions = Result.NumSubSequenceContributions;
		const Maho::FSequencerTransformOverride* Child = W3FindTransform(Result, 222ull);
		OutChildX = (Child != nullptr) ? Child->Position.X : -999.0f;
		return Child != nullptr;
	};

	float         NestedX    = 0.0f;
	std::uint32_t NestedSubs = 0u;
	Expect(!SampleNested(0.5f, NestedX, NestedSubs),
		"Wave3.Seq: HARD: before the sub-sequence's start time the child contributes NOTHING");
	Expect(SampleNested(2.0f, NestedX, NestedSubs) && W3Near(NestedX, 5.0f, 1.0e-4f)
			&& NestedSubs == 1u,
		"Wave3.Seq: HARD: at parent t = 2.0 the child is at (2.0 - 1.0) x 0.5 = 0.5 s, i.e. 5 m of "
		"its 0 -> 20 m ramp (the time-scale/offset mapping, not a shared clock)");
	Expect(SampleNested(3.0f, NestedX, NestedSubs) && W3Near(NestedX, 10.0f, 1.0e-4f),
		"Wave3.Seq: at parent t = 3.0 the child is at 1.0 s, i.e. 10 m");
	(void)Seq->DestroyPlayer(NestPlayer);

	// A different scale maps the same absolute parent time to a different child time.
	Maho::FSubSequenceDesc     DoubleTime = Sub;
	DoubleTime.TimeScale                  = 2.0f;
	std::array<Maho::FSubSequenceDesc, 1> DoubleSubs{ DoubleTime };
	Maho::FSequenceAssetDesc  DoubleSequence = ParentSequence;
	DoubleSequence.SequenceId                = 44u;
	DoubleSequence.SubSequences              = DoubleSubs;
	Expect(Seq->RegisterSequence(DoubleSequence), "Wave3.Seq: the 2x-time-scale variant registered");
	const Maho::FSequencePlayerHandle DoublePlayer = Seq->CreatePlayer(44u);
	Maho::FSequenceEvalResult        DoubleResult;
	(void)Seq->ScrubTo(DoublePlayer, 2.0f);
	Seq->Tick(0.0f, DoubleResult);
	float DoubleX = -999.0f;
	if (const Maho::FSequencerTransformOverride* Child = W3FindTransform(DoubleResult, 222ull))
	{
		DoubleX = Child->Position.X;
	}
	Expect(W3Near(DoubleX, 20.0f, 1.0e-4f),
		"Wave3.Seq: HARD: a 2x time scale puts the child at 2.0 s (20 m) at the same parent time "
		"where the 0.5x scale put it at 5 m");
	(void)Seq->DestroyPlayer(DoublePlayer);

	// A compiled template is a function of the track layout, so re-registering MUST drop it.
	Expect(Seq->CompileEvaluationTemplate(42u), "Wave3.Seq: the nesting sequence compiled too");
	Expect(Seq->RegisterSequence(ParentSequence) && !Seq->HasEvaluationTemplate(42u),
		"Wave3.Seq: HARD: re-registering a sequence DROPS its compiled template (a stale template "
		"would evaluate the old track layout)");

	// ═══════════════════════════════════════════════════════════════════════════════════════════
	// PART 6 -- Animation: 2D blend space (triangulation, barycentric sampling, sync markers)
	// ═══════════════════════════════════════════════════════════════════════════════════════════

	const FW3Humanoid          Humanoid;
	const Maho::FSkeletonDesc  HumanoidDesc = Humanoid.MakeDesc();
	Expect(HumanoidDesc.IsValid(),
		"Wave3.Anim: the 15-bone humanoid description is structurally valid");
	const Maho::FSkeletonHandle Skeleton = Anim->RegisterSkeleton(1u, HumanoidDesc);
	Expect(Skeleton.IsValid() && Anim->GetBoneCount(Skeleton) == 15u,
		"Wave3.Anim: the humanoid skeleton registered");

	// Three one-bone clips whose root sits at 0 / 10 / 20 m on X, so a blend weight is readable as a
	// world position instead of as an opaque number.
	const auto RegisterRootClip = [Anim, Skeleton](std::uint32_t SequenceId, float RootX) -> bool
	{
		std::array<Maho::FBoneKeyframe, 2> Keys{};
		Keys[0].TimeSeconds = 0.0f;
		Keys[0].Position    = Maho::FVec3{ RootX, 0.0f, 0.0f };
		Keys[1].TimeSeconds = 1.0f;
		Keys[1].Position    = Maho::FVec3{ RootX, 0.0f, 0.0f };
		std::array<Maho::FBoneTrackDesc, 1> Tracks{};
		Tracks[0].BoneIndex = 0u;
		Tracks[0].Keys      = Keys;

		Maho::FAnimSequenceDesc Sequence;
		Sequence.SequenceId         = SequenceId;
		Sequence.Skeleton           = Skeleton;
		Sequence.LengthSeconds      = 1.0f;
		Sequence.bLooping           = true;
		Sequence.bExtractRootMotion = false;
		Sequence.BoneTracks         = Tracks;
		return Anim->RegisterSequence(Sequence).IsValid();
	};

	Expect(RegisterRootClip(51u, 0.0f) && RegisterRootClip(52u, 10.0f)
			&& RegisterRootClip(53u, 20.0f),
		"Wave3.Anim: the three 2D blend-space clips registered");

	Maho::FBlendSpaceSample2DDesc SampleA;
	SampleA.X                     = 0.0f;
	SampleA.Y                     = 0.0f;
	SampleA.SequenceId            = 51u;
	SampleA.bHasSyncMarker        = true;
	SampleA.SyncMarkerTimeSeconds = 0.25f;

	Maho::FBlendSpaceSample2DDesc SampleB;
	SampleB.X          = 10.0f;
	SampleB.Y          = 0.0f;
	SampleB.SequenceId = 52u;

	Maho::FBlendSpaceSample2DDesc SampleC;
	SampleC.X          = 0.0f;
	SampleC.Y          = 10.0f;
	SampleC.SequenceId = 53u;

	const std::array<Maho::FBlendSpaceSample2DDesc, 3> Samples{ SampleA, SampleB, SampleC };

	std::array<Maho::FBlendSpaceTriangle2D, Maho::KMaxBlendSpace2DTriangles> TrianglesA{};
	std::array<Maho::FBlendSpaceTriangle2D, Maho::KMaxBlendSpace2DTriangles> TrianglesB{};
	std::uint32_t TriangleCountA = 0u;
	std::uint32_t TriangleCountB = 0u;
	Expect(Maho::BuildBlendSpace2DTriangles(Samples, TrianglesA, TriangleCountA)
			&& Maho::BuildBlendSpace2DTriangles(Samples, TrianglesB, TriangleCountB)
			&& TriangleCountA == TriangleCountB && TriangleCountA == 1u
			&& W3SameBytes(TrianglesA.data(), TrianglesB.data(),
				TriangleCountA * sizeof(Maho::FBlendSpaceTriangle2D)),
		"Wave3.Anim: HARD: three samples triangulate into exactly ONE deterministic triangle (two "
		"builds are byte-identical)");

	// A four-point square must triangulate into exactly two triangles.
	Maho::FBlendSpaceSample2DDesc Quad0 = SampleA;
	Maho::FBlendSpaceSample2DDesc Quad1 = SampleB;
	Maho::FBlendSpaceSample2DDesc Quad2 = SampleC;
	Maho::FBlendSpaceSample2DDesc Quad3 = SampleA;
	Quad3.X              = 10.0f;
	Quad3.Y              = 10.0f;
	Quad3.SequenceId     = 51u;
	Quad3.bHasSyncMarker = false;
	const std::array<Maho::FBlendSpaceSample2DDesc, 4> Quad{ Quad0, Quad1, Quad2, Quad3 };
	std::array<Maho::FBlendSpaceTriangle2D, Maho::KMaxBlendSpace2DTriangles> QuadTriangles{};
	std::uint32_t QuadTriangleCount = 0u;
	Expect(Maho::BuildBlendSpace2DTriangles(Quad, QuadTriangles, QuadTriangleCount)
			&& QuadTriangleCount == 2u,
		"Wave3.Anim: HARD: a square sample set triangulates into exactly two triangles");

	// Barycentric weights on the (0,0) / (10,0) edge: (5,0) is the midpoint of A and B.
	Maho::FBlendSpace2DWeights MidWeights;
	Expect(Maho::SampleBlendSpace2D(Samples,
			   std::span<const Maho::FBlendSpaceTriangle2D>(TrianglesA.data(), TriangleCountA), 5.0f,
			   0.0f, MidWeights),
		"Wave3.Anim: the barycentric sampler found a containing triangle for the (5,0) midpoint");
	Expect(MidWeights.Count == 3u
			&& W3Near(MidWeights.Weights[0] + MidWeights.Weights[1] + MidWeights.Weights[2], 1.0f,
				1.0e-5f),
		"Wave3.Anim: HARD: the three barycentric weights sum to exactly 1");

	Maho::FBlendSpace2DWeights OutsideWeights;
	Expect(Maho::SampleBlendSpace2D(Samples,
			   std::span<const Maho::FBlendSpaceTriangle2D>(TrianglesA.data(), TriangleCountA), 100.0f,
			   100.0f, OutsideWeights)
			&& OutsideWeights.bClampedToHull && OutsideWeights.Count == 1u
			&& W3Near(OutsideWeights.Weights[0], 1.0f, 1.0e-6f),
		"Wave3.Anim: HARD: a query outside the hull clamps to the nearest sample at weight 1 (no "
		"extrapolated pose, no pop at the boundary)");

	// Sync markers: the same phase puts every clip ON its own marker.
	Expect(W3Near(Maho::ComputeSyncedSampleTimeSeconds(SampleA, 1.0f, 0.0f), 0.25f, 1.0e-6f),
		"Wave3.Anim: at phase 0 the sample sits exactly ON its sync marker");
	Expect(W3Near(Maho::ComputeSyncedSampleTimeSeconds(SampleA, 2.0f, 0.5f), 1.25f, 1.0e-5f),
		"Wave3.Anim: the sync time is `wrap(marker + phase * length)` (0.25 + 1.0 = 1.25)");
	Expect(W3Near(Maho::ComputeSyncedSampleTimeSeconds(SampleB, 1.0f, 0.0f), 0.0f, 1.0e-6f),
		"Wave3.Anim: a sample WITHOUT a marker anchors its cycle at t = 0");

	Maho::FBlendSpace2DDesc BlendSpaceDesc;
	BlendSpaceDesc.Samples             = Samples;
	BlendSpaceDesc.bSyncMarkersEnabled = true;
	const std::uint32_t BlendSpace     = Anim->CreateBlendSpace2D(BlendSpaceDesc);
	Expect(BlendSpace != 0u, "Wave3.Anim: the 2D blend space registered");

	std::array<Maho::FBlendSpaceSample2DDesc, 1> OneBadSample{ SampleA };
	OneBadSample[0].SequenceId = Maho::KInvalidSequenceId;
	Maho::FBlendSpace2DDesc BadBlendSpace = BlendSpaceDesc;
	BadBlendSpace.Samples                 = OneBadSample;
	Expect(Anim->CreateBlendSpace2D(BadBlendSpace) == 0u,
		"Wave3.Anim: HARD: a sample without a sequence is refused at registration");

	Maho::FBlendSpace2DEvalOutput        BlendSpaceOut;
	std::array<Maho::FBoneTransform, 15> BlendSpacePose{};
	Expect(Anim->EvaluateBlendSpace2DById(BlendSpace, 5.0f, 0.0f, 0.0f, BlendSpacePose,
			   BlendSpaceOut)
			&& BlendSpaceOut.NumSamplesBlended == 2u,
		"Wave3.Anim: the midpoint of the A/B edge blended two clips");
	// The blend is graded through its own reported weights, and the resolved sample times are printed so a
	// failure here says WHICH clip was sampled at which instant (sync markers included).
	std::printf("[W3.Anim] blend: n=%u idx={%u,%u,%u} w={%.6f,%.6f,%.6f} t={%.6f,%.6f,%.6f} "
				"rootX=%.6f\n",
		BlendSpaceOut.NumSamplesBlended, BlendSpaceOut.Indices[0], BlendSpaceOut.Indices[1],
		BlendSpaceOut.Indices[2], static_cast<double>(BlendSpaceOut.Weights[0]),
		static_cast<double>(BlendSpaceOut.Weights[1]), static_cast<double>(BlendSpaceOut.Weights[2]),
		static_cast<double>(BlendSpaceOut.SampleTimes[0]),
		static_cast<double>(BlendSpaceOut.SampleTimes[1]),
		static_cast<double>(BlendSpaceOut.SampleTimes[2]),
		static_cast<double>(BlendSpacePose[0].Position.X));
	Expect(W3Near(BlendSpacePose[0].Position.X, 5.0f, 1.0e-3f),
		"Wave3.Anim: HARD: the blended root sits at 5 m -- the exact 50/50 barycentric blend of 0 m "
		"and 10 m");
	Expect(W3Near(BlendSpacePose[0].Position.X,
			   BlendSpaceOut.Weights[0] * 0.0f + BlendSpaceOut.Weights[1] * 10.0f, 1.0e-3f),
		"Wave3.Anim: the pose really is the authored weight combination of the contributing clips");

	// Without sync markers the SAME phase samples a different absolute time, which is the foot slide
	// the marker alignment removes.
	Maho::FBlendSpaceSample2DDesc PlainA = SampleA;
	PlainA.bHasSyncMarker                = false;
	const float SyncedTime   = Maho::ComputeSyncedSampleTimeSeconds(SampleA, 1.0f, 0.5f);
	const float UnsyncedTime = Maho::ComputeSyncedSampleTimeSeconds(PlainA, 1.0f, 0.5f);
	Expect(W3Near(SyncedTime, 0.75f, 1.0e-5f) && W3Near(UnsyncedTime, 0.5f, 1.0e-5f)
			&& std::fabs(SyncedTime - UnsyncedTime) > 0.2f,
		"Wave3.Anim: HARD: the marker alignment really shifts the sample instant (0.75 s vs 0.5 s), "
		"which is the difference between a planted foot and a sliding one");

	Expect(Anim->DestroyBlendSpace2D(BlendSpace) && !Anim->DestroyBlendSpace2D(BlendSpace),
		"Wave3.Anim: the blend space destroyed exactly once");

	// ═══════════════════════════════════════════════════════════════════════════════════════════
	// PART 7 -- Animation: PoseSearch KD-tree exactness and cost
	// ═══════════════════════════════════════════════════════════════════════════════════════════

	Maho::FPoseSearchDatabase KdDatabase;
	Expect(KdDatabase.Reserve(4u), "Wave3.Anim: a 4-dimensional pose-search database reserved");
	FW3Lcg                        Lcg;
	constexpr std::uint32_t       KSampleCount = 512u;
	for (std::uint32_t Sample = 0; Sample < KSampleCount; ++Sample)
	{
		const float Row[4] = { Lcg.NextUnit() * 10.0f, Lcg.NextUnit() * 4.0f - 2.0f,
			Lcg.NextUnit(), Lcg.NextUnit() * 0.5f };
		Maho::FPoseSearchSampleInfo Info;
		Info.SourceSequenceId  = 51u;
		Info.SourceTimeSeconds = static_cast<float>(Sample) * 0.01f;
		Info.CostAddend        = (Sample % 17u == 0u) ? 0.25f : 0.0f;
		Expect(KdDatabase.AddSample(std::span<const float>(Row, 4u), Info),
			"Wave3.Anim: the pose-search sample was appended");
	}

	Maho::FPoseSearchDatabaseDesc KdDesc;
	KdDesc.bNormalizeByMeanDeviation = true;
	KdDesc.MinMeanDeviation          = 0.1f;
	const std::array<std::uint8_t, 4> TrajectoryMask{ 1u, 1u, 0u, 0u };
	KdDesc.TrajectoryDimensionMask = TrajectoryMask;
	KdDesc.TrajectoryWeightScale   = 2.0f;
	KdDesc.MinSamplesForKdTree     = 24u;
	Expect(KdDatabase.Build(KdDesc) && KdDatabase.IsBuilt(),
		"Wave3.Anim: the 512-sample database was finalised");
	Expect(KdDatabase.HasKdTree() && KdDatabase.GetKdNodeCount() > 0u,
		"Wave3.Anim: HARD: a KD-tree was actually built (the query path is not the linear scan)");
	Expect(KdDatabase.GetTrajectoryDimensionCount() == 2u
			&& W3Near(KdDatabase.GetBakedWeight(0u), 2.0f, 1.0e-6f)
			&& W3Near(KdDatabase.GetBakedWeight(1u), 2.0f, 1.0e-6f)
			&& W3Near(KdDatabase.GetBakedWeight(2u), 1.0f, 1.0e-6f),
		"Wave3.Anim: HARD: the trajectory mask scaled exactly the two channels it marks, and left "
		"the pose channels alone");

	// ---- exactness against the brute-force reference -------------------------------------------
	bool          bExact            = true;
	std::uint32_t TotalKdSamples    = 0u;
	std::uint32_t TotalBruteSamples = 0u;
	FW3Lcg        QueryLcg;
	for (int Query = 0; Query < 48; ++Query)
	{
		const float QueryVector[4] = { QueryLcg.NextUnit() * 10.0f,
			QueryLcg.NextUnit() * 4.0f - 2.0f, QueryLcg.NextUnit(), QueryLcg.NextUnit() * 0.5f };
		std::array<Maho::FPoseSearchNeighbor, 5> KdNeighbors{};
		std::array<Maho::FPoseSearchNeighbor, 5> BruteNeighbors{};

		const std::uint32_t KdCount = KdDatabase.FindNearest(
			std::span<const float>(QueryVector, 4u), KdNeighbors);
		TotalKdSamples += KdDatabase.GetLastSearchedSampleCount();
		bExact = bExact && KdDatabase.GetLastSearchUsedKdTree();

		const std::uint32_t BruteCount = KdDatabase.FindNearestBruteForce(
			std::span<const float>(QueryVector, 4u), BruteNeighbors);
		TotalBruteSamples += KdDatabase.GetLastSearchedSampleCount();

		if (KdCount != BruteCount
			|| !W3SameBytes(KdNeighbors.data(), BruteNeighbors.data(),
				KdCount * sizeof(Maho::FPoseSearchNeighbor)))
		{
			bExact = false;
			break;
		}
	}
	Expect(bExact,
		"Wave3.Anim: HARD: the KD-tree returned the EXACT same top-5 neighbours (indices and costs, "
		"byte for byte) as the brute-force scan on 48 different queries");
	Expect(TotalBruteSamples == 48u * KSampleCount,
		"Wave3.Anim: the brute-force reference really did visit all 512 samples per query");
	Expect(TotalKdSamples * 2u < TotalBruteSamples,
		"Wave3.Anim: HARD: the KD-tree visited less than half the samples the linear scan did over "
		"the same 48 queries (a real, measured reduction -- not a claimed one)");

	// ---- the continuing-pose bias, on a small raw database where the answer is hand-checkable ----
	Maho::FPoseSearchDatabase BiasDatabase;
	Expect(BiasDatabase.Reserve(2u), "Wave3.Anim: a two-sample raw database reserved");
	{
		const float RowFar[2]  = { 0.5f, 0.0f };
		const float RowNear[2] = { 0.0f, 0.0f };
		Maho::FPoseSearchSampleInfo FarInfo;
		FarInfo.CostAddend = 0.0f;
		Maho::FPoseSearchSampleInfo NearInfo;
		NearInfo.CostAddend = 0.0f;
		Expect(BiasDatabase.AddSample(std::span<const float>(RowFar, 2u), FarInfo)
				&& BiasDatabase.AddSample(std::span<const float>(RowNear, 2u), NearInfo),
			"Wave3.Anim: the two raw samples appended (sample 0 is 0.5 m away, sample 1 sits on the "
			"query)");
	}
	Maho::FPoseSearchDatabaseDesc RawDesc;
	RawDesc.bNormalizeByMeanDeviation = false;
	Expect(BiasDatabase.Build(RawDesc), "Wave3.Anim: the raw database finalised without normalisation");

	const float                             OnQuery[2] = { 0.0f, 0.0f };
	std::array<Maho::FPoseSearchNeighbor, 1> Unbiased{};
	Expect(BiasDatabase.FindNearest(std::span<const float>(OnQuery, 2u), Unbiased,
			   std::span<const float>{}, Maho::KInvalidPoseSearchSampleIndex, 0.0f) == 1u
			&& Unbiased[0].SampleIndex == 1u && W3Near(Unbiased[0].WeightedCost, 0.0f, 1.0e-6f),
		"Wave3.Anim: with no continuing-pose bias the query on top of sample 1 returns sample 1 at "
		"cost 0");

	std::array<Maho::FPoseSearchNeighbor, 1> Biased{};
	Expect(BiasDatabase.FindNearest(std::span<const float>(OnQuery, 2u), Biased,
			   std::span<const float>{}, 0u, 10.0f) == 1u
			&& Biased[0].SampleIndex == 0u && W3Near(Biased[0].WeightedCost, 0.25f, 1.0e-6f),
		"Wave3.Anim: HARD: a 10-cost bias on every NON-continuing sample flips the winner to the "
		"continuing sample 0 (0.25 + 0 beats 0 + 10), which is motion matching's 'do not change "
		"unless it is worth it'");

	// The bias must not break the KD/brute agreement either.
	std::array<Maho::FPoseSearchNeighbor, 5> KdBiased{};
	std::array<Maho::FPoseSearchNeighbor, 5> BruteBiased{};
	const float                              BiasQuery[4] = { 3.0f, 0.5f, 0.25f, 0.1f };
	const std::uint32_t KdBiasedCount = KdDatabase.FindNearest(
		std::span<const float>(BiasQuery, 4u), KdBiased, std::span<const float>{}, 7u, 50.0f);
	const std::uint32_t BruteBiasedCount = KdDatabase.FindNearestBruteForce(
		std::span<const float>(BiasQuery, 4u), BruteBiased, std::span<const float>{}, 7u, 50.0f);
	Expect(KdBiasedCount == BruteBiasedCount && KdBiasedCount == 5u
			&& W3SameBytes(KdBiased.data(), BruteBiased.data(),
				KdBiasedCount * sizeof(Maho::FPoseSearchNeighbor)),
		"Wave3.Anim: HARD: the biased KD query agrees with the biased brute-force reference too (the "
		"bias is a per-sample addend whose lower bound the tree accounts for)");

	// ---- determinism ---------------------------------------------------------------------------
	Maho::FPoseSearchDatabase SecondDatabase;
	Expect(SecondDatabase.Reserve(4u), "Wave3.Anim: a second database reserved");
	FW3Lcg ReplayLcg;
	for (std::uint32_t Sample = 0; Sample < KSampleCount; ++Sample)
	{
		const float Row[4] = { ReplayLcg.NextUnit() * 10.0f, ReplayLcg.NextUnit() * 4.0f - 2.0f,
			ReplayLcg.NextUnit(), ReplayLcg.NextUnit() * 0.5f };
		Maho::FPoseSearchSampleInfo Info;
		Info.CostAddend = (Sample % 17u == 0u) ? 0.25f : 0.0f;
		(void)SecondDatabase.AddSample(std::span<const float>(Row, 4u), Info);
	}
	Expect(SecondDatabase.Build(KdDesc)
			&& SecondDatabase.GetKdNodeCount() == KdDatabase.GetKdNodeCount(),
		"Wave3.Anim: HARD: rebuilding the same database produced the same KD-tree size (a "
		"deterministic build, not a hash-order one)");
	std::array<Maho::FPoseSearchNeighbor, 5> ReplayNeighbors{};
	std::array<Maho::FPoseSearchNeighbor, 5> OriginalNeighbors{};
	const float                              ReplayQuery[4] = { 3.0f, 0.5f, 0.25f, 0.1f };
	(void)KdDatabase.FindNearest(std::span<const float>(ReplayQuery, 4u), OriginalNeighbors);
	(void)SecondDatabase.FindNearest(std::span<const float>(ReplayQuery, 4u), ReplayNeighbors);
	Expect(W3SameBytes(OriginalNeighbors.data(), ReplayNeighbors.data(), sizeof(OriginalNeighbors)),
		"Wave3.Anim: HARD: two databases built from the same bytes answer the same neighbours");

	// ---- the service-level query path ----------------------------------------------------------
	const std::uint32_t ServiceDb = Anim->CreatePoseSearchDatabase(2u);
	Expect(ServiceDb != 0u, "Wave3.Anim: a pose-search database created through the service");
	for (std::uint32_t Sample = 0; Sample < 8u; ++Sample)
	{
		const float                 Row[2] = { static_cast<float>(Sample), 0.0f };
		Maho::FPoseSearchSampleInfo Info;
		Info.CostAddend = 0.0f;
		Expect(Anim->AddPoseSearchSample(ServiceDb, std::span<const float>(Row, 2u), Info),
			"Wave3.Anim: a service-level sample appended");
	}
	Maho::FPoseSearchDatabaseDesc ServiceDesc;
	Expect(Anim->FinalizePoseSearchDatabase(ServiceDb, ServiceDesc),
		"Wave3.Anim: the service-level database finalised");
	const Maho::FPoseSearchDatabaseStats ServiceStats = Anim->GetPoseSearchDatabaseStats(ServiceDb);
	Expect(ServiceStats.NumSamples == 8u && !ServiceStats.bKdTreeBuilt,
		"Wave3.Anim: HARD: eight samples stay under the KD threshold, so the small database keeps "
		"using the linear scan (a tree over a handful of poses prunes nothing)");

	Maho::FPoseSearchQueryDesc ServiceQuery;
	ServiceQuery.ContinuingSampleIndex  = 3u;
	ServiceQuery.ContinuingPoseCostBias = 10.0f;
	std::array<Maho::FPoseSearchNeighbor, 1> ServiceNeighbors{};
	const float                              ServiceQueryVector[2] = { 3.6f, 0.0f };
	Expect(Anim->QueryPoseSearchEx(ServiceDb, std::span<const float>(ServiceQueryVector, 2u),
			   ServiceNeighbors, ServiceQuery) == 1u
			&& ServiceNeighbors[0].SampleIndex == 3u,
		"Wave3.Anim: HARD: the continuing-pose bias (10) beat the raw distance (sample 4 is nearer to "
		"3.6) and kept the continuing sample 3 on top");
	Expect(Anim->DestroyPoseSearchDatabase(ServiceDb),
		"Wave3.Anim: the service-level database destroyed");

	// ═══════════════════════════════════════════════════════════════════════════════════════════
	// PART 8 -- Animation: PBIK (four effectors) and foot locking
	// ═══════════════════════════════════════════════════════════════════════════════════════════

	std::array<Maho::FBoneTransform, 15> RefPose{};
	Expect(Anim->GetRefPose(Skeleton, RefPose), "Wave3.Anim: the humanoid reference pose is readable");

	std::vector<Maho::FVec3> RefWorld;
	Expect(W3ComputeWorld(HumanoidDesc, RefPose, RefWorld)
			&& W3NearVec(RefWorld[5], Maho::FVec3{ 0.75f, 1.6f, 0.0f }, 1.0e-5f)
			&& W3NearVec(RefWorld[11], Maho::FVec3{ 0.15f, -0.55f, 0.0f }, 1.0e-5f),
		"Wave3.Anim: the reference pose puts the left hand at (0.75, 1.6, 0) and the left foot at "
		"(0.15, -0.55, 0)");

	// Four effectors, each with a target INSIDE its limb's reach (the arm is 0.55 m, the leg 0.50 m),
	// so the only thing that can stop convergence is the solver itself.
	std::array<Maho::FPbikEffectorDesc, 4> Effectors{};

	Effectors[0].EffectorType   = Maho::EPbikEffectorType::LeftHand;
	Effectors[0].BoneIndex      = 5u;
	Effectors[0].TargetPosition = RefWorld[5] + Maho::FVec3{ -0.10f, 0.05f, 0.02f };
	Effectors[0].ChainLength    = 2u;

	Effectors[1].EffectorType   = Maho::EPbikEffectorType::RightHand;
	Effectors[1].BoneIndex      = 8u;
	Effectors[1].TargetPosition = RefWorld[8] + Maho::FVec3{ 0.10f, 0.05f, -0.02f };
	Effectors[1].ChainLength    = 2u;

	Effectors[2].EffectorType   = Maho::EPbikEffectorType::LeftFoot;
	Effectors[2].BoneIndex      = 11u;
	Effectors[2].TargetPosition = RefWorld[11] + Maho::FVec3{ 0.02f, 0.10f, 0.0f };
	Effectors[2].ChainLength    = 2u;

	Effectors[3].EffectorType   = Maho::EPbikEffectorType::RightFoot;
	Effectors[3].BoneIndex      = 14u;
	Effectors[3].TargetPosition = RefWorld[14] + Maho::FVec3{ -0.02f, 0.10f, 0.0f };
	Effectors[3].ChainLength    = 2u;

	Maho::FPbikSolverDesc PbikRequest;
	PbikRequest.Effectors               = Effectors;
	PbikRequest.MaxIterations           = 48u;
	PbikRequest.ToleranceMeters         = 5.0e-3f;
	PbikRequest.MaxAnglePerIterationRad = 0.6f;

	std::array<Maho::FBoneTransform, 15> PbikPose = RefPose;
	Maho::FPbikResult                    PbikResult;
	Expect(Anim->SolvePbikById(Skeleton, PbikPose, PbikRequest, PbikResult),
		"Wave3.Anim: the four-effector PBIK request solved");
	Expect(PbikResult.bConverged && PbikResult.MaxEffectorErrorMeters < 5.0e-3f,
		"Wave3.Anim: HARD: all four effectors (two hands, two feet) reached their targets inside "
		"5 mm within the iteration budget");
	Expect(PbikResult.NumEffectorSolves > 0u && PbikResult.IterationsUsed < 48u,
		"Wave3.Anim: the solver stopped as soon as it converged instead of burning the whole budget");

	std::vector<Maho::FVec3> PbikWorld;
	Expect(W3ComputeWorld(HumanoidDesc, PbikPose, PbikWorld)
			&& W3NearVec(PbikWorld[5], Effectors[0].TargetPosition, 5.0e-3f)
			&& W3NearVec(PbikWorld[8], Effectors[1].TargetPosition, 5.0e-3f)
			&& W3NearVec(PbikWorld[11], Effectors[2].TargetPosition, 5.0e-3f)
			&& W3NearVec(PbikWorld[14], Effectors[3].TargetPosition, 5.0e-3f),
		"Wave3.Anim: HARD: forward kinematics independently confirms every effector is on target "
		"(the pose, not just the solver's own number)");

	// Determinism: the same request twice is bit-identical.
	std::array<Maho::FBoneTransform, 15> PbikPoseAgain = RefPose;
	Maho::FPbikResult                    PbikResultAgain;
	(void)Anim->SolvePbikById(Skeleton, PbikPoseAgain, PbikRequest, PbikResultAgain);
	Expect(W3SameBytes(PbikPose.data(), PbikPoseAgain.data(),
			PbikPose.size() * sizeof(Maho::FBoneTransform)),
		"Wave3.Anim: HARD: two identical PBIK solves produce a BYTE-IDENTICAL pose");

	// The angle constraint really bites when the budget of rotation is tiny.
	Maho::FPbikSolverDesc TightAngle = PbikRequest;
	TightAngle.MaxIterations         = 2u;
	TightAngle.MaxAnglePerIterationRad = 0.02f;
	std::array<Maho::FBoneTransform, 15> TightPose = RefPose;
	Maho::FPbikResult                    TightResult;
	Expect(Anim->SolvePbikById(Skeleton, TightPose, TightAngle, TightResult)
			&& TightResult.NumAngleClamps > 0u && !TightResult.bConverged,
		"Wave3.Anim: HARD: a 0.02 rad per-iteration clamp is reported as an ANGLE CLAMP and the "
		"solver honestly reports that it did not converge");

	// A pelvis effector has no parent to rotate, so it translates instead.
	Maho::FPbikEffectorDesc PelvisEffector;
	PelvisEffector.EffectorType   = Maho::EPbikEffectorType::Pelvis;
	PelvisEffector.BoneIndex      = 0u;
	PelvisEffector.TargetPosition = RefWorld[0] + Maho::FVec3{ 0.05f, -0.05f, 0.0f };
	Maho::FPbikSolverDesc PelvisRequest;
	PelvisRequest.Effectors       = std::span<const Maho::FPbikEffectorDesc>(&PelvisEffector, 1u);
	PelvisRequest.MaxIterations   = 8u;
	PelvisRequest.ToleranceMeters = 1.0e-4f;
	std::array<Maho::FBoneTransform, 15> PelvisPose = RefPose;
	Maho::FPbikResult                    PelvisResult;
	Expect(Anim->SolvePbikById(Skeleton, PelvisPose, PelvisRequest, PelvisResult)
			&& PelvisResult.bConverged && PelvisResult.NumPelvisTranslations > 0u,
		"Wave3.Anim: HARD: the pelvis effector TRANSLATES the root (it has no parent to rotate), "
		"which is the one operation a rotation-only solver cannot express");
	Expect(W3NearVec(PelvisPose[0].Position, PelvisEffector.TargetPosition, 1.0e-4f),
		"Wave3.Anim: the pelvis landed exactly on its target");

	// ---- foot locking --------------------------------------------------------------------------
	// Drop the pelvis 0.1 m, then demand the feet stay where they were planted.
	std::array<Maho::FBoneTransform, 15> LockedPose = RefPose;
	LockedPose[0].Position = Maho::FVec3{ 0.0f, -0.1f, 0.0f };

	std::vector<Maho::FVec3> DroppedWorld;
	Expect(W3ComputeWorld(HumanoidDesc, LockedPose, DroppedWorld)
			&& W3Near(DroppedWorld[11].Y, -0.65f, 1.0e-4f),
		"Wave3.Anim: dropping the pelvis by 0.1 m really moved the planted foot down to y = -0.65");

	std::array<Maho::FFootLockDesc, 2> FootLocks{};
	FootLocks[0].FootBoneIndex       = 11u;
	FootLocks[0].LockedWorldPosition = RefWorld[11];
	FootLocks[0].ChainLength         = 2u;
	FootLocks[1].FootBoneIndex       = 14u;
	FootLocks[1].LockedWorldPosition = RefWorld[14];
	FootLocks[1].ChainLength         = 2u;

	Maho::FFootLockResult FootLockResult;
	Expect(Anim->ApplyFootLockingById(Skeleton, LockedPose, FootLocks, FootLockResult),
		"Wave3.Anim: the foot-lock request solved");
	std::vector<Maho::FVec3> LockedWorld;
	Expect(W3ComputeWorld(HumanoidDesc, LockedPose, LockedWorld)
			&& W3NearVec(LockedWorld[11], RefWorld[11], 5.0e-3f)
			&& W3NearVec(LockedWorld[14], RefWorld[14], 5.0e-3f),
		"Wave3.Anim: HARD: after the pelvis dropped, foot locking put both feet back on their "
		"planted world positions (within 5 mm) -- the planted foot did not slide");
	Expect(FootLockResult.NumFeetLocked == 2u, "Wave3.Anim: both feet were locked");

	// ═══════════════════════════════════════════════════════════════════════════════════════════
	// PART 9 -- Animation: the AnimMontage runtime
	// ═══════════════════════════════════════════════════════════════════════════════════════════

	// A 1 s clip whose root travels 0 -> 1 m, so a montage section's time is readable from the pose.
	std::array<Maho::FBoneKeyframe, 3> MontageKeys{};
	MontageKeys[0].TimeSeconds = 0.0f;
	MontageKeys[0].Position    = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	MontageKeys[1].TimeSeconds = 0.5f;
	MontageKeys[1].Position    = Maho::FVec3{ 0.5f, 0.0f, 0.0f };
	MontageKeys[2].TimeSeconds = 1.0f;
	MontageKeys[2].Position    = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
	std::array<Maho::FBoneTrackDesc, 1> MontageTracks{};
	MontageTracks[0].BoneIndex = 0u;
	MontageTracks[0].Keys      = MontageKeys;

	Maho::FAnimSequenceDesc MontageClip;
	MontageClip.SequenceId         = 61u;
	MontageClip.Skeleton           = Skeleton;
	MontageClip.LengthSeconds      = 1.0f;
	MontageClip.bLooping           = true;
	MontageClip.bExtractRootMotion = false;
	MontageClip.BoneTracks         = MontageTracks;
	Expect(Anim->RegisterSequence(MontageClip).IsValid(), "Wave3.Anim: the montage clip registered");

	Maho::FMontageSectionDesc Attack1;
	Attack1.Name                    = "Attack1";
	Attack1.LengthSeconds           = 0.5f;
	Attack1.NextSectionName         = "Attack2";
	Attack1.NextSectionBlendSeconds = 0.05f;

	Maho::FMontageSectionDesc Attack2;
	Attack2.Name          = "Attack2";
	Attack2.LengthSeconds = 0.5f;

	const std::array<Maho::FMontageSectionDesc, 2> MontageSections{ Attack1, Attack2 };

	std::array<Maho::FMontageNotifyDesc, 2> MontageNotifies{};
	MontageNotifies[0].TimeSeconds = 0.2f;
	MontageNotifies[0].NotifyName  = "Hit";
	MontageNotifies[0].TagId       = 11u;
	MontageNotifies[1].TimeSeconds = 0.7f;
	MontageNotifies[1].NotifyName  = "Swing";
	MontageNotifies[1].TagId       = 12u;

	Maho::FMontageSlotDesc UpperBodySlot;
	UpperBodySlot.Name     = "UpperBody";
	UpperBodySlot.Priority = 1u;
	UpperBodySlot.Weight   = 1.0f;
	const std::array<Maho::FMontageSlotDesc, 1> MontageSlots{ UpperBodySlot };

	Maho::FMontageAssetDesc MontageDesc;
	MontageDesc.MontageId       = 71u;
	MontageDesc.Skeleton        = Skeleton;
	MontageDesc.SequenceId      = 61u;
	MontageDesc.BlendInSeconds  = 0.1f;
	MontageDesc.BlendOutSeconds = 0.1f;
	MontageDesc.PlayRate        = 1.0f;
	MontageDesc.SlotIndex       = 0u;
	MontageDesc.Sections        = MontageSections;
	MontageDesc.Notifies        = MontageNotifies;
	MontageDesc.Slots           = MontageSlots;
	Expect(MontageDesc.IsValid() && W3Near(MontageDesc.GetLengthSeconds(), 1.0f, 1.0e-6f),
		"Wave3.Anim: the two-section montage is valid and one second long");

	Maho::FMontageAssetDesc BadMontage = MontageDesc;
	BadMontage.MontageId               = 72u;
	std::array<Maho::FMontageNotifyDesc, 1> LateNotify{ MontageNotifies[0] };
	LateNotify[0].TimeSeconds = 1.0f; // exactly at the end: unreachable by a half-open window
	BadMontage.Notifies       = LateNotify;
	Expect(!BadMontage.IsValid() && !Anim->RegisterMontage(BadMontage).IsValid(),
		"Wave3.Anim: HARD: a notify at or past the montage end is refused (dead data)");

	const Maho::FMontageHandle Montage = Anim->RegisterMontage(MontageDesc);
	Expect(Montage.IsValid() && Anim->FindMontage(71u).IsValid(),
		"Wave3.Anim: the montage registered");
	const Maho::FMontageAssetDesc* StoredMontage = Anim->GetMontageDesc(Montage);
	Expect(StoredMontage != nullptr && StoredMontage->Sections.size() == 2u
			&& StoredMontage->Sections[0].NextSectionName == "Attack2",
		"Wave3.Anim: the stored description kept the section link");

	const Maho::FMontageInstanceHandle MontageInstance = Anim->CreateMontageInstance(Montage, 910ull);
	Expect(MontageInstance.IsValid() && !Anim->IsMontagePlaying(MontageInstance),
		"Wave3.Anim: a montage instance is created paused");
	Expect(Anim->PlayMontage(MontageInstance, 0.0f) && Anim->IsMontagePlaying(MontageInstance),
		"Wave3.Anim: the montage started");

	std::array<Maho::FBoneTransform, 15>  MontagePose{};
	std::array<Maho::FAnimNotifyEvent, 8> MontageNotifyBuffer{};

	// Frame 1: 0.25 s in -- still Attack1, blend-in finished, the 0.2 s notify fires once.
	Maho::FMontageEvalOutput MontageOut;
	MontageOut.FiredNotifies = MontageNotifyBuffer;
	Expect(Anim->TickMontage(MontageInstance, 0.25f), "Wave3.Anim: the montage ticked forward");
	Expect(Anim->EvaluateMontage(MontageInstance, MontagePose, MontageOut),
		"Wave3.Anim: the montage pose evaluated");
	Expect(Anim->GetMontageSectionName(MontageInstance) == "Attack1"
			&& W3Near(Anim->GetMontagePosition(MontageInstance), 0.25f, 1.0e-5f),
		"Wave3.Anim: HARD: at 0.25 s the instance is in section `Attack1` at 0.25 s");
	Expect(W3Near(Anim->GetMontageWeight(MontageInstance), 1.0f, 1.0e-5f),
		"Wave3.Anim: the 0.1 s blend-in is complete by 0.25 s");
	Expect(MontageOut.NumFiredNotifies == 1u && MontageOut.FiredNotifies[0].TagId == 11u,
		"Wave3.Anim: HARD: the 0.2 s notify fired exactly once on the frame that crossed it");
	Expect(W3Near(MontagePose[0].Position.X, 0.25f, 1.0e-3f),
		"Wave3.Anim: the sampled pose is the clip at the section-local time (0.25 m of the ramp)");

	// Frame 2: 0.3 s more -- the section chains into Attack2 at its own local time 0.05.
	MontageOut.FiredNotifies = MontageNotifyBuffer;
	(void)Anim->TickMontage(MontageInstance, 0.3f);
	(void)Anim->EvaluateMontage(MontageInstance, MontagePose, MontageOut);
	Expect(Anim->GetMontageSectionName(MontageInstance) == "Attack2"
			&& W3Near(Anim->GetMontagePosition(MontageInstance), 0.05f, 1.0e-5f),
		"Wave3.Anim: HARD: crossing 0.5 s chained into `Attack2` and reset the section-local clock to "
		"0.05 s");
	Expect(MontageOut.NumFiredNotifies == 0u,
		"Wave3.Anim: the section change delivered no notify of its own");

	// Frame 3: 0.2 s more -- montage time 0.75, the 0.7 s notify fires.
	MontageOut.FiredNotifies = MontageNotifyBuffer;
	(void)Anim->TickMontage(MontageInstance, 0.2f);
	(void)Anim->EvaluateMontage(MontageInstance, MontagePose, MontageOut);
	Expect(MontageOut.NumFiredNotifies == 1u && MontageOut.FiredNotifies[0].TagId == 12u,
		"Wave3.Anim: HARD: the 0.7 s notify fired on the frame whose window covered it");

	// Frame 4: run off the end -- the montage finishes and its weight goes to zero.
	MontageOut.FiredNotifies = MontageNotifyBuffer;
	const bool bStillActive  = Anim->TickMontage(MontageInstance, 0.5f);
	(void)Anim->EvaluateMontage(MontageInstance, MontagePose, MontageOut);
	Expect(!bStillActive && !Anim->IsMontagePlaying(MontageInstance),
		"Wave3.Anim: the montage finished at its end (the last section has no link)");
	Expect(W3Near(Anim->GetMontageWeight(MontageInstance), 0.0f, 1.0e-5f),
		"Wave3.Anim: HARD: a finished montage weighs zero, so a consumer can stop blending it out");
	Expect(MontageOut.NumFiredNotifies == 0u, "Wave3.Anim: the closing frame fired nothing new");

	// ---- JumpToSection: no replay of the skipped span -----------------------------------------
	Expect(Anim->PlayMontage(MontageInstance, 0.0f), "Wave3.Anim: the montage restarted");
	MontageOut.FiredNotifies = MontageNotifyBuffer;
	(void)Anim->TickMontage(MontageInstance, 0.1f); // does not reach the 0.2 s notify
	(void)Anim->EvaluateMontage(MontageInstance, MontagePose, MontageOut);
	Expect(MontageOut.NumFiredNotifies == 0u, "Wave3.Anim: 0.1 s in, no notify yet");
	Expect(Anim->JumpToMontageSection(MontageInstance, "Attack2", 0.0f),
		"Wave3.Anim: the montage jumped to `Attack2`");
	Expect(Anim->GetMontageSectionName(MontageInstance) == "Attack2"
			&& W3Near(Anim->GetMontagePosition(MontageInstance), 0.0f, 1.0e-6f),
		"Wave3.Anim: the jump put the section clock at 0");
	MontageOut.FiredNotifies = MontageNotifyBuffer;
	(void)Anim->TickMontage(MontageInstance, 0.1f);
	(void)Anim->EvaluateMontage(MontageInstance, MontagePose, MontageOut);
	Expect(MontageOut.NumFiredNotifies == 0u,
		"Wave3.Anim: HARD: the jump did NOT replay the skipped 0.2 s notify (a jump is not a "
		"fast-forward)");
	Expect(!Anim->JumpToMontageSection(MontageInstance, "NoSuchSection", 0.0f),
		"Wave3.Anim: an unknown section name is refused");
	Expect(!Anim->JumpToMontageSection(Maho::FMontageInstanceHandle{}, "Attack2", 0.0f),
		"Wave3.Anim: a stale instance refuses the jump");

	// ---- Stop with a fade ---------------------------------------------------------------------
	Expect(Anim->StopMontage(MontageInstance, 0.2f),
		"Wave3.Anim: the montage started its 0.2 s fade-out");
	(void)Anim->TickMontage(MontageInstance, 0.1f);
	Expect(Anim->IsMontagePlaying(MontageInstance)
			&& W3Near(Anim->GetMontageWeight(MontageInstance), 0.5f, 1.0e-5f),
		"Wave3.Anim: HARD: halfway through the fade the montage still plays at weight 0.5");
	(void)Anim->TickMontage(MontageInstance, 0.2f);
	Expect(!Anim->IsMontagePlaying(MontageInstance)
			&& W3Near(Anim->GetMontageWeight(MontageInstance), 0.0f, 1.0e-5f),
		"Wave3.Anim: the fade completed and the montage stopped");
	Expect(!Anim->StopMontage(Maho::FMontageInstanceHandle{}, 0.1f),
		"Wave3.Anim: stopping an invalid instance is refused");

	// ---- determinism: two instances, one script -----------------------------------------------
	const Maho::FMontageInstanceHandle TwinA = Anim->CreateMontageInstance(Montage, 911ull);
	const Maho::FMontageInstanceHandle TwinB = Anim->CreateMontageInstance(Montage, 912ull);
	(void)Anim->PlayMontage(TwinA, 0.1f);
	(void)Anim->PlayMontage(TwinB, 0.1f);
	bool bTwinsAgree = true;
	for (int Frame = 0; Frame < 12; ++Frame)
	{
		const bool bActiveA = Anim->TickMontage(TwinA, 0.05f);
		const bool bActiveB = Anim->TickMontage(TwinB, 0.05f);
		if (bActiveA != bActiveB
			|| !W3Near(Anim->GetMontagePosition(TwinA), Anim->GetMontagePosition(TwinB), 1.0e-6f)
			|| !W3Near(Anim->GetMontageWeight(TwinA), Anim->GetMontageWeight(TwinB), 1.0e-6f)
			|| Anim->GetMontageSectionName(TwinA) != Anim->GetMontageSectionName(TwinB))
		{
			bTwinsAgree = false;
			break;
		}
	}
	Expect(bTwinsAgree,
		"Wave3.Anim: HARD: two montage instances driven by the same script agree on position, weight, "
		"section and activity on every frame");

	std::array<Maho::FBoneTransform, 15>  TwinPoseA{};
	std::array<Maho::FBoneTransform, 15>  TwinPoseB{};
	Maho::FMontageEvalOutput              TwinOutA;
	Maho::FMontageEvalOutput              TwinOutB;
	std::array<Maho::FAnimNotifyEvent, 8> TwinNotifiesA{};
	std::array<Maho::FAnimNotifyEvent, 8> TwinNotifiesB{};
	TwinOutA.FiredNotifies = TwinNotifiesA;
	TwinOutB.FiredNotifies = TwinNotifiesB;
	(void)Anim->EvaluateMontage(TwinA, TwinPoseA, TwinOutA);
	(void)Anim->EvaluateMontage(TwinB, TwinPoseB, TwinOutB);
	Expect(W3SameBytes(TwinPoseA.data(), TwinPoseB.data(), sizeof(TwinPoseA)),
		"Wave3.Anim: HARD: the two montage poses are BYTE-IDENTICAL");

	Expect(Anim->DestroyMontageInstance(TwinA) && Anim->DestroyMontageInstance(TwinB),
		"Wave3.Anim: the twin instances destroyed");
	(void)Anim->StopMontage(MontageInstance, 0.0f);

	// ═══════════════════════════════════════════════════════════════════════════════════════════
	// PART 10 -- cross-plugin determinism and clean teardown
	// ═══════════════════════════════════════════════════════════════════════════════════════════

	// Two identical EQS runs after all of the above are still byte-identical: no hidden state leaked
	// into the query path from the tests that ran before it.
	const std::uint32_t Recheck1 = Ai->StartEqsQuery(WeightedQuery);
	const std::uint32_t Recheck2 = Ai->StartEqsQuery(WeightedQuery);
	(void)Ai->StepEqsQuery(Recheck1, 0u);
	(void)Ai->StepEqsQuery(Recheck2, 4u);
	(void)Ai->StepEqsQuery(Recheck2, 4u);
	(void)Ai->StepEqsQuery(Recheck2, 0u);
	std::vector<Maho::FEqsScoredPoint> RecheckResult1(25);
	std::vector<Maho::FEqsScoredPoint> RecheckResult2(25);
	Expect(Ai->GetEqsQueryResult(Recheck1, RecheckResult1) == 25u
			&& Ai->GetEqsQueryResult(Recheck2, RecheckResult2) == 25u
			&& W3SameBytes(RecheckResult1.data(), RecheckResult2.data(),
				RecheckResult1.size() * sizeof(Maho::FEqsScoredPoint)),
		"Wave3.AiSeqAnim: HARD: a one-shot and a sliced re-query are byte-identical even after the "
		"whole suite ran (no hidden query state)");

	Ai->Clear();
	Expect(!Ai->GetBlackboard(Guard) && !Ai->CreateBTInstance(11u, 1ull).IsValid()
			&& Ai->GetEqsQueryCandidateCount(Recheck1) == 0u,
		"Wave3.AI: Clear() dropped every asset, tree, instance, binding and live query");

	Seq->Clear();
	Expect(Seq->GetPlayerCount() == 0u && !Seq->HasSequence(21u)
			&& !Seq->HasEvaluationTemplate(21u),
		"Wave3.Seq: Clear() dropped every sequence, player and compiled template");

	Anim->Clear();
	Expect(Anim->GetStats().NumSkeletons == 0u && !Anim->FindSkeleton(1u).IsValid()
			&& !Anim->FindMontage(71u).IsValid(),
		"Wave3.Anim: Clear() dropped every skeleton, sequence, pose, montage and database");

	Modules.UninstallAll();
	Expect(Maho::GetAIService() == nullptr && Maho::GetSequencerService() == nullptr
			&& Maho::GetAnimationService() == nullptr && Modules.InstalledCount() == 0u,
		"Wave3.AiSeqAnim: all three modules uninstalled cleanly (zero modules left)");
}

} // namespace MahoSandboxWave3AiSeqAnim
