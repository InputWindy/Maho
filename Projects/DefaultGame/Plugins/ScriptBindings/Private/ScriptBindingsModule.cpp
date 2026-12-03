/// @file
/// @brief Anonymous `ScriptBindings.dll`: the game-side script control surface, published purely through
///        `IScriptService::RegisterNativeFunction`.
///
/// **This translation unit contains no `<lua.h>`, no `<sol/sol.hpp>` and no VM type of any kind.** Every
/// function below is an `FScriptNativeFn` over the language-agnostic `FScriptValue` value ABI, which is
/// what makes the same `World.*` / `Input.*` / `Physics.*` / `UI.*` API reachable from any backend the
/// `Script` host ever grows.
///
/// Five design decisions that are load-bearing:
///   1. **Fail-soft on a missing capability.** `GameWorld`, `Physics`, `UI` and `Platform` are resolved
///      through the service registry at CALL time, so this plugin installs in a Script-only process and
///      every function answers `Nil` / `false` instead of dereferencing a null service.
///   2. **Fail-soft on a malformed argument.** Every reader goes through `FScriptValue::AsNumber` /
///      `AsInt` / `AsString`, which have a defined answer for every type tag, and every packed handle is
///      re-validated by the owning service (`IsAlive`, `RemoveStaticBox`, ...). A script cannot crash the
///      host by passing a string where a number belongs.
///   3. **Zero-allocation result caches.** `Physics.Raycast` / `Physics.MoveCapsule` park their result in
///      a module-local `LastHit` / `LastMove`; the `Physics.Hit*` / `Physics.Move*` getters read it, so an
///      FPS script that raycasts every frame allocates nothing.
///   4. **A rising-edge input model.** `UpdateInputSnapshot` folds the frame's events into a key/mouse
///      down-set plus a per-frame pressed-set, which is exactly the `IsKeyDown` / `WasKeyPressed` pair a
///      controller script needs (the snapshot's own `Events` array is not consumable by index from Lua).
///   5. **A HUD is a value tree.** `UI.BeginView` ... `UI.EndView` builds `FUINode`s and publishes them
///      through `IUIService::UpdateViewTree`; no ImGui type, no draw call and no GPU handle ever appears
///      here -- the translator plugin owns all of that.
#include <Components/StandardComponents.h>
#include <Core/Module/Module.h>
#include <ECS/IECS.h>
#include <GameWorld/IGameWorld.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <Physics/IPhysics.h>
#include <Platform/IPlatform.h>
#include <Script/IScript.h>
#include <ScriptBindings/IScriptBindings.h>
#include <UI/IUI.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{

using Maho::ESurfaceType;
using Maho::FCameraComponent;
using Maho::FCapsuleMoveResult;
using Maho::FEntity;
using Maho::FMeshRenderComponent;
using Maho::FPhysicsBoxDesc;
using Maho::FPhysicsBoxHandle;
using Maho::FRaycastHit;
using Maho::FScriptValue;
using Maho::FTransformComponent;
using Maho::FVec3;
using Maho::FVec4;

/// @brief The `Module.Table` names this plugin publishes (also the names `UnbindAll` withdraws).
constexpr const char* KBoundModules[] = { "World", "Input", "Physics", "UI", "Log", "Time" };

// ── argument readers (defined for EVERY value type, so a bad argument can never crash) ───────────

[[nodiscard]] double ArgNumber(std::span<const FScriptValue> Args, std::size_t Index,
	double Default = 0.0) noexcept
{
	return (Index < Args.size()) ? Args[Index].AsNumber(Default) : Default;
}

[[nodiscard]] float ArgFloat(std::span<const FScriptValue> Args, std::size_t Index,
	float Default = 0.0f) noexcept
{
	return static_cast<float>(ArgNumber(Args, Index, static_cast<double>(Default)));
}

[[nodiscard]] std::int64_t ArgInt(std::span<const FScriptValue> Args, std::size_t Index,
	std::int64_t Default = 0) noexcept
{
	return (Index < Args.size()) ? Args[Index].AsInt(Default) : Default;
}

[[nodiscard]] std::uint32_t ArgU32(std::span<const FScriptValue> Args, std::size_t Index,
	std::uint32_t Default = 0) noexcept
{
	return static_cast<std::uint32_t>(ArgInt(Args, Index, static_cast<std::int64_t>(Default)));
}

[[nodiscard]] bool ArgBool(std::span<const FScriptValue> Args, std::size_t Index,
	bool bDefault = false) noexcept
{
	return (Index < Args.size()) ? Args[Index].AsBool(bDefault) : bDefault;
}

[[nodiscard]] std::string ArgString(std::span<const FScriptValue> Args, std::size_t Index)
{
	return (Index < Args.size()) ? std::string(Args[Index].AsString()) : std::string{};
}

// ── value builders ──────────────────────────────────────────────────────────────────────────────

