/// @file
/// @brief Anonymous `AI.dll`: the declarative AI mechanism behind `IAIService`.
///
/// Structure (why it is shaped this way):
///   - **Assets are values, runners are loops.** A StateTree is a flat state array; ticking it is
///     "run the state's task -> pick the highest-priority eligible transition -> maybe move". A
///     BehaviorTree is a flat node array with child indices; ticking it is recursion with a depth cap and
///     a node budget. There is no bytecode, no closure allocation and no per-tick asset copy.
///   - **Generational instance tables.** Both runners own a flat slot vector addressed by an 8-byte
///     `{Index + 1, Generation}` handle, so a handle whose instance is gone is rejected instead of
///     addressing recycled storage.
///   - **Task bindings are ONE ordered table.** `Tasks` is keyed by task name and shared by both runners
///     (a "MoveTo" task means the same thing in a StateTree and in a BehaviorTree). Values are move-only
///     `TUniqueFunction`s, so a Lua-backed closure and a plain C++ lambda are interchangeable here.
///   - **Determinism.** Transition selection is `(priority desc, authored order asc)`; blackboard iteration
///     is lexicographic; perception memory is a vector sorted by entity key; EQS output is sorted by
///     `(score desc, cellZ asc, cellX asc)`. No producing path touches an unordered container.
///   - **Bounded work.** `KAIMaxBTDepth` / `KAIMaxBTNodesPerTick` make a cyclic or pathological tree fail
///     deterministically instead of overflowing the stack, and the EQS grid is capped at
///     `KAIEqsMaxPoints` candidates.
///
/// @note A bound task callback must only touch the blackboard it is handed: it must NOT create or clear
///       instances, because both would reallocate the table the runner is currently walking.
///
/// No runtime dependency: the service is value plumbing over ordered containers, so it installs FIRST in
/// any batch and works in a process that never installed Log (the log macros are null-service safe).
#include <AI/IAI.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using Maho::EAIStimulusType;
using Maho::EAIBlackboardValueType;
using Maho::EBTNodeType;
using Maho::EBtObserverAbortType;
using Maho::EEqsTestType;
using Maho::EStateTreeComparisonOpType;
using Maho::EStateTreeStatusType;
using Maho::EStateTreeTransitionTriggerType;
using Maho::FBehaviorTreeRuntimeStats;
using Maho::FEqsPathCostFn;
using Maho::FEqsScoredPoint;
using Maho::FEqsStepOutput;
using Maho::FEqsTestDesc;
using Maho::FEqsWeightedQueryDesc;
using Maho::FAILineOfSightFn;
using Maho::FAIBlackboard;
using Maho::FAIBlackboardValue;
using Maho::FAIPerceivedTarget;
using Maho::FAIPerceptionConfig;
using Maho::FAIStimulus;
using Maho::FBTInstanceHandle;
using Maho::FBTNodeDesc;
using Maho::FBTTreeDesc;
using Maho::FEqsGridQueryDesc;
using Maho::FStateTreeAssetDesc;
using Maho::FStateTreeConditionDesc;
using Maho::FStateTreeEvaluatorDesc;
using Maho::FStateTreeInstanceHandle;
using Maho::FStateTreeRuntimeStats;
using Maho::FStateTreeStateDesc;
using Maho::FStateTreeTaskFn;
using Maho::FStateTreeTransitionDesc;
using Maho::FVec3;

/// @brief Slot index sentinel: `0xFFFFFFFF` means "no slot".
inline constexpr std::uint32_t KAINoSlot = 0xFFFFFFFFu;

/// @brief Two floats closer than this compare equal (a float `Eq` guard is never exact).
inline constexpr float KAIComparisonEpsilon = 1.0e-6f;

/// @brief Recursion bound for one BehaviorTree tick (a cyclic child graph fails instead of recursing).
inline constexpr int KAIMaxBTDepth = 64;

/// @brief Node budget for one BehaviorTree tick.
inline constexpr std::int32_t KAIMaxBTNodesPerTick = 4096;

/// @brief Hard cap on EQS candidates per query (`41 x 41` still fits).
inline constexpr std::int32_t KAIEqsMaxPoints = 4096;

/// @brief Hard cap on the per-side step count of an EQS grid.
inline constexpr std::int32_t KAIEqsMaxSteps = 31;

/// @brief Hard cap on the Global Evaluator list (a corrupt asset must not size an allocation).
inline constexpr std::uint32_t KAIMaxGlobalEvaluators = 32u;

/// @brief Hard cap on the composable EQS test stack.
inline constexpr std::uint32_t KAIEqsMaxTests = 16u;

/// @brief Hard cap on the number of simultaneously live time-sliced EQS queries.
inline constexpr std::uint32_t KAIEqsMaxLiveQueries = 64u;

