/// @file
/// @brief Anonymous `SceneMirror.dll`: registers the `ISceneMirror` channel and one `IGameWorldSystem`
///        that BAKES the immutable `FRenderSceneSnapshot` from the ECS chunks.
///
/// Why this is a separate DLL (M3 Step 3.0, re-pointed at `GameWorld` in M4 Step 4.3):
///   - `Plugins/World/ECS` must stay 100% generic (zero `Math` / `SceneMirror` / business component) and
///     `GameWorld.dll` must stay free of render knowledge, so the Game -> Render translation cannot
///     live inside either of them;
///   - the publish system runs in `EGameWorldSystemPhase::PostSimulation`, so regardless of the plugin
///     install order it ALWAYS observes the transforms that the simulation systems wrote THIS frame
///     (no one-frame lag), while still being ordered by the host's `FMemoryAccessLedger`;
///   - it reads `World.GetRegistry()`, i.e. whatever container `GameWorld` has ACTIVE this frame --
///     switching worlds (`SetActiveRegistry`) therefore re-points the mirror with zero extra wiring.
///
/// Wave B2b-2 adds the SKINNED half: an entity that carries `FSkeletalMeshComponent` +
/// `FWorldTransformComponent` becomes ONE primitive that names its `ISkeletalRuntime` instance instead of
/// a `MeshId`, and it is removed from the static sweep so a character can never be drawn twice. The
/// instance identity comes from `ISkeletalWorldBridge::FindInstance`, resolved ANONYMOUSLY
/// (`Maho::GetSkeletalWorldBridge()`), so this DLL keeps its import table and a process without
/// `SkeletalRuntime.dll` simply publishes no skinned primitive.
///
/// Dependency red line: `Dependencies = { "GameWorld", "Log" }` (runtime install order only) and the
/// build links nothing but header-only interface targets (`GameWorld.Interfaces` / `ECS.Interfaces` /
/// `Components` / `Math` / `Log.Interfaces` / `SkeletalRuntime.Interfaces` / `Render.Interfaces`), so
/// `dumpbin /DEPENDENTS SceneMirror.dll` shows MahoCore + CRT/KERNEL32 only.

#include <Components/StandardComponents.h>
#include <Core/Module/Module.h>
#include <ECS/EntityQuery.h>
#include <GameWorld/IGameWorld.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <SceneMirror/ISceneMirror.h>
#include <SkeletalRuntime/ISkeletalRuntime.h>
#include <SkeletalRuntime/ISkeletalWorldBridge.h>

#include <algorithm>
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
	bool                bFound = false;
	Maho::FTransformComponent Transform{};
	Maho::FCameraComponent    Camera{};
};

/// @brief Copies the whole PHYSICAL surface of a `FMeshRenderComponent` onto a primitive.
///
/// ONE function for BOTH sweeps (the static mesh one and the Wave B2b-2 skinned one) on purpose: a
/// skinned character must shade exactly like a static mesh with the same material, and a second copy of
/// these assignments is how the two paths silently drift apart (one of them losing `bTwoSided`, say).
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
	// handle means). Without this line the imported level's 62 emissive materials would keep reaching the
	// renderer as an all-zero factor -- i.e. as black lamps.
	Primitive.EmissiveTexture        = Mesh.EmissiveTexture;
	// Gap #1 / 1.2: the sRGB transfer flags + the two-sided bit, same pure passthrough. The renderer
	// decides what they mean (skip its own `pow(2.2)` decode / flip the normal on a back face); this
	// module only refuses to DROP the answer the importer already knew.
	Primitive.bAlbedoSrgb            = Mesh.bAlbedoSrgb;
	Primitive.bEmissiveSrgb          = Mesh.bEmissiveSrgb;
	Primitive.bTwoSided              = Mesh.bTwoSided;
	// Gap #1 / 1.3: the REAL `IMaterialService` instance identity, so the mesh feature can publish it to
	// `SurfaceCache` and `GPUDriven` without re-resolving anything.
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

