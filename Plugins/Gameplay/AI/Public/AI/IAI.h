/// @file
/// @brief Declarative AI runtime mechanism (`IAIService`): a FLAT StateTree IR runner, a classic
///        BehaviorTree runner, a perception memory table and an EQS-style grid scorer.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO graph VM.** A StateTree asset is a FLAT array of states plus per-state transition lists: the
///     runner is a loop with a priority scan, not an interpreter over bytecode. A BehaviorTree asset is a
///     flat array of nodes with child INDICES: the runner is plain recursion with a depth cap. Neither
///     one allocates a closure, a coroutine or a script context, so there is nothing to compile, nothing
///     to GC and nothing to hot-reload.
///   - **Tasks are host callbacks, not scripts.** `BindTask(TaskName, FStateTreeTaskFn)` binds a plain
///     C++ (or a Lua-backed) callable to a declarative task name. The mechanism itself never links Lua:
///     the binding is a move-only `TUniqueFunction` owned by the service.
///   - **The blackboard is an ORDERED key table.** `FAIBlackboard` is a `std::map` with a transparent
///     comparator, so key iteration is lexicographic and two runs always emit the same observation order.
///     Values are tagged (`Float` / `Int64` / `Bool` / `Vec3` / `String` / `EntityKey`) and a type mismatch
///     fails the comparison instead of silently coercing.
///   - **Deterministic everywhere.** Transition selection is `(priority desc, authored order asc)`, EQS
///     output is sorted by `(score desc, cellZ asc, cellX asc)`, perceived targets are sorted by entity
///     key, and no producing path iterates an unordered container.
///
/// @note The `Type` suffix rule applies to every category enum AND every category field below
///       (`TransitionTriggerType`, `TriggerType`, `NodeType`, `StimulusType`, `ComparisonType`, ...).
///
/// **Wave 3 additions** (all appended to the interface, all pure CPU, all deterministic):
///   - a StateTree state may name a `ParentStateIndex`, turning the flat array into a forest. A
///     transition between two states exits everything below their LOWEST COMMON ANCESTOR and enters
///     everything below it on the new chain, so a shared ancestor is neither exited nor entered and
///     `GetActiveStatePath` reports the whole hierarchy root-first;
///   - `FStateTreeEvaluatorDesc` global evaluators run once per instance (not per state) in a priority
///     order computed ONCE, with their own throttling interval and guard list;
///   - `ScheduledTickIntervalSeconds` makes a state SLEEP after an unchanged tick: the next ticks skip
///     the task, the delay accumulation and the transition sort entirely, and
///     `GetNextScheduledTickSeconds` tells a scheduler how long to leave the instance alone;
///   - `EBtObserverAbortType` gives a `BlackboardCheck` leaf the power to abort the running
///     higher-priority branch before it is ticked, and `EBTNodeType::Service` adds the interval-driven
///     service node;
///   - `FEqsWeightedQueryDesc` stacks any number of EQS tests (`Distance` / `LineOfSight` / `CoverDot`
///     / `PathCost`), normalises the weighted result into `[0, 1]`, and can be evaluated in
///     time-sliced steps whose output is byte-identical to a one-shot evaluation.
#pragma once

#include <Core/Base/UniqueFunction.h>
#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief Sentinel for "no such state" / "no such node" in a declarative asset.
inline constexpr std::uint32_t KAIInvalidStateIndex = 0xFFFFFFFFu;

/// @brief Transparent ordering for the blackboard and every named task table (no lookup allocates).
struct FAIStringLess
{
	using is_transparent = void;

	[[nodiscard]] bool operator()(std::string_view Lhs, std::string_view Rhs) const noexcept
	{
		return Lhs < Rhs;
	}
};

/// @brief Which value a blackboard entry holds.
enum class EAIBlackboardValueType : std::uint8_t
{
	Float     = 0,
	Int64     = 1,
	Bool      = 2,
	Vec3      = 3,
	String    = 4,
	EntityKey = 5,
};

/// @brief One blackboard entry: a tagged union with every field inline (no heap indirection, no variant).
struct FAIBlackboardValue
{
	EAIBlackboardValueType ValueType = EAIBlackboardValueType::Float;

	float         FloatValue     = 0.0f;
	std::int64_t  Int64Value     = 0;
	bool          BoolValue      = false;
	FVec3         Vec3Value{};
	std::string   StringValue;
	std::uint64_t EntityKeyValue = 0;

	[[nodiscard]] bool IsNumeric() const noexcept
	{
		return ValueType == EAIBlackboardValueType::Float
			|| ValueType == EAIBlackboardValueType::Int64;
	}

	/// @brief The numeric reading of this entry (a non-numeric entry reads as `0`).
	[[nodiscard]] float AsFloat() const noexcept
	{
		return ValueType == EAIBlackboardValueType::Float ? FloatValue
			: (ValueType == EAIBlackboardValueType::Int64 ? static_cast<float>(Int64Value) : 0.0f);
	}
};

