#include "TestFramework.h"
#include "RenderAssetInputFixture.h"

#include <ProjectImporter/IProjectImporter.h>
#include <ProjectImporter/RenderGpuSceneWorld.h>
#include <ProjectImporter/RenderSceneDeployment.h>
#include <ProjectImporter/RenderSceneIndexBuilder.h>
#include <Runtime/EngineRuntime.h>

#include "PlayerTestProcess.h"

namespace
{
using namespace Maho;
using namespace Maho::Test;
namespace Fixture = Maho::RenderInputFixture;

struct FDeployment
{
	PlayerProcess::FScopedTempDirectory Scratch;
	FEngineRuntime Runtime;
	FLoadedRenderScene Scene;
	std::string Error;

	// Reuse the import fixture. Replace the two repeated source slots with
	// holes, a repeat and five distinct slots for the catalog case.
	static void Expand(FRenderAssetInputs& Inputs)
	{
		auto& Sections = Inputs.Meshes[0].Sections;
		const auto Triangle = Sections.front();
		Sections.clear();
		for (const auto Slot : { 7u, 1u, 7u, 6u, 5u, 2u })
		{
			auto& S = Sections.emplace_back(Triangle);
			S.PrimitiveIndex = static_cast<std::uint32_t>(Sections.size() - 1);
			S.MaterialSlotIndex = Slot;
			for (auto& P : S.Geometry.Positions) P.X += 4.f * static_cast<float>(S.PrimitiveIndex);
		}
		auto Other = Inputs.Materials[0];
		Other.MaterialId = "Other";
		Other.NormalTextureId = Other.OrmTextureId = Other.RampTextureId = "Tint";
		Other.RoughnessTextureId = Other.MetallicTextureId = Other.AmbientOcclusionTextureId = "Tint";
		Other.UvTiling = { 0.25f, 2 };
		Other.UvSubRect = { 0.25f, 0, 0.5f, 0.5f };
		Inputs.Materials.push_back(Other);
		for (auto& Instance : Inputs.Instances)
		{
			Instance.Bindings.clear();
			Instance.Desc.MaterialIds.assign(8, "Unused");
			for (const auto Slot : { 7u, 1u, 6u, 5u, 2u })
			{
				const auto* Id = Instance.Desc.InstanceId == "A" ? "Leaf" : "Other";
				Instance.Desc.MaterialIds[Slot] = Id;
				Instance.Bindings.push_back({ Slot, Id, ProjectImport::DeriveInstanceSlotGuid(
					Inputs.WorldName, Instance.Desc.InstanceId, Slot) });
			}
		}
	}

	bool Start(FCaseContext& Context, std::size_t Count = 2, bool Wide = false)
	{
		FEngineConfig Config;
		Config.NumWorkers = 1;
		Config.StartupModules = { "VFS", "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets",
			"GameWorld", "SceneMirror", "ProjectImporter" };
		const auto& Root = Scratch.Get();
		if (Root.empty() || !Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config)
			|| !GetVFS() || !GetProjectImporter() || !GetGameWorld() || !GetSceneMirror() || !GetECSService()
			|| !Fixture::Write(Root / "input")) return false;
		FRenderAssetInputs Inputs;
		if (!GetProjectImporter()->LoadRenderAssetInputs(Root / "input", { false, { "A", "B" } }, Inputs, &Error))
			return false;
		if (Wide) Expand(Inputs);
		while (Inputs.Instances.size() < Count)
		{
			auto Row = Inputs.Instances[1];
			Row.Desc.InstanceId = "C" + std::to_string(Inputs.Instances.size());
			Row.InstanceGuid = ProjectImport::DeriveInstanceGuid(Inputs.WorldName, Row.Desc.InstanceId);
			for (auto& B : Row.Bindings)
				B.SlotGuid = ProjectImport::DeriveInstanceSlotGuid(Inputs.WorldName, Row.Desc.InstanceId, B.MaterialSlotIndex);
			Inputs.Instances.push_back(std::move(Row));
		}
		for (auto& Row : Inputs.Instances) Row.EntityId = "Shared";
		FRenderAssetProducts Products;
		FRenderSceneIndex Index;
		FRenderScenePublication Publication;
		if (!BuildRenderAssets(Inputs, Root / "cache", Products, Error)
			|| !BuildRenderSceneIndex(Inputs, Products, Index, Error)
			|| !PublishRenderScene(Index, FVirtualResourceCache(Root / "cache"), Root / "scene", Publication, Error))
			return false;
		auto* Vfs = GetVFS();
		const auto Handle = Vfs->MountPhysical("/Scene", PlayerProcess::WideToUtf8((Root / "scene").wstring()), 0, true);
		return Handle.IsValid() && OpenRenderScene(*Vfs, "/Scene", Publication.Revision, Scene, Error)
			&& Vfs->Unmount(Handle);
	}
};

