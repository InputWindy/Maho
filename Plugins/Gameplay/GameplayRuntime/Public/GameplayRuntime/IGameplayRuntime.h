/// @file
/// @brief Pure interface for the GAMEPLAY RUNTIME host (`IGameplayRuntimeService`): the entity
///        behaviour host, the frame-safe gameplay message bus, the deterministic timer manager and the
///        fixed-step accumulator / game-phase skeleton.
///
/// This is the mechanism that closes the single largest lifecycle gap between a UE-style object world
/// and Maho's ECS + service model: a gameplay entity has NO `UObject`, NO `Tick` override and NO
/// `Delegate`. Instead it ATTACHES a set of plain callbacks for the four lifecycle beats it cares
/// about, and the runtime host invokes them at a deterministic point in the frame.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO `UObject`, ZERO GC, ZERO bytecode VM.** A behaviour is four `TUniqueFunction`s and a
///     tick-group ordinal. There is no reflection, no class hierarchy, no script VM: the project side
///     is what gives a callback body meaning.
///   - **ZERO dangling delegate.** Every callback and subscription lives in the service, which means
///     it is destroyed by the service (and therefore by the module that owns it) -- never a bare
///     pointer to a stack object. Every handle is an 8-byte `{Index, Generation}` value, so a handle
///     whose slot was recycled is REJECTED instead of calling into freed storage, the same rule every
///     other Maho cross-DLL handle obeys (`FPhysicsBoxHandle`, `FAssetHandle`, `FRHIBufferHandle`).
///   - **Determinism is part of the contract.** Behaviours tick in `(TickGroup ordinal, attach order)`;
///     timers fire in registration order; messages are delivered in publish order and, inside one
///     message, subscriptions before behaviours, each in registration order. Every container is an
///     ordered `std::vector` walked linearly: no hashing, no `std::unordered_map` iteration order, no
///     pointer-order dependence. Two identical call sequences produce identical side effects.
///   - **Frame-safe messaging.** `PublishMessage` only ENQUEUES. `PumpMessages` (called by `TickFrame`
///     at the fixed-step safety points, and callable by hand) swaps the queue out and delivers the
///     batch, so a handler that publishes during delivery cannot recurse and cannot starve the frame.
///   - **Every classification is spelled `...Type`** (`EGamePhaseType`, `EBehaviorTickGroupType`),
///     matching the rest of the engine (`ESurfaceType`, `EInputValueType`, `ECameraBlendType`).
///
/// Frame model of one `TickFrame(FrameDt)`:
///   1. `FrameDt` is clamped to `KMaxFrameDeltaSeconds` (a loading hitch cannot spiral the loop) and
///      added to the fixed-step accumulator.
///   2. While the accumulator holds a whole step: subtract one step, bump `GetFixedStepCount` and
///      `GetWorldTimeSeconds`, then run one SAFE STEP = timers -> message pump -> behaviours.
///   3. After the loop, pump messages once more, so anything published during the frame (by a
///      behaviour, by a timer, or by the caller itself) is delivered before the frame ends.
///   - In `EGamePhaseType::Paused` the accumulator does not advance and neither timers nor behaviours
///     run; messages are still pumped, because a pause menu is exactly what needs to react.
#pragma once

#include <Core/Base/UniqueFunction.h>
#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>