[[nodiscard]] FScriptValue MakeNumber(float Value) noexcept
{
	return FScriptValue::MakeDouble(static_cast<double>(Value));
}

[[nodiscard]] FScriptValue MakeCount(std::size_t Value) noexcept
{
	return FScriptValue::MakeInt(static_cast<std::int64_t>(Value));
}

// ── packed 64-bit handles (`(Generation << 32) | Index`, exactly as the plan specifies) ─────────

[[nodiscard]] std::int64_t PackEntity(const FEntity& Entity) noexcept
{
	return static_cast<std::int64_t>((static_cast<std::uint64_t>(Entity.Generation) << 32)
		| static_cast<std::uint64_t>(Entity.Index));
}

[[nodiscard]] FEntity UnpackEntity(std::span<const FScriptValue> Args, std::size_t Index) noexcept
{
	FEntity Entity;
	if (Index >= Args.size())
	{
		return Entity;
	}
	const std::uint64_t Packed = static_cast<std::uint64_t>(Args[Index].AsInt());
	Entity.Index      = static_cast<std::uint32_t>(Packed & 0xFFFFFFFFull);
	Entity.Generation = static_cast<std::uint32_t>(Packed >> 32);
	return Entity;
}

[[nodiscard]] std::int64_t PackBox(const FPhysicsBoxHandle& Handle) noexcept
{
	return static_cast<std::int64_t>((static_cast<std::uint64_t>(Handle.Generation) << 32)
		| static_cast<std::uint64_t>(Handle.Index));
}

[[nodiscard]] FPhysicsBoxHandle UnpackBox(std::span<const FScriptValue> Args, std::size_t Index) noexcept
{
	FPhysicsBoxHandle Handle;
	if (Index >= Args.size())
	{
		return Handle;
	}
	const std::uint64_t Packed = static_cast<std::uint64_t>(Args[Index].AsInt());
	Handle.Index      = static_cast<std::uint32_t>(Packed & 0xFFFFFFFFull);
	Handle.Generation = static_cast<std::uint32_t>(Packed >> 32);
	return Handle;
}

// ── capability accessors (all optional: a missing plugin answers "no") ──────────────────────────

[[nodiscard]] Maho::IECSRegistry* GetActiveRegistry() noexcept
{
	Maho::IGameWorld* World = Maho::GetGameWorld();
	return (World != nullptr) ? World->GetRegistry() : nullptr;
}

[[nodiscard]] FTransformComponent* GetTransformWritable(const FEntity& Entity) noexcept
{
	Maho::IECSRegistry* Registry = GetActiveRegistry();
	if (Registry == nullptr || !Entity.IsValid())
	{
		return nullptr;
	}
	return Registry->GetComponent<FTransformComponent>(Entity);
}

[[nodiscard]] const FTransformComponent* GetTransformReadable(const FEntity& Entity) noexcept
{
	const Maho::IECSRegistry* Registry = GetActiveRegistry();
	if (Registry == nullptr || !Entity.IsValid())
	{
		return nullptr;
	}
	return Registry->GetComponent<FTransformComponent>(Entity);
}

/// @brief Routes one script log line to `ILog` (never through a macro: Shipping strips the macros, and a
///        stripped macro would leave the formatted argument unused -- a /W4 warning we refuse to ship).
void ScriptLog(Maho::ELogLevel Level, const std::string& Message)
{
	if (Maho::ILog* Log = Maho::GetLog())
	{
		Log->LogRaw(Level, "Script", Message);
	}
}

/// @brief The anonymous `ScriptBindings` module: `IModule` + `IScriptBindingsService`.
class FScriptBindingsModule final
	: public Maho::IModule
	, public Maho::IScriptBindingsService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IScriptBindingsService ────────────────────────────────────────────────────────────────
	void UpdateInputSnapshot(const Maho::FInputFrame& Frame) override;
	void ResetInputState() override;
	bool BindAll() override;
	void UnbindAll() override;
	[[nodiscard]] std::size_t GetBoundFunctionCount() const noexcept override;

private:
	// ── UI view buffering ─────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool EnsureCachedEvents(const std::string& ViewId);

	std::chrono::steady_clock::time_point StartTime{};
	std::size_t                           BoundFunctionCount = 0;
	std::uint64_t                         LastFrameNumber    = 0;

	// `Physics.*` zero-allocation result caches.
	FRaycastHit       LastHit{};
	FCapsuleMoveResult LastMove{};

	// `Input.*` edge-tracking state.
	float                                        MouseX         = 0.0f;
	float                                        MouseY         = 0.0f;
	float                                        MouseDeltaX    = 0.0f;
	float                                        MouseDeltaY    = 0.0f;
	bool                                         bCursorLocked  = false;
	std::unordered_set<std::uint32_t>            DownKeys;
	std::unordered_set<std::uint32_t>            PressedKeys;
	std::unordered_set<std::uint32_t>            DownMouseButtons;
	std::unordered_set<std::uint32_t>            PressedMouseButtons;

	// `UI.*` declarative-HUD state.
	std::string                PendingViewId;
	std::string                PendingViewTitle;
	float                      PendingPosX     = 16.0f;
	float                      PendingPosY     = 16.0f;
	float                      PendingWidth    = 360.0f;
	float                      PendingHeight   = 240.0f;
	bool                       bPendingOverlay = true;
	std::vector<Maho::FUINode> PendingNodes;
	std::vector<Maho::FUIEvent> CachedEvents;
	std::string                CachedEventViewId;
};

