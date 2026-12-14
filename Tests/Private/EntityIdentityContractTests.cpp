/// @file
/// @brief `World.EntityIdentity` -- the STABLE 128-bit identity of a world object, and the ONE
///        bidirectional table (`CEntityGuidRegistry`) that binds it to a runtime `FEntity`.
///
/// WHY THIS CASE EXISTS (R0). `FEntity{Index, Generation}` is a PROCESS-LOCAL, RECYCLABLE handle: it is
/// the right thing to store in a chunk column and the wrong thing to store in a project document, a save
/// file or a `.mentity` record -- the next process numbers its rows differently and the slot index is
/// handed back out after a destroy. `FEntityGuid` is the identity that survives all of that, and the two
/// things that make it worth having are exactly the two things a picture can never show:
///
///   1. **Derivation is a pure function of the identity TEXT.** `ProjectImport::DeriveInstanceGuid` hashes
///      a domain-tagged, LENGTH-PREFIXED `(worldName, instanceId)` seed, so the same logical object gets
///      the same GUID in every process, at every resolution, in any import order -- and the length prefixes
///      are what make `("a", "bc")` and `("ab", "c")` different objects instead of one concatenated string.
///      A guessed identity (from an array index, a name, a position) is worse than no identity: it silently
///      binds an object to the wrong project object after a re-author, so an empty `instanceId` must return
///      an INVALID guid rather than a substituted one.
///
///   2. **Registration is one namespace with a REFUSAL.** `RegisterEntityGuid` binds a GUID to a live
///      entity; a second LIVE owner is a conflict that answers `false` and leaves both the table and the
///      existing object untouched (never an overwrite -- that would move one object's edits onto another).
///      The identity belongs to the LOGICAL object and the handle to one runtime PART of it, so an identity
///      whose part is gone may be re-bound to a fresh handle: that is how a released-then-re-imported world
///      (or a streamed cell that unloads and reloads) takes its own identities back.
///
/// WHAT IS DELIBERATELY NOT TESTED: ME-01 has no per-entity EDIT REVISION on this interface at all -- the
/// revision table, the optimistic-concurrency lease and the source-writing document writer were removed
/// together with the editor surface. An identity is engine mechanism; an edit protocol is not. A case that
/// still asserted a revision would be asserting a mechanism this tree does not have.
///
/// The world is reached through `Maho::GetGameWorld()` -- an anonymous runtime lookup -- so this binary
/// links no `GameWorld.lib` and the case proves the service-registry path at the same time (R3).
#include "TestFramework.h"

#include <ECS/IECS.h>
#include <GameWorld/IGameWorld.h>
#include <ProjectImporter/InstanceIdentity.h>
#include <Runtime/EngineRuntime.h>

#include <cstddef>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using namespace ::Maho;

/// @brief Boots the foundation + `ECS` + `Asset` + `StandardAssets` + `GameWorld` closure and tears it down.
///
/// The module list is the DECLARED dependency closure, not a convenience list: `InstallBatch` refuses a
/// batch with a missing declared dependency, and `GameWorld` declares `ECS / Asset / StandardAssets / Log`
/// (while `Asset` declares `Paths / Name / Log`, and `Log` declares `Paths / Config`).
class FScopedWorldRuntime
{
public:
	FScopedWorldRuntime() = default;

	FScopedWorldRuntime(const FScopedWorldRuntime&)            = delete;
	FScopedWorldRuntime& operator=(const FScopedWorldRuntime&) = delete;

	~FScopedWorldRuntime() { Runtime.Shutdown(); }

	[[nodiscard]] FEngineRuntime& Get() noexcept { return Runtime; }

private:
	FEngineRuntime Runtime;
};

/// @brief The manifest-shaped instance list the identity validator consumes.
[[nodiscard]] std::vector<FProjectInstanceDesc> MakeInstances(std::initializer_list<const char*> Ids)
{
	std::vector<FProjectInstanceDesc> Instances;
	Instances.reserve(Ids.size());
	for (const char* Id : Ids)
	{
		FProjectInstanceDesc Instance;
		Instance.InstanceId = Id;
		Instances.push_back(std::move(Instance));
	}
	return Instances;
}