/// @brief The shared blackboard: a lexicographically ordered key table with typed values.
///
/// @note Header-only and fully inline: including this file links nothing. The service stores one instance
///       per StateTree instance and one per BehaviorTree instance.
class FAIBlackboard
{
public:
	// ---- writers -------------------------------------------------------------------------------

	void SetFloat(std::string_view Key, float Value)
	{
		FAIBlackboardValue& Slot = Touch(Key);
		Reset(Slot);
		Slot.ValueType  = EAIBlackboardValueType::Float;
		Slot.FloatValue = Value;
	}

	void SetInt64(std::string_view Key, std::int64_t Value)
	{
		FAIBlackboardValue& Slot = Touch(Key);
		Reset(Slot);
		Slot.ValueType  = EAIBlackboardValueType::Int64;
		Slot.Int64Value = Value;
	}

	void SetBool(std::string_view Key, bool Value)
	{
		FAIBlackboardValue& Slot = Touch(Key);
		Reset(Slot);
		Slot.ValueType = EAIBlackboardValueType::Bool;
		Slot.BoolValue = Value;
	}

	void SetVec3(std::string_view Key, const FVec3& Value)
	{
		FAIBlackboardValue& Slot = Touch(Key);
		Reset(Slot);
		Slot.ValueType = EAIBlackboardValueType::Vec3;
		Slot.Vec3Value = Value;
	}

	void SetString(std::string_view Key, std::string_view Value)
	{
		FAIBlackboardValue& Slot = Touch(Key);
		Reset(Slot);
		Slot.ValueType   = EAIBlackboardValueType::String;
		Slot.StringValue = std::string(Value);
	}

	void SetEntityKey(std::string_view Key, std::uint64_t Value)
	{
		FAIBlackboardValue& Slot = Touch(Key);
		Reset(Slot);
		Slot.ValueType      = EAIBlackboardValueType::EntityKey;
		Slot.EntityKeyValue = Value;
	}

	// ---- readers -------------------------------------------------------------------------------

	[[nodiscard]] const FAIBlackboardValue* Find(std::string_view Key) const
	{
		const auto It = Entries.find(Key);
		return It == Entries.end() ? nullptr : &It->second;
	}

	[[nodiscard]] bool HasKey(std::string_view Key) const { return Entries.find(Key) != Entries.end(); }

	/// @brief The stored type, or `DefaultType` when the key is absent.
	[[nodiscard]] EAIBlackboardValueType GetValueType(std::string_view Key,
		EAIBlackboardValueType DefaultType = EAIBlackboardValueType::Float) const
	{
		const FAIBlackboardValue* Value = Find(Key);
		return Value == nullptr ? DefaultType : Value->ValueType;
	}

	[[nodiscard]] float GetFloat(std::string_view Key, float DefaultValue = 0.0f) const
	{
		const FAIBlackboardValue* Value = Find(Key);
		return (Value != nullptr && Value->ValueType == EAIBlackboardValueType::Float)
			? Value->FloatValue : DefaultValue;
	}

	[[nodiscard]] std::int64_t GetInt64(std::string_view Key, std::int64_t DefaultValue = 0) const
	{
		const FAIBlackboardValue* Value = Find(Key);
		return (Value != nullptr && Value->ValueType == EAIBlackboardValueType::Int64)
			? Value->Int64Value : DefaultValue;
	}

	[[nodiscard]] bool GetBool(std::string_view Key, bool bDefaultValue = false) const
	{
		const FAIBlackboardValue* Value = Find(Key);
		return (Value != nullptr && Value->ValueType == EAIBlackboardValueType::Bool)
			? Value->BoolValue : bDefaultValue;
	}

	[[nodiscard]] FVec3 GetVec3(std::string_view Key, const FVec3& DefaultValue = FVec3{}) const
	{
		const FAIBlackboardValue* Value = Find(Key);
		return (Value != nullptr && Value->ValueType == EAIBlackboardValueType::Vec3)
			? Value->Vec3Value : DefaultValue;
	}

	/// @note Returns a COPY: the map may rehash-free but still reallocate the string on the next write, so
	///       a view would be a lifetime trap in a caller's hands.
	[[nodiscard]] std::string GetString(std::string_view Key,
		std::string_view DefaultValue = std::string_view{}) const
	{
		const FAIBlackboardValue* Value = Find(Key);
		return (Value != nullptr && Value->ValueType == EAIBlackboardValueType::String)
			? Value->StringValue : std::string(DefaultValue);
	}

	[[nodiscard]] std::uint64_t GetEntityKey(std::string_view Key,
		std::uint64_t DefaultValue = 0) const
	{
		const FAIBlackboardValue* Value = Find(Key);
		return (Value != nullptr && Value->ValueType == EAIBlackboardValueType::EntityKey)
			? Value->EntityKeyValue : DefaultValue;
	}

	// ---- bookkeeping ---------------------------------------------------------------------------

	bool Remove(std::string_view Key)
	{
		const auto It = Entries.find(Key);
		if (It == Entries.end())
		{
			return false;
		}
		Entries.erase(It);
		return true;
	}

	void Clear() { Entries.clear(); }

	[[nodiscard]] std::size_t GetNum() const noexcept { return Entries.size(); }