[[nodiscard]] bool IsFinite3(const Maho::FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

[[nodiscard]] std::int32_t ClampRunSteps(std::int32_t Value, std::int32_t Low, std::int32_t High) noexcept
{
	return Value < Low ? Low : (Value > High ? High : Value);
}

/// @brief One live StateTree instance.
///
/// `ActivePath` is the whole hierarchy, ROOT FIRST. Everything about the LCA rule follows from it:
/// a transition only has to compare two such vectors and cut the common prefix, which is why the
/// enter/exit sequence is symmetric by construction rather than by reviewer discipline.
struct FStateTreeInstanceSlot
{
	std::uint32_t Generation = 1;
	bool          bUsed      = false;

	std::uint64_t AssetId   = 0;
	std::uint64_t EntityKey = 0;

	/// @brief Leaf state index (the only thing the pre-Wave-3 `GetActiveStateId` ever needed).
	std::uint32_t StateIndex   = 0;
	float         StateElapsed = 0.0f;

	/// @brief `[stateIndex][transitionIndex]` delay accumulators.
	///
	/// Per STATE rather than per "current state": an ancestor's transition delay must keep counting
	/// while a child is active, otherwise a hierarchical wait-and-see guard would reset on every
	/// leaf change. Entering a state zeroes its row.
	std::vector<std::vector<float>> StateTransitionTimers;

	/// @brief Active hierarchy, root first.
	std::vector<std::uint32_t> ActivePath;

	/// @brief Per-state enter/exit counters (the symmetry the acceptance suite asserts).
	std::vector<std::uint32_t> EnterCounts;
	std::vector<std::uint32_t> ExitCounts;

	/// @brief Global evaluator ordering (computed ONCE, never re-sorted per frame) + its timers.
	std::vector<std::uint32_t> EvaluatorOrder;
	std::vector<float>         EvaluatorTimers;

	std::string PendingEventTag;

	/// @brief Scheduled / sleep tick state.
	bool          bSleeping           = false;
	float         SleepRemaining      = 0.0f;
	EStateTreeStatusType LastStatus   = EStateTreeStatusType::Running;

	FStateTreeRuntimeStats Stats{};

	FAIBlackboard         Blackboard;
};

/// @brief One live BehaviorTree instance.
struct FBTInstanceSlot
{
	std::uint32_t Generation = 1;
	bool          bUsed      = false;

	std::uint64_t TreeId    = 0;
	std::uint64_t EntityKey = 0;

	/// Per-node cooldown remainder, keyed by node index (only `Cooldown` nodes ever appear here).
	std::map<std::uint32_t, float> CooldownTimers;

	/// @brief `Service` node timers, keyed by node index. Absence = "never fired yet".
	std::map<std::uint32_t, float> ServiceTimers;

	/// @brief Which child of a composite was running when it last returned `Running`.
	///
	/// This is the ONLY resume state a composite has, and an observer abort is exactly "forget it".
	std::map<std::uint32_t, std::uint32_t> RunningChild;

	FBehaviorTreeRuntimeStats Stats{};

	FAIBlackboard Blackboard;
};

/// @brief One observer's remembered targets (ascending by entity key).
struct FPerceptionState
{
	std::vector<FAIPerceivedTarget> Targets;
};

/// @brief One live time-sliced EQS query.
///
/// The candidate grid is generated eagerly (bounded by `KAIEqsMaxPoints`); only the SCORING is
/// sliced. `Desc.Tests` is deliberately cleared after the stack is copied into `Tests`, so there is
/// no borrowed span left to dangle when the slot is moved inside the ordered map.
struct FEqsQuerySlot
{
	FEqsWeightedQueryDesc Desc{};
	std::vector<FEqsTestDesc> Tests;
	std::vector<FVec3>        Candidates;
	std::vector<std::uint32_t> CellXs;
	std::vector<std::uint32_t> CellZs;
	std::vector<FEqsScoredPoint> Scored;

	std::size_t   Cursor    = 0;
	float         BestScore = 0.0f;
	bool          bComplete = false;
};

/// @brief The anonymous `AI` module: `IModule` + `IAIService`.
class FAIModule final
	: public Maho::IModule
	, public Maho::IAIService
{
public:
	// ---- IModule -------------------------------------------------------------------------------

	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ---- StateTree -----------------------------------------------------------------------------

	bool                        RegisterAsset(const FStateTreeAssetDesc& Asset) override;
	FStateTreeInstanceHandle    CreateInstance(std::uint64_t AssetId, std::uint64_t EntityKey) override;
	bool                        BindTask(std::string_view TaskName, FStateTreeTaskFn Fn) override;
	EStateTreeStatusType        TickInstance(FStateTreeInstanceHandle Handle, float Dt) override;
	[[nodiscard]] std::uint32_t GetActiveStateId(FStateTreeInstanceHandle Handle) const override;
	[[nodiscard]] FAIBlackboard* GetBlackboard(FStateTreeInstanceHandle Handle) override;
	bool                         SendEvent(FStateTreeInstanceHandle Handle, std::string_view EventTag) override;

	// ---- BehaviorTree --------------------------------------------------------------------------

	bool                     RegisterTree(const FBTTreeDesc& Tree) override;
	FBTInstanceHandle        CreateBTInstance(std::uint64_t TreeId, std::uint64_t EntityKey) override;
	EStateTreeStatusType     TickBTInstance(FBTInstanceHandle Handle, float Dt) override;
	[[nodiscard]] FAIBlackboard* GetBTBlackboard(FBTInstanceHandle Handle) override;

	// ---- Perception ----------------------------------------------------------------------------

	bool        SetPerceptionConfig(const FAIPerceptionConfig& Config) override;
	void        BindLineOfSight(FAILineOfSightFn Fn) override;
	std::size_t UpdateSight(std::uint64_t ObserverEntityKey, const Maho::FVec3& ObserverPosition,
		const Maho::FVec3& ObserverForward, std::span<const FAIStimulus> Candidates, float Dt) override;
	std::size_t ReportNoise(std::uint64_t ObserverEntityKey, const Maho::FVec3& ObserverPosition,
		const FAIStimulus& Noise) override;
	void        TickMemory(float Dt) override;
	[[nodiscard]] std::vector<FAIPerceivedTarget> GetPerceivedTargets(
		std::uint64_t ObserverEntityKey) const override;

	// ---- EQS -----------------------------------------------------------------------------------

	[[nodiscard]] std::vector<FEqsScoredPoint> RunGridQuery(const FEqsGridQueryDesc& Query) const override;

	// ---- Lifetime ------------------------------------------------------------------------------

	void Clear() override;

	// ---- Wave 3: StateTree hierarchy / evaluators / sleep tick ---------------------------------

	bool                        BindEvaluator(std::string_view EvaluatorName, FStateTreeTaskFn Fn) override;
	[[nodiscard]] std::vector<std::uint32_t> GetActiveStatePath(
		FStateTreeInstanceHandle Handle) const override;
	[[nodiscard]] std::uint32_t GetStateEnterCount(FStateTreeInstanceHandle Handle,
		std::uint32_t StateIndex) const override;
	[[nodiscard]] std::uint32_t GetStateExitCount(FStateTreeInstanceHandle Handle,
		std::uint32_t StateIndex) const override;
	[[nodiscard]] FStateTreeRuntimeStats GetStateTreeStats(
		FStateTreeInstanceHandle Handle) const override;
	[[nodiscard]] float GetNextScheduledTickSeconds(FStateTreeInstanceHandle Handle) const override;
	bool                WakeStateTree(FStateTreeInstanceHandle Handle) override;

	// ---- Wave 3: BehaviorTree observer aborts + services ---------------------------------------

	[[nodiscard]] FBehaviorTreeRuntimeStats GetBTRuntimeStats(FBTInstanceHandle Handle) const override;

	// ---- Wave 3: weighted, time-sliced EQS -----------------------------------------------------

	void BindEqsPathCost(FEqsPathCostFn Fn) override;
	std::uint32_t StartEqsQuery(const FEqsWeightedQueryDesc& Query) override;
	FEqsStepOutput StepEqsQuery(std::uint32_t QueryId, std::uint32_t MaxCandidates) override;
	bool           CancelEqsQuery(std::uint32_t QueryId) override;
	std::uint32_t  GetEqsQueryResult(std::uint32_t QueryId,
		std::span<FEqsScoredPoint> OutPoints) const override;
	[[nodiscard]] std::uint32_t GetEqsQueryCandidateCount(std::uint32_t QueryId) const override;

private:
	// ---- handle tables -------------------------------------------------------------------------

	[[nodiscard]] std::uint32_t ResolveStateTreeInstance(FStateTreeInstanceHandle Handle) const;
	[[nodiscard]] std::uint32_t ResolveBTInstance(FBTInstanceHandle Handle) const;
	[[nodiscard]] std::uint32_t AllocateStateTreeInstance();
	[[nodiscard]] std::uint32_t AllocateBTInstance();

	// ---- declarative evaluation ----------------------------------------------------------------

	[[nodiscard]] static bool CompareValues(const FAIBlackboardValue& Lhs, const FAIBlackboardValue& Rhs,
		EStateTreeComparisonOpType ComparisonType);
	[[nodiscard]] static bool EvaluateCondition(const FStateTreeConditionDesc& Condition,
		const FAIBlackboard& Blackboard);
	[[nodiscard]] static bool EvaluateConditions(const std::vector<FStateTreeConditionDesc>& Conditions,
		const FAIBlackboard& Blackboard);

	[[nodiscard]] static bool IsTransitionEligible(const FStateTreeTransitionDesc& Transition,
		EStateTreeStatusType Status, const std::string& PendingEventTag);

	// ---- hierarchy ----------------------------------------------------------------------------

	/// @brief Walks `StateIndex -> parent -> ...`, writing the chain ROOT FIRST.
	static void BuildAncestorPath(const FStateTreeAssetDesc& Asset, std::uint32_t StateIndex,
		std::vector<std::uint32_t>& OutPath);

	/// @brief Records the transition into `TargetStateIndex`, cutting the hierarchy at the LCA.
	void TransitionToStateUnlocked(FStateTreeInstanceSlot& Instance, const FStateTreeAssetDesc& Asset,
		std::uint32_t TargetStateIndex);

	void EnterStateUnlocked(FStateTreeInstanceSlot& Instance, std::uint32_t StateIndex);
	void ExitStateUnlocked(FStateTreeInstanceSlot& Instance, std::uint32_t StateIndex);

	// ---- BehaviorTree recursion ----------------------------------------------------------------

	EStateTreeStatusType TickBTNode(FBTInstanceSlot& Instance, const FBTTreeDesc& Tree,
		std::uint32_t NodeIndex, float Dt, int Depth, std::int32_t& Budget);

	/// @brief Forgets the running/decoration state of `NodeIndex` and everything below it.
	void AbortBTSubtree(FBTInstanceSlot& Instance, const FBTTreeDesc& Tree, std::uint32_t NodeIndex,
		int Depth);

	/// @brief The observer pre-pass of one composite: returns the child index to start at and fires
	///        the aborts the firing observers asked for.
	std::uint32_t ProbeBTObservers(FBTInstanceSlot& Instance, const FBTTreeDesc& Tree,
		std::uint32_t NodeIndex, const FBTNodeDesc& Node);

	// ---- EQS helpers ---------------------------------------------------------------------------

	/// @brief Scores one candidate against the whole test stack (`sum(w * s) / sum|w|`).
	[[nodiscard]] float ScoreEqsCandidate(const FEqsQuerySlot& Query, const FVec3& Candidate,
		std::uint32_t& InOutTestsRun);

	// ---- perception helpers --------------------------------------------------------------------

	static void UpsertTarget(FPerceptionState& State, const FAIStimulus& Stimulus,
		float AgeSeconds, float Confidence);
	void        PruneMemory(FPerceptionState& State) const;

	// ---- state ---------------------------------------------------------------------------------

	std::map<std::uint64_t, FStateTreeAssetDesc> Assets;
	std::map<std::uint64_t, FBTTreeDesc>         Trees;
	std::map<std::string, FStateTreeTaskFn, Maho::FAIStringLess> Tasks;
	std::map<std::string, FStateTreeTaskFn, Maho::FAIStringLess> Evaluators;

	std::vector<FStateTreeInstanceSlot> STInstances;
	std::vector<std::uint32_t>          FreeSTInstances;
	std::vector<FBTInstanceSlot>        BTInstances;
	std::vector<std::uint32_t>          FreeBTInstances;

	std::map<std::uint64_t, FPerceptionState> Perception;
	FAIPerceptionConfig                       PerceptionConfig;
	FAILineOfSightFn                          LineOfSight;

	/// @brief Live weighted EQS queries, keyed by their id (never iterated to produce output).
	std::map<std::uint32_t, FEqsQuerySlot> Queries;
	std::uint32_t                          NextQueryId = 1u;
	FEqsPathCostFn                         EqsPathCost;
};

// ---- IModule -----------------------------------------------------------------------------------

bool FAIModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetAIService() != nullptr)
	{
		MAHO_LOG_ERROR("AI", "an IAIService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IAIService>(this))
	{
		MAHO_LOG_ERROR("AI", "the IAIService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("AI", "declarative AI service installed (StateTree + BehaviorTree + perception + EQS)");
	return true;
}

void FAIModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IAIService>(this);
	Clear();
	MAHO_LOG_INFO("AI", "declarative AI service shut down (every asset, instance and memory entry released)");
}

// ---- handle tables ------------------------------------------------------------------------------

std::uint32_t FAIModule::ResolveStateTreeInstance(FStateTreeInstanceHandle Handle) const
{
	if (!Handle.IsValid())
	{
		return KAINoSlot;
	}
	const std::uint32_t SlotIndex = Handle.Index - 1;
	if (SlotIndex >= static_cast<std::uint32_t>(STInstances.size()))
	{
		return KAINoSlot;
	}
	const FStateTreeInstanceSlot& Slot = STInstances[SlotIndex];
	if (!Slot.bUsed || Slot.Generation != Handle.Generation)
	{
		return KAINoSlot;
	}
	return SlotIndex;
}

std::uint32_t FAIModule::ResolveBTInstance(FBTInstanceHandle Handle) const
{
	if (!Handle.IsValid())
	{
		return KAINoSlot;
	}
	const std::uint32_t SlotIndex = Handle.Index - 1;
	if (SlotIndex >= static_cast<std::uint32_t>(BTInstances.size()))
	{
		return KAINoSlot;
	}
	const FBTInstanceSlot& Slot = BTInstances[SlotIndex];
	if (!Slot.bUsed || Slot.Generation != Handle.Generation)
	{
		return KAINoSlot;
	}
	return SlotIndex;
}

std::uint32_t FAIModule::AllocateStateTreeInstance()
{
	std::uint32_t SlotIndex = KAINoSlot;
	if (!FreeSTInstances.empty())
	{
		SlotIndex = FreeSTInstances.back();
		FreeSTInstances.pop_back();
	}
	else
	{
		STInstances.push_back(FStateTreeInstanceSlot{});
		SlotIndex = static_cast<std::uint32_t>(STInstances.size() - 1);
	}

	FStateTreeInstanceSlot& Slot = STInstances[SlotIndex];
	Slot.bUsed                   = true;
	Slot.AssetId                 = 0;
	Slot.EntityKey               = 0;
	Slot.StateIndex              = 0;
	Slot.StateElapsed            = 0.0f;
	Slot.StateTransitionTimers.clear();
	Slot.ActivePath.clear();
	Slot.EnterCounts.clear();
	Slot.ExitCounts.clear();
	Slot.EvaluatorOrder.clear();
	Slot.EvaluatorTimers.clear();
	Slot.PendingEventTag.clear();
	Slot.bSleeping       = false;
	Slot.SleepRemaining  = 0.0f;
	Slot.LastStatus      = EStateTreeStatusType::Running;
	Slot.Stats           = FStateTreeRuntimeStats{};
	Slot.Blackboard.Clear();
	return SlotIndex;
}

std::uint32_t FAIModule::AllocateBTInstance()
{
	std::uint32_t SlotIndex = KAINoSlot;
	if (!FreeBTInstances.empty())
	{
		SlotIndex = FreeBTInstances.back();
		FreeBTInstances.pop_back();
	}
	else
	{
		BTInstances.push_back(FBTInstanceSlot{});
		SlotIndex = static_cast<std::uint32_t>(BTInstances.size() - 1);
	}

	FBTInstanceSlot& Slot = BTInstances[SlotIndex];
	Slot.bUsed            = true;
	Slot.TreeId           = 0;
	Slot.EntityKey        = 0;
	Slot.CooldownTimers.clear();
	Slot.ServiceTimers.clear();
	Slot.RunningChild.clear();
	Slot.Stats = FBehaviorTreeRuntimeStats{};
	Slot.Blackboard.Clear();
	return SlotIndex;
}

// ---- declarative evaluation ---------------------------------------------------------------------

bool FAIModule::CompareValues(const FAIBlackboardValue& Lhs, const FAIBlackboardValue& Rhs,
	EStateTreeComparisonOpType ComparisonType)
{
	bool bComparable = true;
	bool bResult     = false;

	if (Lhs.ValueType == Rhs.ValueType)
	{
		switch (Lhs.ValueType)
		{
		case EAIBlackboardValueType::Float:
		{
			const float Left  = Lhs.FloatValue;
			const float Right = Rhs.FloatValue;
			const bool  bEqual = std::fabs(Left - Right) <= KAIComparisonEpsilon;
			switch (ComparisonType)
			{
			case EStateTreeComparisonOpType::Eq: bResult = bEqual; break;
			case EStateTreeComparisonOpType::Ne: bResult = !bEqual; break;
			case EStateTreeComparisonOpType::Gt: bResult = Left > Right; break;
			case EStateTreeComparisonOpType::Ge: bResult = Left >= Right; break;
			case EStateTreeComparisonOpType::Lt: bResult = Left < Right; break;
			case EStateTreeComparisonOpType::Le: bResult = Left <= Right; break;
			}
			break;
		}
		case EAIBlackboardValueType::Int64:
		{
			const std::int64_t Left  = Lhs.Int64Value;
			const std::int64_t Right = Rhs.Int64Value;
			switch (ComparisonType)
			{
			case EStateTreeComparisonOpType::Eq: bResult = Left == Right; break;
			case EStateTreeComparisonOpType::Ne: bResult = Left != Right; break;
			case EStateTreeComparisonOpType::Gt: bResult = Left > Right; break;
			case EStateTreeComparisonOpType::Ge: bResult = Left >= Right; break;
			case EStateTreeComparisonOpType::Lt: bResult = Left < Right; break;
			case EStateTreeComparisonOpType::Le: bResult = Left <= Right; break;
			}
			break;
		}
		case EAIBlackboardValueType::Bool:
		{
			const int Left  = Lhs.BoolValue ? 1 : 0;
			const int Right = Rhs.BoolValue ? 1 : 0;
			switch (ComparisonType)
			{
			case EStateTreeComparisonOpType::Eq: bResult = Left == Right; break;
			case EStateTreeComparisonOpType::Ne: bResult = Left != Right; break;
			case EStateTreeComparisonOpType::Gt: bResult = Left > Right; break;
			case EStateTreeComparisonOpType::Ge: bResult = Left >= Right; break;
			case EStateTreeComparisonOpType::Lt: bResult = Left < Right; break;
			case EStateTreeComparisonOpType::Le: bResult = Left <= Right; break;
			}
			break;
		}
		case EAIBlackboardValueType::Vec3:
		{
			// Ordering on a vector compares its LENGTH squared; equality is component-wise.
			const Maho::FVec3 Delta = Lhs.Vec3Value - Rhs.Vec3Value;
			const float       DeltaSq = Delta.LengthSq();
			const float       LeftSq  = Lhs.Vec3Value.LengthSq();
			const float       RightSq = Rhs.Vec3Value.LengthSq();
			const bool        bEqual  = DeltaSq <= KAIComparisonEpsilon * KAIComparisonEpsilon;
			switch (ComparisonType)
			{
			case EStateTreeComparisonOpType::Eq: bResult = bEqual; break;
			case EStateTreeComparisonOpType::Ne: bResult = !bEqual; break;
			case EStateTreeComparisonOpType::Gt: bResult = LeftSq > RightSq; break;
			case EStateTreeComparisonOpType::Ge: bResult = LeftSq >= RightSq; break;
			case EStateTreeComparisonOpType::Lt: bResult = LeftSq < RightSq; break;
			case EStateTreeComparisonOpType::Le: bResult = LeftSq <= RightSq; break;
			}
			break;
		}
		case EAIBlackboardValueType::String:
		{
			const std::string& Left  = Lhs.StringValue;
			const std::string& Right = Rhs.StringValue;
			switch (ComparisonType)
			{
			case EStateTreeComparisonOpType::Eq: bResult = Left == Right; break;
			case EStateTreeComparisonOpType::Ne: bResult = Left != Right; break;
			case EStateTreeComparisonOpType::Gt: bResult = Left > Right; break;
			case EStateTreeComparisonOpType::Ge: bResult = Left >= Right; break;
			case EStateTreeComparisonOpType::Lt: bResult = Left < Right; break;
			case EStateTreeComparisonOpType::Le: bResult = Left <= Right; break;
			}
			break;
		}
		case EAIBlackboardValueType::EntityKey:
		{
			const std::uint64_t Left  = Lhs.EntityKeyValue;
			const std::uint64_t Right = Rhs.EntityKeyValue;
			switch (ComparisonType)
			{
			case EStateTreeComparisonOpType::Eq: bResult = Left == Right; break;
			case EStateTreeComparisonOpType::Ne: bResult = Left != Right; break;
			case EStateTreeComparisonOpType::Gt: bResult = Left > Right; break;
			case EStateTreeComparisonOpType::Ge: bResult = Left >= Right; break;
			case EStateTreeComparisonOpType::Lt: bResult = Left < Right; break;
			case EStateTreeComparisonOpType::Le: bResult = Left <= Right; break;
			}
			break;
		}
		default:
			bComparable = false;
			break;
		}
	}
	else if (Lhs.IsNumeric() && Rhs.IsNumeric())
	{
		// A numeric cross-type guard compares as float (Int64 -> Float is the authored intent).
		const float Left  = Lhs.AsFloat();
		const float Right = Rhs.AsFloat();
		const bool  bEqual = std::fabs(Left - Right) <= KAIComparisonEpsilon;
		switch (ComparisonType)
		{
		case EStateTreeComparisonOpType::Eq: bResult = bEqual; break;
		case EStateTreeComparisonOpType::Ne: bResult = !bEqual; break;
		case EStateTreeComparisonOpType::Gt: bResult = Left > Right; break;
		case EStateTreeComparisonOpType::Ge: bResult = Left >= Right; break;
		case EStateTreeComparisonOpType::Lt: bResult = Left < Right; break;
		case EStateTreeComparisonOpType::Le: bResult = Left <= Right; break;
		}
	}
	else
	{
		// A guard that compares a String against a Float is a data error: it never fires.
		bComparable = false;
	}

	return bComparable ? bResult : false;
}

bool FAIModule::EvaluateCondition(const FStateTreeConditionDesc& Condition,
	const FAIBlackboard& Blackboard)
{
	if (Condition.BlackboardKey.empty())
	{
		return false;
	}

	const FAIBlackboardValue* Left = Blackboard.Find(Condition.BlackboardKey);
	if (Left == nullptr)
	{
		// A missing key is `false` regardless of `bNegate`: an unauthored guard must never fire.
		return false;
	}

	const FAIBlackboardValue* Right = nullptr;
	if (!Condition.OperandKey.empty())
	{
		Right = Blackboard.Find(Condition.OperandKey);
		if (Right == nullptr)
		{
			return false;
		}
	}
	else
	{
		Right = &Condition.Operand;
	}

	const bool bResult = CompareValues(*Left, *Right, Condition.ComparisonType);
	return Condition.bNegate ? !bResult : bResult;
}

bool FAIModule::EvaluateConditions(const std::vector<FStateTreeConditionDesc>& Conditions,
	const FAIBlackboard& Blackboard)
{
	for (const FStateTreeConditionDesc& Condition : Conditions)
	{
		if (!EvaluateCondition(Condition, Blackboard))
		{
			return false;
		}
	}
	return true;
}

bool FAIModule::IsTransitionEligible(const FStateTreeTransitionDesc& Transition,
	EStateTreeStatusType Status, const std::string& PendingEventTag)
{
	switch (Transition.TriggerType)
	{
	case EStateTreeTransitionTriggerType::OnTick:
		return true;

	case EStateTreeTransitionTriggerType::OnStateCompleted:
		return Status == EStateTreeStatusType::Succeeded;

	case EStateTreeTransitionTriggerType::OnStateFailed:
		return Status == EStateTreeStatusType::Failed;

	case EStateTreeTransitionTriggerType::OnEvent:
		return !Transition.EventTag.empty() && PendingEventTag == Transition.EventTag;

	default:
		return false;
	}
}

// ---- StateTree ------------------------------------------------------------------------------------

bool FAIModule::RegisterAsset(const FStateTreeAssetDesc& Asset)
{
	if (Asset.AssetId == 0 || Asset.States.empty())
	{
		return false;
	}
	if (Asset.RootStateIndex >= Asset.States.size())
	{
		return false;
	}
	if (Asset.GlobalEvaluators.size() > KAIMaxGlobalEvaluators)
	{
		return false;
	}

	for (std::size_t StateIndex = 0; StateIndex < Asset.States.size(); ++StateIndex)
	{
		const FStateTreeStateDesc& State = Asset.States[StateIndex];
		if (!std::isfinite(State.TaskDurationSeconds) || State.TaskDurationSeconds < 0.0f)
		{
			return false;
		}
		if (!std::isfinite(State.ScheduledTickIntervalSeconds)
			|| State.ScheduledTickIntervalSeconds < 0.0f)
		{
			return false;
		}
		// Hierarchy: a parent must exist and must come BEFORE its child. That single ordering rule
		// is what makes the ancestor chain walkable in one pass and a cycle unrepresentable.
		if (State.ParentStateIndex != Maho::KAIInvalidStateIndex)
		{
			if (State.ParentStateIndex >= Asset.States.size()
				|| State.ParentStateIndex >= static_cast<std::uint32_t>(StateIndex))
			{
				return false;
			}
		}
		for (const FStateTreeTransitionDesc& Transition : State.Transitions)
		{
			if (!std::isfinite(Transition.DelaySeconds) || Transition.DelaySeconds < 0.0f)
			{
				return false;
			}
			if (Transition.TargetStateIndex != Maho::KAIInvalidStateIndex
				&& Transition.TargetStateIndex >= Asset.States.size())
			{
				return false;
			}
		}
	}

	for (const FStateTreeEvaluatorDesc& Evaluator : Asset.GlobalEvaluators)
	{
		if (!std::isfinite(Evaluator.TickIntervalSeconds) || Evaluator.TickIntervalSeconds < 0.0f)
		{
			return false;
		}
	}

	Assets[Asset.AssetId] = Asset;
	return true;
}

FStateTreeInstanceHandle FAIModule::CreateInstance(std::uint64_t AssetId, std::uint64_t EntityKey)
{
	FStateTreeInstanceHandle Handle;
	if (AssetId == 0)
	{
		return Handle;
	}

	const auto AssetIt = Assets.find(AssetId);
	if (AssetIt == Assets.end() || AssetIt->second.States.empty())
	{
		return Handle;
	}

	const FStateTreeAssetDesc& Asset = AssetIt->second;

	const std::uint32_t SlotIndex = AllocateStateTreeInstance();
	FStateTreeInstanceSlot& Slot  = STInstances[SlotIndex];
	Slot.AssetId                  = AssetId;
	Slot.EntityKey                = EntityKey;

	Slot.StateTransitionTimers.assign(Asset.States.size(), std::vector<float>{});
	for (std::size_t State = 0; State < Asset.States.size(); ++State)
	{
		Slot.StateTransitionTimers[State].assign(Asset.States[State].Transitions.size(), 0.0f);
	}
	Slot.EnterCounts.assign(Asset.States.size(), 0u);
	Slot.ExitCounts.assign(Asset.States.size(), 0u);

	// The evaluator order is a property of the ASSET, so it is computed exactly once per instance:
	// the per-frame path never sorts anything (that is the whole point of the sleep tick as well).
	Slot.EvaluatorOrder.resize(Asset.GlobalEvaluators.size());
	for (std::size_t Index = 0; Index < Asset.GlobalEvaluators.size(); ++Index)
	{
		Slot.EvaluatorOrder[Index] = static_cast<std::uint32_t>(Index);
	}
	std::stable_sort(Slot.EvaluatorOrder.begin(), Slot.EvaluatorOrder.end(),
		[&Asset](std::uint32_t Lhs, std::uint32_t Rhs)
		{
			return Asset.GlobalEvaluators[Lhs].Priority > Asset.GlobalEvaluators[Rhs].Priority;
		});
	Slot.EvaluatorTimers.assign(Asset.GlobalEvaluators.size(), 0.0f);

	// The instance starts at the ROOT of the authored hierarchy, entered together with every
	// ancestor above it, so the first tick already has a complete active path.
	Slot.StateIndex = Asset.RootStateIndex;
	Slot.StateElapsed = 0.0f;
	BuildAncestorPath(Asset, Asset.RootStateIndex, Slot.ActivePath);
	for (const std::uint32_t Entered : Slot.ActivePath)
	{
		EnterStateUnlocked(Slot, Entered);
	}

	Slot.PendingEventTag.clear();
	Slot.bSleeping      = false;
	Slot.SleepRemaining = 0.0f;
	Slot.LastStatus     = EStateTreeStatusType::Running;

	Handle.Index      = SlotIndex + 1;
	Handle.Generation = Slot.Generation;
	return Handle;
}

bool FAIModule::BindTask(std::string_view TaskName, FStateTreeTaskFn Fn)
{
	if (TaskName.empty() || !Fn)
	{
		return false;
	}
	Tasks.insert_or_assign(std::string(TaskName), std::move(Fn));
	return true;
}

bool FAIModule::BindEvaluator(std::string_view EvaluatorName, FStateTreeTaskFn Fn)
{
	if (EvaluatorName.empty() || !Fn)
	{
		return false;
	}
	Evaluators.insert_or_assign(std::string(EvaluatorName), std::move(Fn));
	return true;
}

// ---- hierarchy ------------------------------------------------------------------------------------

void FAIModule::BuildAncestorPath(const FStateTreeAssetDesc& Asset, std::uint32_t StateIndex,
	std::vector<std::uint32_t>& OutPath)
{
	OutPath.clear();
	if (StateIndex >= Asset.States.size())
	{
		return;
	}

	std::uint32_t Cursor = StateIndex;
	// The parent-before-child registration rule bounds this walk by the state count; the guard is
	// belt-and-braces for a malformed asset that somehow slipped past registration.
	for (std::size_t Step = 0; Step <= Asset.States.size(); ++Step)
	{
		OutPath.push_back(Cursor);
		const std::uint32_t Parent = Asset.States[Cursor].ParentStateIndex;
		if (Parent == Maho::KAIInvalidStateIndex || Parent >= Asset.States.size())
		{
			break;
		}
		Cursor = Parent;
	}
	std::reverse(OutPath.begin(), OutPath.end());
}

void FAIModule::EnterStateUnlocked(FStateTreeInstanceSlot& Instance, std::uint32_t StateIndex)
{
	if (StateIndex >= Instance.EnterCounts.size())
	{
		return;
	}
	++Instance.EnterCounts[StateIndex];
	++Instance.Stats.NumStatesEntered;
	if (StateIndex < Instance.StateTransitionTimers.size())
	{
		std::fill(Instance.StateTransitionTimers[StateIndex].begin(),
			Instance.StateTransitionTimers[StateIndex].end(), 0.0f);
	}
}

void FAIModule::ExitStateUnlocked(FStateTreeInstanceSlot& Instance, std::uint32_t StateIndex)
{
	if (StateIndex >= Instance.ExitCounts.size())
	{
		return;
	}
	++Instance.ExitCounts[StateIndex];
	++Instance.Stats.NumStatesExited;
}

void FAIModule::TransitionToStateUnlocked(FStateTreeInstanceSlot& Instance,
	const FStateTreeAssetDesc& Asset, std::uint32_t TargetStateIndex)
{
	std::vector<std::uint32_t> NewPath;
	BuildAncestorPath(Asset, TargetStateIndex, NewPath);
	if (NewPath.empty())
	{
		return;
	}

	// Longest common prefix = the lowest common ancestor. Everything BELOW it is exited and then
	// everything below it on the new chain is entered, which is the symmetry the suite asserts:
	// shared ancestors are neither exited nor entered, so `Enter == Exit` for every state that is
	// not on the live path.
	std::size_t Common = 0u;
	const std::size_t SharedLimit = std::min(Instance.ActivePath.size(), NewPath.size());
	while (Common < SharedLimit && Instance.ActivePath[Common] == NewPath[Common])
	{
		++Common;
	}

	// A transition onto the state the instance is ALREADY in is a restart, not a no-op: the state is
	// exited and re-entered so its task and its transition delays begin again (UE re-enters too).
	if (TargetStateIndex == Instance.StateIndex && !Instance.ActivePath.empty())
	{
		Common = Instance.ActivePath.size() - 1u;
	}

	// An LCA resolution is a cut that KEPT a shared prefix: `Common == 0` means the two paths share
	// no ancestor at all (two different roots), which is a full replacement rather than a cut.
	if (Common > 0u
		&& (Common < Instance.ActivePath.size() || Common < NewPath.size()))
	{
		++Instance.Stats.NumLcaResolutions;
	}

	for (std::size_t Index = Instance.ActivePath.size(); Index > Common; --Index)
	{
		ExitStateUnlocked(Instance, Instance.ActivePath[Index - 1u]);
	}
	for (std::size_t Index = Common; Index < NewPath.size(); ++Index)
	{
		EnterStateUnlocked(Instance, NewPath[Index]);
	}

	Instance.ActivePath  = std::move(NewPath);
	Instance.StateIndex  = TargetStateIndex;
	Instance.StateElapsed = 0.0f;
}

EStateTreeStatusType FAIModule::TickInstance(FStateTreeInstanceHandle Handle, float Dt)
{
	const std::uint32_t SlotIndex = ResolveStateTreeInstance(Handle);
	if (SlotIndex == KAINoSlot)
	{
		return EStateTreeStatusType::Failed;
	}

	FStateTreeInstanceSlot& Instance = STInstances[SlotIndex];

	const auto AssetIt = Assets.find(Instance.AssetId);
	if (AssetIt == Assets.end() || AssetIt->second.States.empty())
	{
		return EStateTreeStatusType::Failed;
	}
	const FStateTreeAssetDesc& Asset = AssetIt->second;

	if (Instance.StateIndex >= Asset.States.size())
	{
		Instance.StateIndex = Asset.RootStateIndex;
	}
	if (Instance.ActivePath.empty())
	{
		BuildAncestorPath(Asset, Instance.StateIndex, Instance.ActivePath);
	}

	const float Step = (std::isfinite(Dt) && Dt > 0.0f) ? Dt : 0.0f;

	// ---- 0) scheduled / sleep tick: consume the sleep BEFORE doing any work ---------------------
	//
	// This is the whole feature: a sleeping instance costs one subtraction. It does not run the
	// task, does not advance a transition delay and -- the expensive part -- does not sort the
	// state's transition list.
	if (Instance.bSleeping)
	{
		Instance.SleepRemaining -= Step;
		if (Instance.SleepRemaining > 0.0f)
		{
			++Instance.Stats.NumScheduledTicksSkipped;
			Instance.Stats.bSleeping = true;
			return Instance.LastStatus;
		}
		Instance.bSleeping      = false;
		Instance.SleepRemaining = 0.0f;
	}
	Instance.Stats.bSleeping = false;
	++Instance.Stats.NumTicks;

	const bool bHadPendingEvent = !Instance.PendingEventTag.empty();

	// ---- 1) global evaluators, in the order computed once at instance creation -------------------
	for (const std::uint32_t EvaluatorIndex : Instance.EvaluatorOrder)
	{
		if (EvaluatorIndex >= Asset.GlobalEvaluators.size()
			|| EvaluatorIndex >= Instance.EvaluatorTimers.size())
		{
			continue;
		}
		const FStateTreeEvaluatorDesc& Evaluator = Asset.GlobalEvaluators[EvaluatorIndex];

		float& Timer = Instance.EvaluatorTimers[EvaluatorIndex];
		Timer += Step;
		if (Evaluator.TickIntervalSeconds > 0.0f && Timer < Evaluator.TickIntervalSeconds)
		{
			continue;
		}
		Timer = 0.0f;

		if (!Evaluator.Conditions.empty())
		{
			const bool bGate = EvaluateConditions(Evaluator.Conditions, Instance.Blackboard);
			if (bGate == Evaluator.bNegateConditions)
			{
				continue;
			}
		}

		const auto EvaluatorIt = Evaluator.EvaluatorName.empty()
			? Evaluators.end() : Evaluators.find(Evaluator.EvaluatorName);
		if (EvaluatorIt == Evaluators.end() || !EvaluatorIt->second)
		{
			continue; // an unbound evaluator is inert, never an error: it may be bound later
		}
		// The status is recorded by the callback's own bookkeeping, not consumed here: an evaluator
		// observes and refreshes, it does not decide the state machine.
		(void)EvaluatorIt->second(Instance.Blackboard, Step);
		++Instance.Stats.NumEvaluatorsRun;
	}

	const FStateTreeStateDesc& State = Asset.States[Instance.StateIndex];

	if (Instance.StateTransitionTimers.size() != Asset.States.size())
	{
		Instance.StateTransitionTimers.assign(Asset.States.size(), std::vector<float>{});
		for (std::size_t Index = 0; Index < Asset.States.size(); ++Index)
		{
			Instance.StateTransitionTimers[Index].assign(Asset.States[Index].Transitions.size(), 0.0f);
		}
	}

	// ---- 2) run the state task ------------------------------------------------------------------
	Instance.StateElapsed += Step;

	EStateTreeStatusType Status = EStateTreeStatusType::Running;

	const auto TaskIt = State.TaskName.empty() ? Tasks.end() : Tasks.find(State.TaskName);
	if (TaskIt != Tasks.end() && static_cast<bool>(TaskIt->second))
	{
		Status = TaskIt->second(Instance.Blackboard, Step);
	}
	else if (State.TaskDurationSeconds > 0.0f && Instance.StateElapsed >= State.TaskDurationSeconds)
	{
		// An unbound state with a duration is a WAIT state: it succeeds once its timer elapses.
		Status = EStateTreeStatusType::Succeeded;
	}

	// ---- 3) advance the transition delays of every ACTIVE state --------------------------------
	for (const std::uint32_t ActiveStateIndex : Instance.ActivePath)
	{
		if (ActiveStateIndex >= Instance.StateTransitionTimers.size())
		{
			continue;
		}
		for (float& Timer : Instance.StateTransitionTimers[ActiveStateIndex])
		{
			Timer += Step;
		}
	}

	// ---- 4) pick the highest-priority eligible transition --------------------------------------
	//
	// Walked LEAF FIRST, then up the ancestors: the deepest state that wants to leave wins, which is
	// the hierarchical reading of "the child has priority over its parent". A tree with no authored
	// parents has a one-element path, so this is exactly the pre-Wave-3 loop.
	bool bChanged = false;
	std::uint32_t FiredTarget = Maho::KAIInvalidStateIndex;
	bool          bTerminal  = false;

	for (std::size_t PathIndex = Instance.ActivePath.size(); PathIndex > 0u; --PathIndex)
	{
		const std::uint32_t ActiveStateIndex = Instance.ActivePath[PathIndex - 1u];
		if (ActiveStateIndex >= Asset.States.size())
		{
			continue;
		}
		const FStateTreeStateDesc& ActiveState = Asset.States[ActiveStateIndex];
		const std::size_t TransitionCount      = ActiveState.Transitions.size();
		if (TransitionCount == 0u)
		{
			continue;
		}

		std::vector<float>& Timers = Instance.StateTransitionTimers[ActiveStateIndex];
		if (Timers.size() != TransitionCount)
		{
			Timers.assign(TransitionCount, 0.0f);
		}

		std::vector<std::size_t> Order(TransitionCount);
		for (std::size_t Index = 0; Index < TransitionCount; ++Index)
		{
			Order[Index] = Index;
		}
		std::stable_sort(Order.begin(), Order.end(),
			[&ActiveState](std::size_t Lhs, std::size_t Rhs)
			{
				if (ActiveState.Transitions[Lhs].Priority != ActiveState.Transitions[Rhs].Priority)
				{
					return ActiveState.Transitions[Lhs].Priority
						> ActiveState.Transitions[Rhs].Priority;
				}
				return Lhs < Rhs;
			});

		bool bFired = false;
		for (const std::size_t OrderIndex : Order)
		{
			const FStateTreeTransitionDesc& Transition = ActiveState.Transitions[OrderIndex];
			++Instance.Stats.NumTransitionsEvaluated;

			if (!IsTransitionEligible(Transition, Status, Instance.PendingEventTag))
			{
				continue;
			}
			if (Timers[OrderIndex] < Transition.DelaySeconds)
			{
				continue;
			}
			if (!EvaluateConditions(Transition.Conditions, Instance.Blackboard))
			{
				continue;
			}

			if (Transition.TriggerType == EStateTreeTransitionTriggerType::OnEvent)
			{
				Instance.PendingEventTag.clear();
			}
			++Instance.Stats.NumTransitionsFired;

			if (Transition.TargetStateIndex >= Asset.States.size())
			{
				bTerminal = true;
				bFired    = true;
				break; // terminal transition: the tree keeps answering with the current status
			}

			FiredTarget = Transition.TargetStateIndex;
			bFired      = true;
			break;
		}

		if (bFired)
		{
			break;
		}
	}

	if (bTerminal)
	{
		Instance.LastStatus = Status;
		return Status;
	}

	if (FiredTarget != Maho::KAIInvalidStateIndex)
	{
		TransitionToStateUnlocked(Instance, Asset, FiredTarget);
		bChanged = true;
	}

	// ---- 5) the sleep decision ------------------------------------------------------------------
	//
	// Sleeping is allowed only when the tick CHANGED NOTHING: no transition fired, no event is
	// waiting to be consumed, and the state asked for a minimum tick interval. Anything else keeps
	// the instance on the every-frame path, so sleep can never delay a real decision.
	const FStateTreeStateDesc& LeafState = Asset.States[Instance.StateIndex];
	if (!bChanged && !bHadPendingEvent && !bTerminal && LeafState.ScheduledTickIntervalSeconds > 0.0f
		&& Instance.PendingEventTag.empty())
	{
		Instance.bSleeping      = true;
		Instance.SleepRemaining = LeafState.ScheduledTickIntervalSeconds;
	}

	Instance.LastStatus = bChanged ? EStateTreeStatusType::Running : Status;
	Instance.Stats.bSleeping = Instance.bSleeping;
	return Instance.LastStatus;
}

std::uint32_t FAIModule::GetActiveStateId(FStateTreeInstanceHandle Handle) const
{
	const std::uint32_t SlotIndex = ResolveStateTreeInstance(Handle);
	if (SlotIndex == KAINoSlot)
	{
		return 0;
	}

	const FStateTreeInstanceSlot& Instance = STInstances[SlotIndex];
	const auto AssetIt = Assets.find(Instance.AssetId);
	if (AssetIt == Assets.end() || Instance.StateIndex >= AssetIt->second.States.size())
	{
		return 0;
	}
	return AssetIt->second.States[Instance.StateIndex].StateId;
}

FAIBlackboard* FAIModule::GetBlackboard(FStateTreeInstanceHandle Handle)
{
	const std::uint32_t SlotIndex = ResolveStateTreeInstance(Handle);
	return SlotIndex == KAINoSlot ? nullptr : &STInstances[SlotIndex].Blackboard;
}

bool FAIModule::SendEvent(FStateTreeInstanceHandle Handle, std::string_view EventTag)
{
	const std::uint32_t SlotIndex = ResolveStateTreeInstance(Handle);
	if (SlotIndex == KAINoSlot || EventTag.empty())
	{
		return false;
	}
	FStateTreeInstanceSlot& Instance = STInstances[SlotIndex];
	Instance.PendingEventTag = std::string(EventTag);
	// An external stimulus must never be delayed by a sleep: the event wakes the instance so the
	// very next tick evaluates the transitions for real.
	Instance.bSleeping      = false;
	Instance.SleepRemaining = 0.0f;
	return true;
}

// ---- Wave 3: hierarchy queries / sleep tick -------------------------------------------------------

std::vector<std::uint32_t> FAIModule::GetActiveStatePath(FStateTreeInstanceHandle Handle) const
{
	const std::uint32_t SlotIndex = ResolveStateTreeInstance(Handle);
	if (SlotIndex == KAINoSlot)
	{
		return {};
	}
	const FStateTreeInstanceSlot& Instance = STInstances[SlotIndex];

	// The answer is StateIds (the authored identifiers), root first, so a caller/test never has to
	// know the array index of anything.
	const auto AssetIt = Assets.find(Instance.AssetId);
	if (AssetIt == Assets.end())
	{
		return {};
	}
	const FStateTreeAssetDesc& Asset = AssetIt->second;

	std::vector<std::uint32_t> Ids;
	Ids.reserve(Instance.ActivePath.size());
	for (const std::uint32_t StateIndex : Instance.ActivePath)
	{
		Ids.push_back(StateIndex < Asset.States.size() ? Asset.States[StateIndex].StateId
			: Maho::KAIInvalidStateIndex);
	}
	return Ids;
}

std::uint32_t FAIModule::GetStateEnterCount(FStateTreeInstanceHandle Handle,
	std::uint32_t StateIndex) const
{
	const std::uint32_t SlotIndex = ResolveStateTreeInstance(Handle);
	if (SlotIndex == KAINoSlot || StateIndex >= STInstances[SlotIndex].EnterCounts.size())
	{
		return 0u;
	}
	return STInstances[SlotIndex].EnterCounts[StateIndex];
}

std::uint32_t FAIModule::GetStateExitCount(FStateTreeInstanceHandle Handle,
	std::uint32_t StateIndex) const
{
	const std::uint32_t SlotIndex = ResolveStateTreeInstance(Handle);
	if (SlotIndex == KAINoSlot || StateIndex >= STInstances[SlotIndex].ExitCounts.size())
	{
		return 0u;
	}
	return STInstances[SlotIndex].ExitCounts[StateIndex];
}

FStateTreeRuntimeStats FAIModule::GetStateTreeStats(FStateTreeInstanceHandle Handle) const
{
	const std::uint32_t SlotIndex = ResolveStateTreeInstance(Handle);
	return SlotIndex == KAINoSlot ? FStateTreeRuntimeStats{} : STInstances[SlotIndex].Stats;
}

float FAIModule::GetNextScheduledTickSeconds(FStateTreeInstanceHandle Handle) const
{
	const std::uint32_t SlotIndex = ResolveStateTreeInstance(Handle);
	if (SlotIndex == KAINoSlot)
	{
		return 0.0f;
	}
	const FStateTreeInstanceSlot& Instance = STInstances[SlotIndex];
	return Instance.bSleeping ? Instance.SleepRemaining : 0.0f;
}

bool FAIModule::WakeStateTree(FStateTreeInstanceHandle Handle)
{
	const std::uint32_t SlotIndex = ResolveStateTreeInstance(Handle);
	if (SlotIndex == KAINoSlot)
	{
		return false;
	}
	STInstances[SlotIndex].bSleeping      = false;
	STInstances[SlotIndex].SleepRemaining = 0.0f;
	return true;
}

// ---- BehaviorTree ---------------------------------------------------------------------------------

bool FAIModule::RegisterTree(const FBTTreeDesc& Tree)
{
	if (Tree.TreeId == 0 || Tree.Nodes.empty() || Tree.RootNodeIndex >= Tree.Nodes.size())
	{
		return false;
	}

	for (const FBTNodeDesc& Node : Tree.Nodes)
	{
		if (!std::isfinite(Node.CooldownSeconds) || Node.CooldownSeconds < 0.0f)
		{
			return false;
		}
		if (!std::isfinite(Node.ServiceIntervalSeconds) || Node.ServiceIntervalSeconds < 0.0f)
		{
			return false;
		}
		if (static_cast<std::uint8_t>(Node.NodeType) > static_cast<std::uint8_t>(EBTNodeType::Service))
		{
			return false;
		}
		// An observer MUST be a side-effect-free leaf: the composite probes it before ticking, so a
		// task-backed observer would run twice per frame. Rejecting it here is the only place that
		// can catch it.
		if (Node.ObserverAbortType != EBtObserverAbortType::None
			&& Node.NodeType != EBTNodeType::BlackboardCheck)
		{
			return false;
		}
		for (std::uint32_t Child : Node.Children)
		{
			if (Child >= Tree.Nodes.size())
			{
				return false;
			}
		}
	}

	Trees[Tree.TreeId] = Tree;
	return true;
}

FBTInstanceHandle FAIModule::CreateBTInstance(std::uint64_t TreeId, std::uint64_t EntityKey)
{
	FBTInstanceHandle Handle;
	if (TreeId == 0 || Trees.find(TreeId) == Trees.end())
	{
		return Handle;
	}

	const std::uint32_t SlotIndex = AllocateBTInstance();
	FBTInstanceSlot&    Instance  = BTInstances[SlotIndex];
	Instance.TreeId               = TreeId;
	Instance.EntityKey            = EntityKey;
	Instance.CooldownTimers.clear();
	Instance.ServiceTimers.clear();
	Instance.RunningChild.clear();

	Handle.Index      = SlotIndex + 1;
	Handle.Generation = Instance.Generation;
	return Handle;
}

FBehaviorTreeRuntimeStats FAIModule::GetBTRuntimeStats(FBTInstanceHandle Handle) const
{
	const std::uint32_t SlotIndex = ResolveBTInstance(Handle);
	return SlotIndex == KAINoSlot ? FBehaviorTreeRuntimeStats{} : BTInstances[SlotIndex].Stats;
}

void FAIModule::AbortBTSubtree(FBTInstanceSlot& Instance, const FBTTreeDesc& Tree,
	std::uint32_t NodeIndex, int Depth)
{
	if (Depth > KAIMaxBTDepth || NodeIndex >= Tree.Nodes.size())
	{
		return;
	}

	// Forgetting the cooldown/service timers is what makes an abort MEAN something in a runner that
	// otherwise re-evaluates from the root every frame: the abandoned branch restarts instead of
	// resuming a half-finished cooldown when it next becomes active.
	bool bTouched = false;
	if (Instance.CooldownTimers.erase(NodeIndex) > 0u)
	{
		bTouched = true;
	}
	if (Instance.ServiceTimers.erase(NodeIndex) > 0u)
	{
		bTouched = true;
	}
	if (Instance.RunningChild.erase(NodeIndex) > 0u)
	{
		bTouched = true;
	}
	if (bTouched)
	{
		++Instance.Stats.NumNodesAborted;
	}

	for (const std::uint32_t Child : Tree.Nodes[NodeIndex].Children)
	{
		AbortBTSubtree(Instance, Tree, Child, Depth + 1);
	}
}

std::uint32_t FAIModule::ProbeBTObservers(FBTInstanceSlot& Instance, const FBTTreeDesc& Tree,
	std::uint32_t NodeIndex, const FBTNodeDesc& Node)
{
	std::uint32_t StartIndex = 0u;

	for (std::size_t ChildIndex = 0; ChildIndex < Node.Children.size(); ++ChildIndex)
	{
		const std::uint32_t Child = Node.Children[ChildIndex];
		if (Child >= Tree.Nodes.size())
		{
			continue;
		}
		const FBTNodeDesc& ChildNode = Tree.Nodes[Child];
		if (ChildNode.ObserverAbortType == EBtObserverAbortType::None)
		{
			continue;
		}
		// The probe is a pure blackboard read: registration guarantees an observer is a
		// `BlackboardCheck`, so this cannot run a task or mutate anything.
		if (!EvaluateCondition(ChildNode.Condition, Instance.Blackboard))
		{
			continue;
		}

		++Instance.Stats.NumObserverAborts;

		// The composite's OWN "which child was running" decoration points at the branch that is about to
		// be abandoned, so the abort has to forget it too -- otherwise the abandoned branch keeps its
		// resume state and the next frame would report it as running again. This is the piece of
		// decoration `AbortBTSubtree` cannot see, because it lives on the COMPOSITE, not on the child.
		const auto RunningIt = Instance.RunningChild.find(NodeIndex);
		if (RunningIt != Instance.RunningChild.end()
			&& static_cast<std::size_t>(RunningIt->second) < ChildIndex)
		{
			(void)Instance.RunningChild.erase(RunningIt);
			++Instance.Stats.NumNodesAborted;
		}

		if (ChildNode.ObserverAbortType == EBtObserverAbortType::Self
			|| ChildNode.ObserverAbortType == EBtObserverAbortType::Both)
		{
			AbortBTSubtree(Instance, Tree, Child, 0);
		}
		if (ChildNode.ObserverAbortType == EBtObserverAbortType::LowerPriority
			|| ChildNode.ObserverAbortType == EBtObserverAbortType::Both)
		{
			++Instance.Stats.NumLowerPriorityAborts;
			for (std::size_t Later = ChildIndex + 1u; Later < Node.Children.size(); ++Later)
			{
				AbortBTSubtree(Instance, Tree, Node.Children[Later], 0);
			}
		}

		// Several observers can fire on the same frame; the LAST one (authored order) decides where
		// the composite starts, which is a total, order-independent rule rather than a race.
		//
		// The composite resumes on the branch AFTER the observer, not on the observer itself: a
		// `BlackboardCheck` observer is a MARKER between two branches (it has no child), so starting the
		// scan on it would just re-evaluate the same condition and return Succeeded without ever ticking
		// the branch the abort was supposed to hand control to. With the observer last, the composite has
		// nothing left to run and fails, which is the honest outcome.
		StartIndex = static_cast<std::uint32_t>(
			(std::min)(ChildIndex + 1u, Node.Children.size()));
	}

	return StartIndex;
}

EStateTreeStatusType FAIModule::TickBTInstance(FBTInstanceHandle Handle, float Dt)
{
	const std::uint32_t SlotIndex = ResolveBTInstance(Handle);
	if (SlotIndex == KAINoSlot)
	{
		return EStateTreeStatusType::Failed;
	}

	FBTInstanceSlot& Instance = BTInstances[SlotIndex];

	const auto TreeIt = Trees.find(Instance.TreeId);
	if (TreeIt == Trees.end() || TreeIt->second.Nodes.empty())
	{
		return EStateTreeStatusType::Failed;
	}

	const float Step = (std::isfinite(Dt) && Dt > 0.0f) ? Dt : 0.0f;

	++Instance.Stats.NumTicks;

	// ---- 1) cool every cooldown node down -------------------------------------------------------
	for (auto& Pair : Instance.CooldownTimers)
	{
		Pair.second = std::max(0.0f, Pair.second - Step);
	}

	// ---- 2) re-evaluate the whole tree from the root (stateless except cooldowns) ---------------
	std::int32_t Budget = KAIMaxBTNodesPerTick;
	return TickBTNode(Instance, TreeIt->second, TreeIt->second.RootNodeIndex, Step, 0, Budget);
}

EStateTreeStatusType FAIModule::TickBTNode(FBTInstanceSlot& Instance, const FBTTreeDesc& Tree,
	std::uint32_t NodeIndex, float Dt, int Depth, std::int32_t& Budget)
{
	if (Depth > KAIMaxBTDepth || Budget <= 0 || NodeIndex >= Tree.Nodes.size())
	{
		return EStateTreeStatusType::Failed;
	}
	--Budget;
	++Instance.Stats.NumNodesTicked;

	const FBTNodeDesc& Node = Tree.Nodes[NodeIndex];

	switch (Node.NodeType)
	{
	case EBTNodeType::Selector:
	{
		// The observer pre-pass can force the composite to START at a later child, which is exactly
		// "the running higher-priority branch is abandoned this frame" -- and it happens BEFORE the
		// branch is ticked, so no side effect of the abandoned branch can leak out.
		const std::uint32_t StartIndex = ProbeBTObservers(Instance, Tree, NodeIndex, Node);

		for (std::size_t ChildIndex = StartIndex; ChildIndex < Node.Children.size(); ++ChildIndex)
		{
			const EStateTreeStatusType ChildStatus = TickBTNode(Instance, Tree,
				Node.Children[ChildIndex], Dt, Depth + 1, Budget);
			if (ChildStatus != EStateTreeStatusType::Failed)
			{
				if (ChildStatus == EStateTreeStatusType::Running)
				{
					Instance.RunningChild[NodeIndex] = static_cast<std::uint32_t>(ChildIndex);
				}
				else
				{
					(void)Instance.RunningChild.erase(NodeIndex);
				}
				return ChildStatus;
			}
		}
		(void)Instance.RunningChild.erase(NodeIndex);
		return EStateTreeStatusType::Failed;
	}

	case EBTNodeType::Sequence:
	{
		const std::uint32_t StartIndex = ProbeBTObservers(Instance, Tree, NodeIndex, Node);

		for (std::size_t ChildIndex = StartIndex; ChildIndex < Node.Children.size(); ++ChildIndex)
		{
			const EStateTreeStatusType ChildStatus = TickBTNode(Instance, Tree,
				Node.Children[ChildIndex], Dt, Depth + 1, Budget);
			if (ChildStatus != EStateTreeStatusType::Succeeded)
			{
				if (ChildStatus == EStateTreeStatusType::Running)
				{
					Instance.RunningChild[NodeIndex] = static_cast<std::uint32_t>(ChildIndex);
				}
				else
				{
					(void)Instance.RunningChild.erase(NodeIndex);
				}
				return ChildStatus;
			}
		}
		(void)Instance.RunningChild.erase(NodeIndex);
		return EStateTreeStatusType::Succeeded;
	}

	case EBTNodeType::Parallel:
	{
		std::int32_t ChildCount = 0;
		std::int32_t Succeeded  = 0;
		std::int32_t Failed     = 0;

		for (std::uint32_t Child : Node.Children)
		{
			++ChildCount;
			const EStateTreeStatusType ChildStatus = TickBTNode(Instance, Tree, Child, Dt, Depth + 1,
				Budget);
			if (ChildStatus == EStateTreeStatusType::Succeeded)
			{
				++Succeeded;
			}
			else if (ChildStatus == EStateTreeStatusType::Failed)
			{
				++Failed;
			}
		}

		const std::int32_t Threshold = Node.SuccessThreshold >= 0 ? Node.SuccessThreshold : ChildCount;
		if (Succeeded >= Threshold)
		{
			return EStateTreeStatusType::Succeeded;
		}
		if (Succeeded + (ChildCount - Succeeded - Failed) < Threshold)
		{
			return EStateTreeStatusType::Failed; // the threshold can no longer be met this tick
		}
		return EStateTreeStatusType::Running;
	}

	case EBTNodeType::Inverter:
	{
		if (Node.Children.empty())
		{
			return EStateTreeStatusType::Failed;
		}
		const EStateTreeStatusType ChildStatus = TickBTNode(Instance, Tree, Node.Children.front(), Dt,
			Depth + 1, Budget);
		if (ChildStatus == EStateTreeStatusType::Succeeded)
		{
			return EStateTreeStatusType::Failed;
		}
		if (ChildStatus == EStateTreeStatusType::Failed)
		{
			return EStateTreeStatusType::Succeeded;
		}
		return EStateTreeStatusType::Running;
	}

	case EBTNodeType::Cooldown:
	{
		float& Timer = Instance.CooldownTimers[NodeIndex];
		if (Timer > 0.0f)
		{
			return EStateTreeStatusType::Failed;
		}
		if (Node.Children.empty())
		{
			return EStateTreeStatusType::Failed;
		}

		const EStateTreeStatusType ChildStatus = TickBTNode(Instance, Tree, Node.Children.front(), Dt,
			Depth + 1, Budget);
		if (ChildStatus == EStateTreeStatusType::Succeeded && Node.CooldownSeconds > 0.0f)
		{
			Timer = Node.CooldownSeconds;
		}
		return ChildStatus;
	}

	case EBTNodeType::Service:
	{
		// A service decorates exactly one child and (re)invokes its task on an interval while that
		// branch is active. The FIRST tick of the branch fires it immediately, which is what makes a
		// "refresh target" service useful on the frame the branch is entered rather than one
		// interval later.
		if (Node.Children.empty())
		{
			return EStateTreeStatusType::Failed;
		}

		if (!Node.Name.empty())
		{
			auto TimerIt = Instance.ServiceTimers.find(NodeIndex);
			const bool bNeverFired = (TimerIt == Instance.ServiceTimers.end());
			if (bNeverFired)
			{
				TimerIt = Instance.ServiceTimers.emplace(NodeIndex, 0.0f).first;
			}
			TimerIt->second += Dt;

			if (bNeverFired || !(Node.ServiceIntervalSeconds > 0.0f)
				|| TimerIt->second >= Node.ServiceIntervalSeconds)
			{
				TimerIt->second = 0.0f;
				const auto TaskIt = Tasks.find(Node.Name);
				if (TaskIt != Tasks.end() && static_cast<bool>(TaskIt->second))
				{
					// The status of a service is deliberately ignored: a service decorates, it does
					// not decide which child wins.
					(void)TaskIt->second(Instance.Blackboard, Dt);
				}
				++Instance.Stats.NumServicesInvoked;
			}
		}

		return TickBTNode(Instance, Tree, Node.Children.front(), Dt, Depth + 1, Budget);
	}

	case EBTNodeType::BlackboardCheck:
		return EvaluateCondition(Node.Condition, Instance.Blackboard)
			? EStateTreeStatusType::Succeeded
			: EStateTreeStatusType::Failed;

	case EBTNodeType::Task:
	{
		if (Node.Name.empty())
		{
			return EStateTreeStatusType::Failed;
		}
		const auto It = Tasks.find(Node.Name);
		if (It == Tasks.end() || !It->second)
		{
			return EStateTreeStatusType::Failed; // an unbound task fails instead of hanging the tree
		}
		return It->second(Instance.Blackboard, Dt);
	}

	default:
		return EStateTreeStatusType::Failed;
	}
}

FAIBlackboard* FAIModule::GetBTBlackboard(FBTInstanceHandle Handle)
{
	const std::uint32_t SlotIndex = ResolveBTInstance(Handle);
	return SlotIndex == KAINoSlot ? nullptr : &BTInstances[SlotIndex].Blackboard;
}

// ---- Perception ------------------------------------------------------------------------------------

bool FAIModule::SetPerceptionConfig(const FAIPerceptionConfig& Config)
{
	if (!std::isfinite(Config.SightRadius) || Config.SightRadius < 0.0f
		|| !std::isfinite(Config.HalfFovRadians) || Config.HalfFovRadians < 0.0f
		|| !std::isfinite(Config.HearingRadius) || Config.HearingRadius < 0.0f
		|| !std::isfinite(Config.MemoryDurationSeconds) || Config.MemoryDurationSeconds < 0.0f)
	{
		return false;
	}
	PerceptionConfig = Config;
	return true;
}

void FAIModule::BindLineOfSight(FAILineOfSightFn Fn)
{
	LineOfSight = std::move(Fn);
}

void FAIModule::UpsertTarget(FPerceptionState& State, const FAIStimulus& Stimulus, float AgeSeconds,
	float Confidence)
{
	const auto It = std::lower_bound(State.Targets.begin(), State.Targets.end(),
		Stimulus.TargetEntityKey,
		[](const FAIPerceivedTarget& Lhs, std::uint64_t Rhs)
		{
			return Lhs.TargetEntityKey < Rhs;
		});

	if (It != State.Targets.end() && It->TargetEntityKey == Stimulus.TargetEntityKey)
	{
		It->LastKnownPosition = Stimulus.Position;
		It->LastSeenAgeSeconds = AgeSeconds;
		It->Confidence         = Confidence;
		It->LastStimulusType   = Stimulus.StimulusType;
		return;
	}

	FAIPerceivedTarget Target;
	Target.TargetEntityKey     = Stimulus.TargetEntityKey;
	Target.LastKnownPosition   = Stimulus.Position;
	Target.LastSeenAgeSeconds  = AgeSeconds;
	Target.Confidence          = Confidence;
	Target.LastStimulusType    = Stimulus.StimulusType;
	State.Targets.insert(It, Target);
}

void FAIModule::PruneMemory(FPerceptionState& State) const
{
	const float Window = PerceptionConfig.MemoryDurationSeconds;
	State.Targets.erase(std::remove_if(State.Targets.begin(), State.Targets.end(),
		[Window](const FAIPerceivedTarget& Target)
		{
			return Target.LastSeenAgeSeconds > Window;
		}),
		State.Targets.end());
}

std::size_t FAIModule::UpdateSight(std::uint64_t ObserverEntityKey,
	const Maho::FVec3& ObserverPosition, const Maho::FVec3& ObserverForward,
	std::span<const FAIStimulus> Candidates, float Dt)
{
	if (ObserverEntityKey == 0 || !IsFinite3(ObserverPosition))
	{
		return 0;
	}

	FPerceptionState& State = Perception[ObserverEntityKey];
	const float       Step  = (std::isfinite(Dt) && Dt > 0.0f) ? Dt : 0.0f;

	// Every remembered entry ages; the ones seen again this call are reset below.
	for (FAIPerceivedTarget& Target : State.Targets)
	{
		Target.LastSeenAgeSeconds += Step;
	}

	Maho::FVec3 Forward = ObserverForward;
	bool        bDirectional = false;
	const float ForwardLengthSq = Forward.LengthSq();
	if (ForwardLengthSq > KAIComparisonEpsilon * KAIComparisonEpsilon)
	{
		Forward      = Forward * (1.0f / std::sqrt(ForwardLengthSq));
		bDirectional = true;
	}

	const float CosHalfFov = std::cos(PerceptionConfig.HalfFovRadians);

	for (const FAIStimulus& Candidate : Candidates)
	{
		if (Candidate.TargetEntityKey == 0 || !IsFinite3(Candidate.Position))
		{
			continue;
		}

		const Maho::FVec3 Delta    = Candidate.Position - ObserverPosition;
		const float       Distance = Delta.Length();
		if (Distance > PerceptionConfig.SightRadius)
		{
			continue;
		}

		if (bDirectional && Distance > KAIComparisonEpsilon)
		{
			const float CosAngle = Delta.Dot(Forward) / Distance;
			if (CosAngle < CosHalfFov)
			{
				continue;
			}
		}

		if (LineOfSight && !LineOfSight(ObserverPosition, Candidate.Position))
		{
			continue;
		}

		const float Confidence = std::min(1.0f, std::max(0.0f, Candidate.Strength));
		UpsertTarget(State, Candidate, 0.0f, Confidence);
	}

	PruneMemory(State);
	return State.Targets.size();
}

std::size_t FAIModule::ReportNoise(std::uint64_t ObserverEntityKey,
	const Maho::FVec3& ObserverPosition, const FAIStimulus& Noise)
{
	if (ObserverEntityKey == 0 || Noise.TargetEntityKey == 0 || !IsFinite3(ObserverPosition)
		|| !IsFinite3(Noise.Position))
	{
		return 0;
	}

	const float Distance = (Noise.Position - ObserverPosition).Length();
	if (Distance > PerceptionConfig.HearingRadius)
	{
		return 0;
	}

	FPerceptionState& State = Perception[ObserverEntityKey];
	const float Confidence = std::min(1.0f, std::max(0.0f, Noise.Strength));
	UpsertTarget(State, Noise, 0.0f, Confidence);
	PruneMemory(State);
	return 1;
}

void FAIModule::TickMemory(float Dt)
{
	const float Step = (std::isfinite(Dt) && Dt > 0.0f) ? Dt : 0.0f;

	for (auto& Pair : Perception)
	{
		for (FAIPerceivedTarget& Target : Pair.second.Targets)
		{
			Target.LastSeenAgeSeconds += Step;
			Target.Confidence = std::max(0.0f, Target.Confidence - Step
				/ std::max(PerceptionConfig.MemoryDurationSeconds, KAIComparisonEpsilon));
		}
		PruneMemory(Pair.second);
	}
}

std::vector<FAIPerceivedTarget> FAIModule::GetPerceivedTargets(std::uint64_t ObserverEntityKey) const
{
	const auto It = Perception.find(ObserverEntityKey);
	return It == Perception.end() ? std::vector<FAIPerceivedTarget>{} : It->second.Targets;
}

// ---- EQS ------------------------------------------------------------------------------------------

std::vector<FEqsScoredPoint> FAIModule::RunGridQuery(const FEqsGridQueryDesc& Query) const
{
	std::vector<FEqsScoredPoint> Points;

	if (!IsFinite3(Query.Origin) || !IsFinite3(Query.TargetPosition))
	{
		return Points;
	}
	if (!std::isfinite(Query.Spacing) || !(Query.Spacing > 0.0f))
	{
		return Points;
	}
	if (!std::isfinite(Query.GridHalfExtent) || Query.GridHalfExtent < 0.0f
		|| !std::isfinite(Query.PreferredDistance))
	{
		return Points;
	}

	std::int32_t Steps = static_cast<std::int32_t>(std::floor(Query.GridHalfExtent / Query.Spacing));
	Steps = ClampRunSteps(Steps, 0, KAIEqsMaxSteps);

	const std::int32_t Side = Steps * 2 + 1;
	if (static_cast<std::int64_t>(Side) * static_cast<std::int64_t>(Side) > KAIEqsMaxPoints)
	{
		return Points;
	}

	const float MaxDistanceTerm = std::max(1.0f, Query.GridHalfExtent);
	const float OriginScale     = std::max(1.0f, Query.GridHalfExtent * 1.41421356f);

	Points.reserve(static_cast<std::size_t>(Side) * static_cast<std::size_t>(Side));

	for (std::int32_t CellZ = -Steps; CellZ <= Steps; ++CellZ)
	{
		for (std::int32_t CellX = -Steps; CellX <= Steps; ++CellX)
		{
			FEqsScoredPoint Point;
			Point.Position = Maho::FVec3{ Query.Origin.X + static_cast<float>(CellX) * Query.Spacing,
				Query.Origin.Y, Query.Origin.Z + static_cast<float>(CellZ) * Query.Spacing };
			Point.CellX = static_cast<std::uint32_t>(CellX + Steps);
			Point.CellZ = static_cast<std::uint32_t>(CellZ + Steps);

			const float DistanceToTarget = (Point.Position - Query.TargetPosition).Length();
			const float DistanceToOrigin = (Point.Position - Query.Origin).Length();

			const float DistanceTerm  = 1.0f - std::min(1.0f,
				std::fabs(DistanceToTarget - Query.PreferredDistance) / MaxDistanceTerm);
			const float ProximityTerm = 1.0f - std::min(1.0f, DistanceToOrigin / OriginScale);

			Point.Score = 0.6f * DistanceTerm + 0.4f * ProximityTerm;
			Points.push_back(Point);
		}
	}

	std::stable_sort(Points.begin(), Points.end(),
		[](const FEqsScoredPoint& Lhs, const FEqsScoredPoint& Rhs)
		{
			if (Lhs.Score != Rhs.Score)
			{
				return Lhs.Score > Rhs.Score;
			}
			if (Lhs.CellZ != Rhs.CellZ)
			{
				return Lhs.CellZ < Rhs.CellZ;
			}
			return Lhs.CellX < Rhs.CellX;
		});

	return Points;
}

// ---- EQS: composable tests, normalised weights, time slicing ---------------------------------------

void FAIModule::BindEqsPathCost(FEqsPathCostFn Fn)
{
	EqsPathCost = std::move(Fn);
}

float FAIModule::ScoreEqsCandidate(const FEqsQuerySlot& Query, const FVec3& Candidate,
	std::uint32_t& InOutTestsRun)
{
	const FEqsWeightedQueryDesc& Desc = Query.Desc;

	float WeightedSum = 0.0f;
	float WeightTotal = 0.0f;

	const float FallbackBand = Desc.GridHalfExtent > 0.0f ? Desc.GridHalfExtent : 1.0f;
	const float MaxPathCost  = Desc.MaxPathCost > 0.0f ? Desc.MaxPathCost : 1.0f;

	for (const FEqsTestDesc& Test : Query.Tests)
	{
		const float Weight = std::isfinite(Test.Weight) ? Test.Weight : 0.0f;
		if (Weight == 0.0f)
		{
			continue;
		}
		++InOutTestsRun;

		float Score = 0.0f;
		switch (Test.TestType)
		{
		case EEqsTestType::Distance:
		{
			const float Band = Test.ToleranceBand > 0.0f ? Test.ToleranceBand : FallbackBand;
			const float Distance = (Candidate - Desc.TargetPosition).Length();
			Score = 1.0f - std::min(1.0f, std::fabs(Distance - Test.PreferredValue) / Band);
			break;
		}

		case EEqsTestType::LineOfSight:
		{
			// An unbound probe means "nothing occludes anything", which is the only reading that
			// keeps a query without a physics/navigation service usable.
			Score = (!LineOfSight || LineOfSight(Desc.Origin, Candidate)) ? 1.0f : 0.0f;
			break;
		}

		case EEqsTestType::CoverDot:
		{
			const FVec3 ToCandidate = Candidate - Desc.TargetPosition;
			const FVec3 Normal      = Test.Vector;
			if (!(ToCandidate.LengthSq() > KAIComparisonEpsilon * KAIComparisonEpsilon)
				|| !(Normal.LengthSq() > KAIComparisonEpsilon * KAIComparisonEpsilon))
			{
				Score = 0.5f; // degenerate: a zero direction has no opinion, so answer neutral
				break;
			}
			const float Dot = std::clamp(ToCandidate.Normalized().Dot(Normal.Normalized()), -1.0f, 1.0f);
			Score = (Dot + 1.0f) * 0.5f;
			break;
		}

		case EEqsTestType::PathCost:
		{
			if (!EqsPathCost)
			{
				Score = 0.0f; // "no path known" must never be rewarded
				break;
			}
			const float Cost = EqsPathCost(Desc.Origin, Candidate);
			Score = (std::isfinite(Cost) && Cost >= 0.0f)
				? 1.0f - std::min(1.0f, Cost / MaxPathCost)
				: 0.0f;
			break;
		}

		default:
			Score = 0.0f;
			break;
		}

		if (Test.bInvert)
		{
			Score = 1.0f - Score;
		}

		WeightedSum += Weight * Score;
		WeightTotal += std::fabs(Weight);
	}

	// Weights are NORMALISED by the absolute weight sum, so the score is a weighted average in
	// `[0, 1]` no matter how many tests are stacked or how large the authored weights are. That is
	// what makes a 2-test and a 6-test query comparable.
	if (!(WeightTotal > 0.0f))
	{
		return 0.0f;
	}
	return std::clamp(WeightedSum / WeightTotal, 0.0f, 1.0f);
}

std::uint32_t FAIModule::StartEqsQuery(const FEqsWeightedQueryDesc& Query)
{
	if (!IsFinite3(Query.Origin) || !IsFinite3(Query.TargetPosition))
	{
		return 0u;
	}
	if (!std::isfinite(Query.Spacing) || !(Query.Spacing > 0.0f))
	{
		return 0u;
	}
	if (!std::isfinite(Query.GridHalfExtent) || Query.GridHalfExtent < 0.0f)
	{
		return 0u;
	}
	if (Query.Tests.size() > KAIEqsMaxTests)
	{
		return 0u;
	}
	if (Queries.size() >= KAIEqsMaxLiveQueries)
	{
		return 0u;
	}

	std::int32_t Steps = static_cast<std::int32_t>(std::floor(Query.GridHalfExtent / Query.Spacing));
	Steps = ClampRunSteps(Steps, 0, KAIEqsMaxSteps);
	const std::int32_t Side = Steps * 2 + 1;
	if (static_cast<std::int64_t>(Side) * static_cast<std::int64_t>(Side) > KAIEqsMaxPoints)
	{
		return 0u;
	}

	FEqsQuerySlot Slot;
	Slot.Desc = Query;
	// The borrowed span is REPLACED by owned storage immediately; clearing it here is what makes it
	// impossible for the slot to keep a pointer into a caller's array after it is moved into the map.
	Slot.Desc.Tests = {};
	Slot.Tests.assign(Query.Tests.begin(), Query.Tests.end());

	const std::size_t CandidateCount = static_cast<std::size_t>(Side) * static_cast<std::size_t>(Side);
	Slot.Candidates.reserve(CandidateCount);
	Slot.CellXs.reserve(CandidateCount);
	Slot.CellZs.reserve(CandidateCount);

	for (std::int32_t CellZ = -Steps; CellZ <= Steps; ++CellZ)
	{
		for (std::int32_t CellX = -Steps; CellX <= Steps; ++CellX)
		{
			Slot.Candidates.push_back(Maho::FVec3{
				Query.Origin.X + static_cast<float>(CellX) * Query.Spacing,
				Query.Origin.Y,
				Query.Origin.Z + static_cast<float>(CellZ) * Query.Spacing });
			Slot.CellXs.push_back(static_cast<std::uint32_t>(CellX + Steps));
			Slot.CellZs.push_back(static_cast<std::uint32_t>(CellZ + Steps));
		}
	}

	const std::uint32_t QueryId = NextQueryId++;
	Queries.emplace(QueryId, std::move(Slot));
	return QueryId;
}

FEqsStepOutput FAIModule::StepEqsQuery(std::uint32_t QueryId, std::uint32_t MaxCandidates)
{
	FEqsStepOutput Output;

	const auto Found = Queries.find(QueryId);
	if (Found == Queries.end())
	{
		return Output;
	}
	FEqsQuerySlot& Query = Found->second;

	if (Query.bComplete)
	{
		Output.bComplete = true;
		Output.BestScore = Query.BestScore;
		return Output;
	}

	const std::size_t Total    = Query.Candidates.size();
	const std::size_t Budget   = (MaxCandidates == 0u)
		? (Total - Query.Cursor) : std::min<std::size_t>(MaxCandidates, Total - Query.Cursor);

	for (std::size_t Index = 0; Index < Budget; ++Index)
	{
		const std::size_t Candidate = Query.Cursor + Index;

		FEqsScoredPoint Point{};
		Point.Position = Query.Candidates[Candidate];
		Point.Score    = ScoreEqsCandidate(Query, Point.Position, Output.NumTestsRun);
		Point.CellX    = Query.CellXs[Candidate];
		Point.CellZ    = Query.CellZs[Candidate];
		Query.Scored.push_back(Point);
		Query.BestScore = std::max(Query.BestScore, Point.Score);
	}
	Query.Cursor += Budget;
	Output.NumCandidatesEvaluated = static_cast<std::uint32_t>(Budget);
	Output.NumCandidatesRemaining = static_cast<std::uint32_t>(Total - Query.Cursor);
	Output.BestScore              = Query.BestScore;

	if (Query.Cursor >= Total)
	{
		// The sort runs ONCE, on the complete candidate set: that is why a sliced query and a
		// one-shot query produce identical bytes instead of "nearly the same" order.
		std::stable_sort(Query.Scored.begin(), Query.Scored.end(),
			[](const FEqsScoredPoint& Lhs, const FEqsScoredPoint& Rhs)
			{
				if (Lhs.Score != Rhs.Score)
				{
					return Lhs.Score > Rhs.Score;
				}
				if (Lhs.CellZ != Rhs.CellZ)
				{
					return Lhs.CellZ < Rhs.CellZ;
				}
				return Lhs.CellX < Rhs.CellX;
			});
		Query.bComplete = true;
		Output.bComplete = true;
	}

	return Output;
}

bool FAIModule::CancelEqsQuery(std::uint32_t QueryId)
{
	const auto Found = Queries.find(QueryId);
	if (Found == Queries.end() || Found->second.bComplete)
	{
		return false;
	}
	Queries.erase(Found);
	return true;
}

std::uint32_t FAIModule::GetEqsQueryResult(std::uint32_t QueryId,
	std::span<FEqsScoredPoint> OutPoints) const
{
	const auto Found = Queries.find(QueryId);
	if (Found == Queries.end() || !Found->second.bComplete)
	{
		return 0u;
	}
	const std::vector<FEqsScoredPoint>& Scored = Found->second.Scored;
	const std::size_t Written = std::min(Scored.size(), OutPoints.size());
	for (std::size_t Index = 0; Index < Written; ++Index)
	{
		OutPoints[Index] = Scored[Index];
	}
	return static_cast<std::uint32_t>(Written);
}

std::uint32_t FAIModule::GetEqsQueryCandidateCount(std::uint32_t QueryId) const
{
	const auto Found = Queries.find(QueryId);
	return Found == Queries.end() ? 0u : static_cast<std::uint32_t>(Found->second.Candidates.size());
}

// ---- Lifetime ---------------------------------------------------------------------------------------

void FAIModule::Clear()
{
	Assets.clear();
	Trees.clear();
	Tasks.clear();
	Evaluators.clear();

	STInstances.clear();
	FreeSTInstances.clear();
	BTInstances.clear();
	FreeBTInstances.clear();

	Perception.clear();
	PerceptionConfig = FAIPerceptionConfig{};
	LineOfSight      = nullptr;

	Queries.clear();
	NextQueryId = 1u;
	EqsPathCost = nullptr;
}

} // namespace

// No runtime dependency: the service is value plumbing over ordered tables, so it installs FIRST in any
// batch and works in a process that never installed Log (the log macros are null-service safe).
static constexpr const char* KAIDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FAIModule, "AI", KAIDependencies)
