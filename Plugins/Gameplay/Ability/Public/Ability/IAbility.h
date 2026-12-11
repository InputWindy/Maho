/// @file
/// @brief Pure ECS data-driven lightweight ability mechanism (`IAbilityService`): attributed entities,
///        owned 64-bit gameplay tags, GameplayEffect modifiers with stacking / duration / periodicity,
///        GameplayAbility activation gating, and a drained GameplayCue queue.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO UObject / ZERO GC.** An "entity" is nothing but a caller-chosen `std::uint64_t` key. The
///     service never allocates a reflected object, never registers a garbage-collection root and never
///     hands out a pointer into its storage, so `Ability.dll` installs in a headless CLI server exactly
///     like it does inside a game.
///   - **ZERO cross-plugin link dependency.** Tags cross the interface as PLAIN `std::uint64_t` values,
///     so this plugin links no tag provider at all: the authoritative tag table, its hierarchy and its
///     prefix matching belong to the `GameplayTags` mechanism. Here a tag is an opaque id and every
///     test is exact equality, which is what keeps the PE import table down to
///     `MahoCore.dll + KERNEL32.dll + MSVC CRT`.
///   - **Deterministic.** Every container the service iterates to produce output is ordered (entity
///     table by ascending key, attributes by name, granted abilities by id, effect slots by stable
///     index), so two runs fed identical calls emit byte-identical cue sequences.
///   - **Values, not pointers.** Every struct below is either trivially copyable or a plain standard
///     container; nothing virtual returns a reference into internal storage.
///   - **No `Type`-less classification field.** Every category enum and every category field carries the
///     `Type` suffix (`DurationType`, `OpType`, `StackingType`, `TriggerType`, `...`).
///
/// @note Ability lifecycle implemented by the service (the "GAS" shape, with no montage / no task graph):
///       `CanActivate` (tag gate + cooldown + cost) -> `Activate` (pay cost, start cooldown, cancel tagged
///       abilities, emit the activation cue) -> `CommitCooldownAndCost` -> `ApplyEffect(OnCommit)` ->
///       `Tick` (duration, period, cooldown, attribute recompute) -> `End` when the committed effect dies
///       or `Cancel` when another ability cancels it by tag.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief The "no id" sentinel for every id field (`EffectId`, `AbilityId`, `TagId`, entity keys).
inline constexpr std::uint64_t KAbilityNoId = 0;

/// @brief 8-byte generational handle to one LIVE effect instance (0 / 0 is the invalid handle).
///
/// `Index` is 1-based and `Generation` is bumped on release, so a handle whose effect already expired
/// is REJECTED instead of addressing a recycled slot -- the rule every other Maho cross-DLL handle obeys.
struct FActiveEffectHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FActiveEffectHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FActiveEffectHandle&) const noexcept = default;
};

/// @brief One named attribute owned by one entity.
///
/// @note `MaxValue <= MinValue` means UNBOUNDED on that side (a caller may author a purely additive
///       attribute without inventing a huge sentinel). A finite, ordered range clamps both the base and
///       the computed current value.
struct FAttributeDesc
{
	std::string Name;
	float       BaseValue = 0.0f;
	float       MinValue  = 0.0f;
	float       MaxValue  = 0.0f;
};

/// @brief How long a GameplayEffect instance lives.
enum class EAbilityEffectDurationType : std::uint8_t
{
	/// Consumed the moment it is applied: it pulses its modifiers into the attribute base once.
	Instant     = 0,
	/// Lives `DurationSeconds`, then expires (granted tags drop, an expiry cue is emitted).
	HasDuration = 1,
	/// Never expires on its own; only `RemoveActiveEffect` / `Clear` end it.
	Infinite    = 2,
};

/// @brief How one modifier folds into an attribute.
///
/// Evaluation order per attribute (deterministic, documented so a caller can predict the number):
///   1. start from `Base` (or from the LAST `Override` magnitude in slot order, when one exists);
///   2. add the sum of every `Add` magnitude;
///   3. multiply by the product of `(1 + Magnitude)` for every `Multiply`;
///   4. clamp into `[MinValue, MaxValue]` when the range is ordered.
enum class EAbilityModifierOpType : std::uint8_t
{
	Add      = 0,
	Multiply = 1,
	Override = 2,
};