void Catalog(FCaseContext& Context)
{
	FDeployment D;
	MAHO_TEST_REQUIRE_MSG(Context, D.Start(Context, 2, true), D.Error);
	GpuScene::FCatalog C;
	const FRenderGpuSceneBinding Extra[]{ { 0, 1 } };
	constexpr std::uint64_t Generation = 0x700000005ull;
	MAHO_TEST_REQUIRE_MSG(Context, BuildRenderGpuSceneCatalog(D.Scene, Generation, Extra, C, D.Error), D.Error);
	const std::vector<std::uint32_t> Sections{ 7, 1, 7, 6, 5, 2 }, Slots{ 1, 2, 5, 6, 7 };
	MAHO_TEST_REQUIRE(Context, C.Geometries.size() == 1 && C.Geometries[0].SectionSlots == Sections
		&& C.Geometries[0].Generation == Generation && C.BindingSets.size() == 3 && C.Materials.size() == 2);
	for (std::size_t I = 0; I < C.BindingSets.size(); ++I)
	{
		const auto& Set = C.BindingSets[I];
		MAHO_TEST_REQUIRE(Context, Set.Geometry == 0 && Set.Bindings.size() == Slots.size());
		for (std::size_t J = 0; J < Slots.size(); ++J)
		{
			const auto& B = Set.Bindings[J];
			const auto Guid = ProjectImport::DeriveInstanceSlotGuid("Fixture", I == 1 ? "B" : "A", Slots[J]);
			MAHO_TEST_CHECK(Context, B.MaterialSlotIndex == Slots[J] && B.Material == (I ? 1u : 0u)
				&& B.SlotGuid.High == Guid.High && B.SlotGuid.Low == Guid.Low);
		}
	}
	const auto& M = C.Materials[1];
	MAHO_TEST_CHECK(Context, M.TwoSided && M.BlendModeType == 1 && M.AlphaCutoff == 0.75f
		&& M.TangentSlotAuthored && M.TangentSlot == 255 && M.UvTiling.X == 0.25f && M.UvSubRect.Z == 0.5f);
	for (const auto& R : M.Textures)
		MAHO_TEST_CHECK(Context, R.Resource != GpuScene::KInvalid && R.Generation == Generation && R.Layer == 0);
	const auto Resource = [&](GpuScene::ETextureRoleType Role)
	{
		return M.Textures[static_cast<std::size_t>(Role)].Resource;
	};
	using RoleType = GpuScene::ETextureRoleType;
	MAHO_TEST_CHECK(Context, Resource(RoleType::Albedo) == Resource(RoleType::Emissive)
		&& Resource(RoleType::Orm) == Resource(RoleType::Metallic)
		&& Resource(RoleType::Normal) != Resource(RoleType::Orm)
		&& C.Materials[0].Textures[static_cast<std::size_t>(RoleType::Orm)].Resource == GpuScene::KInvalid);
	const FRenderGpuSceneBinding Bad[]{ { 2, 0 } };
	MAHO_TEST_CHECK(Context, !BuildRenderGpuSceneCatalog(D.Scene, Generation, Bad, C, D.Error));
	MAHO_TEST_CHECK(Context, !BuildRenderGpuSceneCatalog(D.Scene, 0, {}, C, D.Error));
	std::swap(D.Scene.Resources[0], D.Scene.Resources[1]);
	MAHO_TEST_CHECK(Context, !BuildRenderGpuSceneCatalog(D.Scene, Generation, Extra, C, D.Error));
	std::swap(D.Scene.Resources[0], D.Scene.Resources[1]);
	D.Scene.Index.Instances[0].Desc.Position.X += 1;
	MAHO_TEST_CHECK(Context, !BuildRenderGpuSceneCatalog(D.Scene, Generation, Extra, C, D.Error)
		&& C.BindingSets.size() == 3 && !D.Error.empty());
}

