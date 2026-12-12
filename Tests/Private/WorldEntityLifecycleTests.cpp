/// @file
/// @brief `World.EntityLifecycle` -- the entity/component lifetime contract of the `ECS` mechanism:
///        creation, component mount, destruction, and the generational handle that must make a STALE
///        copy of a destroyed entity impossible to use.
///
/// Why the generational half matters more than the creation half: a destroyed entity's slot index is
/// handed straight back out to the next entity, so an index-only handle would silently address
/// somebody else's data -- a bug that shows up as a random entity losing its transform an hour later,
/// never as a crash at the destroy site. `FEntity::Generation` exists precisely to make that
/// addressable-by-stale-copy bug impossible, and this test is what keeps it honest.
///
/// The registry is reached through `Maho::GetECSService()` -- an anonymous runtime lookup -- so the
/// test links no `ECS.lib` and proves the service-registry path at the same time.
#include "TestFramework.h"

#include <ECS/IECS.h>
#include <Runtime/EngineRuntime.h>

namespace
{

using namespace ::Maho;

/// @brief One trivially-copyable component (the `CComponent` concept requires exactly that).
struct FContractPosition
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;
};

/// @brief A second component, so mounting one migrates the entity to a new archetype.
struct FContractVelocity
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;
};

/// @brief A zero-byte TAG component: a valid component that owns no column bytes.
struct FContractTag
{
};

/// @brief Boots the foundation + `ECS` module set and guarantees teardown on every exit path.
class FScopedEcsRuntime
{
public:
	FScopedEcsRuntime() = default;

	FScopedEcsRuntime(const FScopedEcsRuntime&)            = delete;
	FScopedEcsRuntime& operator=(const FScopedEcsRuntime&) = delete;

	~FScopedEcsRuntime() { Runtime.Shutdown(); }

	[[nodiscard]] FEngineRuntime& Get() noexcept { return Runtime; }

private:
	FEngineRuntime Runtime;
};

