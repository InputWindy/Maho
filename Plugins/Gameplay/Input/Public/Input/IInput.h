/// @file
/// @brief Pure interface for the INPUT mechanism (`IInputService`): an Enhanced-Input-shaped action /
///        mapping-context / modifier-chain / trigger-state-machine pipeline distilled to value
///        plumbing, with no window, no device, no message pump and no platform type in the ABI.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO device coupling.** The service never opens a window, never reads a keyboard, never owns
///     a clock. The host samples the platform ONCE per frame and hands the result to
///     `Tick(std::span<const FRawKeySample>, Dt)`; `Input.dll` is therefore 100% exercisable in a
///     window-less CLI process (assume-input replay, deterministic trace regression, unit tests).
///   - **ZERO app assumption.** Nothing here names an entity, a camera, a HUD or a game mode. The
///     project side decides which actions exist and which keys feed them.
///   - **Determinism is part of the contract.** Contexts are processed in `(Priority descending,
///     registration order ascending)`; mappings inside a context run in declaration order; every
///     container the service owns is an ordered `std::vector` walked linearly. Two identical sample
///     spans therefore produce byte-identical action states and frame-event lists, with no dependence
///     on hashing, addresses or `std::unordered_map` iteration order.
///   - **Every classification is spelled `...Type`** (`EInputValueType`, `EInputTriggerType`, ...),
///     matching the rest of the engine (`ESurfaceType`, `ECameraBlendType`, `EGamePhaseType`).
///
/// Frame model (what one `Tick` does, in order):
///   1. Sort the contexts by priority (descending) then by registration order.
///   2. Build the key-claim table: for every sampled key, the rank of the HIGHEST-priority context
///      that both maps that key and sets `bConsumeInput`. A context at a LOWER rank than that one is
///      blocked for the key (the classic "the combat context eats `E` so the UI never sees it" rule).
///   3. Evaluate every surviving mapping: base scale -> modifier chain -> value-type clamp -> the
///      trigger state machine for each trigger on that mapping.
///   4. Fold each reported event into its action: the per-component value with the LARGER magnitude
///      wins (so `W` + `D` compose into a diagonal, while `W` + `S` cannot add up to `2`), the event
///      with the highest precedence wins, and `ElapsedSeconds` is the longest contributing interaction.
///   5. Publish `FInputActionState` for EVERY registered action (a silent action reports
///      `None` / zero / inactive) and collect the non-`None` ones for `GetFrameEvents`.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief The value shape one action produces (what the consumer reads out of `FInputActionState`).
///
/// The ordinal order is FROZEN: a script binding packs it into a number.
enum class EInputValueType : std::uint8_t
{
	Digital = 0, ///< On/off button: `Value.X` is `+1` down, `-1` inverted down, `0` up.
	Axis1D  = 1, ///< One scalar in `Value.X` (throttle, wheel, trigger pressure).
	Axis2D  = 2, ///< Two axes in `Value.X` / `Value.Y` (stick, WASD movement).
	Axis3D  = 3, ///< Three axes (3D mouse, motion-controller delta).
};

/// @brief The interaction rule a mapping runs, i.e. WHEN a held key is allowed to become an event.
///
/// The six rules cover the whole Enhanced-Input trigger set that matters for gameplay (chord / combo
/// triggers stay out of scope by design -- a chord is an app-level composition of two actions):
///
/// | Trigger  | press frame | held frames                              | release frame        |
/// |----------|-------------|------------------------------------------|----------------------|
/// | `Down`   | `Triggered` | `Ongoing`                                | `Completed`          |
/// | `Pressed`| `Triggered` (once, edge-triggered) | --                             | --                   |
/// | `Released`| --         | --                                       | `Triggered` (once)   |
/// | `Hold`   | `Started`   | `Ongoing` until `HoldTimeSeconds`, then one `Triggered`, then `Ongoing` | `Completed` (fired) / `Canceled` (too short) |
/// | `Tap`    | `Started`   | `Ongoing` while `<= TapMaxTimeSeconds`, else one `Canceled` | `Triggered` (short enough) / `Canceled` |
/// | `Pulse`  | `Triggered` | `Triggered` every `PulseIntervalSeconds`, `Ongoing` between | `Completed` |
enum class EInputTriggerType : std::uint8_t
{
	Down     = 0,
	Pressed  = 1,
	Released = 2,
	Hold     = 3,
	Tap      = 4,
	Pulse    = 5,
};

/// @brief What one action reports for ONE frame (`None` means "registered but silent this frame").
enum class EInputTriggerEventType : std::uint8_t
{
	None      = 0, ///< No interaction this frame (also the state of an action nobody maps).
	Started   = 1, ///< A timed interaction began (press frame of `Hold` / `Tap`).
	Ongoing   = 2, ///< The interaction is alive but has not fired yet (or keeps being held).
	Triggered = 3, ///< The discrete fire (edge of `Pressed`, threshold of `Hold`, pulse tick, ...).
	Completed = 4, ///< The interaction ended normally (release after the fire).
	Canceled  = 5, ///< The interaction ended WITHOUT firing (released too early, held too long).
};

