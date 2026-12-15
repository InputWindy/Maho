/// @file World-step and display costs with a fixed, independently checked ECS workload.
#include "TestFramework.h"

#include <Components/StandardComponents.h>
#include <Core/Memory/Memory.h>
#include <GameWorld/IGameWorld.h>
#include <GameWorld/RigidBodyWorld.h>
#include <GameWorld/SceneStep3d.h>
#include <Runtime/EngineRuntime.h>
#include <SceneMirror/ISceneMirror.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <format>
#include <latch>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FMesh = FMeshRenderComponent;
using FPose = FTransformComponent;

static_assert(!std::is_move_constructible_v<FRenderSceneRead> && !std::is_copy_constructible_v<FRenderSceneRead>);
static_assert(std::is_same_v<decltype(FRenderProxyChunk::Meshes), std::span<const FMesh>>);
static_assert(std::is_same_v<decltype(FRenderProxyChunk::Transforms), std::span<const FPose>>);
static_assert(std::is_same_v<decltype(FRenderProxyChunk::Entities), std::span<const FEntity>>);

void VisitDraws(const FRenderSceneView& Scene, auto&& Visit)
{
	for (const bool Blended : { false, true })
	{
		for (const auto& Chunk : Scene.Chunks)
		{
			for (std::size_t I = 0; I < Chunk.Entities.size(); ++I)
			{
				const auto& Mesh = Chunk.Meshes[I];
				if (Mesh.bVisible && IsBlendedMesh(Mesh) == Blended)
				{
					Visit(Chunk.Entities[I], Chunk.Transforms[I], Mesh);
				}
			}
		}
	}
}

bool SameCamera(const FRenderCamera& A, const FRenderCamera& B)
{
	return std::ranges::equal(A.ViewMatrix.M, B.ViewMatrix.M)
		&& A.Position.X == B.Position.X && A.Position.Y == B.Position.Y && A.Position.Z == B.Position.Z
		&& A.FovYRadians == B.FovYRadians && A.NearZ == B.NearZ && A.FarZ == B.FarZ;
}

FRenderCamera CameraAt(const FPose& Pose, const FCameraComponent& Lens)
{
	return { FMat4::LookAt(Pose.Position, Lens.Target, Lens.Up), Pose.Position, Lens.FovYRadians, Lens.NearZ, Lens.FarZ };
}

// Check the actual column addresses, including hidden rows. A detached copy with
// correct numbers must fail. Borrowed addresses never leave the read phase.
bool SameRows(const IGameWorld& World, const FRenderSceneView& Scene, std::span<const FEntity> Expected)
{
	for (const auto& Chunk : Scene.Chunks)
	{
		const auto N = Chunk.Entities.size();
		if (!N || Chunk.Transforms.size() != N || Chunk.Meshes.size() != N || N > Expected.size()) { return false; }
		for (std::size_t I = 0; I < N; ++I)
		{
			const auto E = Chunk.Entities[I];
			if (E != Expected[I] || &Chunk.Transforms[I] != World.GetComponent<FPose>(E)
				|| &Chunk.Meshes[I] != World.GetComponent<FMesh>(E)) { return false; }
		}
		Expected = Expected.subspan(N);
	}
	return Expected.empty();
}

// Both workers must hold the read phase simultaneously. Let the owner queue
// a different environment before either worker inspects the borrowed arrays.
bool ParallelRead(FTaskSystem& Tasks, FWorkerPool& Pool, const IGameWorld& World,
	ISceneMirror& Mirror, const FRenderSceneView& Scene, FEntity First)
{
	if (Pool.GetWorkerCount() < 2) { return false; }
	struct FResult { std::int32_t Worker{ -1 }; bool Valid{}; };
	std::array<FResult, 2> Results{};
	const auto* Transform = World.GetComponent<FPose>(First);
	const auto* Mesh = World.GetComponent<FMesh>(First);
	const auto Frame = Tasks.Frame();
	auto Next = *Scene.Environment;
	Next.Lights.clear();
	std::latch Ready(2), Continue(1);
	for (auto& Result : Results)
	{
		(void)Tasks.AddTask("ReadRenderScene", [&](FTaskBuilder& Builder)
		{
			const auto Input = Builder.Read(Scene);
			const auto Output = Builder.Write(Result);
			return [=, &Pool, &Mirror, &Ready, &Continue]
			{
				Ready.count_down();
				Continue.wait();
				const auto* Active = Mirror.GetActiveScene();
				const bool Valid = Active == &Input.Get() && Active->FrameNumber == Frame
					&& !Active->Chunks.empty() && Active->Chunks[0].Transforms.data() == Transform
					&& Active->Chunks[0].Meshes.data() == Mesh && Active->Environment
					&& Active->Environment->Lights.size() == 1 && Active->Environment->Lights[0].Radius == 30;
				*Output = { Pool.GetCurrentWorkerIndex(), Valid };
			};
		});
	}
	Ready.wait();
	Mirror.SetEnvironment(Next);
	Continue.count_down();
	Tasks.Wait();
	return Results[0].Valid && Results[1].Valid && Results[0].Worker >= 0 && Results[1].Worker >= 0
		&& Results[0].Worker != Results[1].Worker;
}

