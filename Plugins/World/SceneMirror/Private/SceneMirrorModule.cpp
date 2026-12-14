/// @file
/// @brief Anonymous `SceneMirror.dll`: registers the `ISceneMirror` channel and one `IGameWorldSystem`
///        that BAKES the immutable `FRenderSceneSnapshot` from the ECS chunks.
///
/// Why this is a separate DLL:
///   - `Plugins/World/ECS` must stay 100% generic (zero `Math` / `SceneMirror` / business component) and
///     `GameWorld.dll` must stay free of render knowledge, so the Game -> Render translation cannot
///     live inside either of them;
///   - the publish system runs in `EGameWorldSystemPhase::PostSimulation`, so regardless of the plugin
///     install order it ALWAYS observes the transforms that the simulation systems wrote THIS frame
///     (no one-frame lag), while still being ordered by the host's `FMemoryAccessLedger`;
///   - it reads `World.GetRegistry()`, i.e. whatever container `GameWorld` has ACTIVE this frame --
///     switching worlds (`SetActiveRegistry`) therefore re-points the mirror with zero extra wiring.
///
/// What it publishes, exactly: one primitive per VISIBLE entity that carries
/// `FTransformComponent` + `FMeshRenderComponent` (the whole PBR surface travels verbatim), the primary
/// `FCameraComponent`'s view matrix and optics, and the frame number. It applies NO policy of its own:
/// an invalid texture handle, an unknown shading-model ordinal or a `MeshId` the renderer does not know
/// are all answered by the render side, which is the only layer that owns those interpretations.
///
/// Dependency red line: `Dependencies = { "GameWorld", "Log" }` (runtime install order only) and the
/// build links nothing but header-only interface targets (`GameWorld.Interfaces` / `ECS.Interfaces` /
/// `Components` / `Math` / `Log.Interfaces`), so `dumpbin /DEPENDENTS SceneMirror.dll` shows
/// MahoCore + CRT/KERNEL32 only.

#include <Components/StandardComponents.h>
#include <Core/Module/Module.h>
#include <ECS/EntityQuery.h>
#include <GameWorld/IGameWorld.h>
#include <Log/ILog.h>
#include <SceneMirror/ISceneMirror.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

/// @brief The resolved primary camera of one frame (a plain value, no ECS handle kept alive).
struct FBakedCamera
{
	bool                      bFound = false;
	Maho::FTransformComponent Transform{};
	Maho::FCameraComponent    Camera{};
};