void World(FCaseContext& Context)
{
	FDeployment D;
	MAHO_TEST_REQUIRE_MSG(Context, D.Start(Context), D.Error);
	auto& Game = *GetGameWorld();
	auto* Previous = Game.GetRegistry();
	const auto Containers = GetECSService()->GetRegistryCount();
	const FRenderGpuSceneBinding Extra[]{ { 0, 1 } };
	FRenderGpuSceneDelta First;
	FEntity A{};
	std::uint64_t Generation{};
	{
		FRenderGpuSceneWorld W;
		MAHO_TEST_CHECK(Context, !W.Open(D.Scene, 0, D.Error));
		MAHO_TEST_REQUIRE_MSG(Context, W.Open(D.Scene, 4, D.Error, Extra), D.Error);
		Generation = W.GetRegistrationGeneration();
		MAHO_TEST_REQUIRE(Context, Generation && Game.GetRegistry() != Previous
			&& Game.GetRegistry() == &W.GetRegistry() && Game.GetEntityCount() == 2);
		A = W.GetEntity(0);
		FEntityGuid Id;
		MAHO_TEST_CHECK(Context, A.IsValid() && W.GetEntity(1) != A && !W.GetEntity(2).IsValid()
			&& Game.FindGuidByEntity(A, Id) && Id == D.Scene.Index.Instances[0].InstanceGuid);
		FRenderGpuSceneWorld Conflict;
		MAHO_TEST_CHECK(Context, !Conflict.Open(D.Scene, 4, D.Error) && Game.GetRegistry() == &W.GetRegistry()
			&& GetECSService()->GetRegistryCount() == Containers + 1 && W.GetEntity(0) == A);
		MAHO_TEST_CHECK(Context, !W.Prepare(First, D.Error));
		{
			FRenderSceneRead Read(*GetSceneMirror(), 1);
			MAHO_TEST_REQUIRE_MSG(Context, Read && W.Prepare(First, D.Error), D.Error);
			MAHO_TEST_REQUIRE(Context, First.Batch.Rebuild && First.Rows == 2 && First.Batch.Changes.size() == 2
				&& First.Batch.Changes.front().Scale.X == -1 && First.Upper.Session == Generation);
			MAHO_TEST_CHECK(Context, !W.Remove(0) && !W.SetBinding(0, 2) && W.Commit(First) && !W.Commit(First));
		}
		MAHO_TEST_CHECK(Context, !W.SetBinding(0, 1) && !W.SetBinding(1, 2) && !W.Spawn(0) && !W.Remove(2));
		MAHO_TEST_REQUIRE(Context, W.SetBinding(0, 2) && W.GetRegistry().PublishChanges());
		{
			FRenderSceneRead Read(*GetSceneMirror(), 2);
			FRenderGpuSceneDelta Change;
			MAHO_TEST_REQUIRE(Context, Read && W.Prepare(Change, D.Error) && Change.Rows == 1 && W.Commit(Change));
			MAHO_TEST_CHECK(Context, Change.Batch.Changes.front().BindingSet == 2 && !Change.Batch.Rebuild);
		}
	}
	MAHO_TEST_CHECK(Context, Game.GetRegistry() == Previous && GetECSService()->GetRegistryCount() == Containers
		&& !GetECSService()->IsEntityAlive(A));
	FRenderGpuSceneWorld Next;
	MAHO_TEST_REQUIRE(Context, Next.Open(D.Scene, 4, D.Error) && Next.GetRegistrationGeneration() != Generation
		&& Next.GetCatalog().Geometries[0].Generation == Next.GetRegistrationGeneration() && Next.GetEntity(0) != A);
	FRenderSceneRead Read(*GetSceneMirror(), 1);
	FRenderGpuSceneDelta Current;
	MAHO_TEST_REQUIRE(Context, Read && Next.Prepare(Current, D.Error) && !Next.Commit(First) && Next.Commit(Current));
}

struct FMigrateTag {};