namespace Maho
{

/// @brief The coarse session phase. The runtime host does not act on a phase beyond `Paused` (it
///        freezes simulation); a project layer is what gives `Loading` / `Cutscene` / `GameOver`
///        project-specific meaning.
enum class EGamePhaseType : std::uint8_t
{
	Loading  = 0,
	Playing  = 1,
	Paused   = 2,
	Cutscene = 3,
	GameOver = 4,
};

/// @brief When a behaviour's `OnTick` runs inside one fixed step.
///
/// The ordinal order is the execution order and is FROZEN: a simulation behaviour that must see the
/// pre-integration state declares `PrePhysics`, one that reacts to the solved state declares
/// `PostPhysics`, and a presentation behaviour (animation / audio / UI) declares `PostUpdate`.
/// Behaviours in the SAME group run in attach order.
enum class EBehaviorTickGroupType : std::uint8_t
{
	PrePhysics    = 0,
	DuringPhysics = 1,
	PostPhysics   = 2,
	PostUpdate    = 3,
};

/// @brief One structured gameplay message: a channel, a sender, an optional target, and three payload
///        shapes that cover the overwhelming majority of gameplay events.
///
/// `TargetEntityKey == 0` means "broadcast": only channel subscribers see it. A non-zero target also
/// delivers the message to every behaviour attached to that entity, through its `OnEvent`.
struct FGameplayMessage
{
	std::uint64_t ChannelTagId    = 0;
	std::uint64_t SenderEntityKey = 0;
	std::uint64_t TargetEntityKey = 0;
	double        PayloadNumber   = 0.0;
	std::string   PayloadText;
	FVec3         PayloadVec3{};
};

/// @brief The four lifecycle callbacks one entity behaviour can attach, plus its tick group.
///
/// MOVE-ONLY on purpose: a behaviour body owns whatever it captured (`std::unique_ptr`, a handle, a
/// staging buffer) and is moved into the runtime host exactly once. There is no copy, so there is no
/// question about who destroys a captured resource.
///
/// Any callback may be left unset (a default-constructed `TUniqueFunction` is falsy and skipped);
/// `TickGroup` alone is enough to exist as a "tick-only" behaviour.
struct FEntityBehaviorCallbacks
{
	/// @brief Runs once, immediately inside `AttachBehavior` (after the handle exists).
	TUniqueFunction<void(std::uint64_t EntityKey)> OnSpawn;

	/// @brief Runs once per fixed step, in `TickGroup` then attach order. `float` is the fixed step.
	TUniqueFunction<void(std::uint64_t EntityKey, float StepSeconds)> OnTick;

	/// @brief Runs for every message that targets this entity (see `FGameplayMessage`).
	TUniqueFunction<void(std::uint64_t EntityKey, const FGameplayMessage& Message)> OnEvent;

	/// @brief Runs once, inside `DetachBehavior` / `DestroyEntityBehaviors` / teardown.
	TUniqueFunction<void(std::uint64_t EntityKey)> OnDestroy;

	EBehaviorTickGroupType TickGroup = EBehaviorTickGroupType::PrePhysics;
};

/// @brief 8-byte generational handle to one attached behaviour (0 / 0 is the invalid handle).
///
/// `Index` is 1-based (a slot index is never issued as 0) and `Generation` is bumped every time the
/// slot is released, so a stale handle can never address a behaviour that reused the slot.
struct FBehaviorHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] explicit constexpr operator bool() const noexcept { return IsValid(); }
	[[nodiscard]] constexpr bool operator==(const FBehaviorHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FBehaviorHandle&) const noexcept = default;
};

/// @brief 8-byte generational handle to one message subscription (0 / 0 is the invalid handle).
struct FMessageSubscriptionHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] explicit constexpr operator bool() const noexcept { return IsValid(); }
	[[nodiscard]] constexpr bool operator==(const FMessageSubscriptionHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FMessageSubscriptionHandle&) const noexcept = default;
};

/// @brief 8-byte generational handle to one timer (0 / 0 is the invalid handle).
///
/// A one-shot timer releases its slot the moment it fires, so clearing it from inside its own body is
/// a no-op (`ClearTimer` answers `false`) instead of a use-after-free.
struct FTimerHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] explicit constexpr operator bool() const noexcept { return IsValid(); }
	[[nodiscard]] constexpr bool operator==(const FTimerHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FTimerHandle&) const noexcept = default;
};

/// @brief The gameplay runtime host (implemented by the anonymous `GameplayRuntime.dll` plugin).
///
/// Threading: SINGLE-THREADED by contract -- attach / detach / publish / timer / `TickFrame` all run on
/// the game thread, and a callback runs on the thread that pumped it. The service owns no lock, no
/// thread and no clock of its own.
class IGameplayRuntimeService
{
public:
	/// @brief A message-bus subscriber body.
	using FMessageCallback = TUniqueFunction<void(const FGameplayMessage&)>;

