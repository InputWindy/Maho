/// @file
/// @brief Anonymous `Input.dll`: the pure-mechanism action / context / modifier / trigger pipeline
///        behind `IInputService`.
///
/// Structure (why it is shaped this way):
///   - **Ordered vectors only.** Actions, contexts, mappings and frame events live in `std::vector`s
///     and are walked linearly. Nothing is keyed by a hash, so the result of a tick depends only on
///     the sample span and the registration order -- never on addresses or bucket layout.
///   - **Priority is recomputed, never cached.** `SetContextPriority` only writes the number; the
///     rank order is rebuilt at the top of every `Tick`. Insertion / removal therefore cannot leave a
///     stale ordering behind, and the tie-break is the context's registration order.
///   - **Consumption is a per-key rank, not a flag.** For every sampled key the service finds the
///     rank of the highest-priority context that both maps that key and sets `bConsumeInput`; a
///     mapping at a strictly lower rank is skipped. One pass, no per-frame allocation.
///   - **Trigger runtimes are per (mapping, trigger) pairs** and survive frames, because a `Hold` or a
///     `Pulse` is a state machine over time. A blocked (consumed) mapping is skipped WITHOUT advancing
///     its runtimes, so a context pop resumes an interaction instead of restarting it.
///   - **Value folding is per component, magnitude wins.** `W` + `D` on one `Axis2D` action composes
///     into a diagonal; `W` + `S` cannot add up to `2`, because two opposing keys of equal magnitude
///     resolve to the earlier one.
///   - **Only event frames contribute.** A mapping whose trigger reported no event this frame folds
///     nothing, which makes a one-shot (`Pressed`) action report zero on the frames after the fire
///     instead of holding a stale value for ever.
#include <Core/Module/Module.h>
#include <Input/IInput.h>
#include <Log/ILog.h>
#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace
{

using Maho::EInputModifierType;
using Maho::EInputTriggerEventType;
using Maho::EInputTriggerType;
using Maho::EInputValueType;
using Maho::FInputActionDesc;
using Maho::FInputActionState;
using Maho::FInputKeyMappingDesc;
using Maho::FInputMappingContextDesc;
using Maho::FInputModifierDesc;
using Maho::FInputTriggerDesc;
using Maho::FRawKeySample;
using Maho::FVec3;

/// @brief Squared magnitude below which a vector is treated as "no axis value at all".
inline constexpr float KValueEpsilonSq = 1.0e-12f;

/// @brief Floor for every authored duration, so a zero-length trigger cannot divide by zero.
inline constexpr float KMinTriggerSeconds = 1.0e-3f;

/// @brief The sentinel rank meaning "no context consumes this key".
inline constexpr std::size_t KNoRank = static_cast<std::size_t>(-1);

/// @brief The implicit rule of a mapping that declares no trigger at all: one plain `Down`.
constexpr FInputTriggerDesc KDefaultTrigger{};

/// @brief Live state of ONE trigger of ONE mapping (a `Hold` accumulator lives here, not in the desc).
struct FTriggerRuntime
{
	float ElapsedSeconds   = 0.0f;
	float PulseAccumulator = 0.0f;
	bool  bDownLastFrame     = false;
	bool  bActuatedLastFrame = false;
	bool  bHoldFired         = false;
	bool  bTapExpired        = false;
};

/// @brief The trigger runtimes of one mapping (parallel to the mapping's effective trigger list).
struct FMappingRuntime
{
	std::vector<FTriggerRuntime> Triggers;
};

/// @brief One live mapping context: its description, its runtimes and its registration order.
struct FContextRecord
{
	FInputMappingContextDesc    Desc;
	std::vector<FMappingRuntime> Mappings;
	std::uint64_t               InsertionOrder = 0;
};

/// @brief One registered action: its description and the state published for the last frame.
struct FActionRecord
{
	FInputActionDesc Desc;
	FInputActionState State;
};

/// @brief Per-frame folding target for one action (reset at the top of every `Tick`).
struct FActionAccumulator
{
	FVec3                  Value{};
	EInputTriggerEventType EventType     = EInputTriggerEventType::None;
	int                    EventPriority = -1;
	float                  ElapsedSeconds = 0.0f;
};

/// @brief The consumption claim of one sampled key: contexts ranked BELOW this one do not see it.
struct FKeyClaim
{
	std::int32_t KeyCode      = 0;
	std::size_t  ConsumerRank = KNoRank;
};

/// @brief Event precedence used when several triggers of one action fire in the same frame.
///
/// A discrete event always beats a passive one (`Triggered` over `Ongoing`), and a terminal event
/// (`Completed` / `Canceled`) beats silence -- so a reused action can never keep a stale event.
[[nodiscard]] constexpr int EventPriorityOf(EInputTriggerEventType Type) noexcept
{
	switch (Type)
	{
	case EInputTriggerEventType::Triggered: return 4;
	case EInputTriggerEventType::Started:   return 3;
	case EInputTriggerEventType::Ongoing:   return 2;
	case EInputTriggerEventType::Canceled:  return 1;
	case EInputTriggerEventType::Completed: return 0;
	case EInputTriggerEventType::None:      break;
	}
	return -1;
}

/// @brief Whether the event means "an interaction is alive right now".
[[nodiscard]] constexpr bool IsActiveEvent(EInputTriggerEventType Type) noexcept
{
	return Type == EInputTriggerEventType::Started || Type == EInputTriggerEventType::Ongoing
		|| Type == EInputTriggerEventType::Triggered;
}

/// @brief Clamps a value to the components its value type owns (and normalizes `Digital` to +-1).
[[nodiscard]] FVec3 ClampToValueType(EInputValueType Type, const FVec3& Value) noexcept
{
	FVec3 Result{};
	switch (Type)
	{
	case EInputValueType::Digital:
		Result.X = (Value.X > 0.0f) ? 1.0f : ((Value.X < 0.0f) ? -1.0f : 0.0f);
		break;
	case EInputValueType::Axis1D:
		Result.X = Value.X;
		break;
	case EInputValueType::Axis2D:
		Result.X = Value.X;
		Result.Y = Value.Y;
		break;
	case EInputValueType::Axis3D:
		Result = Value;
		break;
	}
	return Result;
}

/// @brief Applies ONE modifier link.
[[nodiscard]] FVec3 ApplyModifier(const FInputModifierDesc& Modifier, const FVec3& Value) noexcept
{
	FVec3 Result = Value;
	switch (Modifier.ModifierType)
	{
	case EInputModifierType::Negate:
		Result = FVec3{
			Modifier.bNegateX ? -Value.X : Value.X,
			Modifier.bNegateY ? -Value.Y : Value.Y,
			Modifier.bNegateZ ? -Value.Z : Value.Z };
		break;
	case EInputModifierType::SwizzleYXZ:
		Result = FVec3{ Value.Y, Value.X, Value.Z };
		break;
	case EInputModifierType::Scale:
		Result = FVec3{
			Value.X * Modifier.Scale.X, Value.Y * Modifier.Scale.Y, Value.Z * Modifier.Scale.Z };
		break;
	case EInputModifierType::DeadZone:
	{
		const float Inner     = std::max(Modifier.DeadZoneInner, 0.0f);
		const float Outer     = Modifier.DeadZoneOuter;
		const float Magnitude = Value.Length();
		if (!(Outer > Inner))
		{
			// A degenerate band is a hard cut-off, never a divide by zero.
			Result = (Magnitude > Inner) ? Value : FVec3{};
		}
		else if (!(Magnitude > Inner))
		{
			Result = FVec3{};
		}
		else
		{
			const float Mapped = std::min((Magnitude - Inner) / (Outer - Inner), 1.0f);
			Result             = Value * (Mapped / Magnitude);
		}
		break;
	}
	case EInputModifierType::Clamp:
	{
		const FVec3 Low{ std::min(Modifier.ClampMin.X, Modifier.ClampMax.X),
			std::min(Modifier.ClampMin.Y, Modifier.ClampMax.Y),
			std::min(Modifier.ClampMin.Z, Modifier.ClampMax.Z) };
		const FVec3 High{ std::max(Modifier.ClampMin.X, Modifier.ClampMax.X),
			std::max(Modifier.ClampMin.Y, Modifier.ClampMax.Y),
			std::max(Modifier.ClampMin.Z, Modifier.ClampMax.Z) };
		Result = FVec3{ std::clamp(Value.X, Low.X, High.X), std::clamp(Value.Y, Low.Y, High.Y),
			std::clamp(Value.Z, Low.Z, High.Z) };
		break;
	}
	}
	return Result;
}

/// @brief Applies a mapping's whole modifier chain, left to right.
[[nodiscard]] FVec3 ApplyModifierChain(const std::vector<FInputModifierDesc>& Chain, const FVec3& Value)
{
	FVec3 Result = Value;
	for (const FInputModifierDesc& Modifier : Chain)
	{
		Result = ApplyModifier(Modifier, Result);
	}
	return Result;
}

/// @brief What one trigger decided for this frame.
struct FTriggerOutcome
{
	EInputTriggerEventType EventType      = EInputTriggerEventType::None;
	float                  ElapsedSeconds = 0.0f;
};

/// @brief Advances ONE trigger state machine by one frame.
///
/// The six rules are spelled out in `<Input/IInput.h>`; this function is the only place that reads
/// `bDownLastFrame`, so a rule can never desynchronize from the shared edges.
///
/// @param bDown     The key is physically down this frame.
/// @param bActuated `bDown` AND the value cleared the trigger's actuation threshold (or the action is
///                  digital, where any press counts).
[[nodiscard]] FTriggerOutcome AdvanceTrigger(const FInputTriggerDesc& Desc, FTriggerRuntime& Runtime,
	bool bDown, bool bActuated, float Dt) noexcept
{
	const bool bJustPressed  = bDown && !Runtime.bDownLastFrame;
	const bool bJustReleased = !bDown && Runtime.bDownLastFrame;

	if (bDown)
	{
		Runtime.ElapsedSeconds += Dt;
	}

	FTriggerOutcome Outcome{};
	Outcome.ElapsedSeconds = Runtime.ElapsedSeconds;

	switch (Desc.TriggerType)
	{
	case EInputTriggerType::Down:
		if (bJustPressed)
		{
			Outcome.EventType = EInputTriggerEventType::Triggered;
		}
		else if (bDown)
		{
			Outcome.EventType = EInputTriggerEventType::Ongoing;
		}
		else if (bJustReleased)
		{
			Outcome.EventType = EInputTriggerEventType::Completed;
		}
		break;

	case EInputTriggerType::Pressed:
		if (bActuated && !Runtime.bActuatedLastFrame)
		{
			Outcome.EventType = EInputTriggerEventType::Triggered;
		}
		break;

	case EInputTriggerType::Released:
		if (bJustReleased)
		{
			Outcome.EventType = EInputTriggerEventType::Triggered;
		}
		break;

	case EInputTriggerType::Hold:
	{
		const float HoldSeconds = std::max(Desc.HoldTimeSeconds, KMinTriggerSeconds);
		if (bJustPressed)
		{
			Runtime.bHoldFired = false;
		}

		if (bJustReleased)
		{
			// The fire either happened or it did not; a release never retracts one that did.
			Outcome.EventType = Runtime.bHoldFired ? EInputTriggerEventType::Completed
												   : EInputTriggerEventType::Canceled;
		}
		else if (bDown && !Runtime.bHoldFired && Runtime.ElapsedSeconds >= HoldSeconds)
		{
			Runtime.bHoldFired = true;
			Outcome.EventType  = EInputTriggerEventType::Triggered;
		}
		else if (bDown)
		{
			Outcome.EventType = bJustPressed ? EInputTriggerEventType::Started
											 : EInputTriggerEventType::Ongoing;
		}
		break;
	}

	case EInputTriggerType::Tap:
	{
		const float MaxHoldSeconds = std::max(Desc.TapMaxTimeSeconds, KMinTriggerSeconds);
		if (bJustPressed)
		{
			Runtime.bTapExpired = false;
		}

		if (bJustReleased)
		{
			Outcome.EventType = (Runtime.ElapsedSeconds <= MaxHoldSeconds)
				? EInputTriggerEventType::Triggered
				: EInputTriggerEventType::Canceled;
		}
		else if (bDown && Runtime.ElapsedSeconds > MaxHoldSeconds)
		{
			// The window closed while the key is still down: say so ONCE, then stay silent.
			if (!Runtime.bTapExpired)
			{
				Runtime.bTapExpired = true;
				Outcome.EventType   = EInputTriggerEventType::Canceled;
			}
		}
		else if (bDown)
		{
			Outcome.EventType = bJustPressed ? EInputTriggerEventType::Started
											 : EInputTriggerEventType::Ongoing;
		}
		break;
	}

	case EInputTriggerType::Pulse:
	{
		const float IntervalSeconds = std::max(Desc.PulseIntervalSeconds, KMinTriggerSeconds);
		if (bJustPressed)
		{
			Runtime.PulseAccumulator = 0.0f;
			Outcome.EventType        = EInputTriggerEventType::Triggered;
		}
		else if (bJustReleased)
		{
			Outcome.EventType = EInputTriggerEventType::Completed;
		}
		else if (bDown)
		{
			Runtime.PulseAccumulator += Dt;
			if (Runtime.PulseAccumulator >= IntervalSeconds)
			{
				// At most one pulse per frame: a long step can never flood the event list.
				Runtime.PulseAccumulator -= IntervalSeconds;
				if (Runtime.PulseAccumulator >= IntervalSeconds)
				{
					Runtime.PulseAccumulator = 0.0f;
				}
				Outcome.EventType = EInputTriggerEventType::Triggered;
			}
			else
			{
				Outcome.EventType = EInputTriggerEventType::Ongoing;
			}
		}
		break;
	}
	}

	Runtime.bDownLastFrame     = bDown;
	Runtime.bActuatedLastFrame = bActuated;
	if (bJustReleased)
	{
		// Every per-interaction accumulator restarts with the next press, never mid-air.
		Runtime.ElapsedSeconds   = 0.0f;
		Runtime.PulseAccumulator = 0.0f;
		Runtime.bHoldFired       = false;
		Runtime.bTapExpired      = false;
	}
	return Outcome;
}

/// @brief The anonymous `Input` module: `IModule` + `IInputService`.
class FInputModule final
	: public Maho::IModule
	, public Maho::IInputService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IInputService ─────────────────────────────────────────────────────────────────────────
	bool RegisterAction(const FInputActionDesc& Desc) override;
	bool AddMappingContext(const FInputMappingContextDesc& Desc) override;
	bool RemoveMappingContext(std::uint64_t ContextId) override;
	bool SetContextPriority(std::uint64_t ContextId, std::int32_t Priority) override;

	void Tick(std::span<const FRawKeySample> Samples, float DeltaSeconds) override;

	[[nodiscard]] const FInputActionState* GetActionState(std::uint64_t ActionId) const override;
	[[nodiscard]] std::span<const FInputActionState> GetFrameEvents() const override;

	void Clear() override;

private:
	[[nodiscard]] FActionRecord* FindAction(std::uint64_t ActionId) noexcept;
	[[nodiscard]] const FActionRecord* FindAction(std::uint64_t ActionId) const noexcept;
	[[nodiscard]] std::size_t FindContextIndex(std::uint64_t ContextId) const noexcept;

	[[nodiscard]] static const FRawKeySample* FindSample(std::span<const FRawKeySample> Samples,
		std::int32_t KeyCode) noexcept;

	[[nodiscard]] static bool ContextMapsKey(const FInputMappingContextDesc& Desc,
		std::int32_t KeyCode) noexcept;

	/// @brief Whether a mapping at `Rank` is hidden by a higher-priority consuming context.
	[[nodiscard]] bool IsKeyConsumed(std::int32_t KeyCode, std::size_t Rank) const noexcept;

	/// @brief Rebuilds a context's trigger runtimes after an insert or a replacement.
	void ResetContextRuntimes(FContextRecord& Record);

	/// @brief Folds one reported event of one mapping into its action's accumulator.
	void FoldEvent(std::size_t ActionIndex, const FVec3& Value, const FTriggerOutcome& Outcome);

	std::vector<FActionRecord>     Actions;
	std::vector<FContextRecord>    Contexts;
	std::vector<FInputActionState> FrameEvents;

	// ── per-tick scratch, capacity retained so a steady-state frame allocates nothing ─────────
	std::vector<std::size_t>       ContextOrder;
	std::vector<FKeyClaim>         KeyClaims;
	std::vector<FActionAccumulator> Accumulators;

	std::uint64_t NextInsertionOrder = 1;
};

