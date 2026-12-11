/// @file
/// @brief Anonymous `GameplayRuntime.dll`: the entity behaviour host, the frame-safe gameplay message
///        bus, the deterministic timer manager and the fixed-step / phase skeleton behind
///        `IGameplayRuntimeService`.
///
/// Structure (why it is shaped this way):
///   - **Three generational slot tables, one convention.** Behaviours, subscriptions and timers each
///     live in a `std::vector<Slot>` with a free list; a slot is never moved while it is live, its
///     `Generation` is bumped on every insert and a handle is validated against `(Index, Generation)`
///     before it is used. A stale handle therefore answers `false` instead of calling into recycled
///     storage -- the same rule `FPhysicsBoxHandle` / `FAssetHandle` obey.
///   - **Callables are held by `shared_ptr`.** The apparent cost (one allocation per behaviour /
///     subscription / timer) buys the one property that matters here: a callback may detach ITSELF,
///     clear its own timer or unsubscribe itself from inside the call, because the object stays alive
///     in the callee's local `shared_ptr` until the call returns.
///   - **Attach order is an explicit sequence number, not a vector index.** A recycled slot index
///     would otherwise reorder the tick, the delivery and the fire order -- the exact class of bug
///     that makes a "deterministic" scheduler non-deterministic.
///   - **Registration order is the only order.** Every phase walks a sorted-by-order vector, never a
///     hash, never a pointer, so two identical call sequences produce identical side effects.
///   - **The message bus is a two-buffer queue.** `PublishMessage` only appends. `PumpMessages` swaps
///     the pending vector into a local batch and delivers it; anything published by a handler lands in
///     the (now empty) pending vector and is delivered by the NEXT pump. A handler can therefore
///     publish freely without recursing and without starving the frame.
///   - **Time is a counter, not a clock.** Timers and behaviours advance ONLY with whole fixed steps,
///     so a session is reproducible from `(fixed step, step count, call sequence)` alone -- which is
///     what a trace-based regression needs.
///   - `TickFrame` is NOT re-entrant: a callback may publish, attach, detach, set and clear timers, but
///     must not call `TickFrame` again from inside a callback (it would clobber the tick scratch list).
#include <Core/Module/Module.h>
#include <GameplayRuntime/IGameplayRuntime.h>
#include <Log/ILog.h>
#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace
{

using Maho::EBehaviorTickGroupType;
using Maho::EGamePhaseType;
using Maho::FBehaviorHandle;
using Maho::FEntityBehaviorCallbacks;
using Maho::FGameplayMessage;
using Maho::FMessageSubscriptionHandle;
using Maho::FTimerHandle;

/// @brief Longest frame delta the accumulator accepts (a loading hitch must not spiral the loop).
inline constexpr double KMaxFrameDeltaSeconds = 0.25;

/// @brief Hard cap on the fixed steps one `TickFrame` may run (see the file header).
inline constexpr std::uint64_t KMaxStepsPerFrame = 256;

/// @brief Smallest / largest fixed step the caller may configure, in seconds.
inline constexpr double KMinFixedStepSeconds = 1.0e-4;
inline constexpr double KMaxFixedStepSeconds = 0.25;

/// @brief Default fixed step: 60 Hz, the rate the engine's frame model assumes.
inline constexpr double KDefaultFixedStepSeconds = 1.0 / 60.0;

/// @brief Floor for a timer delay, so a looping zero-delay timer cannot flood a step.
inline constexpr double KMinTimerDelaySeconds = 1.0e-4;

/// @brief One behaviour slot. `Callbacks` is null exactly when the slot is free.
struct FBehaviorSlot
{
	std::uint64_t EntityKey   = 0;
	std::string   Name;
	std::shared_ptr<FEntityBehaviorCallbacks> Callbacks;
	std::uint64_t AttachOrder = 0;
	std::uint32_t Generation  = 0;
	bool          bUsed       = false;
};

/// @brief One message-subscription slot.
struct FSubscriptionSlot
{
	std::uint64_t ChannelTagId = 0;
	std::shared_ptr<Maho::IGameplayRuntimeService::FMessageCallback> Callback;
	std::uint64_t SubscribeOrder = 0;
	std::uint32_t Generation     = 0;
	bool          bUsed          = false;
};

/// @brief One timer slot. `RemainingSeconds` is what the fixed step decrements.
struct FTimerSlot
{
	double DelaySeconds     = 0.0;
	double RemainingSeconds = 0.0;
	bool   bLooping         = false;
	bool   bPaused          = false;
	std::shared_ptr<Maho::IGameplayRuntimeService::FTimerCallback> Callback;
	std::uint64_t RegisterOrder = 0;
	std::uint32_t Generation    = 0;
	bool          bUsed         = false;
};

/// @brief Bumps a generation, skipping the invalid `0` (a handle must never look "empty").
[[nodiscard]] std::uint32_t NextGeneration(std::uint32_t Current) noexcept
{
	return (Current >= 0xFFFFFFFFu) ? 1u : (Current + 1u);
}

/// @brief The anonymous `GameplayRuntime` module: `IModule` + `IGameplayRuntimeService`.
class FGameplayRuntimeModule final
	: public Maho::IModule
	, public Maho::IGameplayRuntimeService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── Behaviour host ────────────────────────────────────────────────────────────────────────
	FBehaviorHandle AttachBehavior(std::uint64_t EntityKey, std::string Name,
		FEntityBehaviorCallbacks Callbacks) override;
	bool        DetachBehavior(FBehaviorHandle Handle) override;
	std::size_t DestroyEntityBehaviors(std::uint64_t EntityKey) override;
	[[nodiscard]] std::size_t GetActiveBehaviorCount() const noexcept override;

	// ── Gameplay message bus ─────────────────────────────────────────────────────────────────
	FMessageSubscriptionHandle SubscribeMessage(std::uint64_t ChannelTagId,
		FMessageCallback Callback) override;
	bool        UnsubscribeMessage(FMessageSubscriptionHandle Handle) override;
	void        PublishMessage(const FGameplayMessage& Message) override;
	std::size_t PumpMessages() override;
	[[nodiscard]] std::size_t GetPendingMessageCount() const noexcept override;

	// ── Deterministic timers ─────────────────────────────────────────────────────────────────
	FTimerHandle SetTimer(double DelaySeconds, bool bLooping, FTimerCallback Callback) override;
	bool        ClearTimer(FTimerHandle Handle) override;
	bool        PauseTimer(FTimerHandle Handle, bool bPaused) override;
	[[nodiscard]] std::size_t GetActiveTimerCount() const noexcept override;

	// ── Fixed step and session phase ─────────────────────────────────────────────────────────
	void SetFixedTimeStep(double StepSeconds) override;
	[[nodiscard]] double GetFixedTimeStep() const noexcept override;
	void SetGamePhase(EGamePhaseType InPhase) override;
	[[nodiscard]] EGamePhaseType GetGamePhase() const noexcept override;
	void TickFrame(double FrameDeltaSeconds) override;
	[[nodiscard]] std::uint64_t GetFixedStepCount() const noexcept override;
	[[nodiscard]] double GetWorldTimeSeconds() const noexcept override;
	void Clear() override;

private:
	// ── slot tables ──────────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool IsBehaviorLive(FBehaviorHandle Handle) const noexcept;
	[[nodiscard]] bool IsSubscriptionLive(FMessageSubscriptionHandle Handle) const noexcept;
	[[nodiscard]] bool IsTimerLive(FTimerHandle Handle) const noexcept;

	void ReleaseBehaviorSlot(std::size_t Index);
	void ReleaseSubscriptionSlot(std::size_t Index);
	void ReleaseTimerSlot(std::size_t Index);

	// ── one fixed step, in the documented order ──────────────────────────────────────────────
	void AdvanceTimers(double StepSeconds);
	void TickBehaviors(float StepSeconds);

	/// @brief Sorts the live behaviour handles by `(TickGroup, attach order)` into `TickHandles`.
	void BuildBehaviorTickOrder();

	std::vector<FBehaviorSlot>     Behaviors;
	std::vector<std::uint32_t>     FreeBehaviorSlots;
	std::size_t                    LiveBehaviorCount = 0;

	std::vector<FSubscriptionSlot> Subscriptions;
	std::vector<std::uint32_t>     FreeSubscriptionSlots;
	std::size_t                    LiveSubscriptionCount = 0;

	std::vector<FTimerSlot>        Timers;
	std::vector<std::uint32_t>     FreeTimerSlots;
	std::size_t                    LiveTimerCount = 0;

	std::vector<FGameplayMessage>  PendingMessages;

	// ── per-step scratch, capacity retained so a steady-state step allocates nothing ──────────
	std::vector<FBehaviorHandle>   TickHandles;
	std::vector<std::size_t>       TimerOrder;
	std::vector<std::shared_ptr<FTimerCallback>> FiredTimers;

	// ── clocks ───────────────────────────────────────────────────────────────────────────────
	double        FixedStepSeconds  = KDefaultFixedStepSeconds;
	double        StepAccumulator   = 0.0;
	double        WorldTimeSeconds  = 0.0;
	std::uint64_t FixedStepCount    = 0;
	EGamePhaseType Phase            = EGamePhaseType::Playing;

	std::uint64_t NextBehaviorOrder     = 1;
	std::uint64_t NextSubscriptionOrder = 1;
	std::uint64_t NextTimerOrder        = 1;
};