void CheckScene(FContext& Context, IGameWorld& World, ISceneMirror& Mirror, FTaskSystem& Tasks, FWorkerPool& Pool)
{
	auto& Registry = *World.GetRegistry();
	auto& ECS = *GetECSService();
	const auto NextFrame = [&] { return Tasks.Advance(Tasks.Frame() + 1).Frame; };
	MAHO_TEST_REQUIRE(Context, !Mirror.GetActiveScene() && Registry.ConfigureChanges(512));
	FRenderSceneEnvironment Day{};
	Day.SunIntensity = 12;
	Day.Lights.emplace_back().Radius = 15;
	Mirror.SetEnvironment(Day);
	{
		const FRenderSceneRead Read(Mirror, NextFrame());
		const auto* Scene = Mirror.GetActiveScene();
		MAHO_TEST_REQUIRE(Context, Read && Scene && Scene->FrameNumber == Tasks.Frame() && Scene->Chunks.empty()
			&& SameCamera(Scene->Camera, {}) && Scene->Environment && Scene->Environment->Lights.size() == 1);
		{
			const FRenderSceneRead Nested(Mirror, Tasks.Frame() + 1);
			MAHO_TEST_REQUIRE(Context, !Nested);
		}
		Day.SunIntensity = 20;
		Day.Lights[0].Radius = 30;
		Mirror.SetEnvironment(Day);
		MAHO_TEST_REQUIRE(Context, Mirror.GetActiveScene() == Scene && Scene->FrameNumber == Tasks.Frame()
			&& Scene->Environment->SunIntensity == 12 && Scene->Environment->Lights.size() == 1
			&& Scene->Environment->Lights.front().Radius == 15 && Mirror.GetEnvironment().SunIntensity == 12);
	}
	MAHO_TEST_REQUIRE(Context, !Mirror.GetActiveScene() && Mirror.GetEnvironment().SunIntensity == 20);

	std::array<FEntity, 9> Rows{};
	constexpr unsigned Modes[] = { 2, 0, 4, 1, 3, 1, 0, 0, 0 };
	for (unsigned I = 0; I < Rows.size(); ++I)
	{
		FMesh Mesh{};
		Mesh.BlendModeType = Modes[I];
		Mesh.BaseColor.W = I == 3 ? 0.999f : (I == 5 ? 0.998f : 1.0f);
		Mesh.bVisible = I != 6;
		Mesh.MeshId = 10 + I;
		Mesh.AlbedoTexture = { 7, 0x80000001u + I };
		Rows[I] = World.CreateEntity(FPose{ { static_cast<float>(I), 1, 2 } }, Mesh);
		MAHO_TEST_REQUIRE(Context, Rows[I].IsValid());
	}
	MAHO_TEST_REQUIRE(Context, World.CreateEntity(FPose{}).IsValid() && World.CreateEntity(FMesh{}).IsValid()
		&& World.CreateEntity(FCameraComponent{}).IsValid());
	const FPose A{ { 1, 2, 7 } }, B{ { 4, 5, -6 } };
	FCameraComponent Other{};
	Other.bPrimary = false;
	FCameraComponent Main{};
	Main.NearZ = 0.05f;
	Main.FarZ = 300;
	Main.FovYRadians = 0.8f;
	const auto First = World.CreateEntity(A, Other);
	const auto Primary = World.CreateEntity(B, Main);
	const auto Later = World.CreateEntity(A, Main);
	MAHO_TEST_REQUIRE(Context, First.IsValid() && Primary.IsValid() && Later.IsValid() && Registry.PublishChanges());
	const auto Before = Registry.ReadChanges({}).Upper;
	for (int Repaint = 0; Repaint < 2; ++Repaint)
	{
		const FRenderSceneRead Read(Mirror, NextFrame());
		const auto* Scene = Mirror.GetActiveScene();
		MAHO_TEST_REQUIRE(Context, Read && Scene && Scene->FrameNumber == Tasks.Frame() && Scene->Environment
			&& Scene->Environment->SunIntensity == 20 && Scene->Environment->Lights.empty() == (Repaint == 1)
			&& SameRows(World, *Scene, Rows) && SameCamera(Scene->Camera, CameraAt(B, Main)));
		if (Repaint == 0) { MAHO_TEST_REQUIRE(Context, ParallelRead(Tasks, Pool, World, Mirror, *Scene, Rows[0])); }
		std::vector<FEntity> Draws;
		VisitDraws(*Scene, [&](FEntity E, const FPose& Pose, const FMesh& Mesh)
		{
			Draws.push_back(E);
			const auto I = Mesh.MeshId - 10;
			const FRHITextureHandle Texture{ 7, 0x80000001u + I };
			MAHO_TEST_CHECK(Context, I < Rows.size() && E == Rows[I] && Pose.Position.X == static_cast<float>(I)
				&& Mesh.AlbedoTexture == Texture);
		});
		const std::array Expected{ Rows[1], Rows[3], Rows[7], Rows[8], Rows[0], Rows[2], Rows[4], Rows[5] };
		MAHO_TEST_REQUIRE(Context, std::ranges::equal(Draws, Expected));
	}
	const auto Unchanged = Registry.ReadChanges(Before);
	MAHO_TEST_REQUIRE(Context, Unchanged.Status == EChangeStatusType::Ready && Unchanged.Upper == Before);

	const auto Old = Rows[0];
	MAHO_TEST_REQUIRE(Context, World.DestroyEntity(Old));
	Rows[0] = Rows.back();
	FMesh Replacement{};
	Replacement.AlbedoTexture = { 7, 2 };
	Rows.back() = World.CreateEntity(FPose{ { -1, 0, 0 } }, Replacement);
	MAHO_TEST_REQUIRE(Context, Rows.back().Index == Old.Index && Rows.back() != Old && !World.IsAlive(Old));
	MAHO_TEST_REQUIRE(Context, World.DestroyEntity(Primary) && World.DestroyEntity(Later) && Registry.PublishChanges());
	{
		const FRenderSceneRead Read(Mirror, NextFrame());
		const auto* Scene = Mirror.GetActiveScene();
		MAHO_TEST_REQUIRE(Context, Read && Scene && SameCamera(Scene->Camera, CameraAt(A, Other))
			&& SameRows(World, *Scene, Rows) && Scene->Chunks.back().Meshes.back().AlbedoTexture == Replacement.AlbedoTexture);
	}

	// Migrate one middle row. Its previous slot receives the last row.
	MAHO_TEST_REQUIRE(Context, World.AddComponent(Rows[1], FVelocityComponent{}) && World.DestroyEntity(First)
		&& Registry.PublishChanges());
	std::swap(Rows[1], Rows.back());
	{
		const FRenderSceneRead Read(Mirror, NextFrame());
		const auto* Scene = Mirror.GetActiveScene();
		MAHO_TEST_REQUIRE(Context, Read && Scene && Scene->Chunks.size() == 2 && SameCamera(Scene->Camera, {})
			&& SameRows(World, *Scene, Rows));
	}
	auto* Alternate = ECS.CreateRegistry("OtherRenderWorld");
	MAHO_TEST_REQUIRE(Context, Alternate && World.SetActiveRegistry(Alternate));
	const auto Twin = World.CreateEntity(B, Replacement);
	MAHO_TEST_REQUIRE(Context, Twin.IsValid() && Twin.Index == Rows[1].Index && Twin != Rows[1]);
	{
		const FRenderSceneRead Read(Mirror, NextFrame());
		const auto* Scene = Mirror.GetActiveScene();
		MAHO_TEST_REQUIRE(Context, Read && Scene && SameRows(World, *Scene, std::array{ Twin }));
	}
	MAHO_TEST_REQUIRE(Context, World.SetActiveRegistry(nullptr) && ECS.DestroyRegistry(Alternate));
	{
		const FRenderSceneRead Read(Mirror, NextFrame());
		const auto* Scene = Mirror.GetActiveScene();
		MAHO_TEST_REQUIRE(Context, Read && Scene && SameRows(World, *Scene, Rows));
	}
	World.Clear();
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
	const FRenderSceneRead Read(Mirror, NextFrame());
	const auto* Scene = Mirror.GetActiveScene();
	MAHO_TEST_REQUIRE(Context, Read && Scene && Scene->Chunks.empty());
}

