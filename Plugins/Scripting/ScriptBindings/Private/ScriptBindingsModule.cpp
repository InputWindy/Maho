/// @file
/// @brief Anonymous `ScriptBindings.dll`: the MINIMAL runtime script control surface, published purely
///        through `IScriptService::RegisterNativeFunction`.
///
/// **This translation unit contains no `<lua.h>`, no `<sol/sol.hpp>` and no VM type at all.** Every
/// function below is an `FScriptNativeFn` over the language-agnostic `FScriptValue` value ABI, which is
/// what makes the same `World.*` / `Input.*` / `Time.*` / `Log.*` API reachable from any backend the
/// `Script` host ever grows.
///
/// Four design decisions that are load-bearing:
///   1. **The surface is the MINIMUM a game loop needs.** An entity and its transform, the frame's input
///      edges, the host's frame clock, a log line, and a game-state save/load that moves a STRING. No
///      gameplay stack, no HUD, no editor verb: a script therefore has no path to project source content
///      -- `SaveState` returns the document, it never writes a file.
///   2. **Fail-soft on a missing capability.** `GameWorld` and `Log` are resolved through the service
///      registry at CALL time, so this plugin installs in a Script-only process and every function answers
///      `Nil` / `false` instead of dereferencing a null service.
///   3. **Fail-soft on a malformed argument.** Every reader goes through `FScriptValue::AsNumber` /
///      `AsInt` / `AsString`, which have a defined answer for every type tag, and every packed handle is
///      re-validated by the world (`IsAlive`). A script cannot crash the host by passing a string where a
///      number belongs.
///   4. **The value ABI carries ONE scalar.** A vector is therefore WRITTEN in one call
///      (`SetPosition(entity, x, y, z)`) and READ one axis at a time (`GetPosition(entity, axis)`,
///      `axis` = 0 / 1 / 2). That asymmetry is the honest consequence of a five-tag value type: inventing
///      a table constructor here would make the C++ ABI Lua-specific, which is the one thing this file
///      exists to avoid.
///
/// Names are script aliases, not engine data: `World.SpawnEntity(name)` records `name -> entity` in a
/// module-local table, `World.FindEntityByName` resolves it, and the alias is dropped when that entity is
/// destroyed (or when the whole game state is replaced by `World.LoadState`). Nothing about a name reaches
/// the engine's scene document, so a load cannot silently resurrect a stale handle.
#include <Components/StandardComponents.h>
#include <Core/Module/Module.h>
#include <ECS/IECS.h>
#include <GameWorld/IGameWorld.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
#include <Script/IScript.h>
#include <ScriptBindings/IScriptBindings.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace
{

using Maho::FEntity;
using Maho::FMeshRenderComponent;
using Maho::FScriptValue;
using Maho::FTransformComponent;
using Maho::FVec3;
using Maho::FVec4;

/// @brief The `Module.Table` names this plugin publishes (also the names `UnbindAll` withdraws).
///
/// Four tables, and that list is the whole surface: `World` (entities / transforms / game state),
/// `Input` (the frame's edges), `Time` (the host's clock) and `Log`. Adding a name here is adding a
/// capability to every script the project ships, so it is deliberately a short list.
constexpr const char* KBoundModules[] = { "World", "Input", "Time", "Log" };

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

[[nodiscard]] bool ArgBool(std::span<const FScriptValue> Args, std::size_t Index,
	bool Default = false) noexcept
{
	return (Index < Args.size()) ? Args[Index].AsBool(Default) : Default;
}

[[nodiscard]] std::string ArgString(std::span<const FScriptValue> Args, std::size_t Index)
{
	return (Index < Args.size()) ? std::string(Args[Index].AsString()) : std::string();
}

// ── value builders ──────────────────────────────────────────────────────────────────────────────

[[nodiscard]] FScriptValue MakeNumber(double Value) noexcept
{
	return FScriptValue::MakeDouble(Value);
}

[[nodiscard]] FScriptValue MakeCount(std::size_t Value) noexcept
{
	return FScriptValue::MakeInt(static_cast<std::int64_t>(Value));
}

/// @brief A finite non-negative double, or `Default` when the value is NaN / infinite / negative.
///
/// A delta time or an elapsed time that arrives as `-1` or `NaN` would poison every `Position +=
/// Velocity * Dt` a script performs, so the reader normalises it instead of handing the poison on.
[[nodiscard]] double SanitizeSeconds(double Value) noexcept
{
	if (!std::isfinite(Value) || Value < 0.0)
	{
		return 0.0;
	}
	return Value;
}

// ── packed 64-bit entity handles (`(Generation << 32) | Index`) ────────────────────────────────

[[nodiscard]] std::int64_t PackEntity(const FEntity& Entity) noexcept
{
	return static_cast<std::int64_t>((static_cast<std::uint64_t>(Entity.Generation) << 32)
		| static_cast<std::uint64_t>(Entity.Index));
}

[[nodiscard]] FEntity UnpackEntity(std::span<const FScriptValue> Args, std::size_t Index) noexcept
{
	const std::int64_t Packed = ArgInt(Args, Index, 0);
	FEntity            Entity;
	Entity.Index      = static_cast<std::uint32_t>(static_cast<std::uint64_t>(Packed) & 0xFFFFFFFFull);
	Entity.Generation = static_cast<std::uint32_t>(static_cast<std::uint64_t>(Packed) >> 32);
	return Entity;
}

// ── capability accessors (all optional: a missing plugin answers "no") ──────────────────────────

[[nodiscard]] Maho::IGameWorld* GetWorld() noexcept
{
	return Maho::GetGameWorld();
}

/// @brief The `name -> entity` alias table `SpawnEntity` fills and `FindEntityByName` reads.
///
/// A function-local static instead of a member, because the published closures are stateless by design
/// (they are replayed by the script service into any backend); `UnbindAll` clears it, so a reloaded
/// module never inherits a stale handle.
[[nodiscard]] std::unordered_map<std::string, FEntity>& NamedEntities()
{
	static std::unordered_map<std::string, FEntity> Table;
	return Table;
}

/// @brief Drops every alias that names `Entity` (`World.DestroyEntity` keeps the table honest).
void ForgetNameOf(const FEntity& Entity) noexcept
{
	auto& Table = NamedEntities();
	for (auto It = Table.begin(); It != Table.end();)
	{
		if (It->second == Entity)
		{
			It = Table.erase(It);
		}
		else
		{
			++It;
		}
	}
}

/// @brief The transform of `Entity` for WRITING (`nullptr` when the entity is dead / has no transform).
[[nodiscard]] FTransformComponent* GetTransformWritable(const FEntity& Entity) noexcept
{
	Maho::IGameWorld* World = GetWorld();
	if (World == nullptr || !Entity.IsValid() || !World->IsAlive(Entity))
	{
		return nullptr;
	}
	return World->GetComponent<FTransformComponent>(Entity);
}

/// @brief The transform of `Entity` for READING (`nullptr` when the entity is dead / has no transform).
[[nodiscard]] const FTransformComponent* GetTransformReadable(const FEntity& Entity) noexcept
{
	Maho::IGameWorld* World = GetWorld();
	if (World == nullptr || !Entity.IsValid() || !World->IsAlive(Entity))
	{
		return nullptr;
	}
	return World->GetComponent<FTransformComponent>(Entity);
}

/// @brief The render component of `Entity` for WRITING (`nullptr` when it owns none).
[[nodiscard]] FMeshRenderComponent* GetMeshWritable(const FEntity& Entity) noexcept
{
	Maho::IGameWorld* World = GetWorld();
	if (World == nullptr || !Entity.IsValid() || !World->IsAlive(Entity))
	{
		return nullptr;
	}
	return World->GetComponent<FMeshRenderComponent>(Entity);
}

/// @brief Reads a vector argument group: `[X, Y, Z]` starting at `FirstArg`.
///
/// A missing component keeps `Default`'s value (the reader is defined for every type tag), and a
/// non-finite result falls back to `Default` as a whole: half of a NaN position is not a position.
[[nodiscard]] FVec3 ArgVector(std::span<const FScriptValue> Args, std::size_t FirstArg,
	FVec3 Default = FVec3{ 0.0f, 0.0f, 0.0f }) noexcept
{
	FVec3 Value;
	Value.X = ArgFloat(Args, FirstArg, Default.X);
	Value.Y = ArgFloat(Args, FirstArg + 1u, Default.Y);
	Value.Z = ArgFloat(Args, FirstArg + 2u, Default.Z);
	if (!std::isfinite(Value.X) || !std::isfinite(Value.Y) || !std::isfinite(Value.Z))
	{
		return Default;
	}
	return Value;
}

/// @brief Writes one axis of `Vector` into a script value (`Nil` for an axis outside 0..2).
[[nodiscard]] FScriptValue AxisValue(const FVec3& Vector, std::int64_t Axis) noexcept
{
	switch (Axis)
	{
	case 0: return MakeNumber(static_cast<double>(Vector.X));
	case 1: return MakeNumber(static_cast<double>(Vector.Y));
	case 2: return MakeNumber(static_cast<double>(Vector.Z));
	default: return FScriptValue::MakeNil();
	}
}

/// @brief One `ELogLevel` line on the `"Script"` category (`Log.Info` / `Log.Warn` / `Log.Error`).
void ScriptLog(Maho::ELogLevel Level, const std::string& Message)
{
	if (Maho::ILog* Log = Maho::GetLog())
	{
		Log->LogRaw(Level, "Script", Message);
	}
}

/// @brief The `Time.*` state the host publishes once per frame (`IScriptBindingsService`).
struct FScriptClockState
{
	std::uint64_t FrameNumber       = 0;
	double        DeltaSeconds      = 0.0;
	double        ElapsedSeconds    = 0.0;
	double        FixedDeltaSeconds = 0.0;
};

[[nodiscard]] FScriptClockState& ClockState() noexcept
{
	static FScriptClockState State;
	return State;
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
	void UpdateTimeSnapshot(const Maho::FScriptTimeFrame& Frame) override;
	bool BindAll() override;
	void UnbindAll() override;
	[[nodiscard]] std::size_t GetBoundFunctionCount() const noexcept override;

private:
	// ── `Input.*` edge-tracking state ─────────────────────────────────────────────────────────
	float                             MouseDeltaX    = 0.0f;
	float                             MouseDeltaY    = 0.0f;
	std::unordered_set<std::uint32_t> DownKeys;
	std::unordered_set<std::uint32_t> PressedKeys;

	std::size_t BoundFunctionCount = 0;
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

	if (!BindAll())
	{
		// `Script` is a declared runtime dependency, so this only happens when the plugin was loaded by
		// hand. The service stays registered and a later `BindAll()` publishes everything at once.
		MAHO_LOG_WARN("ScriptBindings", "IScriptService is absent; the API stays unpublished until BindAll()");
		return true;
	}

	MAHO_LOG_INFO("ScriptBindings", "runtime script bindings published ({} native functions)",
		BoundFunctionCount);
	return true;
}

void FScriptBindingsModule::Shutdown(Maho::FModuleContext& Context)
{
	// FIRST, before anything else: every published closure captures `this`, so leaving one behind while
	// this DLL unloads would be a dangling call waiting to happen.
	UnbindAll();

	(void)Context.Services.Unregister<Maho::IScriptBindingsService>(this);

	MAHO_LOG_INFO("ScriptBindings", "runtime script bindings withdrawn (every module table removed)");
}

void FScriptBindingsModule::UpdateInputSnapshot(const Maho::FInputFrame& Frame)
{
	MouseDeltaX = Frame.MouseDeltaX;
	MouseDeltaY = Frame.MouseDeltaY;

	// Edges are per FRAME: the pressed-set starts empty and only an event can fill it.
	PressedKeys.clear();

	for (const Maho::FInputEvent& Event : Frame.Events)
	{
		switch (Event.Type)
		{
		case Maho::EInputEventType::KeyDown:
			DownKeys.insert(Event.KeyCode);
			PressedKeys.insert(Event.KeyCode);
			break;
		case Maho::EInputEventType::KeyUp:
			DownKeys.erase(Event.KeyCode);
			break;
		case Maho::EInputEventType::WindowFocus:
			// Losing focus delivers its `KeyUp`s inconsistently across window managers, so the whole
			// down-set is dropped: a script that keeps walking after an alt-tab is a stuck-input bug.
			if (!Event.bFocused)
			{
				DownKeys.clear();
			}
			break;
		default:
			break;
		}
	}
}

void FScriptBindingsModule::ResetInputState()
{
	MouseDeltaX = 0.0f;
	MouseDeltaY = 0.0f;
	DownKeys.clear();
	PressedKeys.clear();
}

void FScriptBindingsModule::UpdateTimeSnapshot(const Maho::FScriptTimeFrame& Frame)
{
	FScriptClockState& Clock = ClockState();
	Clock.FrameNumber       = Frame.FrameNumber;
	Clock.DeltaSeconds      = SanitizeSeconds(Frame.DeltaSeconds);
	Clock.ElapsedSeconds    = SanitizeSeconds(Frame.ElapsedSeconds);
	Clock.FixedDeltaSeconds = SanitizeSeconds(Frame.FixedDeltaSeconds);
}

void FScriptBindingsModule::UnbindAll()
{
	if (Maho::IScriptService* Script = Maho::GetScriptService(); Script != nullptr)
	{
		for (const char* ModuleName : KBoundModules)
		{
			Script->UnregisterNativeModule(ModuleName);
		}
	}
	BoundFunctionCount = 0;
	NamedEntities().clear();
	ClockState() = FScriptClockState{};
	ResetInputState();
}

std::size_t FScriptBindingsModule::GetBoundFunctionCount() const noexcept
{
	return BoundFunctionCount;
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

	// ══ World.* (entity + transform + game state) ═════════════════════════════════════════════════
	Publish("World", "GetEntityCount", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameWorld* World = GetWorld();
		if (World == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return MakeCount(World->GetEntityCount());
	});

	// `World.SpawnEntity(name)` -> packed entity handle. The entity is created with BOTH a transform and
	// a render component (the engine's default cube), so the very next `SetPosition` / `SetVisible` /
	// `SetBaseColor` call has something to write: a transform-only entity would need a second mechanism to
	// ever become drawable, and "spawn a prop" is the only thing a game loop spawns.
	Publish("World", "SpawnEntity", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameWorld* World = GetWorld();
		if (World == nullptr)
		{
			return FScriptValue::MakeNil();
		}

		FTransformComponent Transform;
		FMeshRenderComponent Mesh;
		Mesh.bVisible = true;

		const FEntity Entity =
			World->CreateEntity<FTransformComponent, FMeshRenderComponent>(Transform, Mesh);
		if (!Entity.IsValid())
		{
			return FScriptValue::MakeNil();
		}

		std::string Name = ArgString(Args, 0);
		if (!Name.empty())
		{
			(void)NamedEntities().insert_or_assign(std::move(Name), Entity);
		}
		return FScriptValue::MakeInt(PackEntity(Entity));
	});

	Publish("World", "DestroyEntity", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameWorld* World = GetWorld();
		if (World == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		const FEntity Entity = UnpackEntity(Args, 0);
		if (!Entity.IsValid())
		{
			return FScriptValue::MakeBool(false);
		}
		// The alias goes first: a failed destroy leaves the entity alive and unnamed, which is recoverable;
		// a successful one must not leave a name pointing at a recycled handle.
		ForgetNameOf(Entity);
		return FScriptValue::MakeBool(World->DestroyEntity(Entity));
	});

	Publish("World", "IsAlive", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameWorld* World = GetWorld();
		if (World == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		const FEntity Entity = UnpackEntity(Args, 0);
		return FScriptValue::MakeBool(Entity.IsValid() && World->IsAlive(Entity));
	});

	// `World.FindEntityByName(name)` -> packed handle, or Nil. The lookup prunes a dead alias on the way
	// out, so a name never survives the entity it was given to.
	Publish("World", "FindEntityByName", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameWorld* World = GetWorld();
		const std::string Name  = ArgString(Args, 0);
		if (World == nullptr || Name.empty())
		{
			return FScriptValue::MakeNil();
		}
		auto& Table = NamedEntities();
		const auto Found = Table.find(Name);
		if (Found == Table.end())
		{
			return FScriptValue::MakeNil();
		}
		if (!World->IsAlive(Found->second))
		{
			(void)Table.erase(Found);
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeInt(PackEntity(Found->second));
	});

	Publish("World", "GetPosition", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		if (Transform == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return AxisValue(Transform->Position, ArgInt(Args, 1, 0));
	});

	Publish("World", "SetPosition", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		FTransformComponent* Transform = GetTransformWritable(UnpackEntity(Args, 0));
		if (Transform == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Transform->Position = ArgVector(Args, 1);
		return FScriptValue::MakeBool(true);
	});

	Publish("World", "GetRotation", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		if (Transform == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return AxisValue(Transform->RotationEuler, ArgInt(Args, 1, 0));
	});

	Publish("World", "SetRotation", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		FTransformComponent* Transform = GetTransformWritable(UnpackEntity(Args, 0));
		if (Transform == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		// Radians, XYZ -- the component's own unit (see `FTransformComponent`). A script that thinks in
		// degrees multiplies by `pi / 180` itself; converting here would make one published value disagree
		// with every other consumer of the same component.
		Transform->RotationEuler = ArgVector(Args, 1);
		return FScriptValue::MakeBool(true);
	});

	Publish("World", "GetScale", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* Transform = GetTransformReadable(UnpackEntity(Args, 0));
		if (Transform == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return AxisValue(Transform->Scale, ArgInt(Args, 1, 0));
	});

	Publish("World", "SetScale", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		FTransformComponent* Transform = GetTransformWritable(UnpackEntity(Args, 0));
		if (Transform == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Transform->Scale = ArgVector(Args, 1, FVec3{ 1.0f, 1.0f, 1.0f });
		return FScriptValue::MakeBool(true);
	});

	Publish("World", "SetVisible", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FEntity Entity = UnpackEntity(Args, 0);
		FMeshRenderComponent* Mesh = GetMeshWritable(Entity);
		if (Mesh == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Mesh->bVisible = ArgBool(Args, 1, true);
		return FScriptValue::MakeBool(true);
	});

	Publish("World", "SetBaseColor", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		FMeshRenderComponent* Mesh = GetMeshWritable(UnpackEntity(Args, 0));
		if (Mesh == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		const FVec4 Current = Mesh->BaseColor;
		FVec4 Color;
		Color.X = ArgFloat(Args, 1, Current.X);
		Color.Y = ArgFloat(Args, 2, Current.Y);
		Color.Z = ArgFloat(Args, 3, Current.Z);
		Color.W = ArgFloat(Args, 4, Current.W);
		if (!std::isfinite(Color.X) || !std::isfinite(Color.Y) || !std::isfinite(Color.Z)
			|| !std::isfinite(Color.W))
		{
			return FScriptValue::MakeBool(false);
		}
		Mesh->BaseColor = Color;
		return FScriptValue::MakeBool(true);
	});

	// `World.SaveState()` -> the game state as a STRING (the engine's scene document). It never writes a
	// file: a script holding the string decides for itself, and the host's own save path owns the disk.
	Publish("World", "SaveState", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameWorld* World = GetWorld();
		if (World == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		std::string Document;
		if (!World->SaveSceneToString(Document))
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeString(Document);
	});

	// `World.LoadState(document)` -> bool. The load REPLACES the world's entities, so every handle a script
	// was holding dies with them and every name alias is dropped: keeping either would let a script drive a
	// recycled handle that now belongs to a different entity.
	Publish("World", "LoadState", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameWorld* World = GetWorld();
		const std::string_view Document = (Args.empty()) ? std::string_view()
														 : Args[0].AsString();
		if (World == nullptr || Document.empty())
		{
			return FScriptValue::MakeBool(false);
		}
		if (!World->LoadSceneFromString(Document, /*bClearFirst=*/true))
		{
			return FScriptValue::MakeBool(false);
		}
		NamedEntities().clear();
		return FScriptValue::MakeBool(true);
	});

	// ══ Input.* (the frame's edges, pushed by the host) ═══════════════════════════════════════════
	Publish("Input", "IsKeyDown", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const std::int64_t Key = ArgInt(Args, 0, -1);
		if (Key < 0)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(
			DownKeys.find(static_cast<std::uint32_t>(Key)) != DownKeys.end());
	});

	Publish("Input", "WasKeyPressed", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const std::int64_t Key = ArgInt(Args, 0, -1);
		if (Key < 0)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(
			PressedKeys.find(static_cast<std::uint32_t>(Key)) != PressedKeys.end());
	});

	// `Input.GetMouseDelta(axis)` -> the frame's accumulated raw delta (`0` = X, `1` = Y).
	Publish("Input", "GetMouseDelta", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		switch (ArgInt(Args, 0, 0))
		{
		case 0: return MakeNumber(static_cast<double>(MouseDeltaX));
		case 1: return MakeNumber(static_cast<double>(MouseDeltaY));
		default: return FScriptValue::MakeNil();
		}
	});

	// `Input.GetMoveAxis(axis)` -> -1 / 0 / +1 from the classic key pairs (`0` = A/D + Left/Right,
	// `1` = W/S + Up/Down). It is a KEY STATE read, not an axis value: a binding that smoothed or
	// clamped it would silently rewrite the game's own movement curve.
	Publish("Input", "GetMoveAxis", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const auto Held = [this](std::uint32_t First, std::uint32_t Second) -> bool
		{
			return DownKeys.find(First) != DownKeys.end() || DownKeys.find(Second) != DownKeys.end();
		};
		double Axis = 0.0;
		switch (ArgInt(Args, 0, 0))
		{
		case 0:
			// `VK_LEFT` (0x25) / `VK_RIGHT` (0x27) and `A` (0x41) / `D` (0x44).
			Axis = (Held(0x44u, 0x27u) ? 1.0 : 0.0) - (Held(0x41u, 0x25u) ? 1.0 : 0.0);
			break;
		case 1:
			// `VK_UP` (0x26) / `VK_DOWN` (0x28) and `W` (0x57) / `S` (0x53). Up is +1.
			Axis = (Held(0x57u, 0x26u) ? 1.0 : 0.0) - (Held(0x53u, 0x28u) ? 1.0 : 0.0);
			break;
		default:
			return FScriptValue::MakeNil();
		}
		return MakeNumber(Axis);
	});

	// ══ Time.* (the HOST's clock) ═════════════════════════════════════════════════════════════════
	Publish("Time", "GetDelta", [](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(ClockState().DeltaSeconds);
	});

	Publish("Time", "GetElapsed", [](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(ClockState().ElapsedSeconds);
	});

	Publish("Time", "GetFrame", [](std::span<const FScriptValue>) -> FScriptValue
	{
		return FScriptValue::MakeInt(static_cast<std::int64_t>(ClockState().FrameNumber));
	});

	Publish("Time", "GetFixedDelta", [](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(ClockState().FixedDeltaSeconds);
	});

	// ══ Log.* ════════════════════════════════════════════════════════════════════════════════════
	Publish("Log", "Info", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		ScriptLog(Maho::ELogLevel::Info, ArgString(Args, 0));
		return FScriptValue::MakeBool(true);
	});

	Publish("Log", "Warn", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		ScriptLog(Maho::ELogLevel::Warn, ArgString(Args, 0));
		return FScriptValue::MakeBool(true);
	});

	Publish("Log", "Error", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		ScriptLog(Maho::ELogLevel::Error, ArgString(Args, 0));
		return FScriptValue::MakeBool(true);
	});

	return true;
}

} // namespace

// `Script` is the only hard runtime dependency: `GameWorld` / `Log` / `Platform` are resolved lazily and
// are optional, which is what lets this plugin install into a Script-only process and answer `false` from
// every function instead of failing to load.
static constexpr const char* KScriptBindingsDependencies[] = { "Script", "GameWorld", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(FScriptBindingsModule, "ScriptBindings", KScriptBindingsDependencies)