void Changes(FCaseContext& Context)
{
	FDeployment D;
	constexpr std::size_t Count = 130;
	MAHO_TEST_REQUIRE_MSG(Context, D.Start(Context, Count), D.Error);
	FRenderGpuSceneWorld W;
	MAHO_TEST_REQUIRE_MSG(Context, W.Open(D.Scene, 4, D.Error), D.Error);
	auto& R = W.GetRegistry();
	const auto A = W.GetEntity(0);
	FRenderGpuSceneDelta Delta;
	std::uint64_t Frame = 0;
	const auto Read = [&](bool Accept = true)
	{
		FRenderSceneRead Scope(*GetSceneMirror(), ++Frame);
		return Scope && W.Prepare(Delta, D.Error) && (!Accept || W.Commit(Delta));
	};
	MAHO_TEST_REQUIRE(Context, Read() && Delta.Batch.Rebuild && Delta.Rows == Count && Delta.Chunks > 1);
	const auto Before = W.GetCursor();
	MAHO_TEST_CHECK(Context, Read() && Delta.Rows == 0 && Delta.Chunks == 0 && Delta.Batch.Changes.empty());
	for (int I = 1; I <= 3; ++I)
	{
		R.GetComponent<FTransformComponent>(A)->Position.X = static_cast<float>(I);
		MAHO_TEST_CHECK(Context, !Read() && W.GetCursor() == Before);
		MAHO_TEST_REQUIRE(Context, R.PublishChanges());
	}
	// 130 creations leave two records at the end of a four-entry ring.
	MAHO_TEST_REQUIRE(Context, Read(false) && Delta.First == 2 && Delta.Second == 1 && Delta.Rows == 1
		&& Delta.Batch.Changes.front().Position.X == 3 && W.GetCursor() == Before);
	const auto Pending = Delta.Upper;
	MAHO_TEST_CHECK(Context, !W.Commit(Delta) && Read() && Delta.Before == Before && Delta.Upper == Pending);
	for (int I = 0; I < 5; ++I) R.GetComponent<FTransformComponent>(A)->Position.Y += 1;
	MAHO_TEST_CHECK(Context, R.PublishChanges() && Read() && Delta.Batch.Rebuild && Delta.Rows == Count);
	MAHO_TEST_REQUIRE(Context, R.ConfigureChanges(0) && !Read() && R.ConfigureChanges(64) && R.PublishChanges()
		&& Read() && Delta.Batch.Rebuild && Delta.Upper.Session != Before.Session
		&& W.GetRegistrationGeneration() == Before.Session);
	const auto Blocks = Delta.Chunks;
	// Two intents per chunk, followed by a structural move before publication.
	for (int I = 0; I < 2; ++I)
		R.Query().ForEach([A](FEntity E, FTransformComponent& Pose)
		{
			if (A == E) Pose.Position.Z += 1;
		});
	MAHO_TEST_REQUIRE(Context, R.AddTag<FMigrateTag>(A) && R.PublishChanges() && Read()
		&& !Delta.Batch.Rebuild && Delta.Chunks == Blocks && Delta.Rows == Count);
	const auto* Pose = std::as_const(R).GetComponent<FTransformComponent>(A);
	MAHO_TEST_REQUIRE(Context, Pose && Pose->Position.Z == 2 && Delta.Batch.Changes.front().Position.Z == 2);
	MAHO_TEST_REQUIRE(Context, R.RemoveComponent<FTransformComponent>(A) && R.PublishChanges() && Read()
		&& Delta.Rows == 1 && Delta.Batch.Changes.front().Removed);
	MAHO_TEST_REQUIRE(Context, R.AddComponent(A, FTransformComponent{}) && R.PublishChanges() && Read()
		&& !Delta.Batch.Changes.front().Removed);
	MAHO_TEST_REQUIRE(Context, R.RemoveComponent<FTransformComponent>(A) && R.AddComponent(A, FTransformComponent{})
		&& R.PublishChanges() && Read() && Delta.Batch.Changes.front().ResetHistory);
	R.GetComponent<FRenderGpuSceneReference>(A)->BindingSet = 1;
	MAHO_TEST_CHECK(Context, R.PublishChanges() && !Read() && Delta.Batch.Changes.empty());
	MAHO_TEST_REQUIRE(Context, W.SetBinding(0, 0) && R.PublishChanges() && Read());
	MAHO_TEST_REQUIRE(Context, W.Remove(0) && W.Spawn(0) && R.PublishChanges() && Read());
	const auto B = W.GetEntity(0);
	MAHO_TEST_REQUIRE(Context, B.Index == A.Index && B.Generation != A.Generation && Delta.Rows == 2);
	MAHO_TEST_CHECK(Context, Delta.Batch.Changes[0].Removed && Delta.Batch.Changes[0].EntityGeneration == A.Generation
		&& !Delta.Batch.Changes[1].Removed && Delta.Batch.Changes[1].EntityGeneration == B.Generation);
	R.Clear();
	MAHO_TEST_CHECK(Context, R.PublishChanges() && Read() && Delta.Batch.Rebuild && !Delta.Rows && !W.GetEntity(0).IsValid());
}
} // namespace

MAHO_TEST_CASE("GpuScene.Catalog", Catalog)
MAHO_TEST_CASE("GpuScene.World", World)
MAHO_TEST_CASE("GpuScene.Changes", Changes)