/// @brief One link of a mapping's modifier chain (applied left to right, in declared order).
enum class EInputModifierType : std::uint8_t
{
	Negate     = 0, ///< Per-axis sign flip (`bNegateX` / `bNegateY` / `bNegateZ`).
	SwizzleYXZ = 1, ///< Fixed permutation `(X, Y, Z) -> (Y, X, Z)`: the "this stick is rotated" fix.
	Scale      = 2, ///< Component-wise multiply by `Scale`.
	DeadZone   = 3, ///< Radial dead zone remapping `[DeadZoneInner, DeadZoneOuter]` onto `[0, 1]`.
	Clamp      = 4, ///< Component-wise clamp to `[ClampMin, ClampMax]` (min/max are normalized).
};

/// @brief What an action IS: its identity, its readable name and its value shape.
struct FInputActionDesc
{
	std::uint64_t   ActionId  = 0; ///< Stable caller-chosen key (`0` is reserved = "no action").
	std::string     Name;          ///< Diagnostic name (`"Move"`, `"Fire"`); never used as a key.
	EInputValueType ValueType = EInputValueType::Digital;
};

/// @brief One modifier link. Only the fields its `ModifierType` reads are meaningful; the rest are
///        neutral defaults, so a chain is authored as a braced list.
struct FInputModifierDesc
{
	EInputModifierType ModifierType = EInputModifierType::Scale;

	FVec3 Scale{ 1.0f, 1.0f, 1.0f }; ///< `Scale` link: component-wise multiplier.
	bool  bNegateX = false;          ///< `Negate` link: flip `X`.
	bool  bNegateY = false;          ///< `Negate` link: flip `Y`.
	bool  bNegateZ = false;          ///< `Negate` link: flip `Z`.

	float DeadZoneInner = 0.2f; ///< `DeadZone` link: below this magnitude the value is zero.
	float DeadZoneOuter = 1.0f; ///< `DeadZone` link: at/above this the magnitude passes unchanged.

	FVec3 ClampMin{ -1.0f, -1.0f, -1.0f }; ///< `Clamp` link: lower bound per axis.
	FVec3 ClampMax{ 1.0f, 1.0f, 1.0f };    ///< `Clamp` link: upper bound per axis.
};

/// @brief One interaction rule plus its tuning values (only the fields its `TriggerType` reads are
///        meaningful).
struct FInputTriggerDesc
{
	EInputTriggerType TriggerType = EInputTriggerType::Down;

	float HoldTimeSeconds     = 0.5f; ///< `Hold`: continuous hold required before the fire.
	float TapMaxTimeSeconds   = 0.2f; ///< `Tap`: longest hold that still counts as a tap.
	float PulseIntervalSeconds = 0.1f; ///< `Pulse`: spacing between the repeated fires.
	float ActuationThreshold  = 0.5f; ///< Axis magnitude that counts as "actuated" (ignored by `Digital`).
};

/// @brief One key -> action binding: which key feeds which action, through which modifier chain and
///        which trigger rules.
///
/// `Triggers` may hold more than one rule (UE calls these "trigger combinators" when they are
/// stacked on one mapping). An EMPTY list means "one plain `Down` rule", which is the overwhelmingly
/// common case and keeps a simple authoring site short.
struct FInputKeyMappingDesc
{
	std::uint64_t ActionId = 0;
	std::int32_t  KeyCode  = 0; ///< Platform-neutral key identity supplied by `FRawKeySample`.

	FVec3 Scale{ 1.0f, 1.0f, 1.0f }; ///< Base multiplier applied BEFORE the modifier chain.

	std::vector<FInputModifierDesc> Modifiers;
	std::vector<FInputTriggerDesc>  Triggers;
};

/// @brief One mapping context: a named, prioritized bundle of mappings that is pushed and popped as a
///        unit (`"Gameplay"`, `"Vehicle"`, `"Menu"`).
struct FInputMappingContextDesc
{
	std::uint64_t ContextId = 0; ///< Stable caller-chosen key (`0` is rejected).
	std::string   Name;          ///< Diagnostic name only.

	/// @brief Higher runs first. Ties keep registration order, so the order is always total.
	std::int32_t Priority = 0;

	/// @brief When true, every key this context maps is removed from every LOWER-priority context,
	///        whether or not the key is currently down ("the active context owns its keys").
	bool bConsumeInput = false;

	std::vector<FInputKeyMappingDesc> Mappings;
};

/// @brief One raw key sample for the frame: the platform side of the contract, produced by the host.
struct FRawKeySample
{
	std::int32_t KeyCode = 0;
	FVec3        Value{};        ///< Raw axis value (a digital key normally reports `{1, 0, 0}`).
	bool         bDown   = false;
};