	/// @brief A timer body (no argument: a timer is a wake-up, not a message).
	using FTimerCallback = TUniqueFunction<void()>;

	virtual ~IGameplayRuntimeService() = default;

	// ── Behaviour host ────────────────────────────────────────────────────────────────────────

	/// @brief Attaches one behaviour to an entity and primes it with `OnSpawn`.
	///
	/// @param EntityKey The 64-bit gameplay entity key (`0` is allowed: a "world" behaviour).
	/// @param Name      Diagnostic name only; never used as a key.
	/// @param Callbacks Moved into the host. An empty callback set still counts as a live behaviour.
	/// @return A valid handle, or an invalid one when the host is exhausted (`Index` overflow only).
	/// @note `OnSpawn` runs BEFORE this call returns, so a behaviour may publish a message in it (the
	///       message is delivered at the next pump, never re-entrantly).
	virtual FBehaviorHandle AttachBehavior(std::uint64_t EntityKey, std::string Name,
		FEntityBehaviorCallbacks Callbacks) = 0;

	/// @brief Detaches one behaviour and runs its `OnDestroy` once.
	/// @return `false` for an invalid / stale / foreign handle (nothing is destroyed then).
	virtual bool DetachBehavior(FBehaviorHandle Handle) = 0;

	/// @brief Detaches EVERY behaviour attached to one entity.
	/// @return How many behaviours were destroyed (each ran its own `OnDestroy`).
	virtual std::size_t DestroyEntityBehaviors(std::uint64_t EntityKey) = 0;

	/// @brief Number of LIVE behaviours (never counts a recycled slot).
	[[nodiscard]] virtual std::size_t GetActiveBehaviorCount() const noexcept = 0;

	// ── Gameplay message bus ─────────────────────────────────────────────────────────────────

	/// @brief Subscribes to one channel.
	/// @param ChannelTagId The exact channel, or `0` to receive EVERY channel (the wildcard).
	/// @param Callback     Moved into the bus; runs on the pumping thread.
	/// @return A valid handle, or an invalid one for an empty callback.
	virtual FMessageSubscriptionHandle SubscribeMessage(std::uint64_t ChannelTagId,
		FMessageCallback Callback) = 0;

	/// @brief Removes one subscription. A stale / foreign handle answers `false`.
	virtual bool UnsubscribeMessage(FMessageSubscriptionHandle Handle) = 0;

	/// @brief Enqueues one message. NOTHING is delivered here: the queue is drained by `PumpMessages`.
	virtual void PublishMessage(const FGameplayMessage& Message) = 0;

	/// @brief Drains the queue and delivers the batch (the frame-safe point).
	///
	/// Delivery order for each message: every live subscription whose `ChannelTagId` equals the
	/// message channel (or is `0`), in registration order; then, when `TargetEntityKey != 0`, every
	/// live behaviour attached to that entity, in attach order. Messages published DURING a pump land
	/// in the queue and are delivered by the NEXT pump, so a handler can never recurse into itself.
	///
	/// @return How many messages were delivered (not how many callbacks ran).
	virtual std::size_t PumpMessages() = 0;

	/// @brief How many messages are waiting for the next pump.
	[[nodiscard]] virtual std::size_t GetPendingMessageCount() const noexcept = 0;

	// ── Deterministic timers ─────────────────────────────────────────────────────────────────

	/// @brief Starts a timer that fires once (or every `DelaySeconds` when looping).
	///
	/// Timers advance ONLY with the fixed step, so their fire order is a function of the step count,
	/// never of wall-clock jitter. A looping timer fires AT MOST ONCE per fixed step, and its phase is
	/// kept (the remainder is folded forward) instead of being reset to a fresh delay.
	///
	/// @param DelaySeconds Clamped up to a tiny floor; non-finite is rejected.
	/// @return A valid handle, or an invalid one for a non-finite / non-positive delay or an empty body.
	virtual FTimerHandle SetTimer(double DelaySeconds, bool bLooping, FTimerCallback Callback) = 0;