/// @brief How repeated applications of the same effect aggregate.
enum class EAbilityStackingType : std::uint8_t
{
	/// Every application is its own instance (no aggregation at all).
	None             = 0,
	/// One instance per (effect, target, source) triple: a second cast from the same source stacks.
	AggregateBySource = 1,
	/// One instance per (effect, target) pair: every caster stacks the same instance.
	AggregateByTarget = 2,
};

/// @brief One attribute modification carried by a GameplayEffect.
struct FGameplayEffectModifier
{
	std::string            AttributeName;
	EAbilityModifierOpType OpType    = EAbilityModifierOpType::Add;
	float                  Magnitude = 0.0f;
};

/// @brief A GameplayEffect authored as a value (no reflection, no class, no instancing graph).
struct FGameplayEffectDesc
{
	/// Caller-chosen id; registering the same id twice REPLACES the previous description.
	std::uint64_t EffectId = KAbilityNoId;

	EAbilityEffectDurationType DurationType    = EAbilityEffectDurationType::Instant;
	float                      DurationSeconds = 0.0f;

	/// 0 disables periodicity. A period on an `Instant` effect is meaningless (ignored); on a durational
	/// effect it turns the modifiers into a pulse that lands again every `PeriodSeconds`.
	float PeriodSeconds = 0.0f;

	EAbilityStackingType StackingType = EAbilityStackingType::None;
	/// Upper bound on the stack count of one aggregated instance (`0` is treated as `1`).
	std::uint32_t MaxStacks = 1;

	std::vector<FGameplayEffectModifier> Modifiers;

	/// Tags granted to the TARGET entity for as long as this instance is alive (plain 64-bit ids).
	std::vector<std::uint64_t> GrantedTags;

	/// Tag carried by every cue this effect emits (0 = an anonymous cue).
	std::uint64_t CueTagId = KAbilityNoId;
};

/// @brief A GameplayAbility authored as a value.
struct FAbilityDesc
{
	/// Caller-chosen id; registering the same id twice REPLACES the previous description.
	std::uint64_t AbilityId = KAbilityNoId;

	std::string Name;

	/// The tag that identifies this ability in `CancelAbilitiesByTag` / `BlockAbilitiesWithTags`.
	std::uint64_t AbilityTagId = KAbilityNoId;

	/// Cooldown started on a successful activation (`0` = no cooldown).
	float CooldownSeconds = 0.0f;

	/// Attribute paid on activation (empty name or `CostAmount <= 0` = the ability is free).
	std::string CostAttributeName;
	float       CostAmount = 0.0f;

	/// Every owned tag required for activation (missing one -> `MissingRequiredTag`).
	std::vector<std::uint64_t> ActivationRequiredTags;
	/// Any owned tag here blocks activation (`BlockedByTag`).
	std::vector<std::uint64_t> ActivationBlockedTags;

	/// Abilities whose `AbilityTagId` appears here are CANCELLED when this ability activates.
	std::vector<std::uint64_t> CancelAbilitiesWithTags;
	/// Abilities whose `AbilityTagId` appears here cannot activate while THIS ability is active.
	std::vector<std::uint64_t> BlockAbilitiesWithTags;

	/// Effect applied to the target on commit (0 = none). When it is durational / infinite the ability
	/// itself stays ACTIVE for as long as that effect instance lives, which is what makes
	/// `CancelAbilitiesByTag` / `BlockAbilitiesWithTags` observable instead of theoretical.
	std::uint64_t EffectToApplyOnCommit = KAbilityNoId;
};

/// @brief Why an activation request answered the way it did.
enum class EAbilityActivationResultType : std::uint8_t
{
	Succeeded          = 0,
	BlockedByTag       = 1,
	MissingRequiredTag = 2,
	OnCooldown         = 3,
	InsufficientCost   = 4,
	/// The ability id is unknown, or it was never granted to that entity.
	UnknownAbility     = 5,
};