// ── lifecycle ────────────────────────────────────────────────────────────────────────────────────

bool FScriptBindingsModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetScriptBindings() != nullptr)
	{
		MAHO_LOG_ERROR("ScriptBindings", "an IScriptBindingsService is already registered; refusing a second");
		return false;
	}

	if (!Context.Services.Register<Maho::IScriptBindingsService>(this))
	{
		MAHO_LOG_ERROR("ScriptBindings", "the IScriptBindingsService slot was rejected");
		return false;
	}

	StartTime = std::chrono::steady_clock::now();

	if (!BindAll())
	{
		// `Script` is a declared runtime dependency, so this only happens when the plugin was loaded by
		// hand. The service stays registered and a later `BindAll()` publishes everything at once.
		MAHO_LOG_WARN("ScriptBindings", "IScriptService is absent; the API stays unpublished until BindAll()");
		return true;
	}

	MAHO_LOG_INFO("ScriptBindings", "game script bindings published ({} native functions)", BoundFunctionCount);
	return true;
}

void FScriptBindingsModule::Shutdown(Maho::FModuleContext& Context)
{
	// FIRST, before anything else: every published closure captures `this`, so leaving one behind while
	// this DLL unloads would be a dangling call waiting to happen.
	UnbindAll();

	(void)Context.Services.Unregister<Maho::IScriptBindingsService>(this);

	MAHO_LOG_INFO("ScriptBindings", "game script bindings withdrawn (every module table removed)");
}

void FScriptBindingsModule::UpdateInputSnapshot(const Maho::FInputFrame& Frame)
{
	MouseX        = Frame.MouseX;
	MouseY        = Frame.MouseY;
	MouseDeltaX   = Frame.MouseDeltaX;
	MouseDeltaY   = Frame.MouseDeltaY;
	bCursorLocked = Frame.bCursorLocked;
	LastFrameNumber = Frame.FrameNumber;

	// Edges are per FRAME: both pressed-sets start empty and only an event can fill them.
	PressedKeys.clear();
	PressedMouseButtons.clear();

	for (const Maho::FInputEvent& Event : Frame.Events)
	{
		switch (Event.Type)
		{
		case Maho::EInputEventType::KeyDown:
			if (DownKeys.insert(Event.KeyCode).second)
			{
				PressedKeys.insert(Event.KeyCode);
			}
			break;
		case Maho::EInputEventType::KeyUp:
			DownKeys.erase(Event.KeyCode);
			break;
		case Maho::EInputEventType::MouseButtonDown:
			if (DownMouseButtons.insert(Event.Button).second)
			{
				PressedMouseButtons.insert(Event.Button);
			}
			break;
		case Maho::EInputEventType::MouseButtonUp:
			DownMouseButtons.erase(Event.Button);
			break;
		case Maho::EInputEventType::MouseMove:
			MouseX = Event.X;
			MouseY = Event.Y;
			break;
		default:
			// CharInput / MouseWheel / resize / focus carry no state these bindings expose.
			break;
		}
	}
}

void FScriptBindingsModule::ResetInputState()
{
	MouseX       = 0.0f;
	MouseY       = 0.0f;
	MouseDeltaX  = 0.0f;
	MouseDeltaY  = 0.0f;
	bCursorLocked = false;
	DownKeys.clear();
	PressedKeys.clear();
	DownMouseButtons.clear();
	PressedMouseButtons.clear();
	CachedEvents.clear();
	CachedEventViewId.clear();
}

void FScriptBindingsModule::UnbindAll()
{
	Maho::IScriptService* Script = Maho::GetScriptService();
	if (Script != nullptr)
	{
		for (const char* ModuleName : KBoundModules)
		{
			Script->UnregisterNativeModule(ModuleName);
		}
	}
	BoundFunctionCount = 0;
}

std::size_t FScriptBindingsModule::GetBoundFunctionCount() const noexcept
{
	return BoundFunctionCount;
}

bool FScriptBindingsModule::EnsureCachedEvents(const std::string& ViewId)
{
	Maho::IUIService* UI = Maho::GetUIService();
	if (UI == nullptr)
	{
		return false;
	}
	if (CachedEventViewId == ViewId)
	{
		return true;
	}
	CachedEvents.clear();
	CachedEventViewId = ViewId;
	UI->DrainEvents(ViewId, CachedEvents);
	return true;
}