	/// @brief Every key, ASCENDING (the map order), so an observation log is reproducible.
	[[nodiscard]] std::vector<std::string> GetKeys() const
	{
		std::vector<std::string> Keys;
		Keys.reserve(Entries.size());
		for (const auto& Pair : Entries)
		{
			Keys.push_back(Pair.first);
		}
		return Keys;
	}

	/// @brief The ordered table (read-only), for a caller that needs the values in one sweep.
	[[nodiscard]] const std::map<std::string, FAIBlackboardValue, FAIStringLess>& GetValues() const
	{
		return Entries;
	}

private:
	FAIBlackboardValue& Touch(std::string_view Key)
	{
		return Entries[std::string(Key)];
	}

	static void Reset(FAIBlackboardValue& Value) noexcept
	{
		Value.FloatValue     = 0.0f;
		Value.Int64Value     = 0;
		Value.BoolValue      = false;
		Value.Vec3Value      = FVec3{};
		Value.EntityKeyValue = 0;
		Value.StringValue.clear();
	}

	std::map<std::string, FAIBlackboardValue, FAIStringLess> Entries;
};

// ---- StateTree (flat IR) -------------------------------------------------------------------------

/// @brief What makes a transition eligible.
enum class EStateTreeTransitionTriggerType : std::uint8_t
{
	/// Evaluated on every tick while the state is running.
	OnTick           = 0,
	/// Eligible when the state's task reported `Succeeded`.
	OnStateCompleted = 1,
	/// Eligible when the state's task reported `Failed`.
	OnStateFailed    = 2,
	/// Eligible once the instance was sent `EventTag` (the event is consumed by the transition).
	OnEvent          = 3,
};

/// @brief The status a state task (and therefore a state) reports.
enum class EStateTreeStatusType : std::uint8_t
{
	Running   = 0,
	Succeeded = 1,
	Failed    = 2,
};

/// @brief The comparison a condition applies to one blackboard value.
enum class EStateTreeComparisonOpType : std::uint8_t
{
	Eq = 0,
	Ne = 1,
	Gt = 2,
	Ge = 3,
	Lt = 4,
	Le = 5,
};

/// @brief One guard: compare `BlackboardKey` against a constant operand or against `OperandKey`.
///
/// A missing key is `false` (an unauthored guard never fires); a TYPE MISMATCH is also `false` unless both
/// sides are numeric, in which case the comparison is done as `float`.
struct FStateTreeConditionDesc
{
	std::string                BlackboardKey;
	EStateTreeComparisonOpType ComparisonType = EStateTreeComparisonOpType::Eq;

	/// Constant operand, used only when `OperandKey` is empty.
	FAIBlackboardValue Operand;

	/// Non-empty: compare `BlackboardKey` against this second key instead of `Operand`.
	std::string OperandKey;

	/// Inverts the comparison (a caller convenience, not a second operator).
	bool bNegate = false;
};

/// @brief One transition out of a state.
struct FStateTreeTransitionDesc
{
	EStateTreeTransitionTriggerType TriggerType = EStateTreeTransitionTriggerType::OnStateCompleted;

	/// Index into `FStateTreeAssetDesc::States`; `KAIInvalidStateIndex` ends the tree (terminal).
	std::uint32_t TargetStateIndex = KAIInvalidStateIndex;

	/// Higher wins. Equal priorities are resolved by authored order (ascending).
	std::uint32_t Priority = 0;

	/// The transition must stay eligible this long before it fires (accumulated while running).
	float DelaySeconds = 0.0f;

	/// Required for `OnEvent`; ignored otherwise.
	std::string EventTag;

	/// Every guard must pass. An empty list means "always eligible".
	std::vector<FStateTreeConditionDesc> Conditions;
};

/// @brief One state: an optional task binding, its parent in the hierarchy, and its transitions.
///
/// **Hierarchy.** `ParentStateIndex` turns the flat array into a forest without a single graph edge
/// beyond a parent index: the chain `state -> parent -> ... -> root` IS the ancestor path, and a
/// transition between two states only has to exit the states below their **lowest common ancestor**
/// (LCA) and enter the states below it, which is the symmetry the runner guarantees.
///
/// `ParentStateIndex` must be strictly SMALLER than the state's own index (or
/// `KAIInvalidStateIndex` for a root). That single rule makes the ancestor chain walkable in one
/// ascending pass, makes a cycle unrepresentable, and is checked at registration.
struct FStateTreeStateDesc
{
	std::uint32_t StateId = 0;
	std::string   Name;

	/// Bound through `IAIService::BindTask`. Empty = no task.
	std::string TaskName;

	/// Used only when `TaskName` is empty (or unbound): the state succeeds after this many seconds.
	/// `0` keeps an unbound state running forever, which is the correct shape for a pure wait state.
	float TaskDurationSeconds = 0.0f;

	std::vector<FStateTreeTransitionDesc> Transitions;

	/// @brief Parent state in the hierarchy (`KAIInvalidStateIndex` = a root of the forest).
	///
	/// Must be strictly smaller than this state's index. `RootStateIndex` of the asset is entered
	/// together with all of its ancestors, so the very first tick already has a full active path.
	std::uint32_t ParentStateIndex = KAIInvalidStateIndex;