/// @brief One cue a VFX / audio consumer reacts to (the service never plays anything by itself).
///
/// @note The mechanism has NO world concept, so it never invents a position: `WorldPosition` stays zero
///       unless an ability HOST that owns transforms stamps it after `DrainCueEvents`.
struct FGameplayCueEvent
{
	std::uint64_t CueTagId       = KAbilityNoId;
	std::uint64_t TargetEntityKey = 0;
	std::uint64_t SourceEntityKey = 0;
	float         Magnitude      = 0.0f;
	FVec3         WorldPosition{};
};

/// @brief The pure ability mechanism: attributes, owned tags, effects, abilities and a cue queue.
///
/// @warning Every method is expected to run on ONE owner thread per service instance (the sandbox and
///          the game host both do). Unlike `IPhysicsService` there is no internal lock: a GAS tick is a
///          mutation pipeline (pay cost -> start cooldown -> apply effect -> recompute), and serialising
///          it on an internal mutex would only add contention without buying determinism.
class IAbilityService
{
public:
	virtual ~IAbilityService() = default;

	// ---- Attribute set --------------------------------------------------------------------------

	/// @brief Creates or replaces one attribute of one entity.
	///
	/// Replacing an attribute keeps the entity's other attributes intact. The new `CurrentValue` is
	/// recomputed immediately (active effects keep applying to the new base), so a caller sees a
	/// consistent value on the very next `GetAttributeCurrent`.
	/// @return `false` for an empty name or a non-finite value (nothing is stored).
	virtual bool SetEntityAttribute(std::uint64_t EntityKey, const FAttributeDesc& Desc) = 0;

	/// @brief The authored (unmodified) value, or `0` when the entity / attribute is unknown.
	[[nodiscard]] virtual float GetAttributeBase(std::uint64_t EntityKey,
		std::string_view AttributeName) const = 0;

	/// @brief The value after every live modifier and the `[Min, Max]` clamp (`0` when unknown).
	[[nodiscard]] virtual float GetAttributeCurrent(std::uint64_t EntityKey,
		std::string_view AttributeName) const = 0;

	/// @brief Adds `Delta` to the attribute BASE and re-clamps it into `[MinValue, MaxValue]`.
	/// @return The new base value (`0` when the entity / attribute is unknown).
	/// @note This is the instant / "pay cost" primitive: it never touches modifiers, so a live modifier
	///       keeps scaling the new base exactly as it scaled the old one.
	virtual float ModifyAttributeBase(std::uint64_t EntityKey, std::string_view AttributeName,
		float Delta) = 0;

	// ---- Owned tags -----------------------------------------------------------------------------

	/// @brief Grants an explicit tag to an entity (idempotent: the set never holds a duplicate).
	virtual void AddOwnedTag(std::uint64_t EntityKey, std::uint64_t TagId) = 0;

	/// @brief Removes an EXPLICIT tag.
	/// @return `false` when the tag was not explicitly owned. A tag still granted by a live effect
	///         stays owned -- an ability cannot delete another instance's grant.
	virtual bool RemoveOwnedTag(std::uint64_t EntityKey, std::uint64_t TagId) = 0;

	/// @brief Whether the entity owns the tag (explicit grant or a live effect grant). Exact match.
	[[nodiscard]] virtual bool HasOwnedTag(std::uint64_t EntityKey, std::uint64_t TagId) const = 0;

	/// @brief Every owned tag of the entity, ASCENDING and de-duplicated (deterministic order).
	[[nodiscard]] virtual std::vector<std::uint64_t> GetOwnedTags(std::uint64_t EntityKey) const = 0;

	// ---- GameplayEffect -------------------------------------------------------------------------

	/// @brief Registers (or replaces) an effect description.
	/// @return `false` for `EffectId == 0` or a modifier naming an empty attribute.
	virtual bool RegisterEffect(const FGameplayEffectDesc& Desc) = 0;

	/// @brief Applies an effect from `SourceEntityKey` to `TargetEntityKey`.
	///
	/// Stacking is resolved first: with `AggregateBySource` / `AggregateByTarget` an existing instance is
	/// refreshed (duration restarted, stack incremented up to `MaxStacks`) instead of a second instance
	/// being created. An instant effect pulses immediately; a periodic effect pulses on application and
	/// again every `PeriodSeconds`.
	/// @return The handle of the live instance. An `Instant` instance keeps its handle valid until the
	///         next `Tick` releases it, so a caller may inspect or cancel it in the same frame.
	/// @return An invalid handle when the effect id is unknown or the target key is `0` (nothing is
	///         mutated in either case).
	virtual FActiveEffectHandle ApplyEffect(std::uint64_t SourceEntityKey,
		std::uint64_t TargetEntityKey, std::uint64_t EffectId) = 0;