void CheckEntityLifecycle(::Maho::Test::FCaseContext& Context)
{
	FScopedEcsRuntime Scoped;
	FEngineRuntime&   Runtime = Scoped.Get();

	FEngineConfig Config;
	Config.NumWorkers     = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };

	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));

	IECSService* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service != nullptr);
	MAHO_TEST_CHECK(Context, Service->GetRegistryCount() == 0);

	IECSRegistry* Registry = Service->CreateRegistry("ContractTest");
	MAHO_TEST_REQUIRE(Context, Registry != nullptr);
	MAHO_TEST_CHECK(Context, Service->GetRegistryCount() == 1);
	MAHO_TEST_CHECK(Context, Registry->GetName() == "ContractTest");
	MAHO_TEST_CHECK(Context, Registry->GetEntityCount() == 0);

	// Component registration is idempotent for the same layout (a re-register must not conflict).
	MAHO_TEST_CHECK(Context, Registry->RegisterComponent<FContractPosition>());
	MAHO_TEST_CHECK(Context, Registry->RegisterComponent<FContractPosition>());

	// ── positive: creation writes the initial component values in one archetype write ───────────
	const FEntity Entity = Registry->CreateEntity(FContractPosition{ 1.0f, 2.0f, 3.0f });
	MAHO_TEST_REQUIRE(Context, Entity.IsValid());
	MAHO_TEST_CHECK(Context, Registry->IsAlive(Entity));
	MAHO_TEST_CHECK(Context, Registry->GetEntityCount() == 1);
	MAHO_TEST_CHECK(Context, Registry->HasComponent<FContractPosition>(Entity));

	const FContractPosition* Position = Registry->GetComponent<FContractPosition>(Entity);
	MAHO_TEST_REQUIRE(Context, Position != nullptr);
	MAHO_TEST_CHECK(Context,
		Position->X == 1.0f && Position->Y == 2.0f && Position->Z == 3.0f);

	// ── positive: mounting a component migrates the entity into a richer archetype ─────────────
	MAHO_TEST_CHECK(Context, Registry->AddComponent(Entity, FContractVelocity{ 4.0f, 5.0f, 6.0f }));
	MAHO_TEST_CHECK(Context, Registry->HasComponent<FContractVelocity>(Entity));
	const FContractVelocity* Velocity = Registry->GetComponent<FContractVelocity>(Entity);
	MAHO_TEST_REQUIRE(Context, Velocity != nullptr);
	MAHO_TEST_CHECK(Context, Velocity->X == 4.0f && Velocity->Y == 5.0f && Velocity->Z == 6.0f);
	MAHO_TEST_CHECK(Context, Registry->GetArchetypeCount() >= 2);

	// A zero-byte tag component is a component: it must mount, be observable and be removable.
	MAHO_TEST_CHECK(Context, Registry->AddTag<FContractTag>(Entity));
	MAHO_TEST_CHECK(Context, Registry->HasComponent<FContractTag>(Entity));

	// ── negative: the null handle is refused by every structural operation ─────────────────────
	MAHO_TEST_CHECK(Context, !Registry->IsAlive(KInvalidEntity));
	MAHO_TEST_CHECK(Context, !Registry->DestroyEntity(KInvalidEntity));
	MAHO_TEST_CHECK(Context, !Registry->HasComponent<FContractPosition>(KInvalidEntity));
	MAHO_TEST_CHECK(Context, !Registry->AddComponent(KInvalidEntity, FContractPosition{}));
	MAHO_TEST_CHECK(Context, !Registry->RemoveComponent<FContractVelocity>(KInvalidEntity));

	// ── negative: removing a component that is absent is refused; removing it twice is too ──────
	MAHO_TEST_CHECK(Context, Registry->RemoveComponent<FContractTag>(Entity));
	MAHO_TEST_CHECK(Context, !Registry->RemoveComponent<FContractTag>(Entity));

	// The container's data clock: the frame number is stored literally, while the WRITE VERSION is
	// clamped to 1 -- a column written before the first real frame must still be findable by
	// `WithChanged<T>`, and a version of 0 would make it look "older than frame 0".
	Registry->BeginFrame(7);
	MAHO_TEST_CHECK(Context, Registry->GetCurrentFrame() == 7);
	MAHO_TEST_CHECK(Context, Registry->GetWriteVersion() >= 1);
	Registry->BeginFrame(0);
	MAHO_TEST_CHECK(Context, Registry->GetCurrentFrame() == 0);
	MAHO_TEST_CHECK_MSG(Context, Registry->GetWriteVersion() == 1,
		"the write version is clamped to 1 even for frame 0");

	// ── positive + negative: destruction kills the handle, not just the row ────────────────────
	MAHO_TEST_CHECK(Context, Registry->DestroyEntity(Entity));
	MAHO_TEST_CHECK(Context, !Registry->IsAlive(Entity));
	MAHO_TEST_CHECK(Context, Registry->GetEntityCount() == 0);
	MAHO_TEST_CHECK(Context, !Registry->HasComponent<FContractPosition>(Entity));
	MAHO_TEST_CHECK(Context,
		Registry->GetComponentConstRaw(Entity, TypeToken<FContractPosition>()) == nullptr);
	MAHO_TEST_CHECK_MSG(Context, !Registry->DestroyEntity(Entity),
		"destroying an already-destroyed entity must be refused, never a double free");

	// ── positive + negative: the recycled slot bumps its generation and the stale handle stays dead
	const FEntity Recycled = Registry->CreateEntity(FContractPosition{ 7.0f, 8.0f, 9.0f });
	MAHO_TEST_REQUIRE(Context, Recycled.IsValid());
	MAHO_TEST_CHECK(Context, Recycled != Entity);
	MAHO_TEST_CHECK(Context, Registry->IsAlive(Recycled));
	MAHO_TEST_CHECK_MSG(Context, !Registry->IsAlive(Entity),
		"a destroyed handle must stay dead even when its slot index is reused");
	if (Recycled.Index == Entity.Index)
	{
		MAHO_TEST_CHECK_MSG(Context, Recycled.Generation != Entity.Generation,
			"a reused slot must bump its generation");
	}
	else
	{
		Context.Report("the allocator handed out a different slot index; generation bump not observable here");
	}

	// ── positive + negative: containers are independent, and destroying one twice is refused ───
	IECSRegistry* Second = Service->CreateRegistry("ContractTestSecond");
	MAHO_TEST_REQUIRE(Context, Second != nullptr);
	MAHO_TEST_CHECK(Context, Service->GetRegistryCount() == 2);
	MAHO_TEST_CHECK(Context, Second->GetEntityCount() == 0);
	MAHO_TEST_CHECK(Context, !Second->IsAlive(Recycled));

	MAHO_TEST_CHECK(Context, !Service->DestroyRegistry(nullptr));
	MAHO_TEST_CHECK(Context, Service->DestroyRegistry(Second));
	MAHO_TEST_CHECK(Context, !Service->DestroyRegistry(Second));
	MAHO_TEST_CHECK(Context, Service->DestroyRegistry(Registry));
	MAHO_TEST_CHECK(Context, Service->GetRegistryCount() == 0);

	// Unloading the mechanism must remove its service slot: no dangling factory pointer survives.
	Runtime.Shutdown();
	MAHO_TEST_CHECK(Context, GetECSService() == nullptr);
}

void RunWorldEntityLifecycle(::Maho::Test::FCaseContext& Context)
{
	CheckEntityLifecycle(Context);
}

} // namespace

MAHO_TEST_CASE("World.EntityLifecycle", RunWorldEntityLifecycle)