	/// @brief Minimum interval, in seconds, between two REAL ticks of this state (`0` = every tick).
	///
	/// A state that declares a positive interval **sleeps** after any tick that changed nothing: the
	/// next `TickInstance` calls that still fall inside the interval return the previous status
	/// without running the task, without advancing transition delays and -- the point of the feature --
	/// **without sorting the state's transition list**. `IAIService::GetNextScheduledTickSeconds`
	/// reports how long the sleep has left, which is exactly what a scheduler needs to skip the
	/// instance entirely instead of calling into it.
	float ScheduledTickIntervalSeconds = 0.0f;
};

/// @brief One Global Evaluator: a named callable that runs for the whole instance, not one state.
///
/// The callable itself is bound through `IAIService::BindEvaluator` and has the same shape as a task
/// callback (`FAIBlackboard&` in, `float Dt` in, a status out) so a host never needs a second
/// callback convention. The returned status is recorded but never changes the state machine: an
/// evaluator observes and refreshes, it does not decide.
struct FStateTreeEvaluatorDesc
{
	/// @brief Key into the evaluator table (`IAIService::BindEvaluator`). Empty = never runs.
	std::string EvaluatorName;

	/// @brief Minimum seconds between two invocations (`0` = every tick).
	float TickIntervalSeconds = 0.0f;

	/// @brief Higher runs first; equal priorities keep authored order (ascending).
	std::uint32_t Priority = 0;

	/// @brief Optional gate: every guard must pass, otherwise this evaluator is skipped this tick.
	///
	/// Any guard that reads a *sibling evaluator's* output belongs here, which is what makes the
	/// priority order meaningful instead of a comment.
	std::vector<FStateTreeConditionDesc> Conditions;

	/// @brief Inverts the gate (a convenience for "skip while X is high").
	bool bNegateConditions = false;
};

/// @brief A whole StateTree authored as a value (flat, no graph edges beyond transition targets).
struct FStateTreeAssetDesc
{
	std::uint64_t AssetId = 0;
	std::string   Name;

	std::vector<FStateTreeStateDesc> States;

	/// Index into `States` the instance starts in.
	std::uint32_t RootStateIndex = 0;

	/// @brief Global evaluators, run before the active state's task on every (or every Nth) tick.
	///
	/// An evaluator is the UE "Global Evaluator" role: it observes/refreshes the blackboard for the
	/// whole instance rather than for one state, so a shared "threat level" or "distance to player"
	/// is computed once instead of duplicated in every state. Order is `(Priority desc, authored
	/// order asc)` and is computed ONCE per instance, never re-sorted per frame.
	std::vector<FStateTreeEvaluatorDesc> GlobalEvaluators;
};

/// @brief 8-byte generational handle to one live StateTree instance.
struct FStateTreeInstanceHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FStateTreeInstanceHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FStateTreeInstanceHandle&) const noexcept = default;
};

// ---- BehaviorTree ---------------------------------------------------------------------------------

/// @brief The eight node types the linear runner understands.
enum class EBTNodeType : std::uint8_t
{
	/// First non-`Failed` child decides.
	Selector        = 0,
	/// First non-`Succeeded` child decides.
	Sequence        = 1,
	/// Ticks every child; succeeds when `SuccessThreshold` children succeeded.
	Parallel        = 2,
	/// One child; flips `Succeeded` / `Failed`, passes `Running` through.
	Inverter        = 3,
	/// One child; returns `Failed` while cooling down, otherwise ticks the child and arms on success.
	Cooldown        = 4,
	/// No child; evaluates `Condition` against the instance blackboard.
	BlackboardCheck = 5,
	/// No child; calls the task bound to `Name`.
	Task            = 6,
	/// One child; calls the task bound to `Name` on an interval while the branch is active.
	Service         = 7,
};

/// @brief How an observer reacts when its condition becomes true.
///
/// An observer is a `BlackboardCheck` leaf carrying a non-`None` value of this enum, declared as a
/// child of a `Selector` / `Sequence`. Observers are probed BEFORE the composite ticks its children,
/// so the composite can start at the observer instead of at index 0 -- which is exactly "the running
/// higher-priority branch is abandoned this frame". The abort also resets the decorator state
/// (cooldowns, service timers) of the abandoned subtree, so when that branch becomes active again it
/// restarts instead of resuming a half-finished cooldown.
///
/// The probe is a pure blackboard read (this is why the type is restricted to `BlackboardCheck` at
/// registration): an observer that ticked a task would run that task twice per frame.
enum class EBtObserverAbortType : std::uint8_t
{
	/// Never aborts (the default: a plain leaf).
	None          = 0,
	/// Aborts the observer's own branch -- the branch it is attached to restarts.
	Self          = 1,
	/// Aborts every lower-priority sibling *after* the observer.
	LowerPriority = 2,
	/// Both of the above.
	Both          = 3,
};