// The catalog is deliberately rejected after the last solve. The host can
// expose the completed step only after repair; that retry does no physics.
void CheckRigid(FContext& Context, FEngineRuntime& Runtime, IGameWorld& World, ISceneMirror& Mirror)
{
	using E = ESceneStepType;
	using P = EPhysicsStatus;
	constexpr float Dt = 1.0f / 32;
	auto& Tasks = *Runtime.GetTaskSystem();
	auto& Registry = *World.GetRegistry();
	auto* Physics = GetService<IPhysics>();
	FSceneStep3d Scene(&World, Tasks, Dt);
	MAHO_TEST_REQUIRE(Context, Physics && Scene.EnableScene({ 3, 4 }) && Scene.RequestSteps(3));
	auto& Dynamic = *Scene.GetScene();
	const auto Box = Dynamic.Library().AddBox({ -1, -1, -1 }, { 1, 1, 1 });
	const auto Set = Dynamic.Library().AddSet(std::array{ FProxyBinding{ Box } });
	MAHO_TEST_REQUIRE(Context, Set.IsValid());

	FRigidBodyDesc Description{};
	Description.Id = { 5, 6 };
	Description.BodyType = ERigidBodyType::Dynamic;
	Description.ShapeType = ERigidShapeType::Sphere;
	Description.Radius = 0.5f;
	Description.Mass = 1;
	Description.LinearVelocity.X = 4;
	Description.AngularVelocity.Z = 2;
	const FPhysicsSceneConfig Config{ Dt, {}, 0, 1 };
	FPhysicsSceneHandle Handle{};
	std::array<FRigidState, 1> Body{};
	MAHO_TEST_REQUIRE(Context, Physics->CreateScene(*Runtime.GetWorkerPool(), Config,
		std::array{ Description }, Handle, Body) == P::Completed);
	FSceneSpawn3d Spawn{ Description.Id };
	Spawn.Render = FRenderProxy{ Set };
	std::array<FRigidBinding, 1> Bindings{};
	std::optional<FRigidBodyWorld> Bridge;
	struct FNoContacts
	{
		std::size_t Remaining() const { return 0; }
		bool Append(const FRigidContactFact&) const { return false; }
	} Sink;

	const auto Host = Tasks.Advance(Tasks.Frame() + 1);
	for (std::uint64_t Step = 1; Step <= 3; ++Step)
	{
		FSceneInput3d Input{};
		if (Step == 1) { Input.Local = std::span{ &Spawn, 1 }; }
		auto Result = Scene.Advance(Host, Step, [&]
		{
			const auto Entity = Dynamic.Entities().Find(Description.Id);
			if (Step == 1)
			{
				Bindings[0] = { Description.Id, 1, Entity };
				if (!World.AddComponent(Entity, FRigidBodyComponent{ Body[0].Handle })
					|| !World.AddComponent(Entity, FVelocityComponent{ Description.LinearVelocity, Description.AngularVelocity })
					|| !World.AddComponent(Entity, FMesh{})) { return false; }
				Bridge.emplace(Registry, Dynamic.Entities(), Handle, Bindings);
			}
			if (!Bridge || !Bridge->Write(Physics->Step(Handle, Step), Sink)) { return false; }
			if (Step == 3)
			{
				auto* Bounds = World.GetComponent<FRenderProxy>(Entity);
				if (!Bounds) { return false; }
				Bounds->Set = {};
			}
			return true;
		}, Input);
		if (Step == 3)
		{
			MAHO_TEST_REQUIRE(Context, Result.Status == E::CatalogFailed && Scene.IsRepairing()
				&& Scene.Clock().CompletedSteps() == 2 && !Mirror.GetActiveScene());
			auto* Bounds = World.GetComponent<FRenderProxy>(Bindings[0].Entity);
			MAHO_TEST_REQUIRE(Context, Bounds);
			Bounds->Set = Set;
			Result = Scene.RetryPublication(Step);
		}
		MAHO_TEST_REQUIRE_MSG(Context, Result.Status == E::Committed && Scene.Clock().CompletedSteps() == Step
			&& !Mirror.GetActiveScene(), std::format("step={} status={} frame={} committed={}", Step,
				static_cast<unsigned>(Result.Status), Registry.GetCurrentFrame(), Scene.Clock().CompletedSteps()));
	}
	const std::array Handles{ Body[0].Handle };
	MAHO_TEST_REQUIRE(Context, Physics->ReadBodies(Handle, Handles, Body) == P::Completed);
	{
		const FRenderSceneRead Read(Mirror, Host.Frame);
		const auto* View = Mirror.GetActiveScene();
		MAHO_TEST_REQUIRE(Context, Read && View && View->FrameNumber == Host.Frame
			&& SameRows(World, *View, std::array{ Bindings[0].Entity }));
		const auto& Pose = View->Chunks.front().Transforms.front();
		const FVec3 Axis{ 1, 0, 0 };
		const auto Rendered = FQuat::FromEulerXYZ(Pose.RotationEuler).RotateVector(Axis);
		MAHO_TEST_CHECK(Context, Pose.Position.X == 3 * Dt * Description.LinearVelocity.X
			&& Pose.Position.X == Body[0].Position.X && Rendered.Y > 0
			&& (Rendered - Body[0].Rotation.RotateVector(Axis)).Length() < 1e-5f);
	}
	MAHO_TEST_REQUIRE(Context, !Mirror.GetActiveScene() && Physics->DestroyScene(Handle) == P::Completed);
}

