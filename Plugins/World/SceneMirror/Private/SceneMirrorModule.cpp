/// @file Host-scoped ECS reads. See docs/ECS_RENDER_PROXY.md.
#include <Core/Module/Module.h>
#include <GameWorld/IGameWorld.h>
#include <Log/ILog.h>
#include <SceneMirror/ISceneMirror.h>

#include <atomic>
#include <mutex>
#include <new>
#include <optional>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;

template<class T>
void Collect(IECSRegistry& Registry, std::vector<FEntityChunkView>& Scratch)
{
	// Two literal type tokens avoid allocating a query builder per frame.
	const void* Required[]{ TypeToken<FTransformComponent>(), TypeToken<T>() };
	FEntityQueryDesc Desc{};
	Desc.WithAll = Required;
	Registry.QueryChunksRaw(Desc, Scratch);
}

/// Preserve traversal priority without constructing a matrix for every camera.
bool SelectCamera(std::span<const FEntityChunkView> Views, FRenderCamera& Out) noexcept
{
	const FCameraComponent* Camera = nullptr;
	const FTransformComponent* Pose = nullptr;
	for (const auto& View : Views)
	{
		const auto Cameras = View.ReadColumn<FCameraComponent>();
		const auto Transforms = View.ReadColumn<FTransformComponent>();
		if (Cameras.size() != View.Count() || Transforms.size() != View.Count()) { return false; }
		for (std::size_t I = 0; I < Cameras.size(); ++I)
		{
			if (!Camera || Cameras[I].bPrimary)
			{
				Camera = &Cameras[I];
				Pose = &Transforms[I];
				if (Camera->bPrimary) { break; }
			}
		}
		if (Camera && Camera->bPrimary) { break; }
	}
	if (Camera)
	{
		Out.ViewMatrix = FMat4::LookAt(Pose->Position, Camera->Target, Camera->Up);
		Out.Position = Pose->Position;
		Out.FovYRadians = Camera->FovYRadians;
		Out.NearZ = Camera->NearZ;
		Out.FarZ = Camera->FarZ;
	}
	return true;
}

class FSceneMirrorModule final : public IModule, public ISceneMirror
{
public:
	bool Startup(FModuleContext& Context) override
	{
		World = GetGameWorld();
		if (!World || !Context.Services.Register<ISceneMirror>(this))
		{
			ReportError("SceneMirror: missing GameWorld or duplicate scene service");
			return false;
		}
		return true;
	}

	void Shutdown(FModuleContext& Context) override
	{
		Context.Services.Unregister<ISceneMirror>(this);
		World = nullptr;
	}

	[[nodiscard]] const FRenderSceneView* GetActiveScene() const noexcept override
	{
		// Publication only. The host must join readers before ending the phase.
		return Active.load(std::memory_order_acquire);
	}

	void SetEnvironment(const FRenderSceneEnvironment& Environment) override
	{
		FRenderSceneEnvironment Copy = Environment;
		const std::lock_guard Lock(Mutex);
		if (GetActiveScene()) { Pending = std::move(Copy); }
		else { Current = std::move(Copy); }
	}

private:
	void CopyEnvironment(FRenderSceneEnvironment& Out, FCopyEnvironment Copy) const override
	{
		const std::lock_guard Lock(Mutex);
		Copy(Out, Current);
	}

	[[nodiscard]] bool BeginRead(std::uint64_t FrameNumber) override
	{
		const std::lock_guard Lock(Mutex);
		if (GetActiveScene()) { return false; }
		auto* Registry = World->GetRegistry();
		if (!Registry) { return false; }

		FRenderCamera Camera{};
		bool Ready = false;
		try
		{
			Ready = Prepare(*Registry, Camera);
		}
		catch (const std::bad_alloc&)
		{
			// No caller receives a partial view on allocation failure.
		}
		Scratch.clear();
		if (!Ready)
		{
			Chunks.clear();
			return false;
		}
		Scene = { FrameNumber, Camera, &Current, Chunks };
		Active.store(&Scene, std::memory_order_release);
		return true;
	}

	bool Prepare(IECSRegistry& Registry, FRenderCamera& Camera)
	{
		// The registry appends at most one view per chunk. Reserve the upper
		// bound in this DLL so QueryChunksRaw never reallocates our storage.
		Scratch.reserve(Registry.GetChunkCount());
		Collect<FCameraComponent>(Registry, Scratch);
		if (!SelectCamera(Scratch, Camera)) { return false; }

		Collect<FMeshRenderComponent>(Registry, Scratch);
		Chunks.reserve(Scratch.size());
		for (const auto& View : Scratch)
		{
			const auto Transforms = View.ReadColumn<FTransformComponent>().View();
			const auto Meshes = View.ReadColumn<FMeshRenderComponent>().View();
			if (Transforms.size() != View.Count() || Meshes.size() != View.Count()) { return false; }
			Chunks.push_back({ View.GetEntities(), Transforms, Meshes });
		}
		return true;
	}

	void EndRead() noexcept override
	{
		const std::lock_guard Lock(Mutex);
		Active.store(nullptr, std::memory_order_release);
		Scene = {};
		Chunks.clear();
		if (Pending)
		{
			Current = std::move(*Pending);
			Pending.reset();
		}
	}

	IGameWorld* World = nullptr;
	mutable std::mutex Mutex;
	FRenderSceneEnvironment Current;
	std::optional<FRenderSceneEnvironment> Pending;
	std::vector<FEntityChunkView> Scratch;
	std::vector<FRenderProxyChunk> Chunks;
	FRenderSceneView Scene;
	std::atomic<const FRenderSceneView*> Active{ nullptr };
};

} // namespace

static constexpr const char* KSceneMirrorDependencies[] = { "GameWorld", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(FSceneMirrorModule, "SceneMirror", KSceneMirrorDependencies)
