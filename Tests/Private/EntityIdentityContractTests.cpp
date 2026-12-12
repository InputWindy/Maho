/// @file
/// @brief `World.EntityIdentityAndRevision` -- T08's long-lived contract for the two things a project
///        object must never lose: its PERSISTENT IDENTITY and the REVISION an editor's optimistic
///        concurrency check is based on.
///
/// What this case pins down, and why each half matters:
///
///   1. **The derivation is a function, not a coincidence.** `ProjectImporter` derives a logical
///      instance's GUID from `(worldName, instanceId)` and a runtime part's GUID from
///      `(worldName, instanceId, slotIndex)` (`ProjectImport/InstanceIdentity.h`). The test proves the
///      properties the whole identity story rests on: deterministic across calls, golden-stable across
///      processes (hard-coded values, so a change to the seed FAILS here instead of silently renumbering
///      every object in every project), independent of the order instances are visited in, distinct for
///      distinct ids, never zero, and never invented for a bundle that declares no id.
///
///   2. **A duplicate id is a refusal, not an overwrite.** Two instances claiming one identity would make
///      a project document record edits of A under B's GUID. The validator rejects it at parse time, and
///      the world refuses to bind one GUID to a second live entity at registration time -- both are
///      asserted here, because "silently kept the first one" is the failure mode that looks like success.
///
///   3. **Revision 1 exists before the first write.** An imported object is registered at
///      `KInitialEntityEditRevision`, so the first OCC write is admitted instead of the `NotFound` that
///      an empty session table used to produce, and the commit returns the REAL new revision (never `0`).
///      A stale expectation is a `Conflict` and must leave the revision -- and therefore the "what did the
///      client see" story -- unchanged.
///
/// The world is reached through `Maho::GetGameWorld()` (anonymous service lookup), so this binary links
/// no `GameWorld.lib`; every mechanism below is exercised through the same public interface an editor
/// plugin uses.
#include "TestFramework.h"

#include <GameWorld/EntityEditContract.h>
#include <GameWorld/IGameWorld.h>
#include <ProjectImporter/InstanceIdentity.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace ::Maho;

// ── Golden values: the derivation is cross-PROCESS constant, so these are literal ────────────────
//
// `("T08World", "wall-0001")` -- the same strings the assertions below use. A change to the seed text,
// the domain tag or the hash would change these, and that is exactly what must not happen silently: an
// existing project's `.mentity` files are named by these GUIDs.
constexpr std::string_view KGoldenMasterGuid = "500a31ac0ff7f94654a7a45f32147824";
constexpr std::string_view KGoldenSlot0Guid  = "204cd19104ba4ae9ebc870cb8fc595a3";
constexpr std::string_view KGoldenSlot1Guid  = "d01e1168efd6e2305faeac2559a785a5";

/// @brief Boots the foundation + `ECS` + `GameWorld` module set and guarantees teardown on every exit.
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

/// @brief Builds an instance descriptor; only the two identity-relevant fields are ever set here.
[[nodiscard]] FProjectInstanceDesc MakeInstance(std::string InstanceId)
{
	FProjectInstanceDesc Instance;
	Instance.MeshId     = "SM_Wall";
	Instance.Name       = "Wall";
	Instance.InstanceId = std::move(InstanceId);
	return Instance;
}