// ── IModule ──────────────────────────────────────────────────────────────────────────────────────

bool FGameplayRuntimeModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetGameplayRuntimeService() != nullptr)
	{
		MAHO_LOG_ERROR("GameplayRuntime",
			"an IGameplayRuntimeService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IGameplayRuntimeService>(this))
	{
		MAHO_LOG_ERROR("GameplayRuntime",
			"the IGameplayRuntimeService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("GameplayRuntime",
		"behaviour host / message bus / timer manager / fixed-step skeleton installed");
	return true;
}

void FGameplayRuntimeModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IGameplayRuntimeService>(this);

	Clear();

	MAHO_LOG_INFO("GameplayRuntime",
		"gameplay runtime shut down (behaviours, subscriptions, timers and queue released)");
}

// ── behaviour host ──────────────────────────────────────────────────────────────────────────────

FBehaviorHandle FGameplayRuntimeModule::AttachBehavior(std::uint64_t EntityKey, std::string Name,
	FEntityBehaviorCallbacks Callbacks)
{
	std::shared_ptr<FEntityBehaviorCallbacks> Owned =
		std::make_shared<FEntityBehaviorCallbacks>(std::move(Callbacks));

	FBehaviorHandle Handle{};
	if (!FreeBehaviorSlots.empty())
	{
		Handle.Index = FreeBehaviorSlots.back();
		FreeBehaviorSlots.pop_back();

		FBehaviorSlot& Slot = Behaviors[static_cast<std::size_t>(Handle.Index - 1u)];
		Slot.EntityKey      = EntityKey;
		Slot.Name           = std::move(Name);
		Slot.Callbacks      = std::move(Owned);
		Slot.AttachOrder    = NextBehaviorOrder++;
		Slot.Generation     = NextGeneration(Slot.Generation);
		Slot.bUsed          = true;
	}
	else
	{
		if (Behaviors.size() >= 0xFFFFFFFEu)
		{
			return FBehaviorHandle{}; // the slot table is exhausted: no valid index can be issued
		}

		FBehaviorSlot Slot{};
		Slot.EntityKey   = EntityKey;
		Slot.Name        = std::move(Name);
		Slot.Callbacks   = std::move(Owned);
		Slot.AttachOrder = NextBehaviorOrder++;
		Slot.Generation  = 1;
		Slot.bUsed       = true;

		Behaviors.push_back(std::move(Slot));
		Handle.Index = static_cast<std::uint32_t>(Behaviors.size());
	}

	Handle.Generation = Behaviors[static_cast<std::size_t>(Handle.Index - 1u)].Generation;
	++LiveBehaviorCount;

	// OnSpawn runs BEFORE the caller gets the handle back, but AFTER the slot is fully installed, so a
	// spawn handler may publish a message (queued) or attach a child behaviour (deferred to next tick).
	if (const FBehaviorSlot& Slot = Behaviors[static_cast<std::size_t>(Handle.Index - 1u)];
		Slot.Callbacks && Slot.Callbacks->OnSpawn)
	{
		const std::shared_ptr<FEntityBehaviorCallbacks> SpawnCallbacks = Slot.Callbacks;
		SpawnCallbacks->OnSpawn(EntityKey);
	}

	return Handle;
}

bool FGameplayRuntimeModule::DetachBehavior(FBehaviorHandle Handle)
{
	if (!IsBehaviorLive(Handle))
	{
		return false;
	}

	const std::size_t Index = static_cast<std::size_t>(Handle.Index - 1u);
	const std::uint64_t EntityKey = Behaviors[Index].EntityKey;
	const std::shared_ptr<FEntityBehaviorCallbacks> Callbacks = Behaviors[Index].Callbacks;

	ReleaseBehaviorSlot(Index);

	if (Callbacks && Callbacks->OnDestroy)
	{
		Callbacks->OnDestroy(EntityKey);
	}
	return true;
}

std::size_t FGameplayRuntimeModule::DestroyEntityBehaviors(std::uint64_t EntityKey)
{
	// Snapshot first: an OnDestroy body may attach or detach other behaviours of the same entity, and
	// detaching while walking the table would invalidate the walk.
	std::vector<FBehaviorHandle> Doomed;
	Doomed.reserve(Behaviors.size());
	for (std::size_t Index = 0; Index < Behaviors.size(); ++Index)
	{
		if (Behaviors[Index].bUsed && Behaviors[Index].EntityKey == EntityKey)
		{
			Doomed.push_back(FBehaviorHandle{ static_cast<std::uint32_t>(Index + 1u),
				Behaviors[Index].Generation });
		}
	}

	std::size_t Destroyed = 0;
	for (const FBehaviorHandle& Handle : Doomed)
	{
		if (DetachBehavior(Handle))
		{
			++Destroyed;
		}
	}
	return Destroyed;
}

std::size_t FGameplayRuntimeModule::GetActiveBehaviorCount() const noexcept
{
	return LiveBehaviorCount;
}

// ── gameplay message bus ───────────────────────────────────────────────────────────────────────

FMessageSubscriptionHandle FGameplayRuntimeModule::SubscribeMessage(std::uint64_t ChannelTagId,
	FMessageCallback Callback)
{
	if (!Callback)
	{
		return FMessageSubscriptionHandle{};
	}

	std::shared_ptr<FMessageCallback> Owned = std::make_shared<FMessageCallback>(std::move(Callback));

	FMessageSubscriptionHandle Handle{};
	if (!FreeSubscriptionSlots.empty())
	{
		Handle.Index = FreeSubscriptionSlots.back();
		FreeSubscriptionSlots.pop_back();

		FSubscriptionSlot& Slot = Subscriptions[static_cast<std::size_t>(Handle.Index - 1u)];
		Slot.ChannelTagId       = ChannelTagId;
		Slot.Callback           = std::move(Owned);
		Slot.SubscribeOrder     = NextSubscriptionOrder++;
		Slot.Generation         = NextGeneration(Slot.Generation);
		Slot.bUsed              = true;
	}
	else
	{
		if (Subscriptions.size() >= 0xFFFFFFFEu)
		{
			return FMessageSubscriptionHandle{};
		}

		FSubscriptionSlot Slot{};
		Slot.ChannelTagId   = ChannelTagId;
		Slot.Callback       = std::move(Owned);
		Slot.SubscribeOrder = NextSubscriptionOrder++;
		Slot.Generation     = 1;
		Slot.bUsed          = true;

		Subscriptions.push_back(std::move(Slot));
		Handle.Index = static_cast<std::uint32_t>(Subscriptions.size());
	}

	Handle.Generation = Subscriptions[static_cast<std::size_t>(Handle.Index - 1u)].Generation;
	++LiveSubscriptionCount;
	return Handle;
}

bool FGameplayRuntimeModule::UnsubscribeMessage(FMessageSubscriptionHandle Handle)
{
	if (!IsSubscriptionLive(Handle))
	{
		return false;
	}

	ReleaseSubscriptionSlot(static_cast<std::size_t>(Handle.Index - 1u));
	return true;
}

void FGameplayRuntimeModule::PublishMessage(const FGameplayMessage& Message)
{
	// Enqueue only. Delivery happens at the next PumpMessages (a fixed-step safety point or a manual
	// call), so a publisher can never re-enter the bus it is publishing into.
	PendingMessages.push_back(Message);
}

std::size_t FGameplayRuntimeModule::GetPendingMessageCount() const noexcept
{
	return PendingMessages.size();
}

std::size_t FGameplayRuntimeModule::PumpMessages()
{
	if (PendingMessages.empty())
	{
		return 0;
	}

	// Two-buffer drain: the batch is local, so anything published by a handler lands in the (now empty)
	// pending vector and waits for the NEXT pump instead of extending this one.
	std::vector<FGameplayMessage> Batch;
	Batch.reserve(PendingMessages.size());
	Batch.swap(PendingMessages);

	// Snapshot the delivery targets ONCE per pump: a subscription or a behaviour created by a handler
	// must not receive messages of the batch that created it. Liveness is still re-checked per target,
	// so a handler that unsubscribes / detaches DOES take effect for the rest of the batch.
	std::vector<FMessageSubscriptionHandle> SubscriberHandles;
	std::vector<FBehaviorHandle>            TargetBehaviorHandles;
	SubscriberHandles.reserve(Subscriptions.size());
	TargetBehaviorHandles.reserve(Behaviors.size());

	{
		std::vector<std::size_t> Order;
		Order.reserve(Subscriptions.size());
		for (std::size_t Index = 0; Index < Subscriptions.size(); ++Index)
		{
			if (Subscriptions[Index].bUsed)
			{
				Order.push_back(Index);
			}
		}
		std::stable_sort(Order.begin(), Order.end(),
			[this](std::size_t Lhs, std::size_t Rhs) noexcept
			{
				return Subscriptions[Lhs].SubscribeOrder < Subscriptions[Rhs].SubscribeOrder;
			});
		for (const std::size_t Index : Order)
		{
			SubscriberHandles.push_back(FMessageSubscriptionHandle{
				static_cast<std::uint32_t>(Index + 1u), Subscriptions[Index].Generation });
		}
	}

	{
		std::vector<std::size_t> Order;
		Order.reserve(Behaviors.size());
		for (std::size_t Index = 0; Index < Behaviors.size(); ++Index)
		{
			if (Behaviors[Index].bUsed)
			{
				Order.push_back(Index);
			}
		}
		std::stable_sort(Order.begin(), Order.end(),
			[this](std::size_t Lhs, std::size_t Rhs) noexcept
			{
				return Behaviors[Lhs].AttachOrder < Behaviors[Rhs].AttachOrder;
			});
		for (const std::size_t Index : Order)
		{
			TargetBehaviorHandles.push_back(FBehaviorHandle{
				static_cast<std::uint32_t>(Index + 1u), Behaviors[Index].Generation });
		}
	}

	std::size_t Delivered = 0;
	for (const FGameplayMessage& Message : Batch)
	{
		++Delivered;

		// ── 1) channel subscribers (exact channel, or `0` = every channel), in subscribe order ──
		for (const FMessageSubscriptionHandle& Handle : SubscriberHandles)
		{
			if (!IsSubscriptionLive(Handle))
			{
				continue;
			}
			const FSubscriptionSlot& Slot = Subscriptions[static_cast<std::size_t>(Handle.Index - 1u)];
			if (Slot.ChannelTagId != 0 && Slot.ChannelTagId != Message.ChannelTagId)
			{
				continue;
			}
			const std::shared_ptr<FMessageCallback> Callback = Slot.Callback;
			if (Callback && *Callback)
			{
				(*Callback)(Message);
			}
		}

		// ── 2) entity behaviours on the target, in attach order ────────────────────────────────
		if (Message.TargetEntityKey != 0)
		{
			for (const FBehaviorHandle& Handle : TargetBehaviorHandles)
			{
				if (!IsBehaviorLive(Handle))
				{
					continue;
				}
				const FBehaviorSlot& Slot = Behaviors[static_cast<std::size_t>(Handle.Index - 1u)];
				if (Slot.EntityKey != Message.TargetEntityKey)
				{
					continue;
				}
				const std::shared_ptr<FEntityBehaviorCallbacks> Callbacks = Slot.Callbacks;
				if (Callbacks && Callbacks->OnEvent)
				{
					Callbacks->OnEvent(Message.TargetEntityKey, Message);
				}
			}
		}
	}

	return Delivered;
}

// ── deterministic timers ───────────────────────────────────────────────────────────────────────

FTimerHandle FGameplayRuntimeModule::SetTimer(double DelaySeconds, bool bLooping,
	FTimerCallback Callback)
{
	if (!std::isfinite(DelaySeconds) || DelaySeconds <= 0.0 || !Callback)
	{
		return FTimerHandle{};
	}

	const double Delay = std::max(DelaySeconds, KMinTimerDelaySeconds);
	std::shared_ptr<FTimerCallback> Owned = std::make_shared<FTimerCallback>(std::move(Callback));

	FTimerHandle Handle{};
	if (!FreeTimerSlots.empty())
	{
		Handle.Index = FreeTimerSlots.back();
		FreeTimerSlots.pop_back();

		FTimerSlot& Slot      = Timers[static_cast<std::size_t>(Handle.Index - 1u)];
		Slot.DelaySeconds     = Delay;
		Slot.RemainingSeconds = Delay;
		Slot.bLooping         = bLooping;
		Slot.bPaused          = false;
		Slot.Callback         = std::move(Owned);
		Slot.RegisterOrder    = NextTimerOrder++;
		Slot.Generation       = NextGeneration(Slot.Generation);
		Slot.bUsed            = true;
	}
	else
	{
		if (Timers.size() >= 0xFFFFFFFEu)
		{
			return FTimerHandle{};
		}

		FTimerSlot Slot{};
		Slot.DelaySeconds     = Delay;
		Slot.RemainingSeconds = Delay;
		Slot.bLooping         = bLooping;
		Slot.bPaused          = false;
		Slot.Callback         = std::move(Owned);
		Slot.RegisterOrder    = NextTimerOrder++;
		Slot.Generation       = 1;
		Slot.bUsed            = true;

		Timers.push_back(std::move(Slot));
		Handle.Index = static_cast<std::uint32_t>(Timers.size());
	}

	Handle.Generation = Timers[static_cast<std::size_t>(Handle.Index - 1u)].Generation;
	++LiveTimerCount;
	return Handle;
}

bool FGameplayRuntimeModule::ClearTimer(FTimerHandle Handle)
{
	if (!IsTimerLive(Handle))
	{
		return false;
	}

	ReleaseTimerSlot(static_cast<std::size_t>(Handle.Index - 1u));
	return true;
}

bool FGameplayRuntimeModule::PauseTimer(FTimerHandle Handle, bool bPaused)
{
	if (!IsTimerLive(Handle))
	{
		return false;
	}

	Timers[static_cast<std::size_t>(Handle.Index - 1u)].bPaused = bPaused;
	return true;
}

std::size_t FGameplayRuntimeModule::GetActiveTimerCount() const noexcept
{
	return LiveTimerCount;
}

// ── fixed step and session phase ──────────────────────────────────────────────────────────────

void FGameplayRuntimeModule::SetFixedTimeStep(double StepSeconds)
{
	if (!std::isfinite(StepSeconds))
	{
		return;
	}

	FixedStepSeconds = std::clamp(StepSeconds, KMinFixedStepSeconds, KMaxFixedStepSeconds);
	// Clamp the accumulator too: shortening the step must not release a burst of catch-up steps, and
	// lengthening it must not postpone a step that was already due.
	StepAccumulator = std::min(StepAccumulator, FixedStepSeconds);
}

double FGameplayRuntimeModule::GetFixedTimeStep() const noexcept
{
	return FixedStepSeconds;
}

void FGameplayRuntimeModule::SetGamePhase(EGamePhaseType InPhase)
{
	Phase = InPhase;
}

EGamePhaseType FGameplayRuntimeModule::GetGamePhase() const noexcept
{
	return Phase;
}

void FGameplayRuntimeModule::TickFrame(double FrameDeltaSeconds)
{
	if (!std::isfinite(FrameDeltaSeconds) || FrameDeltaSeconds <= 0.0)
	{
		PumpMessages();
		return;
	}

	if (Phase == EGamePhaseType::Paused)
	{
		// A paused session freezes the accumulator, the timers and the behaviour ticks, but the bus
		// stays alive: a pause menu is exactly what has to react.
		PumpMessages();
		return;
	}

	StepAccumulator += std::min(FrameDeltaSeconds, KMaxFrameDeltaSeconds);

	const float StepForBehaviors = static_cast<float>(FixedStepSeconds);
	std::uint64_t StepsThisFrame = 0;
	while (StepAccumulator >= FixedStepSeconds && StepsThisFrame < KMaxStepsPerFrame)
	{
		StepAccumulator -= FixedStepSeconds;
		++FixedStepCount;
		++StepsThisFrame;
		WorldTimeSeconds += FixedStepSeconds;

		// One SAFE STEP: timers -> message pump -> behaviours. The pump sits in the middle on purpose,
		// so a message published by a timer is seen by the behaviours of the SAME step.
		AdvanceTimers(FixedStepSeconds);
		PumpMessages();
		TickBehaviors(StepForBehaviors);
	}

	if (StepsThisFrame >= KMaxStepsPerFrame)
	{
		// Bounded work per frame: a pathological step size drops the backlog instead of stalling.
		StepAccumulator = 0.0;
	}

	// Trailing pump: whatever the frame published outside a step (or in the last step) is delivered
	// before the frame ends.
	PumpMessages();
}

std::uint64_t FGameplayRuntimeModule::GetFixedStepCount() const noexcept
{
	return FixedStepCount;
}

double FGameplayRuntimeModule::GetWorldTimeSeconds() const noexcept
{
	return WorldTimeSeconds;
}

void FGameplayRuntimeModule::Clear()
{
	Behaviors.clear();
	FreeBehaviorSlots.clear();
	LiveBehaviorCount = 0;

	Subscriptions.clear();
	FreeSubscriptionSlots.clear();
	LiveSubscriptionCount = 0;

	Timers.clear();
	FreeTimerSlots.clear();
	LiveTimerCount = 0;

	PendingMessages.clear();

	TickHandles.clear();
	TimerOrder.clear();
	FiredTimers.clear();

	FixedStepSeconds = KDefaultFixedStepSeconds;
	StepAccumulator  = 0.0;
	WorldTimeSeconds = 0.0;
	FixedStepCount   = 0;
	Phase            = EGamePhaseType::Playing;

	NextBehaviorOrder     = 1;
	NextSubscriptionOrder = 1;
	NextTimerOrder        = 1;
}

// ── one fixed step ─────────────────────────────────────────────────────────────────────────────

void FGameplayRuntimeModule::AdvanceTimers(double StepSeconds)
{
	TimerOrder.clear();
	TimerOrder.reserve(Timers.size());
	for (std::size_t Index = 0; Index < Timers.size(); ++Index)
	{
		if (Timers[Index].bUsed)
		{
			TimerOrder.push_back(Index);
		}
	}
	std::stable_sort(TimerOrder.begin(), TimerOrder.end(),
		[this](std::size_t Lhs, std::size_t Rhs) noexcept
		{
			return Timers[Lhs].RegisterOrder < Timers[Rhs].RegisterOrder;
		});

	// Phase 1: advance and collect. No callback runs here, so the table cannot be mutated mid-walk.
	FiredTimers.clear();
	for (const std::size_t Index : TimerOrder)
	{
		FTimerSlot& Slot = Timers[Index];
		if (!Slot.bUsed || Slot.bPaused)
		{
			continue;
		}

		Slot.RemainingSeconds -= StepSeconds;
		if (Slot.RemainingSeconds > 0.0)
		{
			continue;
		}

		if (Slot.Callback)
		{
			FiredTimers.push_back(Slot.Callback);
		}

		if (Slot.bLooping)
		{
			// Keep the phase: fold the overdue remainder forward instead of restarting the full delay.
			Slot.RemainingSeconds += Slot.DelaySeconds;
			while (Slot.RemainingSeconds <= 0.0)
			{
				Slot.RemainingSeconds += Slot.DelaySeconds;
			}
		}
		else
		{
			// A one-shot releases its slot BEFORE it runs, so clearing it from inside is a documented
			// no-op instead of a use-after-free.
			ReleaseTimerSlot(Index);
		}
	}

	// Phase 2: run the bodies. The `shared_ptr` copies keep every body alive even if it clears itself.
	for (const std::shared_ptr<FTimerCallback>& Callback : FiredTimers)
	{
		if (Callback && *Callback)
		{
			(*Callback)();
		}
	}
}

void FGameplayRuntimeModule::TickBehaviors(float StepSeconds)
{
	BuildBehaviorTickOrder();

	for (const FBehaviorHandle& Handle : TickHandles)
	{
		// Re-validate: an earlier behaviour of this step may have detached this one.
		if (!IsBehaviorLive(Handle))
		{
			continue;
		}

		const FBehaviorSlot& Slot = Behaviors[static_cast<std::size_t>(Handle.Index - 1u)];
		const std::shared_ptr<FEntityBehaviorCallbacks> Callbacks = Slot.Callbacks;
		if (!Callbacks || !Callbacks->OnTick)
		{
			continue;
		}
		Callbacks->OnTick(Slot.EntityKey, StepSeconds);
	}
}

void FGameplayRuntimeModule::BuildBehaviorTickOrder()
{
	TickHandles.clear();
	TickHandles.reserve(Behaviors.size());
	for (std::size_t Index = 0; Index < Behaviors.size(); ++Index)
	{
		if (Behaviors[Index].bUsed)
		{
			TickHandles.push_back(
				FBehaviorHandle{ static_cast<std::uint32_t>(Index + 1u), Behaviors[Index].Generation });
		}
	}

	std::stable_sort(TickHandles.begin(), TickHandles.end(),
		[this](const FBehaviorHandle& Lhs, const FBehaviorHandle& Rhs) noexcept
		{
			const FBehaviorSlot& LhsSlot = Behaviors[static_cast<std::size_t>(Lhs.Index - 1u)];
			const FBehaviorSlot& RhsSlot = Behaviors[static_cast<std::size_t>(Rhs.Index - 1u)];

			// An unset callback set cannot happen for a live slot, but a defensive default keeps the
			// comparator a strict weak ordering even if a future edit breaks that invariant.
			const EBehaviorTickGroupType LhsGroup = (LhsSlot.Callbacks != nullptr)
				? LhsSlot.Callbacks->TickGroup
				: EBehaviorTickGroupType::PrePhysics;
			const EBehaviorTickGroupType RhsGroup = (RhsSlot.Callbacks != nullptr)
				? RhsSlot.Callbacks->TickGroup
				: EBehaviorTickGroupType::PrePhysics;

			if (LhsGroup != RhsGroup)
			{
				return static_cast<std::uint8_t>(LhsGroup) < static_cast<std::uint8_t>(RhsGroup);
			}
			return LhsSlot.AttachOrder < RhsSlot.AttachOrder;
		});
}

// ── slot bookkeeping ──────────────────────────────────────────────────────────────────────────

bool FGameplayRuntimeModule::IsBehaviorLive(FBehaviorHandle Handle) const noexcept
{
	if (!Handle.IsValid())
	{
		return false;
	}
	const std::size_t Index = static_cast<std::size_t>(Handle.Index - 1u);
	if (Index >= Behaviors.size())
	{
		return false;
	}
	const FBehaviorSlot& Slot = Behaviors[Index];
	return Slot.bUsed && Slot.Generation == Handle.Generation;
}

bool FGameplayRuntimeModule::IsSubscriptionLive(FMessageSubscriptionHandle Handle) const noexcept
{
	if (!Handle.IsValid())
	{
		return false;
	}
	const std::size_t Index = static_cast<std::size_t>(Handle.Index - 1u);
	if (Index >= Subscriptions.size())
	{
		return false;
	}
	const FSubscriptionSlot& Slot = Subscriptions[Index];
	return Slot.bUsed && Slot.Generation == Handle.Generation;
}

bool FGameplayRuntimeModule::IsTimerLive(FTimerHandle Handle) const noexcept
{
	if (!Handle.IsValid())
	{
		return false;
	}
	const std::size_t Index = static_cast<std::size_t>(Handle.Index - 1u);
	if (Index >= Timers.size())
	{
		return false;
	}
	const FTimerSlot& Slot = Timers[Index];
	return Slot.bUsed && Slot.Generation == Handle.Generation;
}

void FGameplayRuntimeModule::ReleaseBehaviorSlot(std::size_t Index)
{
	FBehaviorSlot& Slot = Behaviors[Index];
	Slot.EntityKey      = 0;
	Slot.Name.clear();
	Slot.Callbacks.reset();
	Slot.bUsed = false;
	FreeBehaviorSlots.push_back(static_cast<std::uint32_t>(Index + 1u));
	if (LiveBehaviorCount > 0)
	{
		--LiveBehaviorCount;
	}
}

void FGameplayRuntimeModule::ReleaseSubscriptionSlot(std::size_t Index)
{
	FSubscriptionSlot& Slot = Subscriptions[Index];
	Slot.ChannelTagId       = 0;
	Slot.Callback.reset();
	Slot.bUsed = false;
	FreeSubscriptionSlots.push_back(static_cast<std::uint32_t>(Index + 1u));
	if (LiveSubscriptionCount > 0)
	{
		--LiveSubscriptionCount;
	}
}

void FGameplayRuntimeModule::ReleaseTimerSlot(std::size_t Index)
{
	FTimerSlot& Slot      = Timers[Index];
	Slot.DelaySeconds     = 0.0;
	Slot.RemainingSeconds = 0.0;
	Slot.bLooping         = false;
	Slot.bPaused          = false;
	Slot.Callback.reset();
	Slot.bUsed = false;
	FreeTimerSlots.push_back(static_cast<std::uint32_t>(Index + 1u));
	if (LiveTimerCount > 0)
	{
		--LiveTimerCount;
	}
}

} // namespace

// No runtime dependency: the host is value plumbing plus caller-supplied callbacks, so it installs
// FIRST in any batch and works in a process that never installed Log (the log macros are
// null-service safe).
static constexpr const char* KGameplayRuntimeDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FGameplayRuntimeModule, "GameplayRuntime", KGameplayRuntimeDependencies)