/// @brief The entity indices of every entity that carries `FSkeletalMeshComponent`, sorted and unique.
///
/// The static sweep consults this so an entity that is bone-driven produces exactly ONE primitive (§11.2:
/// otherwise the character is drawn twice and z-fights with itself). `FEntity::Index` alone is the key
/// because one live registry cannot hold two entities with the same index -- the generation guards a
/// STALE handle, never a live duplicate.
void CollectSkeletalEntityIndices(const std::vector<Maho::FEntityChunkView>& SkeletalChunks,
	std::vector<std::uint32_t>& OutIndices)
{
	OutIndices.clear();
	std::size_t Total = 0;
	for (const Maho::FEntityChunkView& Chunk : SkeletalChunks)
	{
		Total += Chunk.EntityCount;
	}
	OutIndices.reserve(Total);
	for (const Maho::FEntityChunkView& Chunk : SkeletalChunks)
	{
		for (std::size_t Row = 0; Row < Chunk.EntityCount; ++Row)
		{
			OutIndices.push_back(Chunk.Entities[Row].Index);
		}
	}
	std::sort(OutIndices.begin(), OutIndices.end());
	OutIndices.erase(std::unique(OutIndices.begin(), OutIndices.end()), OutIndices.end());
}

/// @brief A skeletal entity's optional `FMeshRenderComponent` (its MATERIAL source), by entity index.
struct FSkeletalMaterialRow
{
	std::uint32_t              EntityIndex = 0;
	Maho::FMeshRenderComponent Mesh{};
};

/// @brief Bakes every VISIBLE mesh chunk into precomputed model matrices.
///
/// @param SkeletalIndices the (sorted) entity indices the SKINNED sweep owns; such an entity is recorded
///        into `OutSkeletalMaterials` and then SKIPPED, so it can never also become a static primitive.
/// @param OutSkeletalMaterials the material half of a skipped skeletal entity (when it had one).
///
/// Wave C1 (§12.3): the OBJECT MATRIX rule of a static mesh is now "the RESOLVED world if the entity has
/// one, else the authored local TRS". A prop hung on a bone socket (a weapon in a hand) is a static mesh
/// whose world matrix can only be produced by the bridge -- `FTransformComponent` is its AUTHORING data
/// and would pin the gun at the origin -- so the resolved `FWorldTransformComponent::World` is used
/// verbatim (never multiplied by the local TRS again: it already IS a world matrix).
///
/// The rule is per ARCHETYPE (a chunk either owns the column or it does not, which is exactly "does this
/// entity have the component"), so an entity without `FWorldTransformComponent` follows the ORIGINAL
/// `FTransformComponent` composition byte for byte -- the existing scenes are unaffected by construction,
/// not by a flag.
void WritePrimitives(Maho::FRenderSceneSnapshot& Snapshot,
	const std::vector<Maho::FEntityChunkView>& MeshChunks,
	const std::vector<std::uint32_t>& SkeletalIndices,
	std::vector<FSkeletalMaterialRow>& OutSkeletalMaterials)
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
		// Empty (size 0) when this archetype has no resolved world at all -- `ReadColumn` answers an
		// empty span for a column the chunk does not own, so no second query is needed.
		const Maho::TReadSpan<Maho::FWorldTransformComponent> Worlds =
			Chunk.ReadColumn<Maho::FWorldTransformComponent>();
		const bool bHasResolvedWorld = Worlds.size() == static_cast<std::size_t>(Chunk.EntityCount);

		for (std::size_t Row = 0; Row < Chunk.EntityCount; ++Row)
		{
			// ── Wave B2b-2: a bone-driven entity belongs to the SKINNED sweep, never to this one ──────
			// Tested BEFORE the visibility check on purpose: the material row is captured whatever the
			// character's visibility is, and visibility is decided ONCE, by the entity's own
			// `FSkeletalMeshComponent::bVisible` (a stale `FMeshRenderComponent::bVisible` must not be
			// able to resurrect a hidden character).
			const std::uint32_t EntityIndex = Chunk.Entities[Row].Index;
			if (std::binary_search(SkeletalIndices.begin(), SkeletalIndices.end(), EntityIndex))
			{
				OutSkeletalMaterials.push_back(FSkeletalMaterialRow{ EntityIndex, Meshes[Row] });
				continue;
			}

			if (!Meshes[Row].bVisible)
			{
				continue;
			}

			Maho::FRenderPrimitive Primitive;
			// Wave C1 (§12.3): the bridge's resolved world wins; a socket-hung prop only exists there.
			Primitive.ObjectMatrix = bHasResolvedWorld
				? Worlds[Row].World
				: Maho::FMat4::MakeTRS(Transforms[Row].Position, Transforms[Row].RotationEuler,
					Transforms[Row].Scale);
			Primitive.EntityIndex = EntityIndex;
			Primitive.Flags       = 1u; // bit 0 == visible (only visible meshes reach the snapshot)
			CopyMeshSurface(Meshes[Row], Primitive);
			Snapshot.Primitives.push_back(Primitive);
		}
	}
}