/// @brief The derivation properties `ProjectImporter` relies on (pure: no engine service involved).
void CheckDeterministicDerivation(::Maho::Test::FCaseContext& Context)
{
	const std::string_view World = "T08World";

	// ── positive: same input, same non-zero output, and it matches the golden value ──────────────
	const FEntityGuid Master = ProjectImport::DeriveInstanceGuid(World, "wall-0001");
	MAHO_TEST_CHECK(Context, Master.IsValid());
	MAHO_TEST_CHECK_MSG(Context, Master.ToString() == KGoldenMasterGuid,
		"master guid drifted: " + Master.ToString());
	MAHO_TEST_CHECK(Context,
		ProjectImport::DeriveInstanceGuid(World, "wall-0001").ToString() == Master.ToString());

	const FEntityGuid Slot0 = ProjectImport::DeriveInstanceSlotGuid(World, "wall-0001", 0u);
	const FEntityGuid Slot1 = ProjectImport::DeriveInstanceSlotGuid(World, "wall-0001", 1u);
	MAHO_TEST_CHECK(Context, Slot0.IsValid() && Slot1.IsValid());
	MAHO_TEST_CHECK_MSG(Context, Slot0.ToString() == KGoldenSlot0Guid,
		"slot 0 guid drifted: " + Slot0.ToString());
	MAHO_TEST_CHECK_MSG(Context, Slot1.ToString() == KGoldenSlot1Guid,
		"slot 1 guid drifted: " + Slot1.ToString());

	// ── positive: the split is traceable -- a part is never its own master, and never its sibling ──
	MAHO_TEST_CHECK(Context, Slot0 != Master);
	MAHO_TEST_CHECK(Context, Slot1 != Master);
	MAHO_TEST_CHECK(Context, Slot0 != Slot1);

	// ── positive: distinct ids are distinct identities, in the SAME world and across worlds ──────
	const FEntityGuid Other = ProjectImport::DeriveInstanceGuid(World, "wall-0002");
	MAHO_TEST_CHECK(Context, Other.IsValid());
	MAHO_TEST_CHECK(Context, Other != Master);
	MAHO_TEST_CHECK(Context, ProjectImport::DeriveInstanceGuid("T08OtherWorld", "wall-0001") != Master);

	// A realistic slot fan-out: every slot of one mesh gets its own identity.
	std::vector<FEntityGuid> Slots;
	Slots.reserve(10u);
	for (std::uint32_t SlotIndex = 0; SlotIndex < 10u; ++SlotIndex)
	{
		Slots.push_back(ProjectImport::DeriveInstanceSlotGuid(World, "wall-0001", SlotIndex));
	}
	for (std::size_t Left = 0; Left < Slots.size(); ++Left)
	{
		MAHO_TEST_CHECK(Context, Slots[Left].IsValid());
		for (std::size_t Right = Left + 1u; Right < Slots.size(); ++Right)
		{
			MAHO_TEST_CHECK(Context, Slots[Left] != Slots[Right]);
		}
	}

	// ── order independence: visiting the same instances in REVERSE derives the same identities ────
	//
	// This is the property that makes a re-exported (re-sorted) manifest a no-op instead of a
	// renumbering of the whole level: nothing here reads an array index.
	{
		const std::vector<std::string> Ids = { "wall-0001", "wall-0002", "wall-0003", "door-0007" };
		std::vector<FEntityGuid> Forward;
		Forward.reserve(Ids.size());
		for (const std::string& Id : Ids)
		{
			Forward.push_back(ProjectImport::DeriveInstanceGuid(World, Id));
		}
		std::vector<FEntityGuid> Backward(Ids.size());
		for (std::size_t Index = Ids.size(); Index > 0u; --Index)
		{
			Backward[Index - 1u] = ProjectImport::DeriveInstanceGuid(World, Ids[Index - 1u]);
		}
		MAHO_TEST_CHECK(Context, Forward == Backward);
		// Interleaving a derivation of a DIFFERENT instance must not disturb the others either.
		(void)ProjectImport::DeriveInstanceSlotGuid(World, "unrelated-0042", 3u);
		for (std::size_t Index = 0; Index < Ids.size(); ++Index)
		{
			MAHO_TEST_CHECK(Context,
				ProjectImport::DeriveInstanceGuid(World, Ids[Index]) == Forward[Index]);
		}
	}

	// ── negative: an instance that declares no id gets NO identity (never a guessed one) ───────────
	MAHO_TEST_CHECK(Context, !ProjectImport::DeriveInstanceGuid(World, "").IsValid());
	MAHO_TEST_CHECK(Context, !ProjectImport::DeriveInstanceSlotGuid(World, "", 0u).IsValid());
}