/// @brief One node of a BehaviorTree (`Children` are indices into `FBTTreeDesc::Nodes`).
struct FBTNodeDesc
{
	EBTNodeType NodeType = EBTNodeType::Task;

	/// The task name for `Task` / `Service` nodes, a diagnostic label for the rest.
	std::string Name;

	std::vector<std::uint32_t> Children;

	/// `Cooldown` only: seconds the node stays closed after a successful child tick (`0` = never closed).
	float CooldownSeconds = 0.0f;

	/// `Parallel` only: how many children must succeed (`-1` = all of them).
	std::int32_t SuccessThreshold = -1;

	/// `BlackboardCheck` only.
	FStateTreeConditionDesc Condition;

	/// @brief Observer role of this leaf (`None` for an ordinary node).
	///
	/// A non-`None` value is only legal on a `BlackboardCheck` node; `RegisterTree` rejects anything
	/// else rather than running a task twice per frame.
	EBtObserverAbortType ObserverAbortType = EBtObserverAbortType::None;

	/// `Service` only: seconds between two invocations of the bound task (`0` = every tick).
	///
	/// The first tick after the branch becomes active invokes the service immediately (UE's
	/// activation behaviour), then it re-arms for `ServiceIntervalSeconds`.
	float ServiceIntervalSeconds = 0.0f;
};

/// @brief A whole BehaviorTree authored as a value.
struct FBTTreeDesc
{
	std::uint64_t TreeId = 0;
	std::string   Name;

	std::vector<FBTNodeDesc> Nodes;
	std::uint32_t           RootNodeIndex = 0;
};

/// @brief 8-byte generational handle to one live BehaviorTree instance.
struct FBTInstanceHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FBTInstanceHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FBTInstanceHandle&) const noexcept = default;
};

// ---- Perception -----------------------------------------------------------------------------------

/// @brief How an observer senses.
struct FAIPerceptionConfig
{
	float SightRadius          = 20.0f;
	/// Half of the horizontal field of view, in radians (a forward vector of length 0 means 360 degrees).
	float HalfFovRadians       = 1.04719755f;
	float HearingRadius        = 15.0f;
	float MemoryDurationSeconds = 5.0f;
};

/// @brief Which sense produced a stimulus / a memory entry.
enum class EAIStimulusType : std::uint8_t
{
	Sight  = 0,
	Hearing = 1,
	Damage = 2,
	Custom = 3,
};

/// @brief One stimulus a caller wants an observer to consider.
struct FAIStimulus
{
	std::uint64_t   TargetEntityKey = 0;
	FVec3           Position{};
	float           Strength   = 1.0f;
	EAIStimulusType StimulusType = EAIStimulusType::Sight;
};

/// @brief One remembered target of one observer.
struct FAIPerceivedTarget
{
	std::uint64_t   TargetEntityKey     = 0;
	FVec3           LastKnownPosition{};
	float           LastSeenAgeSeconds  = 0.0f;
	float           Confidence          = 0.0f;
	EAIStimulusType LastStimulusType    = EAIStimulusType::Sight;
};

/// @brief Optional occlusion probe: `true` when the segment is CLEAR. Bound through `BindLineOfSight`.
using FAILineOfSightFn = TUniqueFunction<bool(const FVec3& From, const FVec3& To)>;

// ---- EQS ------------------------------------------------------------------------------------------

/// @brief A square grid of candidate positions around `Origin`, scored against `TargetPosition`.
struct FEqsGridQueryDesc
{
	FVec3 Origin{};
	float GridHalfExtent   = 10.0f;
	float Spacing          = 2.0f;
	float PreferredDistance = 5.0f;
	FVec3 TargetPosition{};
};

/// @brief One scored candidate.
struct FEqsScoredPoint
{
	FVec3         Position{};
	float         Score = 0.0f;
	std::uint32_t CellX = 0;
	std::uint32_t CellZ = 0;
};

// ---- EQS: the composable, weighted, time-sliced query ---------------------------------------------

/// @brief One test a weighted EQS query can stack. Every test is independent and returns `[0, 1]`.
enum class EEqsTestType : std::uint8_t
{
	/// `1 - clamp(|distance(candidate, Target) - PreferredValue| / ToleranceBand)`.
	Distance    = 0,
	/// `1` when the bound line-of-sight probe is CLEAR, `0` when it is blocked (`1` when unbound).
	LineOfSight = 1,
	/// Cover quality: `(1 + dot(normalize(candidate - Target), normalize(Vector))) * 0.5`.
	CoverDot    = 2,
	/// `1 - clamp(pathCost / MaxPathCost)` from the bound path-cost probe (`0` when unbound).
	PathCost    = 3,
	Count       = 4,
};

/// @brief One entry of the composable test stack.
struct FEqsTestDesc
{
	EEqsTestType TestType = EEqsTestType::Distance;

	/// @brief Relative weight. The final score is `sum(w_i * s_i) / sum(|w_i|)`, i.e. normalised to
	///        `[0, 1]` no matter how many tests or how large the weights are.
	float Weight = 1.0f;

	/// `Distance`: the ideal distance to `TargetPosition`.
	float PreferredValue = 0.0f;