/// @brief Copies the whole PHYSICAL surface of a `FMeshRenderComponent` onto a primitive.
///
/// It is a PURE passthrough -- every field travels verbatim and this module never applies a policy -- so
/// the render side keeps owning what an INVALID texture handle or an unknown shading-model ordinal means.
void CopyMeshSurface(const Maho::FMeshRenderComponent& Mesh, Maho::FRenderPrimitive& Primitive)
{
	Primitive.BaseColor   = Mesh.BaseColor;
	Primitive.MeshId      = Mesh.MeshId;
	// Pure passthrough: the renderer decides what an INVALID handle means (its 1x1 white fallback), so
	// this module never guesses at a texture policy.
	Primitive.AlbedoTexture = Mesh.AlbedoTexture;
	// Stage 3 / 3A: the rest of the PHYSICAL surface travels with the primitive, field for field and with
	// no policy applied -- the render side owns the interpretation (invalid == geometric normal / scalar
	// roughness), exactly like the albedo handle above.
	Primitive.NormalTexture = Mesh.NormalTexture;
	Primitive.OrmTexture    = Mesh.OrmTexture;
	Primitive.Roughness     = Mesh.Roughness;
	Primitive.Metallic      = Mesh.Metallic;
	Primitive.EmissiveColor = Mesh.EmissiveColor;
	Primitive.bCastShadow   = Mesh.bCastShadow;
	// Stage 3 / 3A-2: the SHADING MODEL surface travels with the primitive too. Still a pure passthrough
	// (a plain number / float / vector): this module never decides which model a material has, it only
	// refuses to DROP the answer the converter already knew.
	Primitive.ShadingModelType       = Mesh.ShadingModelType;
	Primitive.BlendModeType          = Mesh.BlendModeType;
	Primitive.AlphaCutoff            = Mesh.AlphaCutoff;
	Primitive.ShadowTint             = Mesh.ShadowTint;
	Primitive.DirectLightScale       = Mesh.DirectLightScale;
	Primitive.ShadowDirectLightScale = Mesh.ShadowDirectLightScale;
	Primitive.ToonRampHardness       = Mesh.ToonRampHardness;
	Primitive.UvTiling               = Mesh.UvTiling;
	// Stage 3 / 3A-3: the emissive map, same pure passthrough (the render side decides what an INVALID
	// handle means). Without this line an imported level's emissive materials would reach the renderer as
	// an all-zero factor -- i.e. as black lamps.
	Primitive.EmissiveTexture        = Mesh.EmissiveTexture;
	// Gap #1 / 1.2: the sRGB transfer flags + the two-sided bit, same pure passthrough. The renderer
	// decides what they mean (skip its own `pow(2.2)` decode / flip the normal on a back face).
	Primitive.bAlbedoSrgb            = Mesh.bAlbedoSrgb;
	Primitive.bEmissiveSrgb          = Mesh.bEmissiveSrgb;
	Primitive.bTwoSided              = Mesh.bTwoSided;
	// Gap #1 / 1.3: the REAL `IMaterialService` instance identity, so a material-aware renderer can
	// consume it without re-resolving anything.
	Primitive.PrimaryMaterialInstanceId = Mesh.PrimaryMaterialInstanceId;
	// ── Wave 2 / E3: the GENERIC VERTEX-SLOT bindings + the TOON RAMP LUT ────────────────────────────
	//
	// Same pure passthrough as every surface channel above, and the same "never drop what the importer
	// already knew" rule. These four fields are what turn a baked `COLOR_0` semantic mask from "an RGB
	// vertex tint multiplied into the albedo" into what it really is: the manifest's `vertexTintSlot`
	// decides, and its native default is `0xFF` ("this material reads no tint slot").
	Primitive.RampTexture           = Mesh.RampTexture;
	Primitive.bRampSrgb             = Mesh.bRampSrgb;
	Primitive.VertexTintSlot        = Mesh.VertexTintSlot;
	Primitive.TangentSlot           = Mesh.TangentSlot;
	Primitive.OutlineNormalSlot     = Mesh.OutlineNormalSlot;
}

/// @brief Bakes every VISIBLE mesh chunk into precomputed model matrices.
///
/// The OBJECT MATRIX rule of a static mesh is the authored local TRS composed once, on the game side:
/// `FTransformComponent` is the entity's placement and this module never re-derives a hierarchy (there
/// is no hierarchy resolver in this build -- a project that wants parented transforms composes them into
/// the child's own transform when it authors the entity).
void WritePrimitives(Maho::FRenderSceneSnapshot& Snapshot,
	const std::vector<Maho::FEntityChunkView>& MeshChunks)
{
	std::size_t Total = 0;
	for (const Maho::FEntityChunkView& Chunk : MeshChunks)
	{
		Total += Chunk.EntityCount;
	}
	Snapshot.Primitives.reserve(Total);

	for (const Maho::FEntityChunkView& Chunk : MeshChunks)
	{
		const Maho::TReadSpan<Maho::FTransformComponent> Transforms =
			Chunk.ReadColumn<Maho::FTransformComponent>();
		const Maho::TReadSpan<Maho::FMeshRenderComponent> Meshes =
			Chunk.ReadColumn<Maho::FMeshRenderComponent>();

		for (std::size_t Row = 0; Row < Chunk.EntityCount; ++Row)
		{
			if (!Meshes[Row].bVisible)
			{
				continue;
			}

			Maho::FRenderPrimitive Primitive;
			Primitive.ObjectMatrix = Maho::FMat4::MakeTRS(Transforms[Row].Position,
				Transforms[Row].RotationEuler, Transforms[Row].Scale);
			Primitive.EntityIndex  = Chunk.Entities[Row].Index;
			Primitive.Flags        = 1u; // bit 0 == visible (only visible meshes reach the snapshot)
			CopyMeshSurface(Meshes[Row], Primitive);
			Snapshot.Primitives.push_back(Primitive);
		}
	}
}