// ── the published API ────────────────────────────────────────────────────────────────────────────

bool FScriptBindingsModule::BindAll()
{
	Maho::IScriptService* Script = Maho::GetScriptService();
	if (Script == nullptr)
	{
		BoundFunctionCount = 0;
		return false;
	}

	// A repeat `BindAll` re-registers the same names in place, so the counter restarts from zero rather
	// than reporting one function per call.
	BoundFunctionCount = 0;

	const auto Publish = [this, Script](const char* ModuleName, const char* FunctionName,
		Maho::FScriptNativeFn Function)
	{
		if (Script->RegisterNativeFunction(ModuleName, FunctionName, std::move(Function)))
		{
			++BoundFunctionCount;
		}
	};

	// ══ World.* (ECS / entity / component / scene / play mode) ══════════════════════════════════
	Publish("World", "GetEntityCount", [](std::span<const FScriptValue>) -> FScriptValue
	{
		const Maho::IECSRegistry* Registry = GetActiveRegistry();
		if (Registry == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return MakeCount(Registry->GetEntityCount());
	});

	Publish("World", "CreateEntity", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameWorld* World = Maho::GetGameWorld();
		if (World == nullptr || Args.size() < 3)
		{
			return FScriptValue::MakeNil();
		}

		FTransformComponent Transform;
		Transform.Position = FVec3{ ArgFloat(Args, 0), ArgFloat(Args, 1), ArgFloat(Args, 2) };

		FEntity Created;
		if (Args.size() >= 4)
		{
			// `meshId` is present: the entity is created with its render component in the SAME archetype
			// write, so no migration ever happens for the common "spawn a visible prop" case.
			FMeshRenderComponent Mesh;
			Mesh.MeshId = ArgU32(Args, 3, 0u);
			Mesh.BaseColor = FVec4{ ArgFloat(Args, 4, 1.0f), ArgFloat(Args, 5, 1.0f),
				ArgFloat(Args, 6, 1.0f), ArgFloat(Args, 7, 1.0f) };
			Mesh.bVisible = true;
			Created = World->CreateEntity<FTransformComponent, FMeshRenderComponent>(Transform, Mesh);
		}
		else
		{
			Created = World->CreateEntity<FTransformComponent>(Transform);
		}

		if (!Created.IsValid())
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeInt(PackEntity(Created));
	});

	Publish("World", "DestroyEntity", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameWorld* World = Maho::GetGameWorld();
		if (World == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(World->DestroyEntity(UnpackEntity(Args, 0)));
	});

	Publish("World", "IsAlive", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameWorld* World = Maho::GetGameWorld();
		if (World == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		const FEntity Entity = UnpackEntity(Args, 0);
		return FScriptValue::MakeBool(Entity.IsValid() && World->IsAlive(Entity));
	});

	Publish("World", "GetPosX", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr) ? MakeNumber(Transform->Position.X) : FScriptValue::MakeNil();
	});
	Publish("World", "GetPosY", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr) ? MakeNumber(Transform->Position.Y) : FScriptValue::MakeNil();
	});
	Publish("World", "GetPosZ", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr) ? MakeNumber(Transform->Position.Z) : FScriptValue::MakeNil();
	});

	// Rotation is expressed in DEGREES at this boundary (the engine stores radians): a script never has
	// to know about `KPi`, and `World.SetPrimaryCamera`'s `fovDeg` uses the same unit.
	Publish("World", "GetRotX", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr)
			? MakeNumber(Transform->RotationEuler.X * Maho::KRadToDeg)
			: FScriptValue::MakeNil();
	});
	Publish("World", "GetRotY", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr)
			? MakeNumber(Transform->RotationEuler.Y * Maho::KRadToDeg)
			: FScriptValue::MakeNil();
	});
	Publish("World", "GetRotZ", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr)
			? MakeNumber(Transform->RotationEuler.Z * Maho::KRadToDeg)
			: FScriptValue::MakeNil();
	});

	Publish("World", "GetScaleX", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr) ? MakeNumber(Transform->Scale.X) : FScriptValue::MakeNil();
	});
	Publish("World", "GetScaleY", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr) ? MakeNumber(Transform->Scale.Y) : FScriptValue::MakeNil();
	});
	Publish("World", "GetScaleZ", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr) ? MakeNumber(Transform->Scale.Z) : FScriptValue::MakeNil();
	});

	Publish("World", "SetPosition", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		FTransformComponent* Transform = GetTransformWritable(UnpackEntity(Args, 0));
		if (Transform == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Transform->Position = FVec3{ ArgFloat(Args, 1), ArgFloat(Args, 2), ArgFloat(Args, 3) };
		return FScriptValue::MakeBool(true);
	});

	Publish("World", "SetRotation", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		FTransformComponent* Transform = GetTransformWritable(UnpackEntity(Args, 0));
		if (Transform == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Transform->RotationEuler = FVec3{ ArgFloat(Args, 1) * Maho::KDegToRad,
			ArgFloat(Args, 2) * Maho::KDegToRad, ArgFloat(Args, 3) * Maho::KDegToRad };
		return FScriptValue::MakeBool(true);
	});

	Publish("World", "SetScale", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		FTransformComponent* Transform = GetTransformWritable(UnpackEntity(Args, 0));
		if (Transform == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Transform->Scale = FVec3{ ArgFloat(Args, 1, 1.0f), ArgFloat(Args, 2, 1.0f),
			ArgFloat(Args, 3, 1.0f) };
		return FScriptValue::MakeBool(true);
	});

	Publish("World", "SetColor", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IECSRegistry* Registry = GetActiveRegistry();
		const FEntity Entity = UnpackEntity(Args, 0);
		if (Registry == nullptr || !Entity.IsValid())
		{
			return FScriptValue::MakeBool(false);
		}
		FMeshRenderComponent* Mesh = Registry->GetComponent<FMeshRenderComponent>(Entity);
		if (Mesh == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Mesh->BaseColor = FVec4{ ArgFloat(Args, 1, 1.0f), ArgFloat(Args, 2, 1.0f),
			ArgFloat(Args, 3, 1.0f), ArgFloat(Args, 4, 1.0f) };
		return FScriptValue::MakeBool(true);
	});

	Publish("World", "SetVisible", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IECSRegistry* Registry = GetActiveRegistry();
		const FEntity Entity = UnpackEntity(Args, 0);
		if (Registry == nullptr || !Entity.IsValid())
		{
			return FScriptValue::MakeBool(false);
		}
		FMeshRenderComponent* Mesh = Registry->GetComponent<FMeshRenderComponent>(Entity);
		if (Mesh == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Mesh->bVisible = ArgBool(Args, 1, true);
		return FScriptValue::MakeBool(true);
	});

	Publish("World", "SetMeshId", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IECSRegistry* Registry = GetActiveRegistry();
		const FEntity Entity = UnpackEntity(Args, 0);
		if (Registry == nullptr || !Entity.IsValid())
		{
			return FScriptValue::MakeBool(false);
		}
		FMeshRenderComponent* Mesh = Registry->GetComponent<FMeshRenderComponent>(Entity);
		if (Mesh == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Mesh->MeshId = ArgU32(Args, 1, 0u);
		// A MeshId names a GPU mesh, never an asset identity: the guid would otherwise outlive this call
		// and re-resolve the mesh on the next load.
		Mesh->MeshAssetGuid = Maho::FAssetGuid{};
		return FScriptValue::MakeBool(true);
	});

	Publish("World", "SetPrimaryCamera",
		[](std::span<const FScriptValue> Args) -> FScriptValue
		{
			Maho::IGameWorld* World = Maho::GetGameWorld();
			if (World == nullptr || Args.size() < 6)
			{
				return FScriptValue::MakeBool(false);
			}

			const FVec3 Position{ ArgFloat(Args, 0), ArgFloat(Args, 1), ArgFloat(Args, 2) };
			const FVec3 Target{ ArgFloat(Args, 3), ArgFloat(Args, 4), ArgFloat(Args, 5) };
			const bool  bHasFov   = Args.size() >= 7;
			const float FovRad    = ArgFloat(Args, 6, 60.0f) * Maho::KDegToRad;

			bool    bUpdated = false;
			World->Query().WithAll<FTransformComponent, FCameraComponent>().ForEach(
				[&](const FEntity& Entity, FTransformComponent& Transform, FCameraComponent& Camera)
				{
					(void)Entity;
					if (bUpdated || !Camera.bPrimary)
					{
						return;
					}
					Transform.Position = Position;
					Camera.Target      = Target;
					if (bHasFov)
					{
						Camera.FovYRadians = FovRad;
					}
					bUpdated = true;
				});

			if (bUpdated)
			{
				return FScriptValue::MakeBool(true);
			}

			// No primary camera yet: this call AUTHORED one, which is what a game bootstrap expects.
			FTransformComponent Transform;
			Transform.Position = Position;
			FCameraComponent Camera;
			Camera.Target      = Target;
			Camera.bPrimary    = true;
			if (bHasFov)
			{
				Camera.FovYRadians = FovRad;
			}
			const FEntity Created =
				World->CreateEntity<FTransformComponent, FCameraComponent>(Transform, Camera);
			return FScriptValue::MakeBool(Created.IsValid());
		});

	Publish("World", "SaveScene", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameWorld* World = Maho::GetGameWorld();
		const std::string Path = ArgString(Args, 0);
		if (World == nullptr || Path.empty())
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(World->SaveSceneFile(Path));
	});

	Publish("World", "LoadScene", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameWorld* World = Maho::GetGameWorld();
		const std::string Path = ArgString(Args, 0);
		if (World == nullptr || Path.empty())
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(World->LoadSceneFile(Path, ArgBool(Args, 1, true)));
	});

	Publish("World", "EnterPlayMode", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameWorld* World = Maho::GetGameWorld();
		return FScriptValue::MakeBool(World != nullptr && World->EnterPlayMode());
	});

	Publish("World", "ExitPlayMode", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameWorld* World = Maho::GetGameWorld();
		return FScriptValue::MakeBool(World != nullptr && World->ExitPlayMode());
	});

	Publish("World", "IsInPlayMode", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameWorld* World = Maho::GetGameWorld();
		return FScriptValue::MakeBool(World != nullptr && World->IsInPlayMode());
	});

	// ══ Input.* (keyboard / mouse / raw delta / lock state) ═════════════════════════════════════
	Publish("Input", "IsKeyDown", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		return FScriptValue::MakeBool(DownKeys.count(ArgU32(Args, 0)) != 0u);
	});
	Publish("Input", "WasKeyPressed", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		return FScriptValue::MakeBool(PressedKeys.count(ArgU32(Args, 0)) != 0u);
	});
	Publish("Input", "IsMouseDown", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		return FScriptValue::MakeBool(DownMouseButtons.count(ArgU32(Args, 0)) != 0u);
	});
	Publish("Input", "WasMousePressed", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		return FScriptValue::MakeBool(PressedMouseButtons.count(ArgU32(Args, 0)) != 0u);
	});
	Publish("Input", "GetMouseX", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(MouseX);
	});
	Publish("Input", "GetMouseY", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(MouseY);
	});
	Publish("Input", "GetMouseDeltaX", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(MouseDeltaX);
	});
	Publish("Input", "GetMouseDeltaY", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(MouseDeltaY);
	});
	Publish("Input", "SetCursorLocked", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const bool bLocked = ArgBool(Args, 0, false);
		bCursorLocked = bLocked;
		if (Maho::IPlatform* Platform = Maho::GetPlatform())
		{
			Platform->SetCursorLocked(bLocked);
		}
		return FScriptValue::MakeNil();
	});
	Publish("Input", "IsCursorLocked", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		if (const Maho::IPlatform* Platform = Maho::GetPlatform())
		{
			return FScriptValue::MakeBool(Platform->IsCursorLocked());
		}
		return FScriptValue::MakeBool(bCursorLocked);
	});

	// ══ Physics.* (static boxes / raycast / LOS / capsule) ══════════════════════════════════════
	Publish("Physics", "AddBox", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IPhysicsService* Physics = Maho::GetPhysicsService();
		if (Physics == nullptr || Args.size() < 6)
		{
			return FScriptValue::MakeNil();
		}

		FPhysicsBoxDesc Desc;
		Desc.Min = FVec3{ ArgFloat(Args, 0), ArgFloat(Args, 1), ArgFloat(Args, 2) };
		Desc.Max = FVec3{ ArgFloat(Args, 3), ArgFloat(Args, 4), ArgFloat(Args, 5) };
		Desc.SurfaceType = static_cast<ESurfaceType>(ArgU32(Args, 6, 0u));
		Desc.LayerMask   = ArgU32(Args, 7, 0xFFFFFFFFu);
		Desc.UserTag     = ArgU32(Args, 8, 0u);

		const FPhysicsBoxHandle Handle = Physics->AddStaticBox(Desc);
		if (!Handle.IsValid())
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeInt(PackBox(Handle));
	});

	Publish("Physics", "RemoveBox", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IPhysicsService* Physics = Maho::GetPhysicsService();
		if (Physics == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(Physics->RemoveStaticBox(UnpackBox(Args, 0)));
	});

	Publish("Physics", "Clear", [](std::span<const FScriptValue>) -> FScriptValue
	{
		if (Maho::IPhysicsService* Physics = Maho::GetPhysicsService())
		{
			Physics->Clear();
		}
		return FScriptValue::MakeNil();
	});

	Publish("Physics", "GetBoxCount", [](std::span<const FScriptValue>) -> FScriptValue
	{
		const Maho::IPhysicsService* Physics = Maho::GetPhysicsService();
		if (Physics == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return MakeCount(Physics->GetBoxCount());
	});

	Publish("Physics", "LineOfSight", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::IPhysicsService* Physics = Maho::GetPhysicsService();
		if (Physics == nullptr || Args.size() < 6)
		{
			return FScriptValue::MakeBool(false);
		}
		const FVec3 From{ ArgFloat(Args, 0), ArgFloat(Args, 1), ArgFloat(Args, 2) };
		const FVec3 To{ ArgFloat(Args, 3), ArgFloat(Args, 4), ArgFloat(Args, 5) };
		return FScriptValue::MakeBool(Physics->LineOfSight(From, To, ArgU32(Args, 6, 0xFFFFFFFFu)));
	});

	Publish("Physics", "Raycast", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::IPhysicsService* Physics = Maho::GetPhysicsService();
		if (Physics == nullptr || Args.size() < 7)
		{
			LastHit = FRaycastHit{};
			return FScriptValue::MakeBool(false);
		}
		const FVec3 Origin{ ArgFloat(Args, 0), ArgFloat(Args, 1), ArgFloat(Args, 2) };
		const FVec3 Direction{ ArgFloat(Args, 3), ArgFloat(Args, 4), ArgFloat(Args, 5) };
		const float MaxDistance = ArgFloat(Args, 6, 0.0f);

		FRaycastHit Hit;
		const bool bHit = Physics->Raycast(Origin, Direction, MaxDistance, Hit,
			ArgU32(Args, 7, 0xFFFFFFFFu));
		LastHit = Hit; // the Hit* getters read this: zero extra allocation, zero extra crossing
		return FScriptValue::MakeBool(bHit);
	});

	Publish("Physics", "HitDistance", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastHit.Distance);
	});
	Publish("Physics", "HitPointX", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastHit.Point.X);
	});
	Publish("Physics", "HitPointY", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastHit.Point.Y);
	});
	Publish("Physics", "HitPointZ", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastHit.Point.Z);
	});
	Publish("Physics", "HitNormalX", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastHit.Normal.X);
	});
	Publish("Physics", "HitNormalY", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastHit.Normal.Y);
	});
	Publish("Physics", "HitNormalZ", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastHit.Normal.Z);
	});
	Publish("Physics", "HitSurface", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return FScriptValue::MakeInt(static_cast<std::int64_t>(LastHit.SurfaceType));
	});
	Publish("Physics", "HitUserTag", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return FScriptValue::MakeInt(static_cast<std::int64_t>(LastHit.UserTag));
	});

	Publish("Physics", "MoveCapsule", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::IPhysicsService* Physics = Maho::GetPhysicsService();
		if (Physics == nullptr || Args.size() < 9)
		{
			LastMove = FCapsuleMoveResult{};
			return FScriptValue::MakeBool(false);
		}

		const FVec3 Position{ ArgFloat(Args, 0), ArgFloat(Args, 1), ArgFloat(Args, 2) };
		const FVec3 Velocity{ ArgFloat(Args, 3), ArgFloat(Args, 4), ArgFloat(Args, 5) };
		const float Radius = ArgFloat(Args, 6, 0.3f);
		const float Height = ArgFloat(Args, 7, 1.8f);
		const float Dt     = ArgFloat(Args, 8, 0.0f);
		const float Step   = ArgFloat(Args, 9, 0.35f);

		LastMove = Physics->MoveCapsule(Position, Velocity, Radius, Height, Dt, Step,
			ArgU32(Args, 10, 0xFFFFFFFFu));
		return FScriptValue::MakeBool(true);
	});

	Publish("Physics", "MovePosX", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastMove.FinalPosition.X);
	});
	Publish("Physics", "MovePosY", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastMove.FinalPosition.Y);
	});
	Publish("Physics", "MovePosZ", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastMove.FinalPosition.Z);
	});
	Publish("Physics", "MoveVelX", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastMove.Velocity.X);
	});
	Publish("Physics", "MoveVelY", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastMove.Velocity.Y);
	});
	Publish("Physics", "MoveVelZ", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastMove.Velocity.Z);
	});
	Publish("Physics", "MoveOnGround", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return FScriptValue::MakeBool(LastMove.bOnGround);
	});
	Publish("Physics", "MoveHitWall", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return FScriptValue::MakeBool(LastMove.bHitWall);
	});
	Publish("Physics", "MoveGroundSurface", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return FScriptValue::MakeInt(static_cast<std::int64_t>(LastMove.GroundSurface));
	});

	// ══ UI.* (declarative HUD; zero ImGui leakage) ══════════════════════════════════════════════
	Publish("UI", "BeginView", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const std::string ViewId = ArgString(Args, 0);
		if (ViewId.empty() || Maho::GetUIService() == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}

		PendingViewId     = ViewId;
		PendingViewTitle  = ArgString(Args, 1);
		PendingPosX       = ArgFloat(Args, 2, 16.0f);
		PendingPosY       = ArgFloat(Args, 3, 16.0f);
		PendingWidth      = ArgFloat(Args, 4, 360.0f);
		PendingHeight     = ArgFloat(Args, 5, 240.0f);
		// `noDecoration` defaults to TRUE: a game HUD is a borderless overlay unless it says otherwise.
		bPendingOverlay   = ArgBool(Args, 6, true);
		PendingNodes.clear();
		return FScriptValue::MakeBool(true);
	});

	Publish("UI", "Text", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::FUINode Node;
		Node.Type  = Maho::EUIWidgetType::Text;
		Node.Id    = ArgString(Args, 0);
		Node.Label = ArgString(Args, 1);
		PendingNodes.push_back(std::move(Node));
		return FScriptValue::MakeNil();
	});

	Publish("UI", "ProgressBar", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::FUINode Node;
		Node.Type       = Maho::EUIWidgetType::ProgressBar;
		Node.Id         = ArgString(Args, 0);
		Node.FloatValue = ArgFloat(Args, 1, 0.0f);
		Node.Label      = ArgString(Args, 2);
		PendingNodes.push_back(std::move(Node));
		return FScriptValue::MakeNil();
	});

	Publish("UI", "Separator", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::FUINode Node;
		Node.Type = Maho::EUIWidgetType::Separator;
		Node.Id   = ArgString(Args, 0);
		PendingNodes.push_back(std::move(Node));
		return FScriptValue::MakeNil();
	});

	Publish("UI", "SameLine", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::FUINode Node;
		Node.Type = Maho::EUIWidgetType::SameLine;
		Node.Id   = ArgString(Args, 0);
		PendingNodes.push_back(std::move(Node));
		return FScriptValue::MakeNil();
	});

	Publish("UI", "Button", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::FUINode Node;
		Node.Type  = Maho::EUIWidgetType::Button;
		Node.Id    = ArgString(Args, 0);
		Node.Label = ArgString(Args, 1);
		PendingNodes.push_back(std::move(Node));
		return FScriptValue::MakeNil();
	});

	Publish("UI", "EndView", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IUIService* UI = Maho::GetUIService();
		if (UI == nullptr || PendingViewId.empty())
		{
			return FScriptValue::MakeBool(false);
		}

		Maho::FUIViewDesc Desc;
		Desc.Id            = PendingViewId;
		Desc.Title         = PendingViewTitle;
		Desc.RenderScope   = "Game"; // the game HUD scope every renderer-side translator reads
		Desc.bOverlay      = bPendingOverlay;
		Desc.bVisible      = true;
		Desc.DefaultPosX   = PendingPosX;
		Desc.DefaultPosY   = PendingPosY;
		Desc.DefaultWidth  = PendingWidth;
		Desc.DefaultHeight = PendingHeight;
		Desc.Ownership     = Maho::EUIOwnership::SameThread;

		// A view id is an identity, not a registration: an already-registered HUD keeps its events and
		// simply receives the new tree (that is what a per-frame rebuild needs).
		if (!UI->RegisterView(Desc))
		{
			(void)UI->SetViewVisible(PendingViewId, true);
		}

		const bool bUpdated = UI->UpdateViewTree(PendingViewId, std::move(PendingNodes));
		PendingNodes.clear();
		PendingViewId.clear();
		PendingViewTitle.clear();
		return FScriptValue::MakeBool(bUpdated);
	});

	Publish("UI", "RemoveView", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IUIService* UI = Maho::GetUIService();
		const std::string ViewId = ArgString(Args, 0);
		if (UI == nullptr || ViewId.empty())
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(UI->UnregisterView(ViewId));
	});

	Publish("UI", "PopClicked", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const std::string ViewId = ArgString(Args, 0);
		const std::string NodeId = ArgString(Args, 1);
		if (ViewId.empty() || !EnsureCachedEvents(ViewId))
		{
			return FScriptValue::MakeBool(false);
		}

		for (auto It = CachedEvents.begin(); It != CachedEvents.end(); ++It)
		{
			if (It->Type != Maho::EUIEventType::Clicked || It->NodeId != NodeId)
			{
				continue;
			}
			// CONSUMED: the next `PopClicked` for the same button must not see this click again.
			CachedEvents.erase(It);
			return FScriptValue::MakeBool(true);
		}
		return FScriptValue::MakeBool(false);
	});

	// ══ Log.* / Time.* ══════════════════════════════════════════════════════════════════════════
	Publish("Log", "Info", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		ScriptLog(Maho::ELogLevel::Info, ArgString(Args, 0));
		return FScriptValue::MakeNil();
	});
	Publish("Log", "Warn", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		ScriptLog(Maho::ELogLevel::Warn, ArgString(Args, 0));
		return FScriptValue::MakeNil();
	});
	Publish("Log", "Error", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		ScriptLog(Maho::ELogLevel::Error, ArgString(Args, 0));
		return FScriptValue::MakeNil();
	});

	Publish("Time", "Now", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		const std::chrono::duration<double> Elapsed = std::chrono::steady_clock::now() - StartTime;
		return FScriptValue::MakeDouble(Elapsed.count());
	});
	Publish("Time", "Frame", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return FScriptValue::MakeInt(static_cast<std::int64_t>(LastFrameNumber));
	});

	return true;
}

} // namespace

// `Script` is the only hard runtime dependency: `GameWorld` / `Physics` / `UI` / `Platform` are resolved
// lazily and are optional, which is what lets this plugin install into a Script-only process and answer
// `false` from every function instead of failing to load.
static constexpr const char* KScriptBindingsDependencies[] = { "Script", nullptr };

MAHO_IMPLEMENT_MODULE(FScriptBindingsModule, "ScriptBindings", KScriptBindingsDependencies)