	/// `Distance`: the half-width of the ideal band (a non-positive value falls back to the grid
	/// half-extent, so an authored `0` never divides by zero).
	float ToleranceBand = 1.0f;

	/// `CoverDot`: the cover plane normal (the direction a target would look FROM).
	FVec3 Vector{ 0.0f, 0.0f, 1.0f };

	/// @brief Inverts the test's score (`s = 1 - s`), the usual way to say "avoid this".
	bool bInvert = false;
};

/// @brief A weighted, composable EQS query over the same square grid `FEqsGridQueryDesc` describes.
struct FEqsWeightedQueryDesc
{
	FVec3 Origin{};
	FVec3 TargetPosition{};
	float GridHalfExtent = 10.0f;
	float Spacing        = 2.0f;

	/// @brief The test stack, evaluated in authored order. An empty stack scores every candidate `0`.
	std::span<const FEqsTestDesc> Tests{};

	/// @brief `PathCost` normaliser: a cost at or above this scores `0`.
	float MaxPathCost = 1.0f;
};

/// @brief What one `StepEqsQuery` call did.
struct FEqsStepOutput
{
	std::uint32_t NumCandidatesEvaluated = 0; ///< this call
	std::uint32_t NumCandidatesRemaining = 0; ///< still to evaluate
	std::uint32_t NumTestsRun            = 0; ///< test evaluations performed this call
	float         BestScore              = 0.0f;
	bool          bComplete              = false;
};

/// @brief Path-cost probe for the `PathCost` test: metres of travel, `NaN`/negative = unreachable.
using FEqsPathCostFn = TUniqueFunction<float(const FVec3& From, const FVec3& To)>;

// ---- The service -----------------------------------------------------------------------------------

/// @brief Which task function a declarative `TaskName` resolves to (move-only, owned by the service).
using FStateTreeTaskFn = TUniqueFunction<EStateTreeStatusType(FAIBlackboard&, float Dt)>;

/// @brief Cumulative per-instance StateTree telemetry (the observability the sleep tick needs).
struct FStateTreeRuntimeStats
{
	std::uint32_t NumTicks                  = 0;
	/// @brief Ticks that were skipped entirely because the instance was asleep.
	std::uint32_t NumScheduledTicksSkipped  = 0;
	/// @brief Transitions whose eligibility was actually evaluated (NOT the whole list).
	std::uint32_t NumTransitionsEvaluated   = 0;
	std::uint32_t NumTransitionsFired       = 0;
	std::uint32_t NumStatesEntered          = 0;
	std::uint32_t NumStatesExited           = 0;
	/// @brief How many times the hierarchy was cut at a lowest common ancestor.
	std::uint32_t NumLcaResolutions         = 0;
	std::uint32_t NumEvaluatorsRun          = 0;
	bool          bSleeping                 = false;
};

/// @brief Cumulative per-instance BehaviorTree telemetry.
struct FBehaviorTreeRuntimeStats
{
	std::uint32_t NumTicks              = 0;
	std::uint32_t NumNodesTicked        = 0;
	/// @brief Observer aborts that fired (`Self` + `LowerPriority` + `Both`).
	std::uint32_t NumObserverAborts     = 0;
	std::uint32_t NumLowerPriorityAborts = 0;
	std::uint32_t NumServicesInvoked    = 0;
	/// @brief Subtree entries whose decorator state an abort reset.
	std::uint32_t NumNodesAborted       = 0;
};

/// @brief The declarative AI mechanism: StateTree + BehaviorTree + perception + EQS.
///
/// @warning One instance is owned by one thread (the AI update phase). The service has no internal lock:
///          the blackboards are handed out as mutable pointers on purpose, and a locked blackboard would
///          simply push the same race one frame later.
class IAIService
{
public:
	virtual ~IAIService() = default;

	// ---- StateTree ------------------------------------------------------------------------------

	/// @brief Registers (or replaces) a flat StateTree asset.
	/// @return `false` for `AssetId == 0`, an empty state list, an out-of-range root, a transition whose
	///         target is neither `KAIInvalidStateIndex` nor a real state, or a non-finite timer.
	virtual bool RegisterAsset(const FStateTreeAssetDesc& Asset) = 0;

	/// @brief Creates one running instance of a registered asset for one entity key.
	/// @return An invalid handle when the asset is unknown (nothing is created).
	virtual FStateTreeInstanceHandle CreateInstance(std::uint64_t AssetId, std::uint64_t EntityKey) = 0;

	/// @brief Binds (or rebinds) the callable a declarative task name resolves to. Global to the service.
	/// @return `false` for an empty name or an empty callable.
	virtual bool BindTask(std::string_view TaskName, FStateTreeTaskFn Fn) = 0;

	/// @brief Advances one instance by `Dt` and returns the status of the state it ends the tick in.
	virtual EStateTreeStatusType TickInstance(FStateTreeInstanceHandle Handle, float Dt) = 0;

	/// @brief The `StateId` of the state the instance is currently in (`0` for an invalid handle).
	[[nodiscard]] virtual std::uint32_t GetActiveStateId(FStateTreeInstanceHandle Handle) const = 0;