/// @brief Picks the primary camera (falling back to any other camera), as a pure value.
[[nodiscard]] FBakedCamera SelectCamera(const std::vector<Maho::FEntityChunkView>& CameraChunks)
{
	FBakedCamera Chosen;
	for (int Pass = 0; Pass < 2 && !Chosen.bFound; ++Pass)
	{
		const bool bPrimaryOnly = (Pass == 0);
		for (const Maho::FEntityChunkView& Chunk : CameraChunks)
		{
			const Maho::TReadSpan<Maho::FTransformComponent> Transforms =
				Chunk.ReadColumn<Maho::FTransformComponent>();
			const Maho::TReadSpan<Maho::FCameraComponent> Cameras =
				Chunk.ReadColumn<Maho::FCameraComponent>();

			for (std::size_t Row = 0; Row < Chunk.EntityCount; ++Row)
			{
				if (bPrimaryOnly && !Cameras[Row].bPrimary)
				{
					continue;
				}
				Chosen.bFound    = true;
				Chosen.Transform = Transforms[Row];
				Chosen.Camera    = Cameras[Row];
				break;
			}
			if (Chosen.bFound)
			{
				break;
			}
		}
	}
	return Chosen;
}

/// @brief Bakes the chosen camera's view matrix + optics into the snapshot.
void WriteCamera(Maho::FRenderSceneSnapshot& Snapshot,
	const std::vector<Maho::FEntityChunkView>& CameraChunks)
{
	const FBakedCamera Chosen = SelectCamera(CameraChunks);
	if (!Chosen.bFound)
	{
		return; // keep the default camera
	}

	Maho::FRenderCamera& Target = Snapshot.Camera;
	Target.ViewMatrix  = Maho::FMat4::LookAt(
		Chosen.Transform.Position, Chosen.Camera.Target, Chosen.Camera.Up);
	Target.Position    = Chosen.Transform.Position;
	Target.FovYRadians = Chosen.Camera.FovYRadians;
	Target.NearZ       = Chosen.Camera.NearZ;
	Target.FarZ        = Chosen.Camera.FarZ;
}

/// @brief `IGameWorldSystem` that publishes an immutable scene snapshot in the PostSimulation phase.
class FSceneMirrorPublishSystem final : public Maho::IGameWorldSystem
{
public:
	using FSnapshotChannel = std::atomic<std::shared_ptr<const Maho::FRenderSceneSnapshot>>;

	explicit FSceneMirrorPublishSystem(FSnapshotChannel& InChannel) noexcept
		: Channel(&InChannel)
	{
	}

	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "SceneMirror.PublishSystem";
	}

	/// @brief Runs AFTER every Simulation system, so it sees this frame's transforms (never the last).
	[[nodiscard]] Maho::EGameWorldSystemPhase GetPhase() const noexcept override
	{
		return Maho::EGameWorldSystemPhase::PostSimulation;
	}

	void RegisterTasks(Maho::FTaskSystem& Tasks, Maho::IGameWorld& World,
		const Maho::FFrameAdvance& Adv, double Dt) override
	{
		(void)Dt;

		// The ACTIVE container of this frame: a `SetActiveRegistry` switch is followed automatically.
		Maho::IECSRegistry* const Registry = World.GetRegistry();
		if (Registry == nullptr)
		{
			return;
		}

		// Serial setup: collect this frame's chunk lists (the query cache makes this O(archetypes)).
		auto MeshChunks   = std::make_shared<std::vector<Maho::FEntityChunkView>>();
		auto CameraChunks = std::make_shared<std::vector<Maho::FEntityChunkView>>();
		Registry->Query().WithAll<Maho::FTransformComponent, Maho::FMeshRenderComponent>()
			.CollectChunks(*MeshChunks);
		Registry->Query().WithAll<Maho::FTransformComponent, Maho::FCameraComponent>()
			.CollectChunks(*CameraChunks);

		std::uint8_t* const TransformToken =
			Registry->GetComponentLedgerToken<Maho::FTransformComponent>();
		std::uint8_t* const MeshToken =
			Registry->GetComponentLedgerToken<Maho::FMeshRenderComponent>();
		std::uint8_t* const CameraToken =
			Registry->GetComponentLedgerToken<Maho::FCameraComponent>();
		FSnapshotChannel* const SnapshotChannel = Channel;
		const std::uint64_t     FrameNumber     = Adv.Frame;

		(void)Tasks.AddTask("SceneMirror.PublishSnapshot",
			[MeshChunks, CameraChunks, TransformToken, MeshToken, CameraToken, SnapshotChannel,
				FrameNumber](Maho::FTaskBuilder& Builder)
			{
				// Reading the component tokens orders this task AFTER every parallel write of those
				// components; writing the channel serializes publication across in-flight frames.
				if (TransformToken != nullptr)
				{
					(void)Builder.Read(*TransformToken);
				}
				if (MeshToken != nullptr)
				{
					(void)Builder.Read(*MeshToken);
				}
				if (CameraToken != nullptr)
				{
					(void)Builder.Read(*CameraToken);
				}
				const auto ChannelHandle = Builder.Write(*SnapshotChannel);

				return [MeshChunks, CameraChunks, ChannelHandle, FrameNumber]()
				{
					auto Snapshot = std::make_shared<Maho::FRenderSceneSnapshot>();
					Snapshot->FrameNumber = FrameNumber;

					WriteCamera(*Snapshot, *CameraChunks);
					WritePrimitives(*Snapshot, *MeshChunks);

					ChannelHandle.Get().store(std::move(Snapshot), std::memory_order_release);
				};
			});
	}