/// @brief `true` when `Text` is 32 lowercase hexadecimal characters (the `FEntityGuid::ToString` contract).
[[nodiscard]] bool IsLowerHex32(std::string_view Text) noexcept
{
	if (Text.size() != 32u)
	{
		return false;
	}
	for (const char Character : Text)
	{
		const bool bDigit = Character >= '0' && Character <= '9';
		const bool bLower = Character >= 'a' && Character <= 'f';
		if (!bDigit && !bLower)
		{
			return false;
		}
	}
	return true;
}

// ── 1) Derivation: a pure function of the identity text ─────────────────────────────────────────

void CheckGuidDerivation(::Maho::Test::FCaseContext& Context)
{
	using ::Maho::ProjectImport::DeriveInstanceGuid;
	using ::Maho::ProjectImport::DeriveInstanceSlotGuid;
	using ::Maho::ProjectImport::KInstanceIdentityDomain;
	using ::Maho::ProjectImport::MakeInstanceIdentitySeed;

	const FEntityGuid Master = DeriveInstanceGuid("FactoryLevel", "machine_0007");

	// ── determinism: the same text is the same identity, in this process and in the next one ──────
	MAHO_TEST_CHECK_MSG(Context, Master.IsValid(),
		"a named logical instance must derive a NON-ZERO identity (all-zero is the 'unset' sentinel)");
	MAHO_TEST_CHECK_MSG(Context, Master == DeriveInstanceGuid("FactoryLevel", "machine_0007"),
		"the derivation must be deterministic: the same (world, instanceId) is the same identity");
	MAHO_TEST_CHECK_MSG(Context, IsLowerHex32(Master.ToString()),
		"`FEntityGuid::ToString` is 32 LOWERCASE hexadecimal characters: " + Master.ToString());

	// ── domain separation: a different instance, or a different WORLD, is a different object ──────
	MAHO_TEST_CHECK_MSG(Context, Master != DeriveInstanceGuid("FactoryLevel", "machine_0008"),
		"two instance ids inside one world must not share an identity");
	MAHO_TEST_CHECK_MSG(Context, Master != DeriveInstanceGuid("HarbourLevel", "machine_0007"),
		"the world name is part of the identity namespace: the same instance id in two worlds is two objects");

	// ── injectivity: the LENGTH PREFIXES are what stop a `'|'` (or any other byte) forging a boundary ──
	MAHO_TEST_CHECK_MSG(Context, DeriveInstanceGuid("ab", "c") != DeriveInstanceGuid("a", "bc"),
		"a plain concatenation would make ('ab','c') and ('a','bc') the same seed; the length prefixes "
		"make the mapping one-to-one");
	MAHO_TEST_CHECK_MSG(Context, DeriveInstanceGuid("w|i1:x", "y") != DeriveInstanceGuid("w", "i1:x|y"),
		"a separator inside an id must not be able to forge the field boundary");

	const std::string Seed = MakeInstanceIdentitySeed("FactoryLevel", "machine_0007");
	// `"<domain>|w<len>:<world>|i<len>:<id>"` -- both fields are LENGTH-PREFIXED, which is what makes the
	// mapping from `(world, id)` to seed text one-to-one for every possible pair of strings.
	const std::string ExpectedSeed =
		std::string(KInstanceIdentityDomain) + "|w12:FactoryLevel|i12:machine_0007";
	MAHO_TEST_CHECK_MSG(Context, Seed == ExpectedSeed,
		"the seed must be '<domain>|w<len>:<world>|i<len>:<id>', got '" + Seed + "'");
	MAHO_TEST_CHECK_MSG(Context, Seed.find("|w12:") != std::string::npos && Seed.find("|i12:") != std::string::npos,
		"each field must carry its own LENGTH ('FactoryLevel' and 'machine_0007' are both 12 bytes): " + Seed);

	// ── legacy compatibility: NO id means NO identity, never a substituted one ─────────────────────
	MAHO_TEST_CHECK_MSG(Context, !DeriveInstanceGuid("FactoryLevel", "").IsValid(),
		"an instance without an `instanceId` owns no identity; deriving one from its index or name is the "
		"'position used as identity' bug this field exists to remove");
	MAHO_TEST_CHECK_MSG(Context, !DeriveInstanceSlotGuid("FactoryLevel", "", 0u).IsValid(),
		"a slot of an anonymous instance is anonymous too");

	// ── the master / part split: slot `n` uses salt `n + 1`, so a part can never collide with its own
	//    master, and adding a slot never changes the object's own identity ──────────────────────────
	const FEntityGuid Slot0 = DeriveInstanceSlotGuid("FactoryLevel", "machine_0007", 0u);
	const FEntityGuid Slot1 = DeriveInstanceSlotGuid("FactoryLevel", "machine_0007", 1u);
	const FEntityGuid Slot3 = DeriveInstanceSlotGuid("FactoryLevel", "machine_0007", 3u);
	MAHO_TEST_CHECK(Context, Slot0.IsValid() && Slot1.IsValid() && Slot3.IsValid());
	MAHO_TEST_CHECK_MSG(Context, Slot0 != Master,
		"slot 0 must not alias the master: the master names the object, the slot names one runtime part");
	MAHO_TEST_CHECK(Context, Slot0 != Slot1);
	MAHO_TEST_CHECK(Context, Slot1 != Slot3);
	MAHO_TEST_CHECK_MSG(Context, Slot0 == DeriveInstanceSlotGuid("FactoryLevel", "machine_0007", 0u),
		"a part identity is deterministic too");

	// The master is INDEPENDENT of how many slots exist: a two-slot machine and a four-slot one are the
	// same project object, which is the whole point of deriving the part from `(seed, slot)`.
	MAHO_TEST_CHECK_MSG(Context, DeriveInstanceGuid("FactoryLevel", "machine_0007") == Master,
		"the logical instance's identity must not depend on its slot count");

	// ── the duplicate scan is the same rule the parser runs before a world exists ───────────────────
	const std::vector<FProjectInstanceDesc> Unique = MakeInstances({ "a", "b", "c" });
	MAHO_TEST_CHECK(Context,
		::Maho::ProjectImport::ValidateInstanceIdentities(Unique, std::span<const FProjectInstanceDesc>()));

	const std::vector<FProjectInstanceDesc> Duplicate = MakeInstances({ "a", "b", "a" });
	std::string DuplicateId;
	std::string DuplicateSource;
	MAHO_TEST_CHECK_MSG(Context,
		!::Maho::ProjectImport::ValidateInstanceIdentities(Duplicate,
			std::span<const FProjectInstanceDesc>(), &DuplicateId, &DuplicateSource),
		"two records claiming one `instanceId` is a conflict, not something to smooth over");
	MAHO_TEST_CHECK_MSG(Context, DuplicateId == "a", "the offending id must be reported: " + DuplicateId);
	MAHO_TEST_CHECK_MSG(Context, DuplicateSource == "instances", "the offending array must be named: " + DuplicateSource);

	// One namespace across BOTH arrays: a static and a skeletal object with one id are one object.
	const std::vector<FProjectInstanceDesc> Static = MakeInstances({ "shared" });
	const std::vector<FProjectInstanceDesc> Skeletal = MakeInstances({ "shared" });
	MAHO_TEST_CHECK_MSG(Context,
		!::Maho::ProjectImport::ValidateInstanceIdentities(Static, Skeletal, &DuplicateId, &DuplicateSource),
		"`instances[]` and `skeletalInstances[]` share ONE identity namespace");
	MAHO_TEST_CHECK_MSG(Context, DuplicateSource == "skeletalInstances",
		"the SECOND occurrence names the array to fix: " + DuplicateSource);

	// An all-anonymous (legacy) manifest is legal: nothing is claimed, so nothing can conflict.
	const std::vector<FProjectInstanceDesc> Anonymous = MakeInstances({ "", "", "" });
	MAHO_TEST_CHECK(Context,
		::Maho::ProjectImport::ValidateInstanceIdentities(Anonymous, std::span<const FProjectInstanceDesc>()));
}

