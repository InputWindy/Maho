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
#include <Ability/IAbility.h>
#include <AI/IAI.h>
#include <Animation/IAnimation.h>
#include <Audio/IAudio.h>
#include <Camera/ICamera.h>
#include <DataTable/IDataTable.h>
#include <GameplayRuntime/IGameplayRuntime.h>
#include <GameplaySave/IGameplaySave.h>
#include <GameplayTags/IGameplayTags.h>
#include <GameWorld/IGameWorld.h>
#include <Input/IInput.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <Navigation/INavigation.h>
#include <Physics/IPhysics.h>
#include <Platform/IPlatform.h>
#include <Script/IScript.h>
#include <ScriptBindings/IScriptBindings.h>
#include <Sequencer/ISequencer.h>
#include <UI/IUI.h>
#include <VFX/IVFX.h>
#include <WorldPartition/IWorldPartition.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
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
///
/// The six original tables are the Wave-A surface. W0.5 adds the fourteen gameplay tables so a Lua
/// designer can reach the L3 stacks (`Ability` / `Camera` / `Sequencer` / `Navigation` / `AI` / ...)
/// that were previously reachable only from C++. Every one of them is fail-soft: the service is
/// probed on EVERY call, so a process without that plugin gets `Nil` / `false` instead of a crash,
/// and `UnbindAll` withdraws all twenty-one tables by name (`Character` is Wave C2a's capsule surface).
constexpr const char* KBoundModules[] = { "World", "Input", "Physics", "UI", "Log", "Time",
	"Tags", "Table", "Save", "ActionInput", "CameraRig", "Gameplay", "Ability", "Nav", "AI", "Anim",
	"Audio", "VFX", "Seq", "Partition", "Character" };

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

// ── W0.5 helpers: every one of them is a pure function of its arguments or of module-local state ──

/// @brief Rebuilds a `FGameplayTag` from the 64-bit id a script holds (`0` is the invalid tag).
[[nodiscard]] Maho::FGameplayTag TagFromId(std::int64_t Id) noexcept
{
	Maho::FGameplayTag Tag;
	Tag.Id = static_cast<std::uint64_t>(Id);
	return Tag;
}

/// @brief The script-side tag container behind `Tags.Add` / `Tags.Remove` / `Tags.Has`.
///
/// A function-local static is deliberate: it outlives a `BindAll` / `UnbindAll` cycle (the plugin is
/// not reloaded when a script rebinds the API) and it is destroyed with the DLL.
[[nodiscard]] Maho::FGameplayTagContainer& ScriptTagContainer() noexcept
{
	static Maho::FGameplayTagContainer Container;
	return Container;
}

/// @brief The script-side save document behind `Save.*`.
[[nodiscard]] Maho::FSaveDocument& ScriptSaveDocument() noexcept
{
	static Maho::FSaveDocument Document;
	return Document;
}

/// @brief The bytes `Save.Serialize` produced, which `Save.Deserialize` decodes back.
[[nodiscard]] std::vector<std::byte>& ScriptSaveBytes() noexcept
{
	static std::vector<std::byte> Bytes;
	return Bytes;
}

/// @brief The `"Script"` section of the script save document, created on first use.
[[nodiscard]] Maho::FSaveSection& ScriptSaveSection()
{
	Maho::FSaveDocument& Document = ScriptSaveDocument();
	for (Maho::FSaveSection& Section : Document.Sections)
	{
		if (Section.SectionName == "Script")
		{
			return Section;
		}
	}
	Maho::FSaveSection Section;
	Section.SectionName = "Script";
	Document.Sections.push_back(std::move(Section));
	return Document.Sections.back();
}

/// @brief Writes (or replaces) one `Key -> Value` entry of the script section.
void ScriptSaveSet(const std::string& Key, const std::string& Value)
{
	if (Key.empty())
	{
		return;
	}
	Maho::FSaveSection& Section = ScriptSaveSection();
	for (Maho::FSaveEntry& Entry : Section.Entries)
	{
		if (Entry.Key == Key)
		{
			Entry.Value = Value;
			return;
		}
	}
	Maho::FSaveEntry Entry;
	Entry.Key   = Key;
	Entry.Value = Value;
	Section.Entries.push_back(std::move(Entry));
}

/// @brief Reads one entry of the script section. @return `false` when the key is absent.
[[nodiscard]] bool ScriptSaveGet(const std::string& Key, std::string& OutValue)
{
	const Maho::FSaveDocument& Document = ScriptSaveDocument();
	for (const Maho::FSaveSection& Section : Document.Sections)
	{
		if (Section.SectionName != "Script")
		{
			continue;
		}
		for (const Maho::FSaveEntry& Entry : Section.Entries)
		{
			if (Entry.Key == Key)
			{
				OutValue = Entry.Value;
				return true;
			}
		}
	}
	return false;
}

/// @brief The stable `ContextId` of a context NAME (`FNV-1a 64`, never `0`).
///
/// `FInputMappingContextDesc::ContextId` is a caller-chosen key, and a script thinks in names. Hashing
/// the name gives a deterministic id that survives a re-registration of the same context, which is what
/// makes `AddContext("Gameplay")` idempotent instead of leaking one context per call.
[[nodiscard]] std::uint64_t ContextIdOfName(std::string_view Name) noexcept
{
	std::uint64_t Hash = 1469598103934665603ull;
	for (const char Character : Name)
	{
		Hash ^= static_cast<std::uint8_t>(Character);
		Hash *= 1099511628211ull;
	}
	return (Hash == 0ull) ? 1ull : Hash;
}

/// @brief The action state for the action id in `Args[0]`, or `nullptr` when the service is absent.
[[nodiscard]] const Maho::FInputActionState* FindActionState(std::span<const FScriptValue> Args) noexcept
{
	Maho::IInputService* Input = Maho::GetInputService();
	if (Input == nullptr)
	{
		return nullptr;
	}
	return Input->GetActionState(static_cast<std::uint64_t>(ArgInt(Args, 0)));
}

/// @brief The data-table cell addressed by `(table, row, columnIndex)` in `Args`, or `nullptr`.
///
/// The row is copied into a module-local scratch row (the service returns it by value) and the cell is
/// returned by pointer into that scratch, which is why the caller must not hold the pointer across
/// another call. That is exactly the lifetime `Table.Get*` needs: one read, one answer.
[[nodiscard]] const Maho::FDataCellValue* FindTableCell(std::span<const FScriptValue> Args)
{
	Maho::IDataTableService* Tables = Maho::GetDataTableService();
	if (Tables == nullptr || Args.size() < 3)
	{
		return nullptr;
	}
	static Maho::FDataTableRow ScratchRow;
	ScratchRow = Maho::FDataTableRow{};
	if (!Tables->FindRow(ArgString(Args, 0), ArgString(Args, 1), ScratchRow))
	{
		return nullptr;
	}
	const std::int64_t ColumnIndex = ArgInt(Args, 2, -1);
	if (ColumnIndex < 0 || static_cast<std::size_t>(ColumnIndex) >= ScratchRow.Cells.size())
	{
		return nullptr;
	}
	return &ScratchRow.Cells[static_cast<std::size_t>(ColumnIndex)];
}