/// @brief Bakes one primitive per VISIBLE, bone-driven entity (Wave B2b-2, §11.2).
///
/// The published order is: every static primitive first, then this sweep, and within the sweep strictly
/// ascending entity index -- the SAME total order `ISkeletalWorldBridge` ticks in, so two runs over the
/// same world publish the same bytes and the renderer's index-aligned `memcmp` change detector keeps
/// working.
///
/// Two fields are deliberately NOT the static ones: `ObjectMatrix` comes from
/// `FWorldTransformComponent` (the RESOLVED world of this frame; `FTransformComponent` is authored LOCAL
/// data) and `MeshId` stays `KInvalidMeshId` because the renderer owns the dynamic mesh window (§11.3).
///
/// A skeletal entity with no live runtime instance is SKIPPED, not published as a bind-pose primitive:
/// `FindInstance` answering `false` means the asset is not registered (or the instance create was
/// refused), and drawing a T-posed stand-in would hide exactly that defect.
///
/// @param OutWithoutInstance counts the entities skipped for "no runtime instance" (diagnostics only).
void WriteSkeletalPrimitives(Maho::FRenderSceneSnapshot& Snapshot,
	const std::vector<Maho::FEntityChunkView>& SkeletalChunks,
	const std::vector<FSkeletalMaterialRow>& SkeletalMaterials,
	const Maho::ISkeletalWorldBridge& Bridge, std::size_t& OutWithoutInstance)
{
	OutWithoutInstance = 0;

	/// @brief One bone-driven entity as THIS frame sees it (a plain value, no chunk pointer kept).
	struct FRow
	{
		Maho::FEntity                  Entity{};
		Maho::FWorldTransformComponent World{};
		Maho::FSkeletalMeshComponent   Skeletal{};
	};

	std::vector<FRow> Rows;
	std::size_t       Total = 0;
	for (const Maho::FEntityChunkView& Chunk : SkeletalChunks)
	{
		Total += Chunk.EntityCount;
	}
	Rows.reserve(Total);
	for (const Maho::FEntityChunkView& Chunk : SkeletalChunks)
	{
		const Maho::TReadSpan<Maho::FWorldTransformComponent> Worlds =
			Chunk.ReadColumn<Maho::FWorldTransformComponent>();
		const Maho::TReadSpan<Maho::FSkeletalMeshComponent> Skeletals =
			Chunk.ReadColumn<Maho::FSkeletalMeshComponent>();
		for (std::size_t Row = 0; Row < Chunk.EntityCount; ++Row)
		{
			Rows.push_back(FRow{ Chunk.Entities[Row], Worlds[Row], Skeletals[Row] });
		}
	}
	std::sort(Rows.begin(), Rows.end(), [](const FRow& Left, const FRow& Right)
		{
			return (Left.Entity.Index != Right.Entity.Index)
				? (Left.Entity.Index < Right.Entity.Index)
				: (Left.Entity.Generation < Right.Entity.Generation);
		});

	Snapshot.Primitives.reserve(Snapshot.Primitives.size() + Rows.size());

	for (const FRow& Row : Rows)
	{
		if (!Row.Skeletal.bVisible)
		{
			continue;
		}

		Maho::FSkeletalInstanceHandle Instance{};
		if (!Bridge.FindInstance(Row.Entity, Instance))
		{
			++OutWithoutInstance;
			continue;
		}

		Maho::FRenderPrimitive Primitive;
		// The RESOLVED world matrix of this frame. `FTransformComponent` is the authored LOCAL data and
		// would put every child of a hierarchy at the origin.
		Primitive.ObjectMatrix = Row.World.World;
		Primitive.EntityIndex  = Row.Entity.Index;
		Primitive.Flags        = 1u; // bit 0 == visible (only visible characters reach the snapshot)
		// `BaseColor` keeps its default `(1,1,1,1)`: a character's colour is its MATERIAL, and a tint
		// baked in here would be multiplied in twice.
		Primitive.MeshId       = Maho::KInvalidMeshId; // the renderer owns the dynamic mesh window
		// Wave B2b-2: the ONE marker that says "this primitive is skinned" (§11.1: no flag bit).
		Primitive.SkinnedInstanceIndex      = Instance.Index;
		Primitive.SkinnedInstanceGeneration = Instance.Generation;

		// The material half: a bone-driven entity that ALSO carries `FMeshRenderComponent` shades with
		// that surface (the component is the authoring source of truth); an entity that carries only
		// `FSkeletalMeshComponent` keeps the neutral defaults.
		const auto MaterialIt = std::lower_bound(SkeletalMaterials.begin(), SkeletalMaterials.end(),
			Row.Entity.Index, [](const FSkeletalMaterialRow& Candidate, std::uint32_t Index)
			{ return Candidate.EntityIndex < Index; });
		if (MaterialIt != SkeletalMaterials.end() && MaterialIt->EntityIndex == Row.Entity.Index)
		{
			CopyMeshSurface(MaterialIt->Mesh, Primitive);
			// `CopyMeshSurface` copied the STATIC mesh id as well: a skinned primitive must never name
			// one, or the renderer would draw the bind-pose static mesh on top of the dynamic one.
			Primitive.MeshId = Maho::KInvalidMeshId;
		}

		Snapshot.Primitives.push_back(Primitive);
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
		auto MeshChunks     = std::make_shared<std::vector<Maho::FEntityChunkView>>();
		auto CameraChunks   = std::make_shared<std::vector<Maho::FEntityChunkView>>();
		// Wave B2b-2: the bone-driven entities, as TWO views of the same fact:
		//   * `SkeletalOwnedChunks` (WithAll<FSkeletalMeshComponent> ALONE) is the SKIP SET of the static
		//     sweep. It must be the naked component, not the (component + world) pair, because an entity
		//     the bridge has not resolved yet has no world component -- and it must STILL never be drawn as
		//     a static bind-pose mesh (§11.2: exactly one primitive per skeletal entity).
		//   * `SkeletalChunks` (component + `FWorldTransformComponent`) is what the skinned sweep can
		//     actually bake: `ObjectMatrix` is this frame's RESOLVED world, written by the bridge.
		auto SkeletalOwnedChunks = std::make_shared<std::vector<Maho::FEntityChunkView>>();
		auto SkeletalChunks      = std::make_shared<std::vector<Maho::FEntityChunkView>>();
		Registry->Query().WithAll<Maho::FTransformComponent, Maho::FMeshRenderComponent>()
			.CollectChunks(*MeshChunks);
		Registry->Query().WithAll<Maho::FTransformComponent, Maho::FCameraComponent>()
			.CollectChunks(*CameraChunks);
		Registry->Query().WithAll<Maho::FSkeletalMeshComponent>().CollectChunks(*SkeletalOwnedChunks);
		Registry->Query().WithAll<Maho::FSkeletalMeshComponent, Maho::FWorldTransformComponent>()
			.CollectChunks(*SkeletalChunks);

		std::uint8_t* const TransformToken =
			Registry->GetComponentLedgerToken<Maho::FTransformComponent>();
		std::uint8_t* const MeshToken =
			Registry->GetComponentLedgerToken<Maho::FMeshRenderComponent>();
		std::uint8_t* const CameraToken =
			Registry->GetComponentLedgerToken<Maho::FCameraComponent>();
		// The two Wave B2b-2 components: read (not written) by the publish task, so the ledger orders it
		// after whichever system produced this frame's skeleton / world state.
		std::uint8_t* const WorldTransformToken =
			Registry->GetComponentLedgerToken<Maho::FWorldTransformComponent>();
		std::uint8_t* const SkeletalToken =
			Registry->GetComponentLedgerToken<Maho::FSkeletalMeshComponent>();
		FSnapshotChannel* const SnapshotChannel = Channel;
		const std::uint64_t     FrameNumber     = Adv.Frame;

		(void)Tasks.AddTask("SceneMirror.PublishSnapshot",
			[MeshChunks, CameraChunks, SkeletalOwnedChunks, SkeletalChunks, TransformToken, MeshToken,
				CameraToken, WorldTransformToken, SkeletalToken, SnapshotChannel, FrameNumber](
				Maho::FTaskBuilder& Builder)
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
				if (WorldTransformToken != nullptr)
				{
					(void)Builder.Read(*WorldTransformToken);
				}
				if (SkeletalToken != nullptr)
				{
					(void)Builder.Read(*SkeletalToken);
				}
				const auto ChannelHandle = Builder.Write(*SnapshotChannel);

				return [MeshChunks, CameraChunks, SkeletalOwnedChunks, SkeletalChunks, ChannelHandle,
					FrameNumber]()
				{
					auto Snapshot = std::make_shared<Maho::FRenderSceneSnapshot>();
					Snapshot->FrameNumber = FrameNumber;

					WriteCamera(*Snapshot, *CameraChunks);

					std::vector<std::uint32_t>     SkeletalIndices;
					std::vector<FSkeletalMaterialRow> SkeletalMaterials;
					CollectSkeletalEntityIndices(*SkeletalOwnedChunks, SkeletalIndices);
					SkeletalMaterials.reserve(SkeletalIndices.size());
					WritePrimitives(*Snapshot, *MeshChunks, SkeletalIndices, SkeletalMaterials);
					std::sort(SkeletalMaterials.begin(), SkeletalMaterials.end(),
						[](const FSkeletalMaterialRow& Left, const FSkeletalMaterialRow& Right)
						{ return Left.EntityIndex < Right.EntityIndex; });

					// Wave B2b-2: the skinned sweep. The bridge is resolved ANONYMOUSLY every frame (a
					// hot-plugged `SkeletalRuntime.dll` is picked up, and its absence is an empty sweep,
					// not a dangling pointer).
					if (!SkeletalChunks->empty())
					{
						if (const Maho::ISkeletalWorldBridge* const Bridge =
								Maho::GetSkeletalWorldBridge();
							Bridge != nullptr)
						{
							std::size_t WithoutInstance = 0;
							WriteSkeletalPrimitives(*Snapshot, *SkeletalChunks, SkeletalMaterials,
								*Bridge, WithoutInstance);
						}
					}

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
	mutable std::mutex          EnvironmentMutex;
	Maho::FRenderSceneEnvironment SceneEnvironment{};

	FSceneMirrorPublishSystem Publisher{ LatestSnapshot };
	Maho::IGameWorld*         WorldRef = nullptr;
};

} // namespace

static constexpr const char* KSceneMirrorDependencies[] = { "GameWorld", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(FSceneMirrorModule, "SceneMirror", KSceneMirrorDependencies)