// ── 2) `FEntityGuid`'s own value contract ──────────────────────────────────────────────────────

void CheckGuidValueContract(::Maho::Test::FCaseContext& Context)
{
	const FEntityGuid Derived = FEntityGuid::FromName("contracttest/entity", 0u);
	MAHO_TEST_CHECK(Context, Derived.IsValid());
	MAHO_TEST_CHECK_MSG(Context, Derived == FEntityGuid::FromName("contracttest/entity", 0u),
		"a name-derived guid must be deterministic (no random number anywhere in the derivation)");
	MAHO_TEST_CHECK_MSG(Context, Derived != FEntityGuid::FromName("contracttest/entity", 1u),
		"the salt must participate in the identity");
	MAHO_TEST_CHECK_MSG(Context, Derived != FEntityGuid::FromName("contracttest/entitx", 0u),
		"one changed character must produce a different identity");

	// A round trip through the text form is identity-preserving: the text is what a document stores.
	FEntityGuid Reparsed;
	MAHO_TEST_CHECK_MSG(Context, FEntityGuid::Parse(Derived.ToString(), Reparsed),
		"the 32-hex spelling must parse: " + Derived.ToString());
	MAHO_TEST_CHECK(Context, Reparsed == Derived);

	// A dashed spelling is the same identity; anything else is refused without touching the sink.
	FEntityGuid Dashed;
	std::string DashedText = Derived.ToString();
	for (std::size_t Index = 8u; Index < DashedText.size(); Index += 9u)
	{
		DashedText.insert(Index, 1u, '-');
	}
	MAHO_TEST_CHECK_MSG(Context, FEntityGuid::Parse(DashedText, Dashed),
		"a dashed spelling is the same identity: " + DashedText);
	MAHO_TEST_CHECK(Context, Dashed == Derived);

	FEntityGuid Untouched = Derived;
	MAHO_TEST_CHECK_MSG(Context, !FEntityGuid::Parse("not-a-guid", Untouched),
		"a non-hexadecimal spelling must be refused");
	MAHO_TEST_CHECK_MSG(Context, Untouched == Derived,
		"a refused parse must leave the destination untouched, not half-written");

	MAHO_TEST_CHECK_MSG(Context, !FEntityGuid{}.IsValid(),
		"all-zero is the 'this object has no identity' sentinel and must never be a valid identity");
	MAHO_TEST_CHECK(Context, FEntityGuid{}.ToString() == std::string(32u, '0'));

	// The deterministic hash is what a `std::unordered_map<FEntityGuid, ...>` key uses; it must not
	// depend on the C++ library's own `std::hash` and it must differ for the two halves swapped.
	FEntityGuid Swapped = Derived;
	std::swap(Swapped.High, Swapped.Low);
	MAHO_TEST_CHECK_MSG(Context, Derived.Hash() != Swapped.Hash(),
		"`Hash` must mix BOTH halves, or swapping them collides");

	// The comparison is a strict weak ordering -- `std::map<FEntityGuid, FEntity>` (the identity table's
	// own container) is only deterministic if it is one.
	MAHO_TEST_CHECK_MSG(Context, (Derived < Swapped) != (Swapped < Derived),
		"exactly one of `a < b` / `b < a` holds for two different identities");
	MAHO_TEST_CHECK(Context, !(Derived < Derived));
}