// ── IModule ──────────────────────────────────────────────────────────────────────────────────────

bool FInputModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetInputService() != nullptr)
	{
		MAHO_LOG_ERROR("Input", "an IInputService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IInputService>(this))
	{
		MAHO_LOG_ERROR("Input", "the IInputService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("Input", "action / mapping-context / modifier / trigger pipeline installed");
	return true;
}

void FInputModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IInputService>(this);

	Clear();

	MAHO_LOG_INFO("Input", "input service shut down (every action, context and runtime released)");
}

// ── authoring ────────────────────────────────────────────────────────────────────────────────────

bool FInputModule::RegisterAction(const FInputActionDesc& Desc)
{
	if (Desc.ActionId == 0)
	{
		return false;
	}

	if (FActionRecord* Existing = FindAction(Desc.ActionId))
	{
		Existing->Desc  = Desc;
		Existing->State = FInputActionState{};
		Existing->State.ActionId  = Desc.ActionId;
		Existing->State.ValueType = Desc.ValueType;
		return true;
	}

	FActionRecord Record{};
	Record.Desc               = Desc;
	Record.State.ActionId     = Desc.ActionId;
	Record.State.ValueType    = Desc.ValueType;
	Actions.push_back(std::move(Record));
	return true;
}

bool FInputModule::AddMappingContext(const FInputMappingContextDesc& Desc)
{
	if (Desc.ContextId == 0)
	{
		return false;
	}

	const std::size_t ExistingIndex = FindContextIndex(Desc.ContextId);
	if (ExistingIndex < Contexts.size())
	{
		// Replacement keeps the original registration order (and therefore the tie-break).
		FContextRecord& Record = Contexts[ExistingIndex];
		Record.Desc            = Desc;
		ResetContextRuntimes(Record);
		return true;
	}

	FContextRecord Record{};
	Record.Desc           = Desc;
	Record.InsertionOrder = NextInsertionOrder++;
	ResetContextRuntimes(Record);
	Contexts.push_back(std::move(Record));
	return true;
}

bool FInputModule::RemoveMappingContext(std::uint64_t ContextId)
{
	const std::size_t Index = FindContextIndex(ContextId);
	if (Index >= Contexts.size())
	{
		return false;
	}

	Contexts.erase(Contexts.begin() + static_cast<std::ptrdiff_t>(Index));
	return true;
}

bool FInputModule::SetContextPriority(std::uint64_t ContextId, std::int32_t Priority)
{
	const std::size_t Index = FindContextIndex(ContextId);
	if (Index >= Contexts.size())
	{
		return false;
	}

	Contexts[Index].Desc.Priority = Priority;
	return true;
}

void FInputModule::Clear()
{
	Actions.clear();
	Contexts.clear();
	FrameEvents.clear();
	ContextOrder.clear();
	KeyClaims.clear();
	Accumulators.clear();
	NextInsertionOrder = 1;
}

// ── frame evaluation ────────────────────────────────────────────────────────────────────────────

void FInputModule::Tick(std::span<const FRawKeySample> Samples, float DeltaSeconds)
{
	FrameEvents.clear();

	const float Dt = (std::isfinite(DeltaSeconds) && DeltaSeconds > 0.0f) ? DeltaSeconds : 0.0f;

	// ── 1) rank order: priority descending, then registration order ascending ──────────────────
	ContextOrder.clear();
	ContextOrder.reserve(Contexts.size());
	for (std::size_t Index = 0; Index < Contexts.size(); ++Index)
	{
		ContextOrder.push_back(Index);
	}
	std::stable_sort(ContextOrder.begin(), ContextOrder.end(),
		[this](std::size_t Lhs, std::size_t Rhs) noexcept
		{
			const std::int32_t LhsPriority = Contexts[Lhs].Desc.Priority;
			const std::int32_t RhsPriority = Contexts[Rhs].Desc.Priority;
			if (LhsPriority != RhsPriority)
			{
				return LhsPriority > RhsPriority;
			}
			return Contexts[Lhs].InsertionOrder < Contexts[Rhs].InsertionOrder;
		});

	// ── 2) key claims: the rank of the highest-priority context that consumes each sampled key ──
	KeyClaims.clear();
	for (const FRawKeySample& Sample : Samples)
	{
		std::size_t ConsumerRank = KNoRank;
		for (std::size_t Rank = 0; Rank < ContextOrder.size(); ++Rank)
		{
			const FInputMappingContextDesc& Candidate = Contexts[ContextOrder[Rank]].Desc;
			if (Candidate.bConsumeInput && ContextMapsKey(Candidate, Sample.KeyCode))
			{
				ConsumerRank = Rank;
				break;
			}
		}
		if (ConsumerRank != KNoRank)
		{
			KeyClaims.push_back(FKeyClaim{ Sample.KeyCode, ConsumerRank });
		}
	}

	// ── 3) fresh folding targets, one per registered action ───────────────────────────────────
	Accumulators.assign(Actions.size(), FActionAccumulator{});

	// ── 4) walk the contexts in rank order and evaluate every surviving mapping ────────────────
	for (std::size_t Rank = 0; Rank < ContextOrder.size(); ++Rank)
	{
		FContextRecord& Context = Contexts[ContextOrder[Rank]];
		for (std::size_t MappingIndex = 0; MappingIndex < Context.Desc.Mappings.size(); ++MappingIndex)
		{
			const FInputKeyMappingDesc& Mapping = Context.Desc.Mappings[MappingIndex];
			FMappingRuntime&            Runtime = Context.Mappings[MappingIndex];

			if (Runtime.Triggers.empty() || IsKeyConsumed(Mapping.KeyCode, Rank))
			{
				continue;
			}

			const FActionRecord* Action = FindAction(Mapping.ActionId);
			if (Action == nullptr)
			{
				continue;
			}
			const std::size_t ActionIndex =
				static_cast<std::size_t>(Action - Actions.data());

			const FRawKeySample* Sample = FindSample(Samples, Mapping.KeyCode);
			const bool           bDown  = (Sample != nullptr) && Sample->bDown;

			// A released key contributes no value at all: whatever axis number the device left behind in
			// the sample is ignored, so an action can never report a non-zero value on its release frame.
			FVec3 Raw = bDown ? Sample->Value : FVec3{};
			if (bDown && !(Raw.LengthSq() > KValueEpsilonSq))
			{
				// A press with no explicit axis value is a digital `1`: hosts may pass `{KeyCode, {}}`.
				Raw = FVec3{ 1.0f, 0.0f, 0.0f };
			}
			Raw = FVec3{ Raw.X * Mapping.Scale.X, Raw.Y * Mapping.Scale.Y, Raw.Z * Mapping.Scale.Z };

			const FVec3 Value =
				ClampToValueType(Action->Desc.ValueType, ApplyModifierChain(Mapping.Modifiers, Raw));
			const bool bDigital = Action->Desc.ValueType == EInputValueType::Digital;

			for (std::size_t TriggerIndex = 0; TriggerIndex < Runtime.Triggers.size(); ++TriggerIndex)
			{
				const FInputTriggerDesc& Trigger =
					Mapping.Triggers.empty() ? KDefaultTrigger : Mapping.Triggers[TriggerIndex];

				const float Threshold = std::max(Trigger.ActuationThreshold, 0.0f);
				const bool  bActuated =
					bDown && (bDigital || (Value.LengthSq() >= (Threshold * Threshold)));

				const FTriggerOutcome Outcome = AdvanceTrigger(
					Trigger, Runtime.Triggers[TriggerIndex], bDown, bActuated, Dt);

				if (Outcome.EventType != EInputTriggerEventType::None)
				{
					FoldEvent(ActionIndex, Value, Outcome);
				}
			}
		}
	}

	// ── 5) publish a state for every action (silent ones included) and collect the events ──────
	for (std::size_t ActionIndex = 0; ActionIndex < Actions.size(); ++ActionIndex)
	{
		const FActionAccumulator& Accum = Accumulators[ActionIndex];
		FInputActionState&        State = Actions[ActionIndex].State;

		State.ActionId       = Actions[ActionIndex].Desc.ActionId;
		State.ValueType      = Actions[ActionIndex].Desc.ValueType;
		State.Value          = Accum.Value;
		State.EventType      = Accum.EventType;
		State.ElapsedSeconds = Accum.ElapsedSeconds;
		State.bActive        = IsActiveEvent(Accum.EventType);

		if (Accum.EventType != EInputTriggerEventType::None)
		{
			FrameEvents.push_back(State);
		}
	}
}

void FInputModule::FoldEvent(std::size_t ActionIndex, const FVec3& Value,
	const FTriggerOutcome& Outcome)
{
	FActionAccumulator& Accum = Accumulators[ActionIndex];

	const int Priority = EventPriorityOf(Outcome.EventType);
	if (Priority > Accum.EventPriority)
	{
		Accum.EventPriority = Priority;
		Accum.EventType     = Outcome.EventType;
	}

	// Per component, the larger magnitude wins: two keys on one axis compose, they never sum.
	if (std::fabs(Value.X) > std::fabs(Accum.Value.X))
	{
		Accum.Value.X = Value.X;
	}
	if (std::fabs(Value.Y) > std::fabs(Accum.Value.Y))
	{
		Accum.Value.Y = Value.Y;
	}
	if (std::fabs(Value.Z) > std::fabs(Accum.Value.Z))
	{
		Accum.Value.Z = Value.Z;
	}

	Accum.ElapsedSeconds = std::max(Accum.ElapsedSeconds, Outcome.ElapsedSeconds);
}

// ── queries ─────────────────────────────────────────────────────────────────────────────────────

const FInputActionState* FInputModule::GetActionState(std::uint64_t ActionId) const
{
	const FActionRecord* Record = FindAction(ActionId);
	return (Record != nullptr) ? &Record->State : nullptr;
}

std::span<const FInputActionState> FInputModule::GetFrameEvents() const
{
	return std::span<const FInputActionState>(FrameEvents.data(), FrameEvents.size());
}

// ── private helpers ─────────────────────────────────────────────────────────────────────────────

FActionRecord* FInputModule::FindAction(std::uint64_t ActionId) noexcept
{
	return const_cast<FActionRecord*>(static_cast<const FInputModule*>(this)->FindAction(ActionId));
}

const FActionRecord* FInputModule::FindAction(std::uint64_t ActionId) const noexcept
{
	for (const FActionRecord& Record : Actions)
	{
		if (Record.Desc.ActionId == ActionId)
		{
			return &Record;
		}
	}
	return nullptr;
}

std::size_t FInputModule::FindContextIndex(std::uint64_t ContextId) const noexcept
{
	for (std::size_t Index = 0; Index < Contexts.size(); ++Index)
	{
		if (Contexts[Index].Desc.ContextId == ContextId)
		{
			return Index;
		}
	}
	return Contexts.size();
}

const FRawKeySample* FInputModule::FindSample(std::span<const FRawKeySample> Samples,
	std::int32_t KeyCode) noexcept
{
	for (const FRawKeySample& Sample : Samples)
	{
		if (Sample.KeyCode == KeyCode)
		{
			return &Sample;
		}
	}
	return nullptr;
}

bool FInputModule::ContextMapsKey(const FInputMappingContextDesc& Desc, std::int32_t KeyCode) noexcept
{
	for (const FInputKeyMappingDesc& Mapping : Desc.Mappings)
	{
		if (Mapping.KeyCode == KeyCode)
		{
			return true;
		}
	}
	return false;
}

bool FInputModule::IsKeyConsumed(std::int32_t KeyCode, std::size_t Rank) const noexcept
{
	for (const FKeyClaim& Claim : KeyClaims)
	{
		if (Claim.KeyCode == KeyCode)
		{
			return Claim.ConsumerRank < Rank;
		}
	}
	return false;
}

void FInputModule::ResetContextRuntimes(FContextRecord& Record)
{
	Record.Mappings.assign(Record.Desc.Mappings.size(), FMappingRuntime{});
	for (std::size_t MappingIndex = 0; MappingIndex < Record.Desc.Mappings.size(); ++MappingIndex)
	{
		const FInputKeyMappingDesc& Mapping = Record.Desc.Mappings[MappingIndex];
		// An empty trigger list still needs ONE runtime: the implicit `Down` rule.
		const std::size_t TriggerCount = Mapping.Triggers.empty() ? 1u : Mapping.Triggers.size();
		Record.Mappings[MappingIndex].Triggers.assign(TriggerCount, FTriggerRuntime{});
	}
}

} // namespace

// No runtime dependency: the service is pure value plumbing over caller-supplied samples, so it
// installs FIRST in any batch and works in a process that never installed Log (the log macros are
// null-service safe).
static constexpr const char* KInputDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FInputModule, "Input", KInputDependencies)