	/// @brief Removes one live effect instance from `TargetEntityKey`.
	/// @return `false` for a stale / foreign / already-removed handle (nothing is removed).
	virtual bool RemoveActiveEffect(std::uint64_t TargetEntityKey, FActiveEffectHandle Handle) = 0;

	/// @brief Number of live effect instances on the entity.
	[[nodiscard]] virtual std::size_t GetActiveEffectCount(std::uint64_t EntityKey) const = 0;

	// ---- GameplayAbility ------------------------------------------------------------------------

	/// @brief Registers (or replaces) an ability description.
	/// @return `false` for `AbilityId == 0`.
	virtual bool RegisterAbility(const FAbilityDesc& Desc) = 0;

	/// @brief Grants an ability to an entity (idempotent). The ability must already be registered.
	virtual bool GrantAbility(std::uint64_t EntityKey, std::uint64_t AbilityId) = 0;

	/// @brief Pure gate evaluation: it mutates NOTHING (safe to call from UI / AI planning).
	///
	/// Evaluation order (first failure wins, so the answer is stable and explained):
	/// unknown ability -> cooldown -> required tags -> blocked tags -> blocking active abilities -> cost.
	[[nodiscard]] virtual EAbilityActivationResultType CanActivateAbility(std::uint64_t EntityKey,
		std::uint64_t AbilityId) const = 0;

	/// @brief Runs the whole synchronous ability lifecycle.
	///
	/// On `Succeeded` the service has already paid the cost, started the cooldown, cancelled the
	/// abilities listed in `CancelAbilitiesWithTags`, emitted the activation cue and applied
	/// `EffectToApplyOnCommit` (which is what keeps the ability ACTIVE for a durational effect).
	/// On every other result nothing was mutated.
	virtual EAbilityActivationResultType TryActivateAbility(std::uint64_t EntityKey,
		std::uint64_t AbilityId, std::uint64_t TargetEntityKey) = 0;

	/// @brief Cancels every ACTIVE ability of the entity whose `AbilityTagId` is `TagId`.
	/// @return How many abilities were cancelled. Their committed effect instance is removed with them.
	virtual std::size_t CancelAbilitiesByTag(std::uint64_t EntityKey, std::uint64_t TagId) = 0;

	/// @brief Remaining cooldown of one granted ability (`0` when ready or unknown).
	[[nodiscard]] virtual float GetCooldownRemaining(std::uint64_t EntityKey,
		std::uint64_t AbilityId) const = 0;

	// ---- Runtime --------------------------------------------------------------------------------

	/// @brief Advances durations, periods, cooldowns; expires effects; recomputes currents; emits cues.
	///
	/// Deterministic order: entities by ascending key, effects by ascending slot index, transitions by
	/// ascending id. `Dt <= 0` is a no-op (a paused frame cannot age a gameplay timer).
	virtual void Tick(float Dt) = 0;

	/// @brief Moves every queued cue into `OutEvents` (appending) and empties the internal queue.
	/// @return How many cues were appended.
	virtual std::size_t DrainCueEvents(std::vector<FGameplayCueEvent>& OutEvents) = 0;

	/// @brief Drops every entity, effect description, ability description, live instance and cue.
	virtual void Clear() = 0;
};

/// @brief Anonymous cross-DLL lookup of the ability service (`nullptr` when `Ability` is absent).
[[nodiscard]] inline IAbilityService* GetAbilityService() noexcept
{
	return GetService<IAbilityService>();
}

static_assert(sizeof(FActiveEffectHandle) == 8,
	"FActiveEffectHandle must stay an 8-byte {Index, Generation} value (memcpy-safe across the ABI)");
static_assert(std::is_trivially_copyable_v<FActiveEffectHandle>
		&& std::is_trivially_copyable_v<FGameplayCueEvent>,
	"Handles and cue events cross the DLL boundary as plain memcpy-safe values");

} // namespace Maho