// ── 3) The bidirectional table: registration, both lookups, and every refusal ────────────────────

void CheckRegistrationAndRefusals(::Maho::Test::FCaseContext& Context, IGameWorld& World)
{
	MAHO_TEST_CHECK_MSG(Context, World.GetEntityCount() == 0u,
		"the world must start empty, or 'baseline' below means nothing");

	const FEntity First  = World.CreateEntity();
	const FEntity Second = World.CreateEntity();
	MAHO_TEST_REQUIRE(Context, First.IsValid() && Second.IsValid());
	MAHO_TEST_REQUIRE(Context, World.GetEntityCount() == 2u);

	const FEntityGuid FirstGuid  = FEntityGuid::FromName("contracttest/first", 0u);
	const FEntityGuid SecondGuid = FEntityGuid::FromName("contracttest/second", 0u);

	// ── positive: register, then resolve in BOTH directions ───────────────────────────────────────
	MAHO_TEST_CHECK(Context, World.RegisterEntityGuid(First, FirstGuid));

	FEntity Resolved{};
	MAHO_TEST_CHECK_MSG(Context, World.FindEntityByGuid(FirstGuid, Resolved),
		"a registered identity must resolve to its entity");
	MAHO_TEST_CHECK_MSG(Context, Resolved == First, "the identity must resolve to the entity it was bound to");

	FEntityGuid Reverse{};
	MAHO_TEST_CHECK(Context, World.FindGuidByEntity(First, Reverse));
	MAHO_TEST_CHECK_MSG(Context, Reverse == FirstGuid, "the reverse lookup must answer the same identity");

	// A repeat registration of the SAME pair is idempotent, not a conflict.
	MAHO_TEST_CHECK_MSG(Context, World.RegisterEntityGuid(First, FirstGuid),
		"re-registering one entity under its own identity must succeed (a save/load replays it)");

	// ── negative: an entity that carries no identity answers `false`, it does not answer a guess ────
	FEntityGuid Unbound{};
	MAHO_TEST_CHECK_MSG(Context, !World.FindGuidByEntity(Second, Unbound),
		"an unregistered entity has no identity; inventing one would bind it to a stranger");
	FEntity UnboundEntity{};
	MAHO_TEST_CHECK(Context, !World.FindEntityByGuid(FEntityGuid::FromName("contracttest/never", 0u), UnboundEntity));

	// ── negative: the two inputs a binding cannot be made from ─────────────────────────────────────
	MAHO_TEST_CHECK_MSG(Context, !World.RegisterEntityGuid(Second, FEntityGuid{}),
		"an all-zero guid identifies nothing and must be refused");
	MAHO_TEST_CHECK_MSG(Context, !World.RegisterEntityGuid(FEntity{}, FirstGuid),
		"the null handle identifies nothing and must be refused");
	MAHO_TEST_CHECK_MSG(Context, !World.RegisterEntityGuid(FEntity{}, FEntityGuid{}),
		"two invalid inputs are still a refusal");

	// ── negative: a DEAD handle cannot be registered (its slot is about to be reused) ──────────────
	const FEntity Doomed = World.CreateEntity();
	MAHO_TEST_REQUIRE(Context, Doomed.IsValid());
	const FEntityGuid DoomedGuid = FEntityGuid::FromName("contracttest/doomed", 0u);
	MAHO_TEST_CHECK(Context, World.RegisterEntityGuid(Doomed, DoomedGuid));
	MAHO_TEST_CHECK(Context, World.DestroyEntity(Doomed));
	MAHO_TEST_CHECK_MSG(Context, !World.RegisterEntityGuid(Doomed, DoomedGuid),
		"a destroyed handle must not be re-bound: the next allocation may hand its slot to somebody else");

	// ── negative: the DUPLICATE GUID refusal -- a conflict never overwrites the live owner ──────────
	MAHO_TEST_CHECK_MSG(Context, !World.RegisterEntityGuid(Second, FirstGuid),
		"a guid that already belongs to a LIVE entity must be refused, never re-pointed");

	FEntity StillFirst{};
	MAHO_TEST_CHECK(Context, World.FindEntityByGuid(FirstGuid, StillFirst));
	MAHO_TEST_CHECK_MSG(Context, StillFirst == First,
		"a refused registration must leave the live binding exactly where it was");
	MAHO_TEST_CHECK_MSG(Context, !World.FindEntityByGuid(FirstGuid, Resolved) || Resolved == First,
		"and it must not have produced a second binding for the same identity");
	FEntityGuid StillSecond{};
	MAHO_TEST_CHECK_MSG(Context, !World.FindGuidByEntity(Second, StillSecond),
		"the refused registrant must stay unidentified");

	// A second, independent identity on the same entity is legal: one runtime part can own more than one.
	MAHO_TEST_CHECK(Context, World.RegisterEntityGuid(Second, SecondGuid));
	MAHO_TEST_CHECK(Context, World.FindEntityByGuid(SecondGuid, Resolved) && Resolved == Second);
	FEntityGuid FirstOfSecond{};
	MAHO_TEST_CHECK(Context, World.FindGuidByEntity(Second, FirstOfSecond) && FirstOfSecond == SecondGuid);
}