	/// @brief Stops and destroys one timer. A stale / foreign handle answers `false`.
	virtual bool ClearTimer(FTimerHandle Handle) = 0;

	/// @brief Pauses / resumes one timer. Pausing keeps the remaining time; a stale handle answers
	///        `false`.
	virtual bool PauseTimer(FTimerHandle Handle, bool bPaused) = 0;

	/// @brief Number of LIVE timers (paused ones included: they still exist).
	[[nodiscard]] virtual std::size_t GetActiveTimerCount() const noexcept = 0;

	// ── Fixed step and session phase ─────────────────────────────────────────────────────────

	/// @brief Sets the fixed step (clamped to `[1e-4, 0.25]`; non-finite is ignored).
	///
	/// The accumulator is clamped to the new step, so shortening the step cannot release a burst of
	/// steps and lengthening it cannot postpone a step that was already due.
	virtual void SetFixedTimeStep(double StepSeconds) = 0;

	/// @brief The configured fixed step, in seconds.
	[[nodiscard]] virtual double GetFixedTimeStep() const noexcept = 0;

	/// @brief Sets the session phase. Entering `Paused` freezes the accumulator, the timers and the
	///        behaviour ticks; leaving it resumes exactly where it stopped (no catch-up burst).
	virtual void SetGamePhase(EGamePhaseType Phase) = 0;

	/// @brief The current session phase.
	[[nodiscard]] virtual EGamePhaseType GetGamePhase() const noexcept = 0;

	/// @brief Advances one frame: accumulate -> per-step (timers -> pump -> behaviours) -> final pump.
	/// @param FrameDeltaSeconds Wall-clock seconds since the previous frame; `<= 0` (or non-finite)
	///        advances nothing and only pumps.
	virtual void TickFrame(double FrameDeltaSeconds) = 0;

	/// @brief How many fixed steps have been executed since the last `Clear` (a deterministic counter).
	[[nodiscard]] virtual std::uint64_t GetFixedStepCount() const noexcept = 0;

	/// @brief The simulated time: the sum of every executed fixed step, in seconds.
	///
	/// It is accumulated (not recomputed from the step count), so retuning `SetFixedTimeStep` mid
	/// session never retroactively changes the time a session has already simulated.
	[[nodiscard]] virtual double GetWorldTimeSeconds() const noexcept = 0;

	/// @brief Drops every behaviour, subscription, timer and queued message and rewinds the clocks.
	///
	/// This restores the CONSTRUCTION state, which includes the default fixed step and the `Playing`
	/// phase: a session restart calls `Clear()` and then re-applies `SetFixedTimeStep` /
	/// `SetGamePhase` explicitly.
	///
	/// @note `Clear` does NOT run any `OnDestroy` / timer body: it is a teardown reset, not a gameplay
	///       event. Call `DetachBehavior` first when the destroy callbacks must run.
	virtual void Clear() = 0;
};

/// @brief Anonymous cross-DLL lookup of the gameplay runtime service (`nullptr` when absent).
[[nodiscard]] inline IGameplayRuntimeService* GetGameplayRuntimeService() noexcept
{
	return GetService<IGameplayRuntimeService>();
}

static_assert(sizeof(FBehaviorHandle) == 8 && sizeof(FMessageSubscriptionHandle) == 8
		&& sizeof(FTimerHandle) == 8,
	"Every gameplay runtime handle must stay an 8-byte {Index, Generation} value (memcpy-safe ABI)");
static_assert(std::is_trivially_copyable_v<FBehaviorHandle>
		&& std::is_trivially_copyable_v<FMessageSubscriptionHandle>
		&& std::is_trivially_copyable_v<FTimerHandle>,
	"Handles cross the DLL boundary by value and must stay trivially copyable");
static_assert(!std::is_copy_constructible_v<FEntityBehaviorCallbacks>
		&& std::is_move_constructible_v<FEntityBehaviorCallbacks>,
	"FEntityBehaviorCallbacks is MOVE-ONLY: a behaviour body is owned by exactly one holder");

} // namespace Maho
