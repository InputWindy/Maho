/// @file
/// @brief Anonymous `Ability.dll`: the pure-ECS lightweight ability mechanism behind `IAbilityService`.
///
/// Structure (why it is shaped this way):
///   - **Three ordered tables, zero reflection.** The entity table is a `std::map` keyed by the caller's
///     64-bit entity key (ascending iteration is what makes the cue stream deterministic), attributes
///     inside one entity are a `std::map` keyed by name, and granted abilities are a sorted vector keyed
///     by id. Nothing is looked up by hash order anywhere on a producing path.
///   - **A generational effect-slot table.** Live effect instances live in one flat vector addressed by
///     `FActiveEffectHandle{Index + 1, Generation}`; releasing a slot bumps its generation, so a handle
///     whose effect expired can never address a recycled instance.
///   - **Two layers of attribute math.** `BaseValue` is the authored number that instant pulses and cost
///     payments touch; `CurrentValue` is `BaseValue` folded with every LIVE (non-periodic) modifier and
///     the `[Min, Max]` clamp. `ApplyEffect` never writes `CurrentValue` directly, so an authored value
///     can never drift away from the modifiers that describe it.
///   - **Owned tags are DERIVED, never accumulated.** `OwnedTags = BaseTags | granted tags of every live
///     effect`, rebuilt on every mutation. An effect that expires can therefore not leak a tag, which a
///     naive add/remove counter pair always eventually does.
///   - **Bounded work.** A period crossing applies at most `KMaxPeriodPulsesPerTick` pulses per slot per
///     tick, so a caller that passes a 10-second `Dt` gets a bounded result instead of a spin.
///
/// No runtime dependency: the service is value plumbing over standard containers, so it installs FIRST
/// in any batch and works in a process that never installed Log (the log macros are null-service safe).
#include <Ability/IAbility.h>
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

using Maho::EAbilityActivationResultType;
using Maho::EAbilityEffectDurationType;
using Maho::EAbilityModifierOpType;
using Maho::EAbilityStackingType;
using Maho::FAbilityDesc;
using Maho::FActiveEffectHandle;
using Maho::FAttributeDesc;
using Maho::FGameplayCueEvent;
using Maho::FGameplayEffectDesc;
using Maho::FGameplayEffectModifier;

/// @brief Slot index sentinel: `0xFFFFFFFF` means "no slot" (a real index is always < 2^32 - 1).
inline constexpr std::uint32_t KNoSlot = 0xFFFFFFFFu;

/// @brief Two floats closer than this are the same attribute value (no spurious change cue).
inline constexpr float KAbilityValueEpsilon = 1.0e-6f;

/// @brief Hard bound on period crossings applied per slot per tick (see the file header).
inline constexpr int KAbilityMaxPeriodPulsesPerTick = 64;

/// @brief Transparent ordering for the named tables, so `find(std::string_view)` allocates nothing.
struct FAbilityStringLess
{
	using is_transparent = void;

	[[nodiscard]] bool operator()(std::string_view Lhs, std::string_view Rhs) const noexcept
	{
		return Lhs < Rhs;
	}
};

/// @brief Clamps into `[MinValue, MaxValue]`; an unordered range (`Max <= Min`) leaves the value alone.
[[nodiscard]] float ClampAttribute(float Value, float MinValue, float MaxValue) noexcept
{
	if (MaxValue > MinValue)
	{
		return std::min(std::max(Value, MinValue), MaxValue);
	}
	return Value;
}

/// @brief One attribute instance: the authored base plus the derived current value.
struct FAttributeSlot
{
	std::string Name;
	float       BaseValue    = 0.0f;
	float       MinValue     = 0.0f;
	float       MaxValue     = 0.0f;
	float       CurrentValue = 0.0f;
};

/// @brief One granted ability plus its own cooldown clock.
struct FGrantedAbilitySlot
{
	std::uint64_t AbilityId        = 0;
	float         CooldownRemaining = 0.0f;
};

/// @brief Everything the service knows about one caller-chosen entity key.
struct FEntitySlot
{
	std::map<std::string, FAttributeSlot, FAbilityStringLess> Attributes;

	/// Tags the caller granted explicitly (`AddOwnedTag` / `RemoveOwnedTag` touch only this list).
	std::vector<std::uint64_t> BaseTags;

	/// Derived: `BaseTags` union every tag granted by a live effect, ascending and unique.
	std::vector<std::uint64_t> OwnedTags;

	/// Granted abilities, ascending by `AbilityId`.
	std::vector<FGrantedAbilitySlot> Granted;
};

/// @brief One LIVE effect instance (the storage behind `FActiveEffectHandle`).
struct FEffectSlot
{
	std::uint64_t                    EffectId       = 0;
	std::uint64_t                    SourceEntityKey = 0;
	std::uint64_t                    TargetEntityKey = 0;
	EAbilityEffectDurationType       DurationType   = EAbilityEffectDurationType::Instant;
	float                            RemainingSeconds = 0.0f;
	float                            PeriodAccumulator = 0.0f;
	std::uint32_t                    StackCount     = 1;
	std::uint32_t                    Generation     = 1;
	bool                             bUsed          = false;
};

/// @brief One ACTIVE ability: kept alive by the effect instance it committed.
struct FActiveAbilitySlot
{
	std::uint64_t       EntityKey   = 0;
	std::uint64_t       AbilityId   = 0;
	FActiveEffectHandle BoundEffect{};
	std::uint32_t       Generation  = 1;
	bool                bUsed       = false;
};