/// @brief The duplicate-`instanceId` refusal, on the manifest side.
void CheckDuplicateIdentityRefusal(::Maho::Test::FCaseContext& Context)
{
	{
		std::vector<FProjectInstanceDesc> Statics = { MakeInstance("wall-0001"),
			MakeInstance("wall-0002"), MakeInstance("wall-0001") };
		std::string                       DuplicateId;
		std::string                       Source;
		MAHO_TEST_CHECK(Context,
			!ProjectImport::ValidateInstanceIdentities(Statics, {}, &DuplicateId, &Source));
		MAHO_TEST_CHECK(Context, DuplicateId == "wall-0001");
		MAHO_TEST_CHECK(Context, Source == "instances");
	}

	// The two manifest arrays share ONE namespace: a static and a skeletal object cannot claim one id.
	{
		std::vector<FProjectInstanceDesc> Statics   = { MakeInstance("truck-0001") };
		std::vector<FProjectInstanceDesc> Skeletals = { MakeInstance("truck-0001") };
		std::string                       DuplicateId;
		std::string                       Source;
		MAHO_TEST_CHECK(Context,
			!ProjectImport::ValidateInstanceIdentities(Statics, Skeletals, &DuplicateId, &Source));
		MAHO_TEST_CHECK(Context, DuplicateId == "truck-0001");
		MAHO_TEST_CHECK(Context, Source == "skeletalInstances");
	}

	// ── positive: unique ids pass, and EMPTY ids never conflict (legacy bundle compatibility) ─────
	{
		std::vector<FProjectInstanceDesc> Statics = { MakeInstance("wall-0001"),
			MakeInstance("wall-0002"), MakeInstance(""), MakeInstance("") };
		std::vector<FProjectInstanceDesc> Skeletals = { MakeInstance(""), MakeInstance("truck-0001") };
		std::string                       DuplicateId;
		std::string                       Source;
		MAHO_TEST_CHECK(Context,
			ProjectImport::ValidateInstanceIdentities(Statics, Skeletals, &DuplicateId, &Source));
		MAHO_TEST_CHECK(Context, DuplicateId.empty());
		MAHO_TEST_CHECK(Context, Source.empty());
	}
}

/// @brief The pure OCC table both the world and the wire share (`GameWorld/EntityEditContract.h`).
void CheckAdmissionContract(::Maho::Test::FCaseContext& Context)
{
	// ── negative: an unidentified handle is `NotFound`, whatever the caller expected ─────────────
	MAHO_TEST_CHECK(Context,
		AdmitEntityEdit(KUnidentifiedEntityEditRevision, 0u) == EEntityEditAdmissionType::NotFound);
	MAHO_TEST_CHECK(Context,
		AdmitEntityEdit(KUnidentifiedEntityEditRevision, 1u) == EEntityEditAdmissionType::NotFound);
	MAHO_TEST_CHECK(Context,
		AdmitEntityEdit(KUnidentifiedEntityEditRevision, 7u) == EEntityEditAdmissionType::NotFound);

	// ── positive: a fresh object admits its FIRST write at revision 1 ───────────────────────────
	MAHO_TEST_CHECK(Context,
		AdmitEntityEdit(KInitialEntityEditRevision, 1u) == EEntityEditAdmissionType::Accepted);

	// ── the FROZEN protocol convention: `ExpectedRevision == 0` means FORCE, not "revision 0" ───
	MAHO_TEST_CHECK(Context,
		AdmitEntityEdit(KInitialEntityEditRevision, 0u) == EEntityEditAdmissionType::Accepted);
	MAHO_TEST_CHECK(Context, AdmitEntityEdit(9u, 0u) == EEntityEditAdmissionType::Accepted);

	// ── negative: a stale expectation is a CONFLICT (both directions of "stale") ────────────────
	MAHO_TEST_CHECK(Context, AdmitEntityEdit(2u, 1u) == EEntityEditAdmissionType::Conflict);
	MAHO_TEST_CHECK(Context, AdmitEntityEdit(1u, 2u) == EEntityEditAdmissionType::Conflict);

	// ── positive: the commit step is strictly increasing and never yields 0 ─────────────────────
	MAHO_TEST_CHECK(Context, NextEntityEditRevision(0u) == KInitialEntityEditRevision);
	MAHO_TEST_CHECK(Context, NextEntityEditRevision(1u) == 2u);
	MAHO_TEST_CHECK(Context, NextEntityEditRevision(41u) == 42u);
	MAHO_TEST_CHECK(Context, NextEntityEditRevision(KInitialEntityEditRevision) > 0u);
}