void RenderProxy(FContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 2;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets",
		"GameWorld", "PhysicsPhysX", "SceneMirror" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* World = GetGameWorld();
	auto* Mirror = GetSceneMirror();
	MAHO_TEST_REQUIRE(Context, World && Mirror && GetECSService() && Runtime.GetTaskSystem() && Runtime.GetWorkerPool());
	CheckScene(Context, *World, *Mirror, *Runtime.GetTaskSystem(), *Runtime.GetWorkerPool());
	if (!Context.IsAborted()) { CheckRigid(Context, Runtime, *World, *Mirror); }
}

using FClock = std::chrono::steady_clock;
constexpr std::size_t Samples = 100, Warm = 10;

struct FDigest
{
	std::uint64_t Rows{}, Hash{};

	void Add(std::uint32_t Index, std::uint32_t MeshId, const FMat4& Model)
	{
		std::uint32_t Bits = 0;
		for (const float Value : Model.M) { Bits ^= std::bit_cast<std::uint32_t>(Value); }
		Hash = Hash * 1099511628211ull + ((std::uint64_t{ Index } << 32) | Bits) + MeshId;
		++Rows;
	}
	bool operator==(const FDigest&) const = default;
};

bool Display(ISceneMirror& Mirror, std::uint64_t Frame, FDigest& Out)
{
	const FRenderSceneRead Read(Mirror, Frame);
	const auto* Scene = Mirror.GetActiveScene();
	if (!Read || !Scene || Scene->FrameNumber != Frame || !Scene->Environment
		|| Scene->Environment->SunIntensity <= 0 || Scene->Camera.NearZ <= 0) { return false; }
	VisitDraws(*Scene, [&](FEntity E, const FPose& Pose, const FMesh& Mesh)
	{
		Out.Add(E.Index, Mesh.MeshId, FMat4::MakeTRS(Pose.Position, Pose.RotationEuler, Pose.Scale));
	});
	return true;
}