/// @brief Packs any `{ Index, Generation }` handle into the one 64-bit value a script carries.
template <typename THandleType>
[[nodiscard]] std::int64_t PackHandle(const THandleType& Handle) noexcept
{
	return static_cast<std::int64_t>((static_cast<std::uint64_t>(Handle.Generation) << 32)
		| static_cast<std::uint64_t>(Handle.Index));
}

/// @brief The exact inverse of `PackHandle`, from `Args[Index]`.
template <typename THandleType>
[[nodiscard]] THandleType UnpackHandle(std::span<const FScriptValue> Args, std::size_t Index) noexcept
{
	THandleType Handle;
	if (Index >= Args.size())
	{
		return Handle;
	}
	const std::uint64_t Packed = static_cast<std::uint64_t>(Args[Index].AsInt());
	Handle.Index      = static_cast<std::uint32_t>(Packed & 0xFFFFFFFFull);
	Handle.Generation = static_cast<std::uint32_t>(Packed >> 32);
	return Handle;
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

/// @brief The capsule controller of `Entity`, writable; `nullptr` when the world / entity / component is
///        missing. This is the fail-soft contract every `Character.*` verb is built on: a script that
///        asks about an entity that is not a character gets `false` / `nil`, never a dereference.
[[nodiscard]] Maho::FCharacterControllerComponent* GetCharacterWritable(const FEntity& Entity) noexcept
{
	Maho::IECSRegistry* const Registry = GetActiveRegistry();
	if (Registry == nullptr || !Entity.IsValid())
	{
		return nullptr;
	}
	return Registry->GetComponent<Maho::FCharacterControllerComponent>(Entity);
}

/// @brief Read-only counterpart (never stamps the column as written).
[[nodiscard]] const Maho::FCharacterControllerComponent* GetCharacterReadable(
	const FEntity& Entity) noexcept
{
	const Maho::IECSRegistry* const Registry = GetActiveRegistry();
	if (Registry == nullptr || !Entity.IsValid())
	{
		return nullptr;
	}
	return Registry->GetComponent<Maho::FCharacterControllerComponent>(Entity);
}

/// @brief `true` when all three components are finite.
///
/// The ONE gate that keeps NaN / Inf out of the capsule: `IPhysicsService::StepCharacterMovement` is a
/// pure value function, so a non-finite wish or teleport would be integrated into `FeetPosition` and
/// poison every later frame (and the renderer's matrix) with a value no assertion can recover from.
[[nodiscard]] bool IsFiniteVector(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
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

	/// @brief Publishes the fourteen W0.5 gameplay module tables (`Tags` / `Table` / `Save` /
	///        `ActionInput` / `CameraRig` / `Gameplay` / `Ability` / `Nav` / `AI` / `Anim` / `Audio` /
	///        `VFX` / `Seq` / `Partition`).
	///
	/// Split out of `BindAll` purely to keep one function readable: the six original tables and the
	/// fourteen gameplay tables have the same shape (probe the service at CALL time, answer `Nil` /
	/// `false` when it is absent, never dereference an unchecked handle), so they are published by the
	/// same counting `/` fail-soft discipline.
	void PublishGameplayModuleTables(Maho::IScriptService& Script);

	std::chrono::steady_clock::time_point StartTime{};
	std::size_t                           BoundFunctionCount = 0;
	std::uint64_t                         LastFrameNumber    = 0;

	// `Physics.*` zero-allocation result caches.
	FRaycastHit       LastHit{};
	FCapsuleMoveResult LastMove{};

	/// @brief The `Nav.FindPath` result cache: `Nav.GetPathLength` / `Nav.GetPathPoints` read it, so the
	///        per-frame pathing loop in a script allocates nothing beyond the search itself.
	Maho::FNavPathResult LastPath{};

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

	// ══ Character.* (the capsule controller, Wave C2a / §16.1) ═════════════════════════════════════
	//
	// The ONE script-facing way a character moves, and it writes COMPONENT FIELDS only:
	// `DesiredVelocity` / `bJumpRequested` / `State.FeetPosition`. The step itself belongs to
	// `ISkeletalWorldBridge::Tick`'s Phase 0 (§12.2), so a binding can never run a second, divergent
	// movement model -- and it can never advance the world in the middle of a frame. What a script
	// writes here is INTENT; the shipping capsule solver turns it into motion on the next tick.
	//
	// Fail-soft on every axis: no `GameWorld` (hence no registry), an entity without the component, a
	// malformed argument count, or a non-finite number answers `nil` / `false` and writes NOTHING. That
	// is what keeps a script typo a readable `false` instead of a NaN inside the solver.
	Publish("Character", "Find", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IECSRegistry* const Registry = GetActiveRegistry();
		if (Registry == nullptr)
		{
			return FScriptValue::MakeNil();
		}

		// §16.1 fixes the answer as the LOWEST `Entity.Index`, and chunk order is an allocator detail:
		// collecting first and sorting on the index is what makes two runs of the same scene agree on
		// "the character", frame after frame.
		std::vector<FEntity>                Candidates;
		std::vector<Maho::FEntityChunkView> Chunks;
		Registry->Query().WithAll<Maho::FCharacterControllerComponent>().CollectChunks(Chunks);
		for (const Maho::FEntityChunkView& Chunk : Chunks)
		{
			for (std::size_t Row = 0; Row < Chunk.EntityCount; ++Row)
			{
				Candidates.push_back(Chunk.Entities[Row]);
			}
		}
		std::sort(Candidates.begin(), Candidates.end(), [](const FEntity& Left, const FEntity& Right)
			{ return Left.Index < Right.Index; });

		for (const FEntity& Candidate : Candidates)
		{
			if (Candidate.IsValid())
			{
				return FScriptValue::MakeInt(PackEntity(Candidate));
			}
		}
		return FScriptValue::MakeNil();
	});

	Publish("Character", "SetDesiredVelocity", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		// The argument count is checked BEFORE the mutable fetch: `GetComponent` stamps the column as
		// written, and a malformed call must not report a change it never made.
		if (Args.size() < 4)
		{
			return FScriptValue::MakeBool(false);
		}
		Maho::FCharacterControllerComponent* const Controller =
			GetCharacterWritable(UnpackEntity(Args, 0));
		if (Controller == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		const FVec3 Wish{ ArgFloat(Args, 1), ArgFloat(Args, 2), ArgFloat(Args, 3) };
		if (!IsFiniteVector(Wish))
		{
			return FScriptValue::MakeBool(false);
		}
		Controller->DesiredVelocity = Wish;
		return FScriptValue::MakeBool(true);
	});

	Publish("Character", "GetDesiredVelocityX", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FCharacterControllerComponent* const Controller =
			GetCharacterReadable(UnpackEntity(Args, 0));
		return (Controller != nullptr) ? MakeNumber(Controller->DesiredVelocity.X)
									   : FScriptValue::MakeNil();
	});
	Publish("Character", "GetDesiredVelocityY", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FCharacterControllerComponent* const Controller =
			GetCharacterReadable(UnpackEntity(Args, 0));
		return (Controller != nullptr) ? MakeNumber(Controller->DesiredVelocity.Y)
									   : FScriptValue::MakeNil();
	});
	Publish("Character", "GetDesiredVelocityZ", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FCharacterControllerComponent* const Controller =
			GetCharacterReadable(UnpackEntity(Args, 0));
		return (Controller != nullptr) ? MakeNumber(Controller->DesiredVelocity.Z)
									   : FScriptValue::MakeNil();
	});

	Publish("Character", "Jump", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::FCharacterControllerComponent* const Controller =
			GetCharacterWritable(UnpackEntity(Args, 0));
		if (Controller == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		// A REQUEST, not a velocity: the bridge consumes it on the next Phase 0 and clears it (§12.2),
		// so a script that raises the edge every frame cannot build a double jump.
		Controller->bJumpRequested = true;
		return FScriptValue::MakeBool(true);
	});

	Publish("Character", "IsOnGround", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FCharacterControllerComponent* const Controller =
			GetCharacterReadable(UnpackEntity(Args, 0));
		// `false` (never `nil`) is the fail-soft answer: "this entity is not a grounded character" and
		// "this entity is not a character at all" both mean "do not jump" to a script.
		return FScriptValue::MakeBool(Controller != nullptr && Controller->bOnGround != 0u);
	});

	// The position family reads `FTransformComponent::Position`, which for a character root IS the
	// capsule's FEET position (§12.1/§12.4): the same value `Character.SetPosition` teleports and the
	// same value the physics state carries, so there is never a second answer to "where is it".
	Publish("Character", "GetPositionX", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* const Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr) ? MakeNumber(Transform->Position.X) : FScriptValue::MakeNil();
	});
	Publish("Character", "GetPositionY", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* const Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr) ? MakeNumber(Transform->Position.Y) : FScriptValue::MakeNil();
	});
	Publish("Character", "GetPositionZ", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const FTransformComponent* const Transform = GetTransformReadable(UnpackEntity(Args, 0));
		return (Transform != nullptr) ? MakeNumber(Transform->Position.Z) : FScriptValue::MakeNil();
	});

	Publish("Character", "SetPosition", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		// Same rule as `SetDesiredVelocity`: no mutable fetch (and therefore no write stamp) until the
		// call is known to be well formed.
		if (Args.size() < 4)
		{
			return FScriptValue::MakeBool(false);
		}
		const FEntity Entity = UnpackEntity(Args, 0);
		FTransformComponent* const                 Transform  = GetTransformWritable(Entity);
		Maho::FCharacterControllerComponent* const Controller = GetCharacterWritable(Entity);
		if (Transform == nullptr || Controller == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		const FVec3 Target{ ArgFloat(Args, 1), ArgFloat(Args, 2), ArgFloat(Args, 3) };
		if (!IsFiniteVector(Target))
		{
			return FScriptValue::MakeBool(false);
		}
		// A TELEPORT has to move BOTH authorities in one call: the renderer draws
		// `FTransformComponent`, while the next Phase 0 integrates `State.FeetPosition`. Writing only
		// one of them would make the capsule snap back on the following tick (or draw one frame at the
		// old place), which is exactly the desync §16.1 exists to prevent.
		Transform->Position            = Target;
		Controller->State.FeetPosition = Target;
		return FScriptValue::MakeBool(true);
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

	PublishGameplayModuleTables(*Script);

	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// W0.5: the fourteen gameplay module tables
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Three rules every table below follows, and none of them is decorative:
//   1. The service is fetched INSIDE the lambda (`GetXxxService()`), never cached at bind time. That is
//      what lets `ScriptBindings` load before the gameplay plugin it drives and still work afterwards.
//   2. A handle crossing the script boundary is ONE 64-bit integer, `(Generation << 32) | Index`, and it
//      is rebuilt into the real handle struct on the way in. The owning service re-validates it, so a
//      stale script value answers `false` instead of touching recycled storage.
//   3. No verb allocates a result array: a multi-value answer is exposed as one scalar getter per
//      component (`CameraRig.GetPoseX`, `Nav.GetPathPoints`, ...), because `FScriptValue` carries scalars.

void FScriptBindingsModule::PublishGameplayModuleTables(Maho::IScriptService& Script)
{
	const auto Bind = [this, &Script](const char* ModuleName, const char* FunctionName,
		Maho::FScriptNativeFn Function)
	{
		if (Script.RegisterNativeFunction(ModuleName, FunctionName, std::move(Function)))
		{
			++BoundFunctionCount;
		}
	};

	// ══ Tags.* (GameplayTags) ═══════════════════════════════════════════════════════════════════
	Bind("Tags", "RegisterTag", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameplayTagService* Tags = Maho::GetGameplayTagService();
		if (Tags == nullptr || Args.empty())
		{
			return FScriptValue::MakeNil();
		}
		const Maho::FGameplayTag Tag = Tags->RegisterTag(ArgString(Args, 0));
		return Tag.IsValid() ? FScriptValue::MakeInt(static_cast<std::int64_t>(Tag.Id))
							 : FScriptValue::MakeNil();
	});
	Bind("Tags", "FindTag", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameplayTagService* Tags = Maho::GetGameplayTagService();
		if (Tags == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		const Maho::FGameplayTag Tag = Tags->FindTag(ArgString(Args, 0));
		return Tag.IsValid() ? FScriptValue::MakeInt(static_cast<std::int64_t>(Tag.Id))
							 : FScriptValue::MakeNil();
	});
	Bind("Tags", "Matches", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameplayTagService* Tags = Maho::GetGameplayTagService();
		if (Tags == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(Tags->MatchesTag(TagFromId(ArgInt(Args, 0)),
			TagFromId(ArgInt(Args, 1))));
	});
	Bind("Tags", "Add", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		// The script-side container is this plugin's OWN value (`ScriptTagContainer`): `Tags.*` is the
		// "what does the script believe about itself" surface, and a script cannot corrupt an entity's
		// real tag set through it.
		const Maho::FGameplayTag Tag = TagFromId(ArgInt(Args, 0));
		if (!Tag.IsValid())
		{
			return FScriptValue::MakeBool(false);
		}
		ScriptTagContainer().AddTag(Tag);
		return FScriptValue::MakeBool(true);
	});
	Bind("Tags", "Remove", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		return FScriptValue::MakeBool(ScriptTagContainer().RemoveTag(TagFromId(ArgInt(Args, 0))));
	});
	Bind("Tags", "Has", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		return FScriptValue::MakeBool(ScriptTagContainer().HasTagExact(TagFromId(ArgInt(Args, 0))));
	});
	Bind("Tags", "Registered", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameplayTagService* Tags = Maho::GetGameplayTagService();
		return (Tags != nullptr) ? MakeCount(Tags->GetRegisteredTagCount()) : FScriptValue::MakeNil();
	});

	// ══ Table.* (DataTable) ══════════════════════════════════════════════════════════════════════
	// Cells are addressed by COLUMN INDEX: the service's `FindRow` hands back the row's cells in schema
	// order and carries no column-name list, so an index is the only addressable selector. A designer
	// keeps the index in a script constant, which is exactly the table's schema order.
	Bind("Table", "Has", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IDataTableService* Tables = Maho::GetDataTableService();
		return FScriptValue::MakeBool(Tables != nullptr && Tables->HasTable(ArgString(Args, 0)));
	});
	Bind("Table", "RowCount", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IDataTableService* Tables = Maho::GetDataTableService();
		if (Tables == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return MakeCount(Tables->GetRowCount(ArgString(Args, 0)));
	});
	Bind("Table", "GetFloat", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FDataCellValue* Cell = FindTableCell(Args);
		if (Cell == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		switch (Cell->Type)
		{
		case Maho::EDataColumnType::Float:  return MakeNumber(Cell->FloatValue);
		case Maho::EDataColumnType::Double: return FScriptValue::MakeDouble(Cell->DoubleValue);
		case Maho::EDataColumnType::Int64:  return FScriptValue::MakeDouble(
			static_cast<double>(Cell->Int64Value));
		case Maho::EDataColumnType::Bool:   return FScriptValue::MakeDouble(Cell->BoolValue ? 1.0 : 0.0);
		default:                            return FScriptValue::MakeNil();
		}
	});
	Bind("Table", "GetInt", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FDataCellValue* Cell = FindTableCell(Args);
		if (Cell == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		switch (Cell->Type)
		{
		case Maho::EDataColumnType::Int64:  return FScriptValue::MakeInt(Cell->Int64Value);
		case Maho::EDataColumnType::Bool:   return FScriptValue::MakeInt(Cell->BoolValue ? 1 : 0);
		case Maho::EDataColumnType::Float:  return FScriptValue::MakeInt(
			static_cast<std::int64_t>(Cell->FloatValue));
		case Maho::EDataColumnType::Double: return FScriptValue::MakeInt(
			static_cast<std::int64_t>(Cell->DoubleValue));
		case Maho::EDataColumnType::TagId:  return FScriptValue::MakeInt(
			static_cast<std::int64_t>(Cell->TagValue));
		default:                            return FScriptValue::MakeNil();
		}
	});
	Bind("Table", "GetString", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FDataCellValue* Cell = FindTableCell(Args);
		if (Cell == nullptr || Cell->Type != Maho::EDataColumnType::String)
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeString(Cell->StringValue);
	});
	Bind("Table", "SampleCurve", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IDataTableService* Tables = Maho::GetDataTableService();
		if (Tables == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		const std::string CurveName = ArgString(Args, 0);
		if (!Tables->HasCurve(CurveName))
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeDouble(Tables->EvaluateCurve(CurveName, ArgNumber(Args, 1)));
	});

	// ══ Save.* (GameplaySave) ═══════════════════════════════════════════════════════════════════
	// One document per process, one section named "Script", one string-valued entry per key. The
	// typed setters/gutters are a STRING encoding on top of that, which is the only payload the
	// container's canonical form guarantees byte-for-byte.
	Bind("Save", "Create", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::FSaveDocument& Document = ScriptSaveDocument();
		Document = Maho::FSaveDocument{};
		Document.WorldName = ArgString(Args, 0);
		ScriptSaveBytes().clear();
		return FScriptValue::MakeBool(true);
	});
	Bind("Save", "SetInt", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		ScriptSaveSet(ArgString(Args, 0), std::to_string(ArgInt(Args, 1)));
		return FScriptValue::MakeBool(true);
	});
	Bind("Save", "GetInt", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		std::string Stored;
		if (!ScriptSaveGet(ArgString(Args, 0), Stored))
		{
			return FScriptValue::MakeInt(ArgInt(Args, 1));
		}
		return FScriptValue::MakeInt(static_cast<std::int64_t>(std::strtoll(Stored.c_str(), nullptr, 10)));
	});
	Bind("Save", "SetFloat", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		ScriptSaveSet(ArgString(Args, 0), std::to_string(ArgNumber(Args, 1)));
		return FScriptValue::MakeBool(true);
	});
	Bind("Save", "GetFloat", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		std::string Stored;
		if (!ScriptSaveGet(ArgString(Args, 0), Stored))
		{
			return FScriptValue::MakeDouble(ArgNumber(Args, 1));
		}
		return FScriptValue::MakeDouble(std::strtod(Stored.c_str(), nullptr));
	});
	Bind("Save", "SetString", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		ScriptSaveSet(ArgString(Args, 0), ArgString(Args, 1));
		return FScriptValue::MakeBool(true);
	});
	Bind("Save", "GetString", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		std::string Stored;
		if (!ScriptSaveGet(ArgString(Args, 0), Stored))
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeString(Stored);
	});
	Bind("Save", "Serialize", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameplaySaveService* Save = Maho::GetGameplaySaveService();
		if (Save == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		std::vector<std::byte>& Bytes = ScriptSaveBytes();
		if (!Save->SerializeToBytes(ScriptSaveDocument(), Bytes))
		{
			return FScriptValue::MakeNil();
		}
		return MakeCount(Bytes.size());
	});
	Bind("Save", "Deserialize", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameplaySaveService* Save = Maho::GetGameplaySaveService();
		const std::vector<std::byte>& Bytes = ScriptSaveBytes();
		if (Save == nullptr || Bytes.empty())
		{
			return FScriptValue::MakeBool(false);
		}
		Maho::FSaveDocument Decoded;
		std::string Error;
		if (!Save->DeserializeFromBytes(Bytes, Decoded, ScriptSaveDocument().SchemaVersion, Error))
		{
			return FScriptValue::MakeBool(false);
		}
		// A successful decode REPLACES the live document, which is what makes "serialize, mutate,
		// deserialize" a real load path rather than a smoke test.
		ScriptSaveDocument() = std::move(Decoded);
		return FScriptValue::MakeBool(true);
	});

	// ══ ActionInput.* (Input) ═══════════════════════════════════════════════════════════════════
	// Wave 0 deliberately exposes the ENHANCED-input stack (contexts + action states) rather than raw
	// keys: `Input.*` already covers the raw edge model, and a gameplay script that asks
	// "is Jump triggered" must go through the context/priority machinery the Input plugin owns.
	Bind("ActionInput", "AddContext", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IInputService* Input = Maho::GetInputService();
		if (Input == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		const std::string Name = ArgString(Args, 0);
		Maho::FInputMappingContextDesc Desc;
		Desc.ContextId = ContextIdOfName(Name);
		Desc.Name      = Name;
		Desc.Priority  = static_cast<std::int32_t>(ArgInt(Args, 1));
		Desc.bConsumeInput = ArgBool(Args, 2, false);
		if (!Input->AddMappingContext(Desc))
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeInt(static_cast<std::int64_t>(Desc.ContextId));
	});
	Bind("ActionInput", "RemoveContext", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IInputService* Input = Maho::GetInputService();
		if (Input == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(Input->RemoveMappingContext(
			static_cast<std::uint64_t>(ArgInt(Args, 0))));
	});
	Bind("ActionInput", "IsTriggered", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FInputActionState* State = FindActionState(Args);
		return FScriptValue::MakeBool(State != nullptr && State->bActive);
	});
	Bind("ActionInput", "GetAxis1D", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FInputActionState* State = FindActionState(Args);
		return State != nullptr ? MakeNumber(State->Value.X) : FScriptValue::MakeNil();
	});
	Bind("ActionInput", "GetAxis2D", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FInputActionState* State = FindActionState(Args);
		if (State == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		// The magnitude of the XY pair: the one scalar a movement script needs. The components stay
		// reachable through `GetAxisX` / `GetAxisY` so a strafe-vs-forward blend is still expressible.
		return MakeNumber(std::sqrt(State->Value.X * State->Value.X
			+ State->Value.Z * State->Value.Z));
	});
	Bind("ActionInput", "GetAxisX", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FInputActionState* State = FindActionState(Args);
		return State != nullptr ? MakeNumber(State->Value.X) : FScriptValue::MakeNil();
	});
	Bind("ActionInput", "GetAxisY", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		const Maho::FInputActionState* State = FindActionState(Args);
		return State != nullptr ? MakeNumber(State->Value.Z) : FScriptValue::MakeNil();
	});

	// ══ CameraRig.* (Camera) ════════════════════════════════════════════════════════════════════
	// A rig is addressed by its caller-chosen stable id, exactly as `FCameraRigDesc::RigId` requires.
	Bind("CameraRig", "PushRig", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::ICameraService* Camera = Maho::GetCameraService();
		const std::uint64_t RigId = static_cast<std::uint64_t>(ArgInt(Args, 0));
		if (Camera == nullptr || RigId == 0u)
		{
			return FScriptValue::MakeBool(false);
		}
		Maho::FCameraRigDesc Desc;
		Desc.RigId    = RigId;
		Desc.Priority = static_cast<std::int32_t>(ArgInt(Args, 1));
		Desc.Weight   = ArgFloat(Args, 2, 1.0f);
		Desc.Pose.Position = FVec3{ ArgFloat(Args, 3), ArgFloat(Args, 4), ArgFloat(Args, 5) };
		Desc.Pose.Target   = FVec3{ ArgFloat(Args, 6), ArgFloat(Args, 7), ArgFloat(Args, 8) };
		Desc.Pose.FovYRadians = ArgFloat(Args, 9, Desc.Pose.FovYRadians);
		return FScriptValue::MakeBool(Camera->PushOrUpdateRig(Desc));
	});
	Bind("CameraRig", "PopRig", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::ICameraService* Camera = Maho::GetCameraService();
		if (Camera == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(Camera->RemoveRig(static_cast<std::uint64_t>(ArgInt(Args, 0))));
	});
	Bind("CameraRig", "AddShake", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::ICameraService* Camera = Maho::GetCameraService();
		if (Camera == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Maho::FCameraShakeDesc Desc;
		Desc.DurationSeconds   = ArgFloat(Args, 0, Desc.DurationSeconds);
		Desc.AmplitudePos      = ArgFloat(Args, 1, Desc.AmplitudePos);
		Desc.AmplitudePitchYaw = ArgFloat(Args, 2, Desc.AmplitudePitchYaw);
		Desc.FrequencyHz       = ArgFloat(Args, 3, Desc.FrequencyHz);
		Desc.Seed              = ArgU32(Args, 4, 1u);
		return FScriptValue::MakeBool(Camera->StartShake(Desc));
	});
	Bind("CameraRig", "GetPoseX", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::ICameraService* Camera = Maho::GetCameraService();
		return Camera != nullptr ? MakeNumber(Camera->GetBlendedPose().Position.X)
								 : FScriptValue::MakeNil();
	});
	Bind("CameraRig", "GetPoseY", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::ICameraService* Camera = Maho::GetCameraService();
		return Camera != nullptr ? MakeNumber(Camera->GetBlendedPose().Position.Y)
								 : FScriptValue::MakeNil();
	});
	Bind("CameraRig", "GetPoseZ", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::ICameraService* Camera = Maho::GetCameraService();
		return Camera != nullptr ? MakeNumber(Camera->GetBlendedPose().Position.Z)
								 : FScriptValue::MakeNil();
	});
	Bind("CameraRig", "GetPoseFovDeg", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::ICameraService* Camera = Maho::GetCameraService();
		return Camera != nullptr
			? MakeNumber(Camera->GetBlendedPose().FovYRadians * Maho::KRadToDeg)
			: FScriptValue::MakeNil();
	});

	// ══ Gameplay.* (GameplayRuntime) ════════════════════════════════════════════════════════════
	Bind("Gameplay", "SetPhase", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameplayRuntimeService* Runtime = Maho::GetGameplayRuntimeService();
		if (Runtime == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		const std::int64_t Phase = ArgInt(Args, 0);
		if (Phase < 0 || Phase > 4)
		{
			return FScriptValue::MakeBool(false); // the phase enum is a closed 0..4 set
		}
		Runtime->SetGamePhase(static_cast<Maho::EGamePhaseType>(Phase));
		return FScriptValue::MakeBool(true);
	});
	Bind("Gameplay", "GetPhase", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameplayRuntimeService* Runtime = Maho::GetGameplayRuntimeService();
		return Runtime != nullptr
			? FScriptValue::MakeInt(static_cast<std::int64_t>(Runtime->GetGamePhase()))
			: FScriptValue::MakeNil();
	});
	Bind("Gameplay", "SetFixedStep", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IGameplayRuntimeService* Runtime = Maho::GetGameplayRuntimeService();
		if (Runtime == nullptr || !(ArgNumber(Args, 0) > 0.0))
		{
			return FScriptValue::MakeBool(false);
		}
		Runtime->SetFixedTimeStep(ArgNumber(Args, 0));
		return FScriptValue::MakeBool(true);
	});
	Bind("Gameplay", "GetFixedStep", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameplayRuntimeService* Runtime = Maho::GetGameplayRuntimeService();
		return Runtime != nullptr ? FScriptValue::MakeDouble(Runtime->GetFixedTimeStep())
								  : FScriptValue::MakeNil();
	});
	Bind("Gameplay", "GetStepCount", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameplayRuntimeService* Runtime = Maho::GetGameplayRuntimeService();
		return Runtime != nullptr
			? FScriptValue::MakeInt(static_cast<std::int64_t>(Runtime->GetFixedStepCount()))
			: FScriptValue::MakeNil();
	});
	Bind("Gameplay", "GetWorldTime", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IGameplayRuntimeService* Runtime = Maho::GetGameplayRuntimeService();
		return Runtime != nullptr ? FScriptValue::MakeDouble(Runtime->GetWorldTimeSeconds())
								  : FScriptValue::MakeNil();
	});

	// ══ Ability.* (Ability) ═════════════════════════════════════════════════════════════════════
	// `EntityKey` is the same packed entity handle `World.*` publishes, so a script can pass
	// `World.CreateEntity(...)`'s return value straight into an attribute / ability verb.
	Bind("Ability", "SetAttribute", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAbilityService* Ability = Maho::GetAbilityService();
		if (Ability == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Maho::FAttributeDesc Desc;
		Desc.Name      = ArgString(Args, 1);
		Desc.BaseValue = ArgFloat(Args, 2);
		Desc.MinValue  = ArgFloat(Args, 3, Desc.BaseValue);
		Desc.MaxValue  = ArgFloat(Args, 4, Desc.BaseValue);
		return FScriptValue::MakeBool(Ability->SetEntityAttribute(
			static_cast<std::uint64_t>(ArgInt(Args, 0)), Desc));
	});
	Bind("Ability", "GetAttribute", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAbilityService* Ability = Maho::GetAbilityService();
		if (Ability == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return MakeNumber(Ability->GetAttributeCurrent(static_cast<std::uint64_t>(ArgInt(Args, 0)),
			ArgString(Args, 1)));
	});
	Bind("Ability", "GrantAbility", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAbilityService* Ability = Maho::GetAbilityService();
		if (Ability == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(Ability->GrantAbility(
			static_cast<std::uint64_t>(ArgInt(Args, 0)),
			static_cast<std::uint64_t>(ArgInt(Args, 1))));
	});
	Bind("Ability", "TryActivate", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAbilityService* Ability = Maho::GetAbilityService();
		if (Ability == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		// The activation RESULT (not a bool): `Succeeded` / `OnCooldown` / `BlockedByTags` is exactly
		// the information a designer's feedback logic needs, and it is a stable enum ordinal.
		return FScriptValue::MakeInt(static_cast<std::int64_t>(Ability->TryActivateAbility(
			static_cast<std::uint64_t>(ArgInt(Args, 0)),
			static_cast<std::uint64_t>(ArgInt(Args, 1)),
			static_cast<std::uint64_t>(ArgInt(Args, 2)))));
	});
	Bind("Ability", "CancelByTag", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAbilityService* Ability = Maho::GetAbilityService();
		if (Ability == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return MakeCount(Ability->CancelAbilitiesByTag(
			static_cast<std::uint64_t>(ArgInt(Args, 0)),
			static_cast<std::uint64_t>(ArgInt(Args, 1))));
	});
	Bind("Ability", "AddOwnedTag", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAbilityService* Ability = Maho::GetAbilityService();
		if (Ability == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Ability->AddOwnedTag(static_cast<std::uint64_t>(ArgInt(Args, 0)),
			static_cast<std::uint64_t>(ArgInt(Args, 1)));
		return FScriptValue::MakeBool(true);
	});
	Bind("Ability", "HasOwnedTag", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAbilityService* Ability = Maho::GetAbilityService();
		return FScriptValue::MakeBool(Ability != nullptr && Ability->HasOwnedTag(
			static_cast<std::uint64_t>(ArgInt(Args, 0)),
			static_cast<std::uint64_t>(ArgInt(Args, 1))));
	});
	Bind("Ability", "GetCooldown", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAbilityService* Ability = Maho::GetAbilityService();
		if (Ability == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return MakeNumber(Ability->GetCooldownRemaining(static_cast<std::uint64_t>(ArgInt(Args, 0)),
			static_cast<std::uint64_t>(ArgInt(Args, 1))));
	});

	// ══ Nav.* (Navigation) ══════════════════════════════════════════════════════════════════════
	// `FindPath` keeps its result in the module's own `LastPath` so the follow-up getters allocate
	// nothing: an AI script that paths every frame pays one search and no copies.
	Bind("Nav", "FindPath", [this](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::INavigationService* Nav = Maho::GetNavigationService();
		if (Nav == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		LastPath = Maho::FNavPathResult{};
		const bool bFound = Nav->FindPath(FVec3{ ArgFloat(Args, 0), ArgFloat(Args, 1),
				ArgFloat(Args, 2) },
			FVec3{ ArgFloat(Args, 3), ArgFloat(Args, 4), ArgFloat(Args, 5) }, LastPath);
		return FScriptValue::MakeBool(bFound && LastPath.bFound);
	});
	Bind("Nav", "GetPathLength", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeNumber(LastPath.TotalLength);
	});
	Bind("Nav", "GetPathPoints", [this](std::span<const FScriptValue>) -> FScriptValue
	{
		return MakeCount(LastPath.Waypoints.size());
	});
	Bind("Nav", "SampleNearestWalkable", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::INavigationService* Nav = Maho::GetNavigationService();
		if (Nav == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(Nav->IsPointWalkable(
			FVec3{ ArgFloat(Args, 0), ArgFloat(Args, 1), ArgFloat(Args, 2) }));
	});
	Bind("Nav", "RebuildDirty", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::INavigationService* Nav = Maho::GetNavigationService();
		return (Nav != nullptr) ? MakeCount(Nav->RebuildDirtyTiles()) : FScriptValue::MakeNil();
	});
	Bind("Nav", "GetDirtyTileCount", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::INavigationService* Nav = Maho::GetNavigationService();
		return (Nav != nullptr) ? MakeCount(Nav->GetDirtyTileCount()) : FScriptValue::MakeNil();
	});
	Bind("Nav", "GetTileCount", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::INavigationService* Nav = Maho::GetNavigationService();
		return (Nav != nullptr) ? MakeCount(Nav->GetTileCount()) : FScriptValue::MakeNil();
	});

	// ══ AI.* (AI) ═══════════════════════════════════════════════════════════════════════════════
	Bind("AI", "CreateStateTreeInstance", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAIService* AI = Maho::GetAIService();
		if (AI == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		const Maho::FStateTreeInstanceHandle Handle = AI->CreateInstance(
			static_cast<std::uint64_t>(ArgInt(Args, 0)),
			static_cast<std::uint64_t>(ArgInt(Args, 1)));
		return Handle.IsValid()
			? FScriptValue::MakeInt(PackHandle(Handle))
			: FScriptValue::MakeNil();
	});
	Bind("AI", "TickStateTree", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAIService* AI = Maho::GetAIService();
		if (AI == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		const Maho::EStateTreeStatusType Status = AI->TickInstance(
			UnpackHandle<Maho::FStateTreeInstanceHandle>(Args, 0), ArgFloat(Args, 1));
		return FScriptValue::MakeInt(static_cast<std::int64_t>(Status));
	});
	Bind("AI", "GetActiveState", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAIService* AI = Maho::GetAIService();
		if (AI == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeInt(static_cast<std::int64_t>(AI->GetActiveStateId(
			UnpackHandle<Maho::FStateTreeInstanceHandle>(Args, 0))));
	});
	Bind("AI", "SendEvent", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAIService* AI = Maho::GetAIService();
		if (AI == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(AI->SendEvent(
			UnpackHandle<Maho::FStateTreeInstanceHandle>(Args, 0), ArgString(Args, 1)));
	});
	Bind("AI", "SetBlackboardFloat", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAIService* AI = Maho::GetAIService();
		if (AI == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Maho::FAIBlackboard* Board = AI->GetBlackboard(
			UnpackHandle<Maho::FStateTreeInstanceHandle>(Args, 0));
		if (Board == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Board->SetFloat(ArgString(Args, 1), ArgFloat(Args, 2));
		return FScriptValue::MakeBool(true);
	});
	Bind("AI", "GetBlackboardFloat", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAIService* AI = Maho::GetAIService();
		if (AI == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		Maho::FAIBlackboard* Board = AI->GetBlackboard(
			UnpackHandle<Maho::FStateTreeInstanceHandle>(Args, 0));
		if (Board == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		const Maho::FAIBlackboardValue* Value = Board->Find(ArgString(Args, 1));
		if (Value == nullptr || !Value->IsNumeric())
		{
			return FScriptValue::MakeDouble(ArgNumber(Args, 2));
		}
		return FScriptValue::MakeDouble((Value->ValueType == Maho::EAIBlackboardValueType::Float)
			? static_cast<double>(Value->FloatValue)
			: static_cast<double>(Value->Int64Value));
	});

	// ══ Anim.* (Animation) ══════════════════════════════════════════════════════════════════════
	// The skeleton / sequence handles never cross the boundary: every verb does find-then-query in one
	// call, so a script cannot hold a handle that the registry has since recycled.
	Bind("Anim", "IsStarted", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IAnimationService* Anim = Maho::GetAnimationService();
		return FScriptValue::MakeBool(Anim != nullptr && Anim->IsStarted());
	});
	Bind("Anim", "GetSequenceLength", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAnimationService* Anim = Maho::GetAnimationService();
		if (Anim == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		const Maho::FAnimSequenceHandle Sequence = Anim->FindSequence(ArgU32(Args, 0));
		return Sequence.IsValid() ? MakeNumber(Anim->GetSequenceLength(Sequence))
								  : FScriptValue::MakeNil();
	});
	Bind("Anim", "GetBoneCount", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAnimationService* Anim = Maho::GetAnimationService();
		if (Anim == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		const Maho::FSkeletonHandle Skeleton = Anim->FindSkeleton(ArgU32(Args, 0));
		return Skeleton.IsValid() ? MakeCount(Anim->GetBoneCount(Skeleton)) : FScriptValue::MakeNil();
	});
	Bind("Anim", "GetBoneParent", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAnimationService* Anim = Maho::GetAnimationService();
		if (Anim == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		const Maho::FSkeletonHandle Skeleton = Anim->FindSkeleton(ArgU32(Args, 0));
		if (!Skeleton.IsValid())
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeInt(static_cast<std::int64_t>(Anim->GetBoneParent(Skeleton,
			ArgU32(Args, 1))));
	});

	// ══ Audio.* (Audio) ═════════════════════════════════════════════════════════════════════════
	Bind("Audio", "Play2D", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAudioService* Audio = Maho::GetAudioService();
		if (Audio == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		const std::int64_t Bus = ArgInt(Args, 1, 0);
		if (Bus < 0 || Bus >= static_cast<std::int64_t>(Maho::KAudioBusCount))
		{
			return FScriptValue::MakeNil();
		}
		const Maho::FAudioVoiceHandle Voice = Audio->Play2D(ArgU32(Args, 0),
			static_cast<Maho::EAudioBusType>(Bus), ArgFloat(Args, 2, 1.0f), ArgBool(Args, 3, false),
			ArgFloat(Args, 4, 1.0f));
		return Voice.IsValid() ? FScriptValue::MakeInt(PackHandle(Voice)) : FScriptValue::MakeNil();
	});
	Bind("Audio", "StopVoice", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAudioService* Audio = Maho::GetAudioService();
		if (Audio == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(Audio->StopVoice(UnpackHandle<Maho::FAudioVoiceHandle>(Args, 0)));
	});
	Bind("Audio", "SetBusVolume", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAudioService* Audio = Maho::GetAudioService();
		const std::int64_t Bus = ArgInt(Args, 0, -1);
		if (Audio == nullptr || Bus < 0 || Bus >= static_cast<std::int64_t>(Maho::KAudioBusCount))
		{
			return FScriptValue::MakeBool(false);
		}
		Audio->SetBusGain(static_cast<Maho::EAudioBusType>(Bus), ArgFloat(Args, 1, 1.0f));
		return FScriptValue::MakeBool(true);
	});
	Bind("Audio", "GetBusVolume", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAudioService* Audio = Maho::GetAudioService();
		const std::int64_t Bus = ArgInt(Args, 0, -1);
		if (Audio == nullptr || Bus < 0 || Bus >= static_cast<std::int64_t>(Maho::KAudioBusCount))
		{
			return FScriptValue::MakeNil();
		}
		return MakeNumber(Audio->GetBusGain(static_cast<Maho::EAudioBusType>(Bus)));
	});
	Bind("Audio", "SetListener", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IAudioService* Audio = Maho::GetAudioService();
		if (Audio == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Maho::FAudioListenerState State = Audio->GetListenerState();
		State.Position = FVec3{ ArgFloat(Args, 0), ArgFloat(Args, 1), ArgFloat(Args, 2) };
		Audio->SetListenerState(State);
		return FScriptValue::MakeBool(true);
	});
	Bind("Audio", "GetClipCount", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IAudioService* Audio = Maho::GetAudioService();
		return (Audio != nullptr) ? MakeCount(Audio->GetClipCount()) : FScriptValue::MakeNil();
	});

	// ══ VFX.* (VFX) ═════════════════════════════════════════════════════════════════════════════
	Bind("VFX", "SpawnSystem", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IVfxService* Vfx = Maho::GetVfxService();
		if (Vfx == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		Maho::FVfxInstanceHandle Handle;
		const FVec3 Position{ ArgFloat(Args, 1), ArgFloat(Args, 2), ArgFloat(Args, 3) };
		if (!Vfx->SpawnSystem(ArgU32(Args, 0), Position, ArgU32(Args, 4, 1u), Handle))
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeInt(PackHandle(Handle));
	});
	Bind("VFX", "DespawnSystem", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IVfxService* Vfx = Maho::GetVfxService();
		if (Vfx == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(Vfx->DespawnInstance(
			UnpackHandle<Maho::FVfxInstanceHandle>(Args, 0)));
	});
	Bind("VFX", "SetTransform", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IVfxService* Vfx = Maho::GetVfxService();
		if (Vfx == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(Vfx->SetInstancePosition(
			UnpackHandle<Maho::FVfxInstanceHandle>(Args, 0),
			FVec3{ ArgFloat(Args, 1), ArgFloat(Args, 2), ArgFloat(Args, 3) }));
	});
	Bind("VFX", "Tick", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IVfxService* Vfx = Maho::GetVfxService();
		if (Vfx == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		// No SDF occlusion provider from a script: `nullptr` is the documented "no voxel occlusion"
		// contract of `IVfxService::Tick`, not a shortcut.
		Vfx->Tick(ArgFloat(Args, 0), nullptr, nullptr);
		return FScriptValue::MakeBool(true);
	});
	Bind("VFX", "GetLiveParticles", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IVfxService* Vfx = Maho::GetVfxService();
		return (Vfx != nullptr) ? MakeCount(Vfx->GetLiveParticleCount()) : FScriptValue::MakeNil();
	});

	// ══ Seq.* (Sequencer) ═══════════════════════════════════════════════════════════════════════
	Bind("Seq", "Play", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::ISequencerService* Sequencer = Maho::GetSequencerService();
		if (Sequencer == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		const Maho::FSequencePlayerHandle Player = Sequencer->CreatePlayer(ArgU32(Args, 0));
		if (!Player.IsValid() || !Sequencer->Play(Player))
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeInt(PackHandle(Player));
	});
	Bind("Seq", "Pause", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::ISequencerService* Sequencer = Maho::GetSequencerService();
		return FScriptValue::MakeBool(Sequencer != nullptr && Sequencer->Pause(
			UnpackHandle<Maho::FSequencePlayerHandle>(Args, 0)));
	});
	Bind("Seq", "Stop", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::ISequencerService* Sequencer = Maho::GetSequencerService();
		return FScriptValue::MakeBool(Sequencer != nullptr && Sequencer->Stop(
			UnpackHandle<Maho::FSequencePlayerHandle>(Args, 0)));
	});
	Bind("Seq", "Scrub", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::ISequencerService* Sequencer = Maho::GetSequencerService();
		return FScriptValue::MakeBool(Sequencer != nullptr && Sequencer->ScrubTo(
			UnpackHandle<Maho::FSequencePlayerHandle>(Args, 0), ArgFloat(Args, 1)));
	});
	Bind("Seq", "GetTime", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::ISequencerService* Sequencer = Maho::GetSequencerService();
		return (Sequencer != nullptr)
			? MakeNumber(Sequencer->GetPlayerTime(
				UnpackHandle<Maho::FSequencePlayerHandle>(Args, 0)))
			: FScriptValue::MakeNil();
	});
	Bind("Seq", "SetLooping", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::ISequencerService* Sequencer = Maho::GetSequencerService();
		return FScriptValue::MakeBool(Sequencer != nullptr && Sequencer->SetLooping(
			UnpackHandle<Maho::FSequencePlayerHandle>(Args, 0), ArgBool(Args, 1, false)));
	});

	// ══ Partition.* (WorldPartition) ════════════════════════════════════════════════════════════
	// W0.6 lands here too: a `LayerBit` above 63 is REFUSED by the service (and logged) instead of
	// being accepted and then silently skipped by the 64-bit cell mask.
	Bind("Partition", "RegisterLayer", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IWorldPartitionService* Partition = Maho::GetWorldPartitionService();
		if (Partition == nullptr)
		{
			return FScriptValue::MakeBool(false);
		}
		Maho::FDataLayerDesc Desc;
		Desc.Name       = ArgString(Args, 0);
		Desc.LayerBit   = ArgU32(Args, 1);
		Desc.ParentName = ArgString(Args, 2);
		const std::int64_t Initial = ArgInt(Args, 3, 2); // `Activated`
		if (Initial < 0 || Initial > 2)
		{
			return FScriptValue::MakeBool(false);
		}
		Desc.InitialStateType = static_cast<Maho::EDataLayerStateType>(Initial);
		return FScriptValue::MakeBool(Partition->RegisterDataLayer(Desc));
	});
	Bind("Partition", "SetLayerState", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IWorldPartitionService* Partition = Maho::GetWorldPartitionService();
		const std::int64_t State = ArgInt(Args, 1, -1);
		if (Partition == nullptr || State < 0 || State > 2)
		{
			return FScriptValue::MakeBool(false);
		}
		return FScriptValue::MakeBool(Partition->SetDataLayerState(ArgString(Args, 0),
			static_cast<Maho::EDataLayerStateType>(State)));
	});
	Bind("Partition", "GetLayerState", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IWorldPartitionService* Partition = Maho::GetWorldPartitionService();
		if (Partition == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		return FScriptValue::MakeInt(static_cast<std::int64_t>(
			Partition->GetEffectiveDataLayerState(ArgString(Args, 0))));
	});
	Bind("Partition", "GetDataLayerEpoch", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IWorldPartitionService* Partition = Maho::GetWorldPartitionService();
		return (Partition != nullptr) ? FScriptValue::MakeInt(
			static_cast<std::int64_t>(Partition->GetDataLayerEpoch()))
									  : FScriptValue::MakeNil();
	});
	Bind("Partition", "GetCellState", [](std::span<const FScriptValue> Args) -> FScriptValue
	{
		Maho::IWorldPartitionService* Partition = Maho::GetWorldPartitionService();
		if (Partition == nullptr)
		{
			return FScriptValue::MakeNil();
		}
		Maho::FCellKey Key;
		Key.GridIndex = ArgU32(Args, 0);
		Key.Level     = static_cast<std::int32_t>(ArgInt(Args, 1));
		Key.CoordX    = ArgInt(Args, 2);
		Key.CoordY    = ArgInt(Args, 3);
		return FScriptValue::MakeInt(static_cast<std::int64_t>(Partition->GetCellState(Key)));
	});
	Bind("Partition", "GetCellCount", [](std::span<const FScriptValue>) -> FScriptValue
	{
		Maho::IWorldPartitionService* Partition = Maho::GetWorldPartitionService();
		return (Partition != nullptr) ? MakeCount(Partition->GetCellCount())
									  : FScriptValue::MakeNil();
	});
}

} // namespace

// `Script` is the only hard runtime dependency: `GameWorld` / `Physics` / `UI` / `Platform` are resolved
// lazily and are optional, which is what lets this plugin install into a Script-only process and answer
// `false` from every function instead of failing to load.
static constexpr const char* KScriptBindingsDependencies[] = { "Script", nullptr };

MAHO_IMPLEMENT_MODULE(FScriptBindingsModule, "ScriptBindings", KScriptBindingsDependencies)