/// @brief The world-side half: identity registration seeds revision 1, commits advance it, and a second
///        live object can never steal an identity that is already bound.
void CheckWorldIdentityAndRevision(::Maho::Test::FCaseContext& Context)
{
	FScopedWorldRuntime Scoped;
	FEngineRuntime&     Runtime = Scoped.Get();

	FEngineConfig Config;
	Config.NumWorkers = 1;
	// `GameWorld` declares `ECS / Asset / StandardAssets / Log` as module dependencies, so the whole
	// closure is named here -- a batch with a missing declared dependency is refused by design.
	Config.StartupModules = { "Paths", "Config", "Log", "ECS", "Name", "Asset", "StandardAssets",
		"GameWorld" };

	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));

	IGameWorld* World = GetGameWorld();
	MAHO_TEST_REQUIRE(Context, World != nullptr);
	MAHO_TEST_REQUIRE(Context, World->GetRegistry() != nullptr);

	FTransformComponent Transform;
	Transform.Position = FVec3{ 1.0f, 2.0f, 3.0f };
	FMeshRenderComponent Mesh;
	Mesh.bVisible = true;

	const FEntity Wall = World->CreateEntity<FTransformComponent, FMeshRenderComponent>(Transform, Mesh);
	MAHO_TEST_REQUIRE(Context, Wall.IsValid());

	// ── negative BEFORE registration: a plain ECS row is not an editable project object ─────────
	{
		std::uint64_t Revision = 0;
		MAHO_TEST_CHECK(Context, !World->GetEntityEditRevision(Wall, Revision));
		MAHO_TEST_CHECK(Context, Revision == 0);
		MAHO_TEST_CHECK_MSG(Context,
			AdmitEntityEdit(Revision, 1u) == EEntityEditAdmissionType::NotFound,
			"an entity without a persistent identity must never be editable by identity");
	}

	// ── positive: registering the identity is ALSO the act that creates revision 1 ───────────────
	const FEntityGuid WallGuid = ProjectImport::DeriveInstanceSlotGuid("T08World", "wall-0001", 0u);
	MAHO_TEST_REQUIRE(Context, WallGuid.IsValid());
	MAHO_TEST_REQUIRE(Context, World->RegisterEntityIdentity(Wall, WallGuid));

	{
		std::uint64_t Revision = 0;
		MAHO_TEST_REQUIRE(Context, World->GetEntityEditRevision(Wall, Revision));
		MAHO_TEST_CHECK_MSG(Context, Revision == KInitialEntityEditRevision,
			"an imported object must start at revision 1, got " + std::to_string(Revision));
	}

	// The GUID is queryable in both directions: the bus reads it for its entity list, the project
	// document goes the other way.
	{
		FEntityGuid Guid;
		MAHO_TEST_CHECK(Context, World->FindGuidByEntity(Wall, Guid));
		MAHO_TEST_CHECK(Context, Guid == WallGuid);
		FEntity Resolved;
		MAHO_TEST_CHECK(Context, World->FindEntityByGuid(WallGuid, Resolved));
		MAHO_TEST_CHECK(Context, Resolved == Wall);
	}

	// ── positive: an admitted write commits to a REAL new revision (never 0) ────────────────────
	{
		std::uint64_t Current = 0;
		MAHO_TEST_REQUIRE(Context, World->GetEntityEditRevision(Wall, Current));
		MAHO_TEST_REQUIRE(Context,
			AdmitEntityEdit(Current, KInitialEntityEditRevision) == EEntityEditAdmissionType::Accepted);
		std::uint64_t NewRevision = 0;
		MAHO_TEST_REQUIRE(Context, World->CommitEntityEditRevision(Wall, NewRevision));
		MAHO_TEST_CHECK_MSG(Context, NewRevision == KInitialEntityEditRevision + 1u,
			"a commit must report the real incremented revision, got " + std::to_string(NewRevision));
		std::uint64_t Observed = 0;
		MAHO_TEST_REQUIRE(Context, World->GetEntityEditRevision(Wall, Observed));
		MAHO_TEST_CHECK(Context, Observed == NewRevision);
	}

	// ── negative: a STALE expectation is a conflict and must not move the revision ──────────────
	{
		std::uint64_t Current = 0;
		MAHO_TEST_REQUIRE(Context, World->GetEntityEditRevision(Wall, Current));
		MAHO_TEST_CHECK_MSG(Context,
			AdmitEntityEdit(Current, KInitialEntityEditRevision) == EEntityEditAdmissionType::Conflict,
			"an out-of-date expectedRevision (1) against a live revision (" + std::to_string(Current)
				+ ") must be a Conflict");
		// Nothing was committed, so the object still reports the SAME revision: this is the invariant a
		// rejected write relies on (its "state did not change" half).
		std::uint64_t AfterRejection = 0;
		MAHO_TEST_REQUIRE(Context, World->GetEntityEditRevision(Wall, AfterRejection));
		MAHO_TEST_CHECK(Context, AfterRejection == Current);
	}

	// ── negative: one identity may not be bound to a SECOND live entity ─────────────────────────
	{
		const FEntity Other = World->CreateEntity<FTransformComponent, FMeshRenderComponent>(Transform,
			Mesh);
		MAHO_TEST_REQUIRE(Context, Other.IsValid());
		MAHO_TEST_CHECK_MSG(Context, !World->RegisterEntityIdentity(Other, WallGuid),
			"registering a live entity's identity to another live entity must be refused");
		// The original binding (and its revision) is untouched: no silent steal.
		FEntity Resolved;
		MAHO_TEST_REQUIRE(Context, World->FindEntityByGuid(WallGuid, Resolved));
		MAHO_TEST_CHECK(Context, Resolved == Wall);
		std::uint64_t Revision = 0;
		MAHO_TEST_CHECK(Context, !World->GetEntityEditRevision(Other, Revision));
		MAHO_TEST_REQUIRE(Context, World->GetEntityEditRevision(Wall, Revision));
		MAHO_TEST_CHECK(Context, Revision == 2u);

		// ── negative: invalid handles / GUIDs are refused, never silently accepted ──────────────
		MAHO_TEST_CHECK(Context, !World->RegisterEntityIdentity(Other, FEntityGuid{}));
		MAHO_TEST_CHECK(Context, !World->RegisterEntityIdentity(FEntity{}, WallGuid));
		std::uint64_t Unused = 0;
		MAHO_TEST_CHECK(Context, !World->GetEntityEditRevision(FEntity{}, Unused));
		MAHO_TEST_CHECK(Context, !World->CommitEntityEditRevision(FEntity{}, Unused));

		// ── positive: a destroyed owner releases the identity for the SAME logical instance ──────
		//
		// A released + re-imported world must be able to take its own identities back instead of being
		// refused forever against a recycled handle.
		MAHO_TEST_REQUIRE(Context, World->DestroyEntity(Wall));
		MAHO_TEST_CHECK(Context, !World->GetEntityEditRevision(Wall, Unused));
		MAHO_TEST_REQUIRE(Context,
			World->RegisterEntityIdentity(Other, WallGuid));
		std::uint64_t RebondedRevision = 0;
		MAHO_TEST_REQUIRE(Context, World->GetEntityEditRevision(Other, RebondedRevision));
		MAHO_TEST_CHECK_MSG(Context, RebondedRevision == KInitialEntityEditRevision,
			"a re-bound identity must start its revision at 1 again, got "
				+ std::to_string(RebondedRevision));
	}

	// ── positive: unloading the mechanism removes the service (no dangling world pointer) ───────
	Runtime.Shutdown();
	MAHO_TEST_CHECK(Context, GetGameWorld() == nullptr);
}

void RunEntityIdentityAndRevision(::Maho::Test::FCaseContext& Context)
{
	CheckDeterministicDerivation(Context);
	CheckDuplicateIdentityRefusal(Context);
	CheckAdmissionContract(Context);
	CheckWorldIdentityAndRevision(Context);
}

} // namespace

MAHO_TEST_CASE("World.EntityIdentityAndRevision", RunEntityIdentityAndRevision)