/// @brief The anonymous `Ability` module: `IModule` + `IAbilityService`.
class FAbilityModule final
	: public Maho::IModule
	, public Maho::IAbilityService
{
public:
	// ---- IModule -------------------------------------------------------------------------------

	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ---- Attributes ----------------------------------------------------------------------------

	bool  SetEntityAttribute(std::uint64_t EntityKey, const FAttributeDesc& Desc) override;
	float GetAttributeBase(std::uint64_t EntityKey, std::string_view AttributeName) const override;
	float GetAttributeCurrent(std::uint64_t EntityKey, std::string_view AttributeName) const override;
	float ModifyAttributeBase(std::uint64_t EntityKey, std::string_view AttributeName,
		float Delta) override;

	// ---- Owned tags ----------------------------------------------------------------------------

	void AddOwnedTag(std::uint64_t EntityKey, std::uint64_t TagId) override;
	bool RemoveOwnedTag(std::uint64_t EntityKey, std::uint64_t TagId) override;
	bool HasOwnedTag(std::uint64_t EntityKey, std::uint64_t TagId) const override;
	std::vector<std::uint64_t> GetOwnedTags(std::uint64_t EntityKey) const override;

	// ---- GameplayEffect ------------------------------------------------------------------------

	bool                RegisterEffect(const FGameplayEffectDesc& Desc) override;
	FActiveEffectHandle ApplyEffect(std::uint64_t SourceEntityKey, std::uint64_t TargetEntityKey,
		std::uint64_t EffectId) override;
	bool                RemoveActiveEffect(std::uint64_t TargetEntityKey, FActiveEffectHandle Handle) override;
	std::size_t         GetActiveEffectCount(std::uint64_t EntityKey) const override;

	// ---- GameplayAbility -----------------------------------------------------------------------

	bool                        RegisterAbility(const FAbilityDesc& Desc) override;
	bool                        GrantAbility(std::uint64_t EntityKey, std::uint64_t AbilityId) override;
	EAbilityActivationResultType CanActivateAbility(std::uint64_t EntityKey,
		std::uint64_t AbilityId) const override;
	EAbilityActivationResultType TryActivateAbility(std::uint64_t EntityKey, std::uint64_t AbilityId,
		std::uint64_t TargetEntityKey) override;
	std::size_t                  CancelAbilitiesByTag(std::uint64_t EntityKey, std::uint64_t TagId) override;
	float                        GetCooldownRemaining(std::uint64_t EntityKey,
		std::uint64_t AbilityId) const override;

	// ---- Runtime -------------------------------------------------------------------------------

	void        Tick(float Dt) override;
	std::size_t DrainCueEvents(std::vector<FGameplayCueEvent>& OutEvents) override;
	void        Clear() override;

private:
	// ---- entity / attribute helpers ------------------------------------------------------------

	FEntitySlot&       TouchEntity(std::uint64_t EntityKey);
	FEntitySlot*       FindEntity(std::uint64_t EntityKey);
	const FEntitySlot* FindEntity(std::uint64_t EntityKey) const;

	[[nodiscard]] static FAttributeSlot* FindAttribute(FEntitySlot& Entity, std::string_view AttributeName);
	[[nodiscard]] static const FAttributeSlot* FindAttribute(const FEntitySlot& Entity,
		std::string_view AttributeName);

	[[nodiscard]] static bool ContainsTag(const std::vector<std::uint64_t>& Tags, std::uint64_t TagId);

	[[nodiscard]] static FGrantedAbilitySlot* FindGranted(FEntitySlot& Entity, std::uint64_t AbilityId);
	[[nodiscard]] static const FGrantedAbilitySlot* FindGranted(const FEntitySlot& Entity,
		std::uint64_t AbilityId);

	// ---- description lookups -------------------------------------------------------------------

	[[nodiscard]] const FGameplayEffectDesc* FindEffect(std::uint64_t EffectId) const;
	[[nodiscard]] const FAbilityDesc*        FindAbility(std::uint64_t AbilityId) const;

	// ---- effect slot table ---------------------------------------------------------------------

	[[nodiscard]] FActiveEffectHandle MakeHandle(std::uint32_t SlotIndex) const;
	[[nodiscard]] std::uint32_t       ResolveHandle(FActiveEffectHandle Handle) const;
	[[nodiscard]] bool                IsHandleLive(FActiveEffectHandle Handle) const;
	[[nodiscard]] std::uint32_t       AllocateEffectSlot();
	void                              ReleaseEffectSlot(std::uint32_t SlotIndex);
	[[nodiscard]] std::uint32_t       FindStackTarget(const FGameplayEffectDesc& Desc,
		std::uint64_t SourceEntityKey, std::uint64_t TargetEntityKey) const;

	// ---- effect application --------------------------------------------------------------------

	FActiveEffectHandle ApplyEffectInternal(std::uint64_t SourceEntityKey, std::uint64_t TargetEntityKey,
		std::uint64_t EffectId);
	void                PulseEffect(const FGameplayEffectDesc& Desc, const FEffectSlot& Slot);
	bool                RemoveEffectSlotInternal(FActiveEffectHandle Handle, std::uint64_t TargetEntityKey);

	// ---- derived state -------------------------------------------------------------------------

	void RebuildOwnedTags(std::uint64_t EntityKey, FEntitySlot& Entity);
	void RecomputeEntityAttributes(std::uint64_t EntityKey, FEntitySlot& Entity, bool bEmitCues);
	void EmitCue(std::uint64_t CueTagId, std::uint64_t TargetEntityKey, std::uint64_t SourceEntityKey,
		float Magnitude);

	// ---- active ability table ------------------------------------------------------------------

	[[nodiscard]] std::uint32_t AllocateActiveAbilitySlot();
	void                        CancelActiveAbilitySlot(std::uint32_t SlotIndex);
	std::size_t                 CancelAbilitiesByTagInternal(std::uint64_t EntityKey, std::uint64_t TagId);

	// ---- state ---------------------------------------------------------------------------------

	std::map<std::uint64_t, FEntitySlot>         Entities;
	std::map<std::uint64_t, FGameplayEffectDesc> Effects;
	std::map<std::uint64_t, FAbilityDesc>        Abilities;

	std::vector<FEffectSlot>        EffectSlots;
	std::vector<std::uint32_t>      FreeEffectSlots;
	std::vector<FActiveAbilitySlot> ActiveAbilities;
	std::vector<std::uint32_t>      FreeActiveAbilitySlots;

	std::vector<FGameplayCueEvent> CueEvents;
};

// ---- IModule -----------------------------------------------------------------------------------