using FTimes = std::array<std::int64_t, Samples>;

std::string Percentiles(FTimes& Ns)
{
	std::ranges::sort(Ns);
	return std::format("{}/{}/{}", Ns[49], Ns[98], Ns.back());
}

void RenderProxyScale(Test::FCaseContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld", "SceneMirror" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* World = GetGameWorld();
	auto* Mirror = GetSceneMirror();
	auto* Tasks = Runtime.GetTaskSystem();
	MAHO_TEST_REQUIRE(Context, World && Tasks && Mirror);

	std::uint64_t Step = 0, Frame = 0;
	const auto Advance = [&](FFrameAdvance Host)
	{
		World->BuildFrame(*Tasks, World->BeginSimulationStep(Host, ++Step), 1.0 / 60.0);
		Tasks->Wait();
	};
	for (const unsigned Count : { 1000u, 10000u })
	{
		std::vector<FEntity> Entities;
		Entities.reserve(Count);
		for (unsigned I = 0; I < Count; ++I)
		{
			FTransformComponent Pose{};
			Pose.Position = { static_cast<float>(I), 2, 3 };
			Pose.RotationEuler = { 0.125f, static_cast<float>(I % 17), -0.5f };
			FMeshRenderComponent Mesh{};
			Mesh.MeshId = I + 1;
			Mesh.BlendModeType = (I / 10) % 5;
			const auto Entity = World->CreateEntity(Pose, Mesh);
			MAHO_TEST_REQUIRE(Context, Entity.IsValid());
			Entities.push_back(Entity);
		}

		const auto& Read = std::as_const(*World);
		for (const unsigned Visible : { 0u, 1u, 10u })
		{
			for (unsigned I = 0; I < Count; ++I)
			{
				auto* Mesh = World->GetComponent<FMeshRenderComponent>(Entities[I]);
				MAHO_TEST_REQUIRE(Context, Mesh);
				Mesh->bVisible = I % 10 < Visible;
			}
			Advance(Tasks->Advance(++Frame));
			FDigest Expected{};
			for (const bool Blended : { false, true })
			{
				for (unsigned I = 0; I < Count; ++I)
				{
					if (I % 10 >= Visible || ((I / 10) % 5 >= 2) != Blended) { continue; }
					const auto* Pose = Read.GetComponent<FTransformComponent>(Entities[I]);
					MAHO_TEST_REQUIRE(Context, Pose);
					Expected.Add(Entities[I].Index, I + 1, FMat4::MakeTRS(Pose->Position, Pose->RotationEuler, Pose->Scale));
				}
			}

			for (const unsigned K : { 0u, 1u, 4u })
			{
				FTimes WorldNs{}, DisplayNs{}, TotalNs{};
				FMemorySnapshot Before{};
				for (std::size_t I = 0; I < Warm + Samples; ++I)
				{
					if (I == Warm) { Before = FMemory::CaptureSnapshot(); }
					FDigest Output{};
					const auto Start = FClock::now();
					const auto Host = Tasks->Advance(++Frame);
					for (unsigned J = 0; J < K; ++J) { Advance(Host); }
					const auto Ready = FClock::now();
					const bool Ok = Display(*Mirror, Host.Frame, Output);
					const auto End = FClock::now();
					MAHO_TEST_REQUIRE(Context, Ok && Output == Expected);
					if (I >= Warm)
					{
						using std::chrono::duration_cast;
						using std::chrono::nanoseconds;
						WorldNs[I - Warm] = duration_cast<nanoseconds>(Ready - Start).count();
						DisplayNs[I - Warm] = duration_cast<nanoseconds>(End - Ready).count();
						TotalNs[I - Warm] = duration_cast<nanoseconds>(End - Start).count();
					}
				}
				const auto After = FMemory::CaptureSnapshot();
				Context.Report(std::format("N={} chunks={} V={} k={} hash={} ns(p50/p99/max) world={} display={} total={} "
					"allocs={} frees={} liveBytes={} peakBytes={}", Count, World->GetChunkCount(), Expected.Rows, K,
					Expected.Hash, Percentiles(WorldNs), Percentiles(DisplayNs), Percentiles(TotalNs),
					After.TotalAllocCount - Before.TotalAllocCount, After.TotalFreeCount - Before.TotalFreeCount,
					After.TotalCurrentBytes, After.TotalPeakBytes));
			}
		}
		World->Clear();
	}
}
} // namespace

MAHO_TEST_CASE("World.RenderProxy", RenderProxy)
MAHO_TEST_CASE("World.RenderProxyScale", RenderProxyScale)