// ── 4) Cross-partition: the identity table is ONE namespace, the handle is per-partition ─────────

void CheckCrossPartitionIdentity(::Maho::Test::FCaseContext& Context, IGameWorld& World)
{
	IECSService* Service = ::Maho::GetECSService();
	MAHO_TEST_REQUIRE_MSG(Context, Service != nullptr, "ECS.dll did not publish IECSService");

	const std::size_t RegistriesBefore = Service->GetRegistryCount();

	IECSRegistry* PartitionA = Service->CreateRegistry("ContractPartitionA");
	IECSRegistry* PartitionB = Service->CreateRegistry("ContractPartitionB");
	MAHO_TEST_REQUIRE(Context, PartitionA != nullptr && PartitionB != nullptr);
	MAHO_TEST_CHECK(Context, Service->GetRegistryCount() == RegistriesBefore + 2u);

	// A's entity is created while A is active; the world's `CreateEntity` forwards to the ACTIVE container,
	// which is the only container a handle can be validated against.
	MAHO_TEST_REQUIRE_MSG(Context, World.SetActiveRegistry(PartitionA),
		"switching the active container must be accepted");
	MAHO_TEST_CHECK(Context, World.GetRegistry() == PartitionA);
	const FEntity EntityInA = World.CreateEntity();
	MAHO_TEST_REQUIRE(Context, EntityInA.IsValid());
	MAHO_TEST_CHECK(Context, PartitionA->GetEntityCount() == 1u);

	const FEntityGuid SharedGuid = ::Maho::ProjectImport::DeriveInstanceGuid("ContractWorld", "logical_object_1");
	MAHO_TEST_REQUIRE(Context, SharedGuid.IsValid());
	MAHO_TEST_CHECK(Context, World.RegisterEntityGuid(EntityInA, SharedGuid));

	// ── the identity survives a partition SWITCH: it is not a property of the active container ─────
	MAHO_TEST_REQUIRE(Context, World.SetActiveRegistry(PartitionB));
	MAHO_TEST_CHECK(Context, World.GetRegistry() == PartitionB);
	MAHO_TEST_CHECK_MSG(Context, PartitionB->GetEntityCount() == 0u,
		"each partition is its own container: switching must not migrate entities");

	FEntity ResolvedAcross{};
	MAHO_TEST_CHECK_MSG(Context, World.FindEntityByGuid(SharedGuid, ResolvedAcross),
		"an identity registered in another partition must still resolve: the table is world-wide");
	MAHO_TEST_CHECK_MSG(Context, ResolvedAcross == EntityInA,
		"and it must resolve to the SAME entity, not to a copy");

	FEntityGuid ReverseAcross{};
	MAHO_TEST_CHECK_MSG(Context, World.FindGuidByEntity(EntityInA, ReverseAcross),
		"the reverse lookup works for an entity of a NON-active partition");
	MAHO_TEST_CHECK(Context, ReverseAcross == SharedGuid);

	// ── the same identity cannot be claimed by a second LIVE part, in this partition or any other ──
	const FEntity EntityInB = World.CreateEntity();
	MAHO_TEST_REQUIRE(Context, EntityInB.IsValid());
	MAHO_TEST_CHECK(Context, PartitionB->GetEntityCount() == 1u);
	MAHO_TEST_CHECK_MSG(Context, !World.RegisterEntityGuid(EntityInB, SharedGuid),
		"one live identity, two live parts is never a legal state, regardless of which partition they live in");
	MAHO_TEST_CHECK(Context, World.FindEntityByGuid(SharedGuid, ResolvedAcross) && ResolvedAcross == EntityInA);

	// ── RE-BIND: an identity whose runtime part is gone belongs to the logical object, not the handle ──
	// The owner must be destroyed in ITS own partition (the handle is only meaningful there).
	MAHO_TEST_REQUIRE(Context, World.SetActiveRegistry(PartitionA));
	MAHO_TEST_CHECK(Context, World.DestroyEntity(EntityInA));
	MAHO_TEST_CHECK(Context, PartitionA->GetEntityCount() == 0u);

	// Back in B, the identity may now be taken over by B's entity: a released world + a re-import (or a
	// streamed cell that unloaded and reloaded) must get its own identities back.
	MAHO_TEST_REQUIRE(Context, World.SetActiveRegistry(PartitionB));
	MAHO_TEST_CHECK_MSG(Context, World.RegisterEntityGuid(EntityInB, SharedGuid),
		"an identity whose part was destroyed must be re-bindable to a fresh handle");
	MAHO_TEST_CHECK(Context, World.FindEntityByGuid(SharedGuid, ResolvedAcross) && ResolvedAcross == EntityInB);

	FEntityGuid ReboundReverse{};
	MAHO_TEST_CHECK(Context, World.FindGuidByEntity(EntityInB, ReboundReverse) && ReboundReverse == SharedGuid);
	FEntityGuid StaleReverse{};
	MAHO_TEST_CHECK_MSG(Context, !World.FindGuidByEntity(EntityInA, StaleReverse) || StaleReverse != SharedGuid,
		"the destroyed part must not still answer the identity: a recycled slot would inherit somebody's object");

	// The second registry's entity is bound to ITS own identity too, so the table is genuinely two-way for
	// more than one object at a time.
	const FEntityGuid OwnGuidOfB = FEntityGuid::FromName("contracttest/partitionb", 0u);
	MAHO_TEST_CHECK(Context, World.RegisterEntityGuid(EntityInB, OwnGuidOfB));

	// ── a null active registry means "back to the module's default container" ──────────────────────
	MAHO_TEST_CHECK_MSG(Context, World.SetActiveRegistry(nullptr),
		"a null registry is the documented 'switch back to the default container' spelling");
	MAHO_TEST_CHECK(Context, World.GetRegistry() == World.GetDefaultRegistry());
	MAHO_TEST_CHECK(Context, World.GetDefaultRegistry() != nullptr);

	// Whatever the default container holds at this point, the two partitions are still independent.
	MAHO_TEST_CHECK(Context, PartitionA->GetEntityCount() == 0u);
	MAHO_TEST_CHECK(Context, PartitionB->GetEntityCount() == 1u);

	MAHO_TEST_CHECK(Context, Service->DestroyRegistry(PartitionA));
	MAHO_TEST_CHECK(Context, Service->DestroyRegistry(PartitionB));
	MAHO_TEST_CHECK(Context, Service->GetRegistryCount() == RegistriesBefore);
}