	/// @brief The instance's blackboard (`nullptr` for an invalid handle). Mutable on purpose.
	[[nodiscard]] virtual FAIBlackboard* GetBlackboard(FStateTreeInstanceHandle Handle) = 0;

	/// @brief Queues an event tag for the instance; the next `OnEvent` transition with that tag consumes it.
	/// @return `false` for an invalid handle or an empty tag.
	virtual bool SendEvent(FStateTreeInstanceHandle Handle, std::string_view EventTag) = 0;

	// ---- BehaviorTree ---------------------------------------------------------------------------

	/// @brief Registers (or replaces) a flat BehaviorTree asset.
	/// @return `false` for `TreeId == 0`, an empty node list, an out-of-range root, or a child index that
	///         does not address a node.
	virtual bool RegisterTree(const FBTTreeDesc& Tree) = 0;

	/// @brief Creates one running BehaviorTree instance for one entity key.
	virtual FBTInstanceHandle CreateBTInstance(std::uint64_t TreeId, std::uint64_t EntityKey) = 0;

	/// @brief Advances one BehaviorTree instance by `Dt` (re-evaluated from the root every tick).
	virtual EStateTreeStatusType TickBTInstance(FBTInstanceHandle Handle, float Dt) = 0;

	/// @brief The instance's blackboard (`nullptr` for an invalid handle).
	[[nodiscard]] virtual FAIBlackboard* GetBTBlackboard(FBTInstanceHandle Handle) = 0;

	// ---- Perception -----------------------------------------------------------------------------

	/// @brief Sets the sensing radii / memory window (non-finite or negative values are rejected).
	virtual bool SetPerceptionConfig(const FAIPerceptionConfig& Config) = 0;

	/// @brief Binds (or clears, with an empty callable) the optional occlusion probe.
	virtual void BindLineOfSight(FAILineOfSightFn Fn) = 0;

	/// @brief Sight pass for one observer.
	///
	/// Every remembered entry ages by `Dt`; a candidate inside `SightRadius`, inside `HalfFovRadians` of
	/// `ObserverForward` (a zero forward vector means 360 degrees) and clear of the occlusion probe
	/// refreshes / inserts its target with confidence `min(1, Strength)` and age 0.
	/// @return How many targets are remembered afterwards.
	virtual std::size_t UpdateSight(std::uint64_t ObserverEntityKey, const FVec3& ObserverPosition,
		const FVec3& ObserverForward, std::span<const FAIStimulus> Candidates, float Dt) = 0;

	/// @brief Hearing pass: a noise inside `HearingRadius` refreshes the target as `Hearing`.
	/// @return `1` when the observer heard it, `0` when it was out of range or rejected.
	virtual std::size_t ReportNoise(std::uint64_t ObserverEntityKey, const FVec3& ObserverPosition,
		const FAIStimulus& Noise) = 0;

	/// @brief Ages every observer's memory by `Dt` and drops entries older than the memory window.
	virtual void TickMemory(float Dt) = 0;

	/// @brief One observer's remembered targets, ASCENDING by entity key.
	[[nodiscard]] virtual std::vector<FAIPerceivedTarget> GetPerceivedTargets(
		std::uint64_t ObserverEntityKey) const = 0;

	// ---- EQS ------------------------------------------------------------------------------------

	/// @brief Scores a square candidate grid and returns it sorted best-first.
	///
	/// `Score = 0.6 * distanceTerm + 0.4 * proximityTerm`, where `distanceTerm` rewards candidates whose
	/// distance to `TargetPosition` is close to `PreferredDistance` and `proximityTerm` rewards staying
	/// near `Origin`. Ties are broken by `(CellZ asc, CellX asc)`, so the ranking is reproducible.
	/// @return An empty list for a non-positive spacing or a non-finite origin.
	virtual std::vector<FEqsScoredPoint> RunGridQuery(const FEqsGridQueryDesc& Query) const = 0;

	// ---- Lifetime -------------------------------------------------------------------------------

	/// @brief Drops every asset, tree, instance, task binding, memory entry and the occlusion probe.
	virtual void Clear() = 0;

	// =============================================================================================
	// Wave 3 additions. Appended after every pre-existing slot on purpose: the vtable layout of
	// slots 0..N is frozen, so an already-compiled consumer keeps working unmodified.
	// =============================================================================================

	// ---- StateTree: hierarchy, global evaluators, scheduled / sleep tick -------------------------

	/// @brief Binds (or rebinds) the callable a Global Evaluator name resolves to.
	/// @return `false` for an empty name or an empty callable.
	virtual bool BindEvaluator(std::string_view EvaluatorName, FStateTreeTaskFn Fn) = 0;

	/// @brief The active state path of one instance, ROOT FIRST, leaf last.
	///
	/// This is the hierarchy the LCA rule operates on: a transition from the leaf to a state whose
	/// ancestor chain shares a prefix of length `K` exits every state BELOW `K` and enters every state
	/// below `K` of the new chain, leaving the shared ancestors untouched. An instance with no
	/// authored `ParentStateIndex` answers a one-element path, which is the pre-Wave-3 behaviour.
	/// @return An empty vector for an invalid handle.
	[[nodiscard]] virtual std::vector<std::uint32_t> GetActiveStatePath(
		FStateTreeInstanceHandle Handle) const = 0;