/// @brief The evaluated state of one action for the frame just ticked (a pure value; safe to copy).
struct FInputActionState
{
	std::uint64_t          ActionId       = 0;
	EInputValueType        ValueType      = EInputValueType::Digital;
	FVec3                  Value{};         ///< Clamped to the action's value type.
	EInputTriggerEventType EventType      = EInputTriggerEventType::None;
	float                  ElapsedSeconds = 0.0f; ///< Held time of the longest contributing interaction.
	bool                   bActive        = false; ///< True for `Started` / `Ongoing` / `Triggered`.
};

/// @brief The input service (implemented by the anonymous `Input.dll` plugin).
///
/// Threading: the service owns no lock and is SINGLE-THREADED by contract -- authoring calls and
/// `Tick` happen on the same (game) thread. `GetActionState` / `GetFrameEvents` are cheap const
/// queries over plain vectors, so a reader on the ticking thread may call them at any time.
class IInputService
{
public:
	virtual ~IInputService() = default;

	// ── Authoring (idempotent; re-registering replaces in place and KEEPS the order) ─────────────

	/// @brief Registers one action.
	/// @return `false` for `ActionId == 0`; `true` on insert OR on in-place replacement. A replaced
	///         action keeps its position in the registration order and starts with a fresh state.
	virtual bool RegisterAction(const FInputActionDesc& Desc) = 0;

	/// @brief Pushes (or, for a known `ContextId`, replaces) one mapping context.
	/// @return `false` for `ContextId == 0`; `true` otherwise. Replacement keeps the original
	///         registration order and resets every trigger runtime of that context.
	virtual bool AddMappingContext(const FInputMappingContextDesc& Desc) = 0;

	/// @brief Pops one context. A stale / unknown id answers `false` and changes nothing.
	virtual bool RemoveMappingContext(std::uint64_t ContextId) = 0;

	/// @brief Retunes the priority of a live context (effective from the NEXT `Tick`).
	/// @return `false` for an unknown `ContextId`.
	virtual bool SetContextPriority(std::uint64_t ContextId, std::int32_t Priority) = 0;

	// ── Frame evaluation ─────────────────────────────────────────────────────────────────────────

	/// @brief Consumes one frame of raw key samples and produces this frame's action states.
	///
	/// Behaviour, all of it deterministic:
	///   - `Samples` is indexed linearly; a key that appears more than once has its FIRST entry win.
	///   - A sampled key that is `bDown` but carries a zero `Value` is normalized to `{1, 0, 0}` (a
	///     digital key press with no explicit axis), so a host may pass `{KeyCode, {}}`.
	///   - A sampled key that is NOT `bDown` contributes no value at all (its `Value` is ignored), so an
	///     action never reports a non-zero value on the frame it is released.
	///   - A mapping whose action was never registered is ignored (there is no dynamic action creation).
	///   - A mapping blocked by a higher-priority consuming context is skipped WITHOUT advancing its
	///     trigger runtimes, so popping that context resumes the interaction where it stopped.
	///   - `DeltaSeconds <= 0` (or non-finite) is treated as `0`: edges still fire, time does not move.
	///   - `GetFrameEvents()` is replaced with the non-`None` states of this frame, in registration
	///     order; `GetActionState()` is updated for every registered action.
	virtual void Tick(std::span<const FRawKeySample> Samples, float DeltaSeconds) = 0;

	/// @brief The current state of one action, or `nullptr` when `ActionId` was never registered.
	/// @warning The pointer stays valid until the next `RegisterAction` / `Clear` (not until the next
	///          `Tick`, which rewrites the state in place), so a frame may hold it freely.
	[[nodiscard]] virtual const FInputActionState* GetActionState(std::uint64_t ActionId) const = 0;

	/// @brief The non-`None` action states produced by the last `Tick`, in registration order.
	/// @note Empty before the first `Tick` and after a frame that produced no events.
	[[nodiscard]] virtual std::span<const FInputActionState> GetFrameEvents() const = 0;

	/// @brief Drops every action, context and frame event (a fresh service with the same identity).
	virtual void Clear() = 0;
};

/// @brief Anonymous cross-DLL lookup of the input service (`nullptr` when `Input` is absent).
[[nodiscard]] inline IInputService* GetInputService() noexcept
{
	return GetService<IInputService>();
}

static_assert(sizeof(FInputActionState) <= 48,
	"FInputActionState must stay a small flat value (it is copied into the frame-event list each tick)");
static_assert(std::is_trivially_copyable_v<FInputActionState>
		&& std::is_trivially_copyable_v<FRawKeySample> && std::is_trivially_copyable_v<FInputTriggerDesc>
		&& std::is_trivially_copyable_v<FInputModifierDesc>,
	"Every input value that crosses the DLL boundary by span / by value must stay trivially copyable");
static_assert(std::is_enum_v<EInputValueType> && std::is_enum_v<EInputTriggerType>
		&& std::is_enum_v<EInputTriggerEventType> && std::is_enum_v<EInputModifierType>,
	"The four input classifications must stay plain enums");

} // namespace Maho