void RunWorldEntityIdentity(::Maho::Test::FCaseContext& Context)
{
	// The derivation half needs no plugin at all -- and grading it FIRST means a broken GUID rule is
	// reported as a GUID failure instead of as a missing service further down.
	CheckGuidDerivation(Context);
	CheckGuidValueContract(Context);
	if (Context.IsAborted())
	{
		return;
	}

	FScopedWorldRuntime Scoped;
	FEngineRuntime&      Runtime = Scoped.Get();

	FEngineConfig Config;
	Config.NumWorkers     = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	MAHO_TEST_CHECK(Context, Runtime.GetModules().InstalledCount() == 8u);

	IGameWorld* World = ::Maho::GetGameWorld();
	MAHO_TEST_REQUIRE_MSG(Context, World != nullptr, "GameWorld.dll did not publish IGameWorld");
	MAHO_TEST_CHECK(Context, World->GetDefaultRegistry() != nullptr);
	MAHO_TEST_CHECK(Context, World->GetRegistry() == World->GetDefaultRegistry());

	// The default container is the one every convenience accessor forwards to.
	MAHO_TEST_CHECK_MSG(Context, World->GetEntityCount() == 0u,
		"the module's default container starts empty");

	CheckRegistrationAndRefusals(Context, *World);
	if (Context.IsAborted())
	{
		return;
	}

	// The container the registration half filled is not the one the partition half uses: clear it first so
	// `GetEntityCount()` means the same thing in both halves.
	World->Clear();
	MAHO_TEST_CHECK(Context, World->GetEntityCount() == 0u);

	CheckCrossPartitionIdentity(Context, *World);
	if (Context.IsAborted())
	{
		return;
	}

	// Unloading the mechanism must remove its service slot: no dangling world pointer survives.
	Runtime.Shutdown();
	MAHO_TEST_CHECK_MSG(Context, ::Maho::GetGameWorld() == nullptr,
		"an unloaded GameWorld must not leave a dangling service pointer behind");
}

} // namespace

MAHO_TEST_CASE("World.EntityIdentity", RunWorldEntityIdentity)