	/// @brief How many times `StateIndex` was entered on this instance (symmetry is `Enter == Exit`).
	[[nodiscard]] virtual std::uint32_t GetStateEnterCount(FStateTreeInstanceHandle Handle,
		std::uint32_t StateIndex) const = 0;

	/// @brief How many times `StateIndex` was exited on this instance.
	[[nodiscard]] virtual std::uint32_t GetStateExitCount(FStateTreeInstanceHandle Handle,
		std::uint32_t StateIndex) const = 0;

	/// @brief Cumulative tick/sleep/LCA telemetry for one instance.
	[[nodiscard]] virtual FStateTreeRuntimeStats GetStateTreeStats(
		FStateTreeInstanceHandle Handle) const = 0;

	/// @brief Seconds until the instance next NEEDS a tick (`0` = it needs one now, i.e. it is awake).
	///
	/// A sleeping instance reports the remainder of its `ScheduledTickIntervalSeconds`; a scheduler
	/// can therefore skip the instance entirely for that many seconds. `SendEvent` and
	/// `WakeStateTree` both wake it immediately, which is why an external stimulus is never delayed
	/// by a sleep.
	[[nodiscard]] virtual float GetNextScheduledTickSeconds(FStateTreeInstanceHandle Handle) const = 0;

	/// @brief Cancels a sleep so the next tick runs the state for real.
	/// @return `false` for an invalid handle.
	virtual bool WakeStateTree(FStateTreeInstanceHandle Handle) = 0;

	// ---- BehaviorTree: observer aborts + services ------------------------------------------------

	/// @brief Cumulative abort/service telemetry for one BehaviorTree instance.
	[[nodiscard]] virtual FBehaviorTreeRuntimeStats GetBTRuntimeStats(FBTInstanceHandle Handle) const = 0;

	// ---- EQS: composable tests, normalised weighting, time slicing -------------------------------

	/// @brief Binds (or clears, with an empty callable) the `PathCost` probe.
	///
	/// The probe answers "how many metres does it cost to walk from A to B"; `NaN` or a negative
	/// value means "unreachable" and scores the candidate `0`. Nothing in this plugin links a
	/// navigation or physics service: the probe is the only seam.
	virtual void BindEqsPathCost(FEqsPathCostFn Fn) = 0;

	/// @brief Starts a weighted query and returns its id (`0` = the query was refused).
	///
	/// The candidate grid is generated eagerly (it is bounded by `KAIEqsMaxPoints`); the SCORING is
	/// what is sliced, so `StartEqsQuery` is O(candidates) and `StepEqsQuery` is O(MaxCandidates).
	virtual std::uint32_t StartEqsQuery(const FEqsWeightedQueryDesc& Query) = 0;

	/// @brief Scores at most `MaxCandidates` more candidates (`0` = evaluate the rest now).
	///
	/// Slicing cannot change the answer: the sort happens once, on the completed candidate set, so a
	/// query stepped in ten slices and the same query stepped in one call produce identical bytes.
	virtual FEqsStepOutput StepEqsQuery(std::uint32_t QueryId, std::uint32_t MaxCandidates) = 0;

	/// @brief Drops a running query (a completed one answers `false`).
	virtual bool CancelEqsQuery(std::uint32_t QueryId) = 0;

	/// @brief Copies a COMPLETED query's scored candidates, best first.
	/// @return How many entries of `OutPoints` were written (`0` while the query is incomplete).
	virtual std::uint32_t GetEqsQueryResult(std::uint32_t QueryId,
		std::span<FEqsScoredPoint> OutPoints) const = 0;

	/// @brief The total candidate count of a query (`0` for an unknown id).
	[[nodiscard]] virtual std::uint32_t GetEqsQueryCandidateCount(std::uint32_t QueryId) const = 0;
};

/// @brief Anonymous cross-DLL lookup of the AI service (`nullptr` when `AI` is absent).
[[nodiscard]] inline IAIService* GetAIService() noexcept
{
	return GetService<IAIService>();
}

static_assert(sizeof(FStateTreeInstanceHandle) == 8 && sizeof(FBTInstanceHandle) == 8,
	"Every AI instance handle must stay an 8-byte {Index, Generation} value (memcpy-safe across the ABI)");
static_assert(std::is_trivially_copyable_v<FStateTreeInstanceHandle>
		&& std::is_trivially_copyable_v<FBTInstanceHandle>
		&& std::is_trivially_copyable_v<FAIStimulus>
		&& std::is_trivially_copyable_v<FEqsScoredPoint>
		&& std::is_trivially_copyable_v<FEqsStepOutput>
		&& std::is_trivially_copyable_v<FStateTreeRuntimeStats>
		&& std::is_trivially_copyable_v<FBehaviorTreeRuntimeStats>,
	"Handles, stimuli, scored points and telemetry cross the DLL boundary as memcpy-safe values");

} // namespace Maho