bool FAbilityModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetAbilityService() != nullptr)
	{
		MAHO_LOG_ERROR("Ability", "an IAbilityService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IAbilityService>(this))
	{
		MAHO_LOG_ERROR("Ability", "the IAbilityService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("Ability", "ability service installed (attributes + tags + effects + abilities + cues)");
	return true;
}

void FAbilityModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IAbilityService>(this);
	Clear();
	MAHO_LOG_INFO("Ability", "ability service shut down (every entity, effect and cue released)");
}

// ---- entity / attribute helpers ----------------------------------------------------------------

FEntitySlot& FAbilityModule::TouchEntity(std::uint64_t EntityKey)
{
	return Entities[EntityKey];
}

FEntitySlot* FAbilityModule::FindEntity(std::uint64_t EntityKey)
{
	const auto It = Entities.find(EntityKey);
	return It == Entities.end() ? nullptr : &It->second;
}

const FEntitySlot* FAbilityModule::FindEntity(std::uint64_t EntityKey) const
{
	const auto It = Entities.find(EntityKey);
	return It == Entities.end() ? nullptr : &It->second;
}

FAttributeSlot* FAbilityModule::FindAttribute(FEntitySlot& Entity,
	std::string_view AttributeName)
{
	const auto It = Entity.Attributes.find(AttributeName);
	return It == Entity.Attributes.end() ? nullptr : &It->second;
}

const FAttributeSlot* FAbilityModule::FindAttribute(const FEntitySlot& Entity,
	std::string_view AttributeName)
{
	const auto It = Entity.Attributes.find(AttributeName);
	return It == Entity.Attributes.end() ? nullptr : &It->second;
}

bool FAbilityModule::ContainsTag(const std::vector<std::uint64_t>& Tags, std::uint64_t TagId)
{
	return std::binary_search(Tags.begin(), Tags.end(), TagId);
}

FGrantedAbilitySlot* FAbilityModule::FindGranted(FEntitySlot& Entity,
	std::uint64_t AbilityId)
{
	for (FGrantedAbilitySlot& Granted : Entity.Granted)
	{
		if (Granted.AbilityId == AbilityId)
		{
			return &Granted;
		}
		if (Granted.AbilityId > AbilityId)
		{
			break;
		}
	}
	return nullptr;
}

const FGrantedAbilitySlot* FAbilityModule::FindGranted(const FEntitySlot& Entity,
	std::uint64_t AbilityId)
{
	for (const FGrantedAbilitySlot& Granted : Entity.Granted)
	{
		if (Granted.AbilityId == AbilityId)
		{
			return &Granted;
		}
		if (Granted.AbilityId > AbilityId)
		{
			break;
		}
	}
	return nullptr;
}

// ---- description lookups -----------------------------------------------------------------------

const FGameplayEffectDesc* FAbilityModule::FindEffect(std::uint64_t EffectId) const
{
	const auto It = Effects.find(EffectId);
	return It == Effects.end() ? nullptr : &It->second;
}

const FAbilityDesc* FAbilityModule::FindAbility(std::uint64_t AbilityId) const
{
	const auto It = Abilities.find(AbilityId);
	return It == Abilities.end() ? nullptr : &It->second;
}

// ---- effect slot table -------------------------------------------------------------------------

FActiveEffectHandle FAbilityModule::MakeHandle(std::uint32_t SlotIndex) const
{
	FActiveEffectHandle Handle;
	if (SlotIndex < static_cast<std::uint32_t>(EffectSlots.size()))
	{
		Handle.Index      = SlotIndex + 1;
		Handle.Generation = EffectSlots[SlotIndex].Generation;
	}
	return Handle;
}

std::uint32_t FAbilityModule::ResolveHandle(FActiveEffectHandle Handle) const
{
	if (!Handle.IsValid())
	{
		return KNoSlot;
	}
	const std::uint32_t SlotIndex = Handle.Index - 1;
	if (SlotIndex >= static_cast<std::uint32_t>(EffectSlots.size()))
	{
		return KNoSlot;
	}
	const FEffectSlot& Slot = EffectSlots[SlotIndex];
	if (!Slot.bUsed || Slot.Generation != Handle.Generation)
	{
		return KNoSlot;
	}
	return SlotIndex;
}

bool FAbilityModule::IsHandleLive(FActiveEffectHandle Handle) const
{
	return ResolveHandle(Handle) != KNoSlot;
}

std::uint32_t FAbilityModule::AllocateEffectSlot()
{
	std::uint32_t SlotIndex = KNoSlot;
	if (!FreeEffectSlots.empty())
	{
		SlotIndex = FreeEffectSlots.back();
		FreeEffectSlots.pop_back();
	}
	else
	{
		EffectSlots.push_back(FEffectSlot{});
		SlotIndex = static_cast<std::uint32_t>(EffectSlots.size() - 1);
	}

	FEffectSlot& Slot       = EffectSlots[SlotIndex];
	Slot.bUsed              = true;
	Slot.EffectId           = 0;
	Slot.SourceEntityKey    = 0;
	Slot.TargetEntityKey    = 0;
	Slot.DurationType       = EAbilityEffectDurationType::Instant;
	Slot.RemainingSeconds   = 0.0f;
	Slot.PeriodAccumulator  = 0.0f;
	Slot.StackCount         = 1;
	return SlotIndex;
}

void FAbilityModule::ReleaseEffectSlot(std::uint32_t SlotIndex)
{
	if (SlotIndex >= static_cast<std::uint32_t>(EffectSlots.size()))
	{
		return;
	}

	FEffectSlot& Slot = EffectSlots[SlotIndex];
	if (!Slot.bUsed)
	{
		return;
	}

	Slot.bUsed             = false;
	Slot.Generation       += 1;
	Slot.EffectId          = 0;
	Slot.SourceEntityKey   = 0;
	Slot.TargetEntityKey   = 0;
	Slot.DurationType      = EAbilityEffectDurationType::Instant;
	Slot.RemainingSeconds  = 0.0f;
	Slot.PeriodAccumulator = 0.0f;
	Slot.StackCount        = 1;

	FreeEffectSlots.push_back(SlotIndex);
}

std::uint32_t FAbilityModule::FindStackTarget(const FGameplayEffectDesc& Desc,
	std::uint64_t SourceEntityKey, std::uint64_t TargetEntityKey) const
{
	if (Desc.StackingType == EAbilityStackingType::None)
	{
		return KNoSlot;
	}

	for (std::uint32_t SlotIndex = 0; SlotIndex < static_cast<std::uint32_t>(EffectSlots.size());
		++SlotIndex)
	{
		const FEffectSlot& Slot = EffectSlots[SlotIndex];
		if (!Slot.bUsed || Slot.EffectId != Desc.EffectId || Slot.TargetEntityKey != TargetEntityKey)
		{
			continue;
		}
		if (Desc.StackingType == EAbilityStackingType::AggregateBySource
			&& Slot.SourceEntityKey != SourceEntityKey)
		{
			continue;
		}
		return SlotIndex;
	}
	return KNoSlot;
}

// ---- effect application ------------------------------------------------------------------------

void FAbilityModule::EmitCue(std::uint64_t CueTagId, std::uint64_t TargetEntityKey,
	std::uint64_t SourceEntityKey, float Magnitude)
{
	FGameplayCueEvent Cue;
	Cue.CueTagId        = CueTagId;
	Cue.TargetEntityKey = TargetEntityKey;
	Cue.SourceEntityKey = SourceEntityKey;
	Cue.Magnitude       = Magnitude;
	Cue.WorldPosition   = Maho::FVec3{};
	CueEvents.push_back(Cue);
}

void FAbilityModule::PulseEffect(const FGameplayEffectDesc& Desc, const FEffectSlot& Slot)
{
	FEntitySlot* Target = FindEntity(Slot.TargetEntityKey);
	if (Target == nullptr)
	{
		return;
	}

	const float StackScale = static_cast<float>(Slot.StackCount);
	float       Magnitude  = 0.0f;

	for (const FGameplayEffectModifier& Modifier : Desc.Modifiers)
	{
		if (Modifier.AttributeName.empty() || !std::isfinite(Modifier.Magnitude))
		{
			continue;
		}

		FAttributeSlot* Attribute = FindAttribute(*Target, Modifier.AttributeName);
		if (Attribute == nullptr)
		{
			continue;
		}

		const float Scaled = Modifier.Magnitude * StackScale;
		if (Modifier.OpType == EAbilityModifierOpType::Add)
		{
			Attribute->BaseValue += Scaled;
			Magnitude            += Scaled;
		}
		else if (Modifier.OpType == EAbilityModifierOpType::Multiply)
		{
			Attribute->BaseValue *= (1.0f + Scaled);
			Magnitude            += Scaled;
		}
		else
		{
			Attribute->BaseValue = Scaled;
			Magnitude            = Scaled;
		}

		Attribute->BaseValue = ClampAttribute(Attribute->BaseValue, Attribute->MinValue,
			Attribute->MaxValue);
	}

	EmitCue(Desc.CueTagId, Slot.TargetEntityKey, Slot.SourceEntityKey, Magnitude);
}

FActiveEffectHandle FAbilityModule::ApplyEffectInternal(std::uint64_t SourceEntityKey,
	std::uint64_t TargetEntityKey, std::uint64_t EffectId)
{
	if (TargetEntityKey == 0 || EffectId == 0)
	{
		return FActiveEffectHandle{};
	}

	const FGameplayEffectDesc* Desc = FindEffect(EffectId);
	if (Desc == nullptr)
	{
		return FActiveEffectHandle{};
	}

	(void)TouchEntity(TargetEntityKey);

	const std::uint32_t MaxStacks = Desc->MaxStacks > 0 ? Desc->MaxStacks : 1;

	// -- stacking: refresh the aggregated instance instead of creating a second one ---------------
	const std::uint32_t Existing = FindStackTarget(*Desc, SourceEntityKey, TargetEntityKey);
	if (Existing != KNoSlot)
	{
		FEffectSlot& Slot = EffectSlots[Existing];
		if (Slot.StackCount < MaxStacks)
		{
			Slot.StackCount += 1;
		}
		if (Desc->DurationType == EAbilityEffectDurationType::HasDuration)
		{
			Slot.RemainingSeconds = std::max(0.0f, Desc->DurationSeconds);
		}
		Slot.PeriodAccumulator = 0.0f;

		FEntitySlot* Target = FindEntity(TargetEntityKey);
		if (Target != nullptr)
		{
			RebuildOwnedTags(TargetEntityKey, *Target);
			RecomputeEntityAttributes(TargetEntityKey, *Target, true);
		}

		if (Desc->DurationType == EAbilityEffectDurationType::Instant || Desc->PeriodSeconds > 0.0f)
		{
			PulseEffect(*Desc, Slot);
			if (Target != nullptr)
			{
				RecomputeEntityAttributes(TargetEntityKey, *Target, false);
			}
		}
		return MakeHandle(Existing);
	}

	// -- a brand new instance ---------------------------------------------------------------------
	const std::uint32_t SlotIndex = AllocateEffectSlot();
	FEffectSlot&        Slot      = EffectSlots[SlotIndex];
	Slot.EffectId                 = Desc->EffectId;
	Slot.SourceEntityKey          = SourceEntityKey;
	Slot.TargetEntityKey          = TargetEntityKey;
	Slot.DurationType             = Desc->DurationType;
	Slot.StackCount               = 1;
	Slot.PeriodAccumulator        = 0.0f;
	Slot.RemainingSeconds = Desc->DurationType == EAbilityEffectDurationType::HasDuration
		? std::max(0.0f, Desc->DurationSeconds)
		: 0.0f;

	FEntitySlot* Target = FindEntity(TargetEntityKey);
	if (Target != nullptr)
	{
		RebuildOwnedTags(TargetEntityKey, *Target);
	}

	if (Desc->DurationType == EAbilityEffectDurationType::Instant || Desc->PeriodSeconds > 0.0f)
	{
		PulseEffect(*Desc, Slot);
	}
	else
	{
		EmitCue(Desc->CueTagId, TargetEntityKey, SourceEntityKey, 0.0f);
	}

	if (Target != nullptr)
	{
		RecomputeEntityAttributes(TargetEntityKey, *Target, false);
	}

	return MakeHandle(SlotIndex);
}

bool FAbilityModule::RemoveEffectSlotInternal(FActiveEffectHandle Handle, std::uint64_t TargetEntityKey)
{
	const std::uint32_t SlotIndex = ResolveHandle(Handle);
	if (SlotIndex == KNoSlot)
	{
		return false;
	}

	const FEffectSlot& Slot = EffectSlots[SlotIndex];
	if (Slot.TargetEntityKey != TargetEntityKey)
	{
		return false;
	}

	const std::uint64_t EffectId = Slot.EffectId;
	ReleaseEffectSlot(SlotIndex);

	FEntitySlot* Target = FindEntity(TargetEntityKey);
	if (Target != nullptr)
	{
		RebuildOwnedTags(TargetEntityKey, *Target);
		RecomputeEntityAttributes(TargetEntityKey, *Target, true);
	}

	if (const FGameplayEffectDesc* Desc = FindEffect(EffectId); Desc != nullptr)
	{
		EmitCue(Desc->CueTagId, TargetEntityKey, 0u, 0.0f);
	}
	return true;
}

// ---- derived state -----------------------------------------------------------------------------

void FAbilityModule::RebuildOwnedTags(std::uint64_t EntityKey, FEntitySlot& Entity)
{
	Entity.OwnedTags.assign(Entity.BaseTags.begin(), Entity.BaseTags.end());

	for (const FEffectSlot& Slot : EffectSlots)
	{
		if (!Slot.bUsed || Slot.TargetEntityKey != EntityKey)
		{
			continue;
		}
		const FGameplayEffectDesc* Desc = FindEffect(Slot.EffectId);
		if (Desc == nullptr)
		{
			continue;
		}
		for (std::uint64_t TagId : Desc->GrantedTags)
		{
			if (TagId != 0)
			{
				Entity.OwnedTags.push_back(TagId);
			}
		}
	}

	std::sort(Entity.OwnedTags.begin(), Entity.OwnedTags.end());
	Entity.OwnedTags.erase(std::unique(Entity.OwnedTags.begin(), Entity.OwnedTags.end()),
		Entity.OwnedTags.end());
}

void FAbilityModule::RecomputeEntityAttributes(std::uint64_t EntityKey, FEntitySlot& Entity,
	bool bEmitCues)
{
	const std::uint32_t SlotCount = static_cast<std::uint32_t>(EffectSlots.size());

	for (auto& Pair : Entity.Attributes)
	{
		FAttributeSlot& Attribute = Pair.second;

		float         AddSum          = 0.0f;
		float         MultiplyProduct = 1.0f;
		bool          bHasOverride    = false;
		float         OverrideValue   = 0.0f;
		std::uint64_t DominantCueTag  = 0;
		float         DominantWeight  = 0.0f;
		std::uint32_t DominantSlot    = KNoSlot;

		for (std::uint32_t SlotIndex = 0; SlotIndex < SlotCount; ++SlotIndex)
		{
			const FEffectSlot& Slot = EffectSlots[SlotIndex];
			if (!Slot.bUsed || Slot.TargetEntityKey != EntityKey)
			{
				continue;
			}

			const FGameplayEffectDesc* Desc = FindEffect(Slot.EffectId);
			if (Desc == nullptr)
			{
				continue;
			}

			// An instant instance already pulsed into the base; a periodic one pulses per period.
			if (Desc->DurationType == EAbilityEffectDurationType::Instant || Desc->PeriodSeconds > 0.0f)
			{
				continue;
			}

			const float Scale = static_cast<float>(Slot.StackCount);
			for (const FGameplayEffectModifier& Modifier : Desc->Modifiers)
			{
				if (Modifier.AttributeName != Attribute.Name || !std::isfinite(Modifier.Magnitude))
				{
					continue;
				}

				const float Scaled = Modifier.Magnitude * Scale;
				if (Modifier.OpType == EAbilityModifierOpType::Add)
				{
					AddSum += Scaled;
				}
				else if (Modifier.OpType == EAbilityModifierOpType::Multiply)
				{
					MultiplyProduct *= (1.0f + Scaled);
				}
				else
				{
					bHasOverride = true;
					OverrideValue = Scaled;
				}

				const float Weight = std::fabs(Scaled);
				if (Weight > DominantWeight || (Weight == DominantWeight && SlotIndex < DominantSlot))
				{
					DominantWeight = Weight;
					DominantSlot   = SlotIndex;
					DominantCueTag = Desc->CueTagId;
				}
			}
		}

		float Value = bHasOverride ? OverrideValue : Attribute.BaseValue;
		Value += AddSum;
		Value *= MultiplyProduct;
		Value = ClampAttribute(Value, Attribute.MinValue, Attribute.MaxValue);

		const float Delta         = Value - Attribute.CurrentValue;
		Attribute.CurrentValue    = Value;

		if (bEmitCues && std::fabs(Delta) > KAbilityValueEpsilon)
		{
			EmitCue(DominantCueTag, EntityKey, 0u, Value);
		}
	}
}

// ---- attributes --------------------------------------------------------------------------------

bool FAbilityModule::SetEntityAttribute(std::uint64_t EntityKey, const FAttributeDesc& Desc)
{
	if (EntityKey == 0 || Desc.Name.empty() || !std::isfinite(Desc.BaseValue)
		|| !std::isfinite(Desc.MinValue) || !std::isfinite(Desc.MaxValue))
	{
		return false;
	}

	FEntitySlot& Entity = TouchEntity(EntityKey);

	FAttributeSlot& Attribute = Entity.Attributes[Desc.Name];
	Attribute.Name            = Desc.Name;
	Attribute.MinValue        = Desc.MinValue;
	Attribute.MaxValue        = Desc.MaxValue;
	Attribute.BaseValue       = ClampAttribute(Desc.BaseValue, Desc.MinValue, Desc.MaxValue);

	RecomputeEntityAttributes(EntityKey, Entity, false);
	return true;
}

float FAbilityModule::GetAttributeBase(std::uint64_t EntityKey, std::string_view AttributeName) const
{
	const FEntitySlot* Entity = FindEntity(EntityKey);
	if (Entity == nullptr || AttributeName.empty())
	{
		return 0.0f;
	}
	const FAttributeSlot* Attribute = FindAttribute(*Entity, AttributeName);
	return Attribute == nullptr ? 0.0f : Attribute->BaseValue;
}

float FAbilityModule::GetAttributeCurrent(std::uint64_t EntityKey, std::string_view AttributeName) const
{
	const FEntitySlot* Entity = FindEntity(EntityKey);
	if (Entity == nullptr || AttributeName.empty())
	{
		return 0.0f;
	}
	const FAttributeSlot* Attribute = FindAttribute(*Entity, AttributeName);
	return Attribute == nullptr ? 0.0f : Attribute->CurrentValue;
}

float FAbilityModule::ModifyAttributeBase(std::uint64_t EntityKey, std::string_view AttributeName,
	float Delta)
{
	FEntitySlot* Entity = FindEntity(EntityKey);
	if (Entity == nullptr || AttributeName.empty() || !std::isfinite(Delta))
	{
		return 0.0f;
	}

	FAttributeSlot* Attribute = FindAttribute(*Entity, AttributeName);
	if (Attribute == nullptr)
	{
		return 0.0f;
	}

	Attribute->BaseValue = ClampAttribute(Attribute->BaseValue + Delta, Attribute->MinValue,
		Attribute->MaxValue);
	RecomputeEntityAttributes(EntityKey, *Entity, true);
	return Attribute->BaseValue;
}

// ---- owned tags --------------------------------------------------------------------------------

void FAbilityModule::AddOwnedTag(std::uint64_t EntityKey, std::uint64_t TagId)
{
	if (EntityKey == 0 || TagId == 0)
	{
		return;
	}

	FEntitySlot& Entity = TouchEntity(EntityKey);
	const auto   It     = std::lower_bound(Entity.BaseTags.begin(), Entity.BaseTags.end(), TagId);
	if (It == Entity.BaseTags.end() || *It != TagId)
	{
		Entity.BaseTags.insert(It, TagId);
	}
	RebuildOwnedTags(EntityKey, Entity);
}

bool FAbilityModule::RemoveOwnedTag(std::uint64_t EntityKey, std::uint64_t TagId)
{
	FEntitySlot* Entity = FindEntity(EntityKey);
	if (Entity == nullptr || TagId == 0)
	{
		return false;
	}

	const auto It = std::lower_bound(Entity->BaseTags.begin(), Entity->BaseTags.end(), TagId);
	if (It == Entity->BaseTags.end() || *It != TagId)
	{
		return false;
	}

	Entity->BaseTags.erase(It);
	RebuildOwnedTags(EntityKey, *Entity);
	return true;
}

bool FAbilityModule::HasOwnedTag(std::uint64_t EntityKey, std::uint64_t TagId) const
{
	const FEntitySlot* Entity = FindEntity(EntityKey);
	return Entity != nullptr && ContainsTag(Entity->OwnedTags, TagId);
}

std::vector<std::uint64_t> FAbilityModule::GetOwnedTags(std::uint64_t EntityKey) const
{
	const FEntitySlot* Entity = FindEntity(EntityKey);
	return Entity == nullptr ? std::vector<std::uint64_t>{} : Entity->OwnedTags;
}

// ---- effects -----------------------------------------------------------------------------------

bool FAbilityModule::RegisterEffect(const FGameplayEffectDesc& Desc)
{
	if (Desc.EffectId == 0 || !std::isfinite(Desc.DurationSeconds)
		|| !std::isfinite(Desc.PeriodSeconds))
	{
		return false;
	}

	for (const FGameplayEffectModifier& Modifier : Desc.Modifiers)
	{
		if (Modifier.AttributeName.empty() || !std::isfinite(Modifier.Magnitude))
		{
			return false;
		}
	}

	Effects[Desc.EffectId] = Desc;
	return true;
}

FActiveEffectHandle FAbilityModule::ApplyEffect(std::uint64_t SourceEntityKey,
	std::uint64_t TargetEntityKey, std::uint64_t EffectId)
{
	return ApplyEffectInternal(SourceEntityKey, TargetEntityKey, EffectId);
}

bool FAbilityModule::RemoveActiveEffect(std::uint64_t TargetEntityKey, FActiveEffectHandle Handle)
{
	return RemoveEffectSlotInternal(Handle, TargetEntityKey);
}

std::size_t FAbilityModule::GetActiveEffectCount(std::uint64_t EntityKey) const
{
	std::size_t Count = 0;
	for (const FEffectSlot& Slot : EffectSlots)
	{
		if (Slot.bUsed && Slot.TargetEntityKey == EntityKey)
		{
			++Count;
		}
	}
	return Count;
}

// ---- abilities ---------------------------------------------------------------------------------

bool FAbilityModule::RegisterAbility(const FAbilityDesc& Desc)
{
	if (Desc.AbilityId == 0 || !std::isfinite(Desc.CooldownSeconds)
		|| !std::isfinite(Desc.CostAmount))
	{
		return false;
	}
	Abilities[Desc.AbilityId] = Desc;
	return true;
}

bool FAbilityModule::GrantAbility(std::uint64_t EntityKey, std::uint64_t AbilityId)
{
	if (EntityKey == 0 || FindAbility(AbilityId) == nullptr)
	{
		return false;
	}

	FEntitySlot& Entity = TouchEntity(EntityKey);
	if (FindGranted(Entity, AbilityId) != nullptr)
	{
		return true;
	}

	FGrantedAbilitySlot Granted;
	Granted.AbilityId = AbilityId;

	const auto It = std::lower_bound(Entity.Granted.begin(), Entity.Granted.end(), AbilityId,
		[](const FGrantedAbilitySlot& Lhs, std::uint64_t Rhs) { return Lhs.AbilityId < Rhs; });
	Entity.Granted.insert(It, Granted);
	return true;
}

EAbilityActivationResultType FAbilityModule::CanActivateAbility(std::uint64_t EntityKey,
	std::uint64_t AbilityId) const
{
	const FAbilityDesc* Ability = FindAbility(AbilityId);
	if (Ability == nullptr || EntityKey == 0)
	{
		return EAbilityActivationResultType::UnknownAbility;
	}

	const FEntitySlot* Entity = FindEntity(EntityKey);
	if (Entity == nullptr)
	{
		return EAbilityActivationResultType::UnknownAbility;
	}

	const FGrantedAbilitySlot* Granted = FindGranted(*Entity, AbilityId);
	if (Granted == nullptr)
	{
		return EAbilityActivationResultType::UnknownAbility;
	}

	if (Granted->CooldownRemaining > 0.0f)
	{
		return EAbilityActivationResultType::OnCooldown;
	}

	for (std::uint64_t TagId : Ability->ActivationRequiredTags)
	{
		if (!ContainsTag(Entity->OwnedTags, TagId))
		{
			return EAbilityActivationResultType::MissingRequiredTag;
		}
	}

	for (std::uint64_t TagId : Ability->ActivationBlockedTags)
	{
		if (ContainsTag(Entity->OwnedTags, TagId))
		{
			return EAbilityActivationResultType::BlockedByTag;
		}
	}

	// A live ability whose own tag appears in `BlockAbilitiesWithTags` blocks this activation.
	for (const FActiveAbilitySlot& Active : ActiveAbilities)
	{
		if (!Active.bUsed || Active.EntityKey != EntityKey)
		{
			continue;
		}
		const FAbilityDesc* Other = FindAbility(Active.AbilityId);
		if (Other == nullptr || Other->AbilityTagId == 0)
		{
			continue;
		}
		for (std::uint64_t TagId : Ability->BlockAbilitiesWithTags)
		{
			if (TagId == Other->AbilityTagId)
			{
				return EAbilityActivationResultType::BlockedByTag;
			}
		}
	}

	if (!Ability->CostAttributeName.empty() && Ability->CostAmount > 0.0f)
	{
		const FAttributeSlot* Attribute = FindAttribute(*Entity, Ability->CostAttributeName);
		if (Attribute == nullptr || Attribute->CurrentValue < Ability->CostAmount)
		{
			return EAbilityActivationResultType::InsufficientCost;
		}
	}

	return EAbilityActivationResultType::Succeeded;
}

EAbilityActivationResultType FAbilityModule::TryActivateAbility(std::uint64_t EntityKey,
	std::uint64_t AbilityId, std::uint64_t TargetEntityKey)
{
	const EAbilityActivationResultType Gate = CanActivateAbility(EntityKey, AbilityId);
	if (Gate != EAbilityActivationResultType::Succeeded)
	{
		return Gate;
	}

	const FAbilityDesc* Ability = FindAbility(AbilityId);
	if (Ability == nullptr)
	{
		return EAbilityActivationResultType::UnknownAbility;
	}

	FEntitySlot* Entity = FindEntity(EntityKey);
	if (Entity == nullptr)
	{
		return EAbilityActivationResultType::UnknownAbility;
	}

	// 1) cost -------------------------------------------------------------------------------------
	if (!Ability->CostAttributeName.empty() && Ability->CostAmount > 0.0f)
	{
		if (FAttributeSlot* Attribute = FindAttribute(*Entity, Ability->CostAttributeName);
			Attribute != nullptr)
		{
			Attribute->BaseValue = ClampAttribute(Attribute->BaseValue - Ability->CostAmount,
				Attribute->MinValue, Attribute->MaxValue);
		}
	}

	// 2) cooldown ---------------------------------------------------------------------------------
	if (FGrantedAbilitySlot* Granted = FindGranted(*Entity, AbilityId); Granted != nullptr)
	{
		Granted->CooldownRemaining = std::max(0.0f, Ability->CooldownSeconds);
	}

	// 3) cancel the abilities this one cancels -----------------------------------------------------
	for (std::uint64_t TagId : Ability->CancelAbilitiesWithTags)
	{
		(void)CancelAbilitiesByTagInternal(EntityKey, TagId);
	}

	// 4) activation cue ---------------------------------------------------------------------------
	const std::uint64_t CueTarget = TargetEntityKey != 0 ? TargetEntityKey : EntityKey;
	EmitCue(Ability->AbilityTagId, CueTarget, EntityKey, 1.0f);

	// 5) commit the effect that keeps the ability active -------------------------------------------
	FActiveEffectHandle BoundEffect{};
	bool                bKeepsActive = false;
	if (Ability->EffectToApplyOnCommit != 0)
	{
		const std::uint64_t CommitTarget = TargetEntityKey != 0 ? TargetEntityKey : EntityKey;
		BoundEffect = ApplyEffectInternal(EntityKey, CommitTarget, Ability->EffectToApplyOnCommit);

		if (const FGameplayEffectDesc* CommitDesc = FindEffect(Ability->EffectToApplyOnCommit);
			CommitDesc != nullptr)
		{
			bKeepsActive = CommitDesc->DurationType != EAbilityEffectDurationType::Instant;
		}
	}

	if (bKeepsActive && BoundEffect.IsValid())
	{
		const std::uint32_t SlotIndex = AllocateActiveAbilitySlot();
		FActiveAbilitySlot& Slot      = ActiveAbilities[SlotIndex];
		Slot.EntityKey                = EntityKey;
		Slot.AbilityId                = AbilityId;
		Slot.BoundEffect              = BoundEffect;
	}

	// 6) refresh the payer's derived state ---------------------------------------------------------
	Entity = FindEntity(EntityKey);
	if (Entity != nullptr)
	{
		RebuildOwnedTags(EntityKey, *Entity);
		RecomputeEntityAttributes(EntityKey, *Entity, true);
	}

	return EAbilityActivationResultType::Succeeded;
}

std::uint32_t FAbilityModule::AllocateActiveAbilitySlot()
{
	std::uint32_t SlotIndex = KNoSlot;
	if (!FreeActiveAbilitySlots.empty())
	{
		SlotIndex = FreeActiveAbilitySlots.back();
		FreeActiveAbilitySlots.pop_back();
	}
	else
	{
		ActiveAbilities.push_back(FActiveAbilitySlot{});
		SlotIndex = static_cast<std::uint32_t>(ActiveAbilities.size() - 1);
	}

	FActiveAbilitySlot& Slot = ActiveAbilities[SlotIndex];
	Slot.bUsed               = true;
	Slot.EntityKey           = 0;
	Slot.AbilityId           = 0;
	Slot.BoundEffect         = FActiveEffectHandle{};
	return SlotIndex;
}

void FAbilityModule::CancelActiveAbilitySlot(std::uint32_t SlotIndex)
{
	if (SlotIndex >= static_cast<std::uint32_t>(ActiveAbilities.size()))
	{
		return;
	}

	FActiveAbilitySlot& Slot = ActiveAbilities[SlotIndex];
	if (!Slot.bUsed)
	{
		return;
	}

	const std::uint64_t EntityKey = Slot.EntityKey;
	if (Slot.BoundEffect.IsValid())
	{
		(void)RemoveEffectSlotInternal(Slot.BoundEffect, EntityKey);
	}

	Slot.bUsed       = false;
	Slot.Generation += 1;
	Slot.EntityKey   = 0;
	Slot.AbilityId   = 0;
	Slot.BoundEffect = FActiveEffectHandle{};
	FreeActiveAbilitySlots.push_back(SlotIndex);
}

std::size_t FAbilityModule::CancelAbilitiesByTagInternal(std::uint64_t EntityKey, std::uint64_t TagId)
{
	if (TagId == 0)
	{
		return 0;
	}

	const std::uint32_t SlotCount = static_cast<std::uint32_t>(ActiveAbilities.size());
	std::size_t         Count     = 0;

	for (std::uint32_t SlotIndex = 0; SlotIndex < SlotCount; ++SlotIndex)
	{
		const FActiveAbilitySlot& Slot = ActiveAbilities[SlotIndex];
		if (!Slot.bUsed || Slot.EntityKey != EntityKey)
		{
			continue;
		}
		const FAbilityDesc* Desc = FindAbility(Slot.AbilityId);
		if (Desc == nullptr || Desc->AbilityTagId != TagId)
		{
			continue;
		}
		CancelActiveAbilitySlot(SlotIndex);
		++Count;
	}

	return Count;
}

std::size_t FAbilityModule::CancelAbilitiesByTag(std::uint64_t EntityKey, std::uint64_t TagId)
{
	return CancelAbilitiesByTagInternal(EntityKey, TagId);
}

float FAbilityModule::GetCooldownRemaining(std::uint64_t EntityKey, std::uint64_t AbilityId) const
{
	const FEntitySlot* Entity = FindEntity(EntityKey);
	if (Entity == nullptr)
	{
		return 0.0f;
	}
	const FGrantedAbilitySlot* Granted = FindGranted(*Entity, AbilityId);
	return Granted == nullptr ? 0.0f : Granted->CooldownRemaining;
}

// ---- runtime -----------------------------------------------------------------------------------

void FAbilityModule::Tick(float Dt)
{
	if (!(Dt > 0.0f) || !std::isfinite(Dt))
	{
		return;
	}

	// 1) cooldowns tick for every granted ability of every entity (ascending key order) ------------
	for (auto& EntityPair : Entities)
	{
		for (FGrantedAbilitySlot& Granted : EntityPair.second.Granted)
		{
			if (Granted.CooldownRemaining > 0.0f)
			{
				Granted.CooldownRemaining = std::max(0.0f, Granted.CooldownRemaining - Dt);
			}
		}
	}

	// 2) durations, expiries and periodic pulses (ascending slot index order) ----------------------
	const std::uint32_t SlotCount = static_cast<std::uint32_t>(EffectSlots.size());
	for (std::uint32_t SlotIndex = 0; SlotIndex < SlotCount; ++SlotIndex)
	{
		FEffectSlot& Slot = EffectSlots[SlotIndex];
		if (!Slot.bUsed)
		{
			continue;
		}

		if (Slot.DurationType == EAbilityEffectDurationType::Instant)
		{
			// The one-frame inspection window is over: release the instant instance.
			ReleaseEffectSlot(SlotIndex);
			continue;
		}

		if (Slot.DurationType == EAbilityEffectDurationType::HasDuration)
		{
			Slot.RemainingSeconds -= Dt;
			if (Slot.RemainingSeconds <= 0.0f)
			{
				const std::uint64_t EffectId = Slot.EffectId;
				const std::uint64_t Target   = Slot.TargetEntityKey;
				const std::uint64_t Source   = Slot.SourceEntityKey;

				ReleaseEffectSlot(SlotIndex);

				if (const FGameplayEffectDesc* Desc = FindEffect(EffectId); Desc != nullptr)
				{
					EmitCue(Desc->CueTagId, Target, Source, 0.0f);
				}
				continue;
			}
		}

		const FGameplayEffectDesc* Desc = FindEffect(Slot.EffectId);
		if (Desc == nullptr || !(Desc->PeriodSeconds > 0.0f))
		{
			continue;
		}

		Slot.PeriodAccumulator += Dt;
		int Pulses = 0;
		while (Slot.PeriodAccumulator >= Desc->PeriodSeconds
			&& Pulses < KAbilityMaxPeriodPulsesPerTick)
		{
			Slot.PeriodAccumulator -= Desc->PeriodSeconds;
			++Pulses;
			PulseEffect(*Desc, Slot);
		}
		if (Pulses >= KAbilityMaxPeriodPulsesPerTick)
		{
			Slot.PeriodAccumulator = 0.0f;
		}
	}

	// 3) an ability whose committed effect died has ENDED -------------------------------------------
	const std::uint32_t ActiveCount = static_cast<std::uint32_t>(ActiveAbilities.size());
	for (std::uint32_t SlotIndex = 0; SlotIndex < ActiveCount; ++SlotIndex)
	{
		FActiveAbilitySlot& Slot = ActiveAbilities[SlotIndex];
		if (!Slot.bUsed)
		{
			continue;
		}
		if (Slot.BoundEffect.IsValid() && !IsHandleLive(Slot.BoundEffect))
		{
			Slot.bUsed       = false;
			Slot.Generation += 1;
			Slot.EntityKey   = 0;
			Slot.AbilityId   = 0;
			Slot.BoundEffect = FActiveEffectHandle{};
			FreeActiveAbilitySlots.push_back(SlotIndex);
		}
	}

	// 4) owned tags and current values are DERIVED: rebuild them once per tick ----------------------
	for (auto& EntityPair : Entities)
	{
		RebuildOwnedTags(EntityPair.first, EntityPair.second);
		RecomputeEntityAttributes(EntityPair.first, EntityPair.second, true);
	}
}

std::size_t FAbilityModule::DrainCueEvents(std::vector<FGameplayCueEvent>& OutEvents)
{
	const std::size_t Count = CueEvents.size();
	if (Count == 0)
	{
		return 0;
	}

	OutEvents.insert(OutEvents.end(), CueEvents.begin(), CueEvents.end());
	CueEvents.clear();
	return Count;
}

void FAbilityModule::Clear()
{
	Entities.clear();
	Effects.clear();
	Abilities.clear();
	EffectSlots.clear();
	FreeEffectSlots.clear();
	ActiveAbilities.clear();
	FreeActiveAbilitySlots.clear();
	CueEvents.clear();
}

} // namespace

// No runtime dependency: the service is value plumbing over ordered tables, so it installs FIRST in any
// batch and works in a process that never installed Log (the log macros are null-service safe).
static constexpr const char* KAbilityDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FAbilityModule, "Ability", KAbilityDependencies)