private:
	FSnapshotChannel* Channel = nullptr;
};

/// @brief The anonymous `SceneMirror` module: `IModule` + the `ISceneMirror` channel.
class FSceneMirrorModule final : public Maho::IModule, public Maho::ISceneMirror
{
public:
	FSceneMirrorModule() = default;

	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override
	{
		if (!Context.Services.Register<Maho::ISceneMirror>(static_cast<Maho::ISceneMirror*>(this)))
		{
			Maho::ReportError("SceneMirror: failed to register the ISceneMirror service");
			return false;
		}

		Maho::IGameWorld* World = Maho::GetGameWorld();
		if (World == nullptr)
		{
			Maho::ReportError("SceneMirror: IGameWorld is absent (GameWorld must be installed first)");
			Context.Services.Unregister<Maho::ISceneMirror>(static_cast<Maho::ISceneMirror*>(this));
			return false;
		}

		if (!World->RegisterSystem(&Publisher))
		{
			Maho::ReportError("SceneMirror: the world rejected the snapshot publish system");
			Context.Services.Unregister<Maho::ISceneMirror>(static_cast<Maho::ISceneMirror*>(this));
			return false;
		}

		WorldRef = World;
		MAHO_LOG_INFO("SceneMirror", "registered snapshot publisher (phase=PostSimulation, systems={})",
			World->GetSystemCount());
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		if (WorldRef != nullptr)
		{
			(void)WorldRef->UnregisterSystem(&Publisher);
			WorldRef = nullptr;
		}

		Context.Services.Unregister<Maho::ISceneMirror>(static_cast<Maho::ISceneMirror*>(this));
		LatestSnapshot.store(std::shared_ptr<const Maho::FRenderSceneSnapshot>{},
			std::memory_order_release);
	}

	// ── ISceneMirror ───────────────────────────────────────────────────────────────────────

	void PublishSnapshot(std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot) override
	{
		LatestSnapshot.store(std::move(Snapshot), std::memory_order_release);
	}

	[[nodiscard]] std::shared_ptr<const Maho::FRenderSceneSnapshot> AcquireLatestSnapshot() const
		noexcept override
	{
		return LatestSnapshot.load(std::memory_order_acquire);
	}

	// ── ISceneMirror: the physical environment ────────────────────────────────────────────────

	void SetEnvironment(const Maho::FRenderSceneEnvironment& Environment) override
	{
		const std::lock_guard Lock(EnvironmentMutex);
		SceneEnvironment = Environment;
	}

	[[nodiscard]] Maho::FRenderSceneEnvironment GetEnvironment() const override
	{
		const std::lock_guard Lock(EnvironmentMutex);
		return SceneEnvironment;
	}

private:
	/// @brief Atomic immutable snapshot channel (lock-free publish / acquire, zero tearing).
	std::atomic<std::shared_ptr<const Maho::FRenderSceneSnapshot>> LatestSnapshot{
		std::shared_ptr<const Maho::FRenderSceneSnapshot>{} };

	/// @brief Guards the environment value (a game thread publishes, a render thread reads).
	mutable std::mutex            EnvironmentMutex;
	Maho::FRenderSceneEnvironment SceneEnvironment{};

	FSceneMirrorPublishSystem Publisher{ LatestSnapshot };
	Maho::IGameWorld*         WorldRef = nullptr;
};

} // namespace

static constexpr const char* KSceneMirrorDependencies[] = { "GameWorld", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(FSceneMirrorModule, "SceneMirror", KSceneMirrorDependencies)
