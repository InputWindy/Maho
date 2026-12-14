/// @file
/// @brief `Script.GameplayContract` -- Lua gameplay through the three scripting plugins: a REAL input
///        snapshot drives spawn / move / destroy at a FIXED timestep, `World.SaveState` / `World.LoadState`
///        round-trip the whole world, and an optional callback that is absent is distinguished from one
///        that throws -- at startup, on frame 0 and mid-run.
///
/// WHY THIS CASE EXISTS (R0). The scripting layer is the one place where a defect is invisible in every
/// artefact a reviewer normally reads: the C++ is correct, the log is clean and the renderer draws what it
/// was told -- it was simply told the wrong thing.
///
///   * **`Time.GetFixedDelta()` must be the HOST's fixed step, not `Time.GetDelta()`.** A movement script
///     writes `Position += Speed * Dt`; if the binding forwarded the frame delta (or a wall clock) instead
///     of the fixed step, a fixed-step game would move at a speed that depends on the frame rate. This case
///     pushes a DELIBERATELY DIFFERENT `DeltaSeconds` (0.5 s) and `FixedDeltaSeconds` (1/60 s) into every
///     frame, so a binding that picked the wrong field moves the entity 30x too far -- a difference no
///     screenshot can attribute.
///   * **`Input.WasKeyPressed` is a per-frame RISING EDGE and `Input.IsKeyDown` is a level.** "Spawn once
///     when the key goes down" is only correct if the edge is per frame; a binding that remembered the
///     press would spawn one entity per frame for as long as the key is held.
///   * **`World.SaveState` / `World.LoadState` move a STRING.** The engine's scene document goes out and
///     comes back, entity count and transforms included -- and the plugins write NO FILE, which is what
///     makes "a save never touches the project's source content" a property instead of a promise. The case
///     proves it byte for byte: the bundle it loads from is captured before the run and re-read after it.
///   * **An absent optional callback is not an error; a throwing one is.** `OnStart` may simply not exist
///     (a level with no startup script), while a callback that RAISES must stop the run and be reportable
///     with the frame it happened on. Conflating the two either ignores every real script error or makes
///     every script mandatory, so the distinction is graded here -- the failure text is the only signal a
///     host has, so the case asserts on it (a nil call reads differently from the script's own `error(...)`).
///
/// The script text is written at RUN time under the OS temp root and deleted afterwards: the repository
/// carries no `.lua` fixture and this file names no machine path (R11). Every engine object is reached
/// through `Maho::GetService<T>()` (R3), so the binary links no plugin `.lib`.
#include "TestFramework.h"

#include <Components/StandardComponents.h>
#include <Core/Memory/Memory.h>
#include <ECS/IECS.h>
#include <GameWorld/IGameWorld.h>
#include <Platform/IPlatform.h>
#include <Runtime/EngineRuntime.h>
#include <Script/IScript.h>
#include <ScriptBindings/IScriptBindings.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{

using namespace ::Maho;

// ── the case's own constants ─────────────────────────────────────────────────────────────────────

/// @brief The fixed simulation step the host publishes (`1/60 s`).
constexpr double KFixedDeltaSeconds = 1.0 / 60.0;

/// @brief A frame delta that is deliberately DIFFERENT from the fixed step (see the file comment).
constexpr double KFrameDeltaSeconds = 0.5;

/// @brief How many frames the gameplay scenario runs.
constexpr std::uint64_t KFrameCount = 10u;

/// @brief The virtual key the script movement reads (`VK_D` = `'D'`, the classic strafe-right key).
constexpr std::uint32_t KMoveKey = 0x44u;

/// @brief Where the script itself puts the spawned entity before it starts moving.
constexpr double KSpawnX = 10.0;

/// @brief Metres per second the script moves the entity at.
constexpr double KSpeed = 5.0;

/// @brief How many ticks move the entity: the key goes down on frame 2 and up on frame 7 (`tick 3..7`).
constexpr std::uint64_t KMovingTicks = 5u;

/// @brief The exact X the script must have reached, in the FIXED-step reading.
constexpr double KExpectedX = KSpawnX + KSpeed * KFixedDeltaSeconds * static_cast<double>(KMovingTicks);

/// @brief The X a binding that forwarded `Time.GetDelta()` instead would reach (the discriminator).
constexpr double KWrongDeltaX = KSpawnX + KSpeed * KFrameDeltaSeconds * static_cast<double>(KMovingTicks);

// ── the scratch directory ───────────────────────────────────────────────────────────────────────

/// @brief A unique scratch directory under the OS temp root, removed on scope exit.
class FScopedScratchDirectory
{
public:
	FScopedScratchDirectory()
	{
		std::error_code ErrorCode;
		const std::filesystem::path Root = std::filesystem::temp_directory_path(ErrorCode);
		if (ErrorCode)
		{
			return;
		}
		const auto Tick = static_cast<unsigned long long>(
			std::chrono::steady_clock::now().time_since_epoch().count());
		Path = Root / ("maho_me01_script_" + std::to_string(Tick));
		std::filesystem::remove_all(Path, ErrorCode);
		std::filesystem::create_directories(Path, ErrorCode);
		if (ErrorCode)
		{
			Path.clear();
		}
	}

	FScopedScratchDirectory(const FScopedScratchDirectory&)            = delete;
	FScopedScratchDirectory& operator=(const FScopedScratchDirectory&) = delete;

	~FScopedScratchDirectory()
	{
		if (Path.empty())
		{
			return;
		}
		std::error_code ErrorCode;
		std::filesystem::remove_all(Path, ErrorCode);
	}

	[[nodiscard]] const std::filesystem::path& Get() const noexcept { return Path; }

private:
	std::filesystem::path Path;
};

/// @brief UTF-8 text of a path (the spelling every engine API expects).
[[nodiscard]] std::string PathToUtf8(const std::filesystem::path& Path)
{
	const std::u8string Utf8 = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

/// @brief Writes `Text` as `Relative` under `Root` and returns the absolute path (empty on failure).
[[nodiscard]] std::filesystem::path WriteScript(const std::filesystem::path& Root,
	std::string_view Relative, std::string_view Text)
{
	if (Root.empty())
	{
		return {};
	}
	const std::filesystem::path Target = Root / std::filesystem::path(std::string(Relative));
	std::error_code             ErrorCode;
	std::filesystem::create_directories(Target.parent_path(), ErrorCode);
	if (ErrorCode)
	{
		return {};
	}
	std::ofstream Stream(Target, std::ios::binary | std::ios::trunc);
	if (!Stream)
	{
		return {};
	}
	Stream.write(Text.data(), static_cast<std::streamsize>(Text.size()));
	if (!Stream)
	{
		return {};
	}
	return Target;
}

// ── the engine-side snapshots one frame consists of ─────────────────────────────────────────────

/// @brief The per-frame input snapshot: a real `FInputFrame` with this frame's key EDGES.
[[nodiscard]] FInputFrame MakeInputFrame(std::uint64_t FrameNumber)
{
	FInputFrame Frame;
	Frame.FrameNumber  = FrameNumber;
	Frame.WindowWidth  = 640u;
	Frame.WindowHeight = 360u;

	// The key goes DOWN on frame 2 and UP on frame 7. Nothing else is delivered, so the DOWN-set persists
	// between the two edges -- exactly like a real platform pump, and exactly what makes the level-vs-edge
	// distinction observable.
	if (FrameNumber == 2u)
	{
		FInputEvent Event;
		Event.Type    = EInputEventType::KeyDown;
		Event.KeyCode = KMoveKey;
		Frame.Events.push_back(Event);
	}
	else if (FrameNumber == 7u)
	{
		FInputEvent Event;
		Event.Type    = EInputEventType::KeyUp;
		Event.KeyCode = KMoveKey;
		Frame.Events.push_back(Event);
	}
	return Frame;
}

/// @brief The per-frame clock the host publishes: a fixed step AND a different frame delta on purpose.
[[nodiscard]] FScriptTimeFrame MakeTimeFrame(std::uint64_t FrameNumber)
{
	FScriptTimeFrame Frame;
	Frame.FrameNumber       = FrameNumber;
	Frame.DeltaSeconds      = KFrameDeltaSeconds;
	Frame.FixedDeltaSeconds = KFixedDeltaSeconds;
	Frame.ElapsedSeconds    = static_cast<double>(FrameNumber) * KFrameDeltaSeconds;
	return Frame;
}

/// @brief `true` when `Text` contains `Needle` (case-insensitive ASCII).
[[nodiscard]] bool ContainsFold(std::string_view Text, std::string_view Needle) noexcept
{
	if (Needle.empty() || Needle.size() > Text.size())
	{
		return false;
	}
	const auto Lower = [](char Character) noexcept
	{
		return (Character >= 'A' && Character <= 'Z') ? static_cast<char>(Character - 'A' + 'a') : Character;
	};
	for (std::size_t Start = 0; Start + Needle.size() <= Text.size(); ++Start)
	{
		bool bMatched = true;
		for (std::size_t Index = 0; Index < Needle.size(); ++Index)
		{
			if (Lower(Text[Start + Index]) != Lower(Needle[Index]))
			{
				bMatched = false;
				break;
			}
		}
		if (bMatched)
		{
			return true;
		}
	}
	return false;
}

/// @brief `true` when a call failed because the function DOES NOT EXIST (Lua: "attempt to call a nil value").
///
/// This is the whole "absent optional callback" distinction: a host cannot ask the VM whether a global
/// exists (`IScriptLanguage` deliberately has no such verb), so the error text is the only signal -- and it
/// is a stable one, because every backend reports "this name is not callable" in its own vocabulary.
[[nodiscard]] bool LooksLikeAbsentCallback(std::string_view Error) noexcept
{
	return ContainsFold(Error, "nil value") || ContainsFold(Error, "not a function")
		|| ContainsFold(Error, "is nil");
}

// ── the script texts ───────────────────────────────────────────────────────────────────────────

/// @brief The gameplay script: spawn once on the key EDGE, move by the FIXED step, save / destroy / load.
constexpr std::string_view KGameplayScript = R"LUA(
-- Maho ME-01 gameplay contract fixture (written at RUN time, never committed).
local Ticks = 0
local Spawned = false
local SavedState = nil
local Restored = false

function GetTicks()
	return Ticks
end

function GetSavedLength()
	if SavedState == nil then
		return 0
	end
	return #SavedState
end

function GetSavedState()
	if SavedState == nil then
		return ""
	end
	return SavedState
end

function WasRestored()
	return Restored
end

function OnStart()
	Log.Info("gameplay fixture started (fixed step " .. tostring(Time.GetFixedDelta()) .. ")")
end

function OnTick()
	Ticks = Ticks + 1

	-- SPAWN: once, on the frame the key goes DOWN (a rising edge, not a level).
	if (not Spawned) and Input.WasKeyPressed(68) then
		Spawned = true
		local Entity = World.SpawnEntity("runner")
		World.SetPosition(Entity, 10.0, 0.0, 0.0)
		World.SetBaseColor(Entity, 0.25, 0.5, 0.75, 1.0)
	end

	local Runner = World.FindEntityByName("runner")

	-- MOVE: while the key is HELD, by the FIXED step the host published (never Time.GetDelta()).
	if Runner ~= nil and Input.IsKeyDown(68) then
		local X = World.GetPosition(Runner, 0)
		World.SetPosition(Runner, X + 5.0 * Time.GetFixedDelta(), 0.0, 0.0)
	end

	-- SAVE -> DESTROY -> LOAD: the whole world moves through a STRING.
	if Ticks == 8 then
		SavedState = World.SaveState()
	elseif Ticks == 9 then
		World.DestroyEntity(Runner)
	elseif Ticks == 10 then
		local stale = assert(World.SpawnEntity("temporary"))
		local id = assert(World.GetObjectGuid(stale))
		assert(World.FindObjectByGuid(id) == stale)
		Restored = World.LoadState(SavedState)
		assert(not World.IsAlive(stale) and not World.SetPosition(stale, 1, 2, 3))
		assert(World.FindObjectByGuid(id) == nil and World.GetObjectGuid(stale) == nil)
		assert(World.FindEntityByName("temporary") == nil)
		local fresh = assert(World.SpawnEntity("temporary"))
		assert(World.GetObjectGuid(fresh) ~= id)
		assert(World.DestroyEntity(fresh))
	end
end
)LUA";

/// @brief A module file: the `LoadModule` / `CallMethod` / `ReleaseModule` round trip.
constexpr std::string_view KModuleScript = R"LUA(
local M = { value = 42 }

function M:GetValue()
	return self.value
end

function M:Add(Other)
	self.value = self.value + Other
	return self.value
end

return M
)LUA";

// ── the host loop the acceptance run models ────────────────────────────────────────────────────

/// @brief What one scripted run produced: whether it finished, where it stopped, and how many frames ran.
struct FScriptRunOutcome
{
	bool          bCompleted      = false;
	std::uint64_t CompletedFrames = 0;
	std::string   Stage;   ///< `""` when the run finished, else `startup` / `frame`.
	std::string   Error;   ///< The backend's verbatim message for the stopping failure.
};

/// @brief Runs `ScriptFile` for `FrameCount` frames: startup callback once, then one tick per frame.
///
/// The protocol is the one a game host implements:
///   1. execute the file (a syntax error stops the run at `startup`);
///   2. call the OPTIONAL `OnStart`: an ABSENT function is legal and the run continues, a THROWING one is
///      a startup failure -- the two are told apart by the error text, never by a guess;
///   3. per frame: publish the input and the clock, then call `OnTick`; a failure stops the run and
///      records the frame it happened on.
[[nodiscard]] FScriptRunOutcome RunScriptedFrames(IScriptService& Script, IScriptBindingsService& Bindings,
	std::string_view ScriptPath, std::uint64_t FrameCount)
{
	FScriptRunOutcome Outcome;

	const std::span<const FScriptValue> NoArguments;

	const FScriptCallResult Executed = Script.ExecuteFile(ScriptPath);
	if (!Executed.bSucceeded)
	{
		Outcome.Stage = "startup";
		Outcome.Error = Executed.ErrorMessage;
		return Outcome;
	}

	// ── the OPTIONAL startup callback ────────────────────────────────────────────────────────────
	const FScriptCallResult Started = Script.CallGlobal("OnStart", NoArguments);
	if (!Started.bSucceeded && !LooksLikeAbsentCallback(Started.ErrorMessage))
	{
		Outcome.Stage = "startup";
		Outcome.Error = Started.ErrorMessage;
		return Outcome;
	}

	// ── one tick per frame ───────────────────────────────────────────────────────────────────────
	for (std::uint64_t Frame = 0; Frame < FrameCount; ++Frame)
	{
		Bindings.UpdateInputSnapshot(MakeInputFrame(Frame));
		Bindings.UpdateTimeSnapshot(MakeTimeFrame(Frame));

		const FScriptCallResult Ticked = Script.CallGlobal("OnTick", NoArguments);
		if (!Ticked.bSucceeded)
		{
			Outcome.Stage = "frame";
			Outcome.Error = Ticked.ErrorMessage;
			return Outcome;
		}
		++Outcome.CompletedFrames;
	}

	Outcome.bCompleted = true;
	return Outcome;
}

/// @brief Boots the whole scripting closure and tears it down on every exit path.
class FScopedScriptRuntime
{
public:
	FScopedScriptRuntime() = default;

	FScopedScriptRuntime(const FScopedScriptRuntime&)            = delete;
	FScopedScriptRuntime& operator=(const FScopedScriptRuntime&) = delete;

	~FScopedScriptRuntime() { Runtime.Shutdown(); }

	[[nodiscard]] FEngineRuntime& Get() noexcept { return Runtime; }

private:
	FEngineRuntime Runtime;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The gameplay scenario: input -> spawn / move / destroy, then the save/load round trip
// ══════════════════════════════════════════════════════════════════════════════════════════════════

// One task frame can contain several simulation steps. Inspect changes before
// BuildFrame as well as afterwards, including a step whose Lua code only reads.
void CheckSimulationWriteVersions(Test::FCaseContext& Context, IScriptService& Script,
	IGameWorld& World, FTaskSystem& Tasks)
{
	const auto Host = Tasks.Advance(1);
	const auto Changed = [&](std::uint64_t Since)
	{
		return World.Query().WithAll<FTransformComponent>().WithChanged<FTransformComponent>(Since).Count();
	};
	constexpr std::string_view Commands[] = {
		"assert(World.SpawnEntity('first'))",
		"assert(World.SetPosition(World.FindEntityByName('first'), 3, 4, 5))",
		R"LUA(
			local entity = assert(World.FindEntityByName("first"))
			assert(World.GetPosition(entity, 0) == 3)
			assert(World.GetRotation(entity, 1) == 0)
			assert(World.GetScale(entity, 2) == 1)
		)LUA",
		"assert(World.SpawnEntity('second'))"
	};
	std::uint64_t Step = 0;
	for (const auto Command : Commands)
	{
		const auto Advance = World.BeginSimulationStep(Host, ++Step);
		MAHO_TEST_REQUIRE(Context, Advance.Frame == Step && Advance.Slot == Host.Slot
			&& Advance.RetiredFrame == Host.RetiredFrame && Host.Frame == 1);
		MAHO_TEST_CHECK(Context, World.GetWriteVersion() == Step && World.GetCurrentFrame() == Step);
		const auto Result = Script.ExecuteString(Command, "write-version");
		MAHO_TEST_REQUIRE_MSG(Context, Result.bSucceeded, Result.ErrorMessage);
		// WithChanged selects whole chunks, not individual rows. A creation
		// in an existing chunk can return both entities at step four.
		MAHO_TEST_CHECK(Context, (Changed(Step - 1) > 0) == (Step != 3));
		MAHO_TEST_CHECK(Context, Changed(Step) == 0);
		World.BuildFrame(Tasks, Advance, KFixedDeltaSeconds);
		Tasks.Wait();
		MAHO_TEST_CHECK(Context, World.GetWriteVersion() == Step);
		MAHO_TEST_CHECK(Context, (Changed(Step - 1) > 0) == (Step != 3));
	}
	auto Standalone = Host;
	Standalone.Frame = 5;
	World.BuildFrame(Tasks, Standalone, KFixedDeltaSeconds);
	Tasks.Wait();
	MAHO_TEST_CHECK(Context, World.GetWriteVersion() == 5 && Changed(4) == 0);
	const auto Cleanup = Script.ExecuteString(R"LUA(
		assert(World.DestroyEntity(World.FindEntityByName("first")))
		assert(World.DestroyEntity(World.FindEntityByName("second")))
	)LUA", "version-cleanup");
	MAHO_TEST_REQUIRE_MSG(Context, Cleanup.bSucceeded, Cleanup.ErrorMessage);
}

void CheckGameplayScenario(::Maho::Test::FCaseContext& Context, IScriptService& Script,
	IScriptBindingsService& Bindings, IGameWorld& World, const std::filesystem::path& ScriptPath)
{
	MAHO_TEST_CHECK_MSG(Context, World.GetEntityCount() == 0u,
		"the world must start empty, or 'exact entity count' below means nothing");
	MAHO_TEST_CHECK_MSG(Context, Bindings.GetBoundFunctionCount() > 0u,
		"ScriptBindings must have published its World/Input/Time/Log functions at startup");
	MAHO_TEST_CHECK_MSG(Context, Script.GetLanguageCount() == 1u,
		"exactly one language backend (Lua) must be registered, got "
			+ std::to_string(Script.GetLanguageCount()));
	MAHO_TEST_CHECK(Context, Script.GetActiveLanguage() != nullptr);

	const FScriptRunOutcome Outcome = RunScriptedFrames(Script, Bindings, PathToUtf8(ScriptPath), KFrameCount);
	MAHO_TEST_REQUIRE_MSG(Context, Outcome.bCompleted,
		"the gameplay script must run all " + std::to_string(KFrameCount) + " frames, stopped at '"
			+ Outcome.Stage + "' with '" + Outcome.Error + "'");
	MAHO_TEST_CHECK(Context, Outcome.CompletedFrames == KFrameCount);

	// ── the tick counter proves the loop really ran one tick per frame ───────────────────────────
	const FScriptCallResult Ticks = Script.CallGlobal("GetTicks");
	MAHO_TEST_REQUIRE_MSG(Context, Ticks.bSucceeded, "GetTicks failed: " + Ticks.ErrorMessage);
	MAHO_TEST_CHECK_MSG(Context, Ticks.ReturnValue.AsInt() == static_cast<std::int64_t>(KFrameCount),
		"the script must have ticked exactly once per frame, got "
			+ std::to_string(Ticks.ReturnValue.AsInt()));

	// ── the SAVE/LOAD round trip restored the exact entity count and the exact transform ─────────
	MAHO_TEST_CHECK_MSG(Context, World.GetEntityCount() == 1u,
		"`World.LoadState` must restore the ONE entity the saved document described, got "
			+ std::to_string(World.GetEntityCount()));

	const FScriptCallResult Restored = Script.CallGlobal("WasRestored");
	MAHO_TEST_REQUIRE(Context, Restored.bSucceeded);
	MAHO_TEST_CHECK_MSG(Context, Restored.ReturnValue.AsBool(),
		"`World.LoadState(doc)` must answer true for the document `World.SaveState()` produced");

	// The document itself: it is the engine's reflected `FSceneDocument`, not a string the binding invented.
	const FScriptCallResult SavedState = Script.CallGlobal("GetSavedState");
	MAHO_TEST_REQUIRE(Context, SavedState.bSucceeded);
	const std::string_view Document = SavedState.ReturnValue.AsString();
	MAHO_TEST_CHECK_MSG(Context, !Document.empty(),
		"`World.SaveState()` must return the scene document as a STRING, never write a file");
	MAHO_TEST_CHECK_MSG(Context, Document.find("FSceneDocument") != std::string_view::npos,
		"the document must be the engine's reflected scene type: "
			+ std::string(Document.substr(0, 64)));

	const FScriptCallResult SavedLength = Script.CallGlobal("GetSavedLength");
	MAHO_TEST_REQUIRE(Context, SavedLength.bSucceeded);
	MAHO_TEST_CHECK(Context, SavedLength.ReturnValue.AsInt() == static_cast<std::int64_t>(Document.size()));

	// ── the restored transform is EXACTLY where the script moved it (fixed step, not frame delta) ──
	// The entity was replaced by `LoadState`, so it is found by sweeping the container: the document is
	// authoritative and no script alias survives a load (the binding drops them on purpose).
	std::vector<FEntityChunkView> Chunks;
	World.GetRegistry()->Query().CollectChunks(Chunks);

	FEntity RestoredEntity{};
	std::size_t RowCount = 0;
	for (const FEntityChunkView& Chunk : Chunks)
	{
		for (std::uint32_t Row = 0; Row < Chunk.EntityCount; ++Row)
		{
			RestoredEntity = Chunk.Entities[Row];
			++RowCount;
		}
	}
	MAHO_TEST_REQUIRE_MSG(Context, RowCount == 1u,
		"the restored world must hold exactly the one entity the document described, swept "
			+ std::to_string(RowCount));

	const FTransformComponent* Transform = World.GetComponent<FTransformComponent>(RestoredEntity);
	MAHO_TEST_REQUIRE_MSG(Context, Transform != nullptr,
		"the restored entity must carry the transform the document described");

	const auto Near = [](double Left, double Right) noexcept
	{
		return std::fabs(Left - Right) <= 1.0e-4;
	};
	MAHO_TEST_CHECK_MSG(Context, Near(static_cast<double>(Transform->Position.X), KExpectedX),
		"the entity must have travelled " + std::to_string(KExpectedX) + " (5 m/s x 1/60 s x 5 ticks), got "
			+ std::to_string(Transform->Position.X) + " -- " + std::to_string(KWrongDeltaX)
			+ " would mean the binding forwarded Time.GetDelta() instead of Time.GetFixedDelta()");
	MAHO_TEST_CHECK_MSG(Context, Near(static_cast<double>(Transform->Position.Y), 0.0),
		"the Y the script wrote must survive the round trip: " + std::to_string(Transform->Position.Y));
	MAHO_TEST_CHECK_MSG(Context, Near(static_cast<double>(Transform->Position.Z), 0.0),
		"the Z the script wrote must survive the round trip: " + std::to_string(Transform->Position.Z));

	// The render component the spawn created survives too (the document's component mask said so).
	MAHO_TEST_CHECK_MSG(Context, World.HasComponent<FMeshRenderComponent>(RestoredEntity),
		"`World.SpawnEntity` created a transform AND a render component; both must come back");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Absent vs throwing callbacks -- startup, frame 0, mid-run
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void CheckCallbackClassification(::Maho::Test::FCaseContext& Context, IScriptService& Script,
	IScriptBindingsService& Bindings, const std::filesystem::path& ScratchRoot)
{
	const std::span<const FScriptValue> NoArguments;

	// ── (a) a callback that DOES NOT EXIST: reported, and NOT confused with a script error ────────
	// `OnStart` is optional in the host protocol, so an absent one must be recognisable from the error
	// text alone -- `IScriptLanguage` deliberately has no "does this global exist" verb.
	const FScriptCallResult Absent = Script.CallGlobal("MahoContractNoSuchCallback", NoArguments);
	MAHO_TEST_CHECK_MSG(Context, !Absent.bSucceeded, "calling a global that does not exist must fail");
	MAHO_TEST_CHECK_MSG(Context, LooksLikeAbsentCallback(Absent.ErrorMessage),
		"the failure must read as 'nothing is callable under that name', got: " + Absent.ErrorMessage);

	// ── (b) a callback that THROWS: the script's own message reaches the host verbatim ────────────
	const std::filesystem::path Throwing = WriteScript(ScratchRoot, "throwing.lua", R"LUA(
function OnStart()
	error("maho-contract-startup-boom")
end
)LUA");
	MAHO_TEST_REQUIRE(Context, !Throwing.empty());

	const FScriptRunOutcome StartupFailure =
		RunScriptedFrames(Script, Bindings, PathToUtf8(Throwing), KFrameCount);
	MAHO_TEST_CHECK_MSG(Context, !StartupFailure.bCompleted,
		"a throwing startup callback must STOP the run");
	MAHO_TEST_CHECK_MSG(Context, StartupFailure.Stage == "startup",
		"and it must be reported at the 'startup' stage, got '" + StartupFailure.Stage + "'");
	MAHO_TEST_CHECK_MSG(Context, StartupFailure.CompletedFrames == 0u,
		"no frame may run after a startup failure");
	MAHO_TEST_CHECK_MSG(Context, ContainsFold(StartupFailure.Error, "maho-contract-startup-boom"),
		"the script's own error text must reach the host: " + StartupFailure.Error);

	// ── (c) a callback that throws on the FIRST tick: frame 0 -- not a startup failure ────────────
	const std::filesystem::path FrameZero = WriteScript(ScratchRoot, "frame_zero.lua", R"LUA(
local Ticks = 0
function OnTick()
	Ticks = Ticks + 1
	error("maho-contract-frame0-boom")
end
function GetTicks()
	return Ticks
end
)LUA");
	MAHO_TEST_REQUIRE(Context, !FrameZero.empty());

	const FScriptRunOutcome FrameZeroFailure =
		RunScriptedFrames(Script, Bindings, PathToUtf8(FrameZero), KFrameCount);
	MAHO_TEST_CHECK_MSG(Context, !FrameZeroFailure.bCompleted, "a throwing tick must stop the run");
	MAHO_TEST_CHECK_MSG(Context, FrameZeroFailure.Stage == "frame",
		"the failure is a FRAME failure even when it happens on frame 0, got '" + FrameZeroFailure.Stage + "'");
	MAHO_TEST_CHECK_MSG(Context, FrameZeroFailure.CompletedFrames == 0u,
		"the tick that threw must not be counted as completed");
	MAHO_TEST_CHECK_MSG(Context, ContainsFold(FrameZeroFailure.Error, "maho-contract-frame0-boom"),
		"the script's own error text must reach the host: " + FrameZeroFailure.Error);

	// ── (d) a callback that throws MID-RUN: the run stops at the exact frame ──────────────────────
	const std::filesystem::path MidRun = WriteScript(ScratchRoot, "mid_run.lua", R"LUA(
local Ticks = 0
function OnTick()
	Ticks = Ticks + 1
	if Ticks == 3 then
		error("maho-contract-midrun-boom")
	end
end
function GetTicks()
	return Ticks
end
)LUA");
	MAHO_TEST_REQUIRE(Context, !MidRun.empty());

	const FScriptRunOutcome MidRunFailure =
		RunScriptedFrames(Script, Bindings, PathToUtf8(MidRun), KFrameCount);
	MAHO_TEST_CHECK_MSG(Context, !MidRunFailure.bCompleted, "a mid-run tick error must stop the run");
	MAHO_TEST_CHECK_MSG(Context, MidRunFailure.CompletedFrames == 2u,
		"exactly the two ticks BEFORE the throwing one completed, got "
			+ std::to_string(MidRunFailure.CompletedFrames));
	MAHO_TEST_CHECK_MSG(Context, ContainsFold(MidRunFailure.Error, "maho-contract-midrun-boom"),
		"the script's own error text must reach the host: " + MidRunFailure.Error);

	// ── (e) an ABSENT tick is legal: a script with no `OnTick` is not a script error ──────────────
	const std::filesystem::path NoTick = WriteScript(ScratchRoot, "no_tick.lua", R"LUA(
function OnStart()
	Log.Info("nothing to tick")
end
)LUA");
	MAHO_TEST_REQUIRE(Context, !NoTick.empty());

	const FScriptCallResult Executed = Script.ExecuteFile(PathToUtf8(NoTick));
	MAHO_TEST_REQUIRE_MSG(Context, Executed.bSucceeded, "the no-tick script must load: " + Executed.ErrorMessage);
	const FScriptCallResult Started = Script.CallGlobal("OnStart", NoArguments);
	MAHO_TEST_CHECK_MSG(Context, Started.bSucceeded && Started.ReturnValue.IsNil(),
		"a startup callback that returns nothing must be reported as success + Nil");
	const FScriptCallResult MissingTick = Script.CallGlobal("OnTick", NoArguments);
	MAHO_TEST_CHECK(Context, !MissingTick.bSucceeded);
	MAHO_TEST_CHECK_MSG(Context, LooksLikeAbsentCallback(MissingTick.ErrorMessage),
		"an absent `OnTick` must be distinguishable from a throwing one: " + MissingTick.ErrorMessage);

	// ── (f) the VM is still healthy after every failure above: a script error is caught, never fatal ──
	const FScriptCallResult Healthy = Script.ExecuteString("return 1 + 1", "contract-health");
	MAHO_TEST_CHECK_MSG(Context, Healthy.bSucceeded,
		"the VM must stay usable after a script error (the backend catches it): " + Healthy.ErrorMessage);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) Module lifecycle + the teardown contract
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// The host supplies one fixed delta on every tick. Compare equal-length runs after warmup.
/// FMemory observes the engine allocator, not the Lua VM's private heap.
void CheckArgumentForwarding(::Maho::Test::FCaseContext& Context, IScriptService& Script)
{
	const auto Setup = Script.ExecuteString(R"lua(
		function OnTick(dt) return dt end
		function Mixed(...)
			assert(select("#", ...) == 7)
			local a, b, c, d, e, f, g = ...
			assert(a == nil and b == true and c == 9007199254740993 and math.type(c) == "integer")
			assert(d == nil and e == 0.25 and f == "a\0b" and g == nil)
			return c
		end
		function Nested(a, b)
			local value = Contract.Reenter(a)
			assert(a == 41 and b == "outer")
			return value
		end
		function Count(...) return select("#", ...) end
	)lua", "contract-arguments");
	MAHO_TEST_REQUIRE_MSG(Context, Setup.bSucceeded, Setup.ErrorMessage);
	const std::array Mixed{ FScriptValue::MakeNil(), FScriptValue::MakeBool(true),
		FScriptValue::MakeInt(9007199254740993LL), FScriptValue::MakeNil(),
		FScriptValue::MakeDouble(0.25), FScriptValue::MakeString(std::string_view("a\0b", 3)),
		FScriptValue::MakeNil() };
	const auto Failed = Script.CallGlobal("Mixed", std::span(Mixed).first(2));
	MAHO_TEST_CHECK(Context, !Failed.bSucceeded && ContainsFold(Failed.ErrorMessage, "assertion"));
	const auto Passed = Script.CallGlobal("Mixed", Mixed);
	MAHO_TEST_REQUIRE_MSG(Context, Passed.bSucceeded, Passed.ErrorMessage);
	MAHO_TEST_CHECK(Context, Passed.ReturnValue.AsInt() == 9007199254740993LL);
	const std::array<FScriptValue, 64> Many{};
	MAHO_TEST_CHECK(Context, Script.CallGlobal("Count", Many).ReturnValue.AsInt() == 64);

	MAHO_TEST_REQUIRE(Context, Script.RegisterNativeFunction("Contract", "Reenter",
		[&Script](std::span<const FScriptValue> Args)
		{
			const std::array Inner{ FScriptValue::MakeInt(Args.size() == 1 ? Args[0].AsInt() + 1 : -1) };
			return Script.CallGlobal("OnTick", Inner).ReturnValue;
		}));
	const std::array Outer{ FScriptValue::MakeInt(41), FScriptValue::MakeString("outer") };
	const auto Nested = Script.CallGlobal("Nested", Outer);
	Script.UnregisterNativeModule("Contract");
	MAHO_TEST_REQUIRE_MSG(Context, Nested.bSucceeded, Nested.ErrorMessage);
	MAHO_TEST_CHECK(Context, Nested.ReturnValue.AsInt() == 42);

	const std::array Step{ FScriptValue::MakeDouble(KFixedDeltaSeconds) };
	constexpr int Calls = 4096;
	const auto Measure = [&](std::span<const FScriptValue> Args)
	{
		const auto Warmup = Script.CallGlobal("OnTick", Args);
		MAHO_TEST_CHECK(Context, Warmup.bSucceeded);
		const auto Before = FMemory::CaptureSnapshot();
		for (int I = 0; I < Calls; ++I)
		{
			const auto Result = Script.CallGlobal("OnTick", Args);
			MAHO_TEST_CHECK(Context, Result.bSucceeded && (Args.empty() ? Result.ReturnValue.IsNil()
				: Result.ReturnValue.AsNumber() == KFixedDeltaSeconds));
		}
		return FMemory::CaptureSnapshot().TotalAllocCount - Before.TotalAllocCount;
	};
	const auto Empty = Measure({});
	const auto Fixed = Measure(Step);
#if MAHO_WITH_STATS
	Context.Report("OnTick " + std::to_string(Calls) + " calls, empty allocations=" + std::to_string(Empty)
		+ ", fixed delta allocations=" + std::to_string(Fixed));
	MAHO_TEST_CHECK(Context, Fixed == Empty);
#if defined(MAHO_BUILD_RELEASE)
	// Debug standard-library builds can also allocate iterator-tracking proxies.
	MAHO_TEST_CHECK(Context, Fixed == 0);
#endif
#else
	MAHO_TEST_CHECK(Context, Fixed == 0 && Empty == 0);
#endif
}

void CheckModuleLifecycleAndTeardown(::Maho::Test::FCaseContext& Context, IScriptService& Script,
	IScriptBindingsService& Bindings, const std::filesystem::path& ModulePath)
{
	MAHO_TEST_CHECK(Context, Script.GetLoadedModuleCount() == 0u);

	std::string     Error;
	const FScriptHandle Handle = Script.LoadModule(PathToUtf8(ModulePath), &Error);
	MAHO_TEST_REQUIRE_MSG(Context, Handle.IsValid(), "LoadModule failed: " + Error);
	MAHO_TEST_CHECK_MSG(Context, Script.GetLoadedModuleCount() == 1u,
		"one live module handle: " + std::to_string(Script.GetLoadedModuleCount()));

	const FScriptCallResult Value = Script.CallMethod(Handle, "GetValue");
	MAHO_TEST_REQUIRE_MSG(Context, Value.bSucceeded, "CallMethod failed: " + Value.ErrorMessage);
	MAHO_TEST_CHECK_MSG(Context, Value.ReturnValue.AsInt() == 42,
		"the module's own state must be reachable through `Module:Method`: "
			+ std::to_string(Value.ReturnValue.AsInt()));

	const FScriptValue Seven = FScriptValue::MakeInt(7);
	const std::span<const FScriptValue> Arguments(&Seven, 1u);
	const FScriptCallResult Added = Script.CallMethod(Handle, "Add", Arguments);
	MAHO_TEST_REQUIRE_MSG(Context, Added.bSucceeded, "CallMethod(Add) failed: " + Added.ErrorMessage);
	MAHO_TEST_CHECK_MSG(Context, Added.ReturnValue.AsInt() == 49,
		"the method's argument must reach the script: " + std::to_string(Added.ReturnValue.AsInt()));

	// Releasing the slot invalidates the handle: a stale handle is refused, never dereferenced.
	MAHO_TEST_CHECK(Context, Script.ReleaseModule(Handle));
	MAHO_TEST_CHECK_MSG(Context, Script.GetLoadedModuleCount() == 0u,
		"the released slot must be gone: " + std::to_string(Script.GetLoadedModuleCount()));
	MAHO_TEST_CHECK_MSG(Context, !Script.ReleaseModule(Handle),
		"a second release of the same handle must be refused (the generation moved)");

	// ── `UnbindAll` withdraws the WHOLE published surface: no half-dead function may survive ──────
	MAHO_TEST_CHECK(Context, Bindings.GetBoundFunctionCount() > 0u);
	Bindings.UnbindAll();
	MAHO_TEST_CHECK_MSG(Context, Bindings.GetBoundFunctionCount() == 0u,
		"UnbindAll must withdraw every published function");
	MAHO_TEST_CHECK_MSG(Context, Script.GetNativeFunctionCount() == 0u,
		"and remove them from the service's own cache, or a reload would replay dead closures");

	const FScriptCallResult Withdrawn = Script.ExecuteString("return World.GetEntityCount()", "contract-withdrawn");
	MAHO_TEST_CHECK_MSG(Context, !Withdrawn.bSucceeded,
		"the `World` table must be GONE after UnbindAll: a script that still sees it holds a dangling closure");
	MAHO_TEST_CHECK_MSG(Context, LooksLikeAbsentCallback(Withdrawn.ErrorMessage)
			|| ContainsFold(Withdrawn.ErrorMessage, "index") || ContainsFold(Withdrawn.ErrorMessage, "world"),
		"and the failure must name the missing table: " + Withdrawn.ErrorMessage);

	// A second UnbindAll is idempotent (the module's own Shutdown calls it again).
	Bindings.UnbindAll();
	MAHO_TEST_CHECK(Context, Bindings.GetBoundFunctionCount() == 0u);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) "A save never touches the project's source content" -- proven byte for byte
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Every regular file under `Root`: its bundle-relative path and its exact bytes.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> ReadTree(
	const std::filesystem::path& Root)
{
	std::vector<std::pair<std::string, std::string>> Files;
	if (Root.empty())
	{
		return Files;
	}
	std::error_code ErrorCode;
	for (const std::filesystem::directory_entry& Entry :
		std::filesystem::recursive_directory_iterator(Root, ErrorCode))
	{
		if (!Entry.is_regular_file(ErrorCode) || ErrorCode)
		{
			continue;
		}
		std::ifstream Stream(Entry.path(), std::ios::binary);
		if (!Stream)
		{
			continue;
		}
		std::string Bytes((std::istreambuf_iterator<char>(Stream)), std::istreambuf_iterator<char>());
		Files.emplace_back(PathToUtf8(Entry.path().lexically_relative(Root)), std::move(Bytes));
	}

	// Directory enumeration order is NOT stable (Windows returns it in whatever order the file system
	// hands it out), so the comparison below is only meaningful on a sorted list.
	std::sort(Files.begin(), Files.end(),
		[](const std::pair<std::string, std::string>& Left,
			const std::pair<std::string, std::string>& Right)
		{
			return Left.first < Right.first;
		});
	return Files;
}

void CheckSourceContentUntouched(::Maho::Test::FCaseContext& Context,
	const std::vector<std::pair<std::string, std::string>>& Before,
	const std::filesystem::path& Root, std::string_view What)
{
	const std::vector<std::pair<std::string, std::string>> After = ReadTree(Root);
	MAHO_TEST_CHECK_MSG(Context, After.size() == Before.size(),
		std::string(What) + ": the save/load cycle must not create or delete a source file ("
			+ std::to_string(Before.size()) + " -> " + std::to_string(After.size()) + ")");
	for (std::size_t Index = 0; Index < Before.size() && Index < After.size(); ++Index)
	{
		MAHO_TEST_CHECK_MSG(Context, After[Index].first == Before[Index].first,
			std::string(What) + ": a source file was RENAMED: '" + Before[Index].first + "' -> '"
				+ After[Index].first + "'");
		MAHO_TEST_CHECK_MSG(Context, After[Index].second == Before[Index].second,
			std::string(What) + ": '" + Before[Index].first
				+ "' was MODIFIED by a save -- `World.SaveState` returns a string and writes no file");
	}
}

void RunScriptGameplayContract(::Maho::Test::FCaseContext& Context)
{
	FScopedScriptRuntime Scoped;
	FEngineRuntime&      Runtime = Scoped.Get();

	FEngineConfig Config;
	Config.NumWorkers = 1;
	// The DECLARED dependency closure of the scripting stack, plus the `Archive`/`Reflect` pair
	// `GameWorld::SaveSceneToString` needs (`GameWorld` itself declares only `ECS / Asset /
	// StandardAssets / Log`; the JSON codec is resolved at CALL time and is optional).
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets",
		"GameWorld", "Reflect", "Archive", "Script", "LuaScript", "ScriptBindings" };
	MAHO_TEST_REQUIRE_MSG(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config),
		"the runtime failed to install the scripting stack (see the log for the module that refused)");
	MAHO_TEST_CHECK(Context, Runtime.GetModules().InstalledCount() == 13u);

	IScriptService* Script = ::Maho::GetScriptService();
	MAHO_TEST_REQUIRE_MSG(Context, Script != nullptr, "Script.dll did not publish IScriptService");
	IScriptBindingsService* Bindings = ::Maho::GetScriptBindings();
	MAHO_TEST_REQUIRE_MSG(Context, Bindings != nullptr, "ScriptBindings.dll did not publish IScriptBindingsService");
	IGameWorld* World = ::Maho::GetGameWorld();
	MAHO_TEST_REQUIRE_MSG(Context, World != nullptr, "GameWorld.dll did not publish IGameWorld");

	MAHO_TEST_CHECK(Context, Script->IsInitialized());
	MAHO_TEST_CHECK(Context, !Script->GetScriptsDirectory().empty());

	FScopedScratchDirectory Scratch;
	MAHO_TEST_REQUIRE_MSG(Context, !Scratch.Get().empty(),
		"the OS temp directory is not usable, so the script fixtures cannot be written");

	// The "project content" tree: a manifest plus the script it names. Nothing in it may change.
	std::filesystem::path ContentRoot = Scratch.Get() / std::filesystem::path("content");
	std::error_code       ErrorCode;
	std::filesystem::create_directories(ContentRoot, ErrorCode);
	MAHO_TEST_REQUIRE(Context, !ErrorCode);
	MAHO_TEST_REQUIRE(Context,
		!WriteScript(ContentRoot, "world_scene_manifest.json",
			"{ \"worldName\": \"ContractWorld\", \"meshes\": [], \"instances\": [] }\n").empty());
	const std::filesystem::path GameplayPath =
		WriteScript(ContentRoot, "Scripts/Gameplay.lua", KGameplayScript);
	MAHO_TEST_REQUIRE_MSG(Context, !GameplayPath.empty(), "the gameplay script could not be written");

	const auto ContentBefore = ReadTree(ContentRoot);
	MAHO_TEST_REQUIRE(Context, ContentBefore.size() == 2u);

	MAHO_TEST_REQUIRE(Context, Runtime.GetTaskSystem() != nullptr);
	CheckSimulationWriteVersions(Context, *Script, *World, *Runtime.GetTaskSystem());
	if (Context.IsAborted())
	{
		return;
	}

	// ── the gameplay scenario ────────────────────────────────────────────────────────────────────
	CheckGameplayScenario(Context, *Script, *Bindings, *World, GameplayPath);
	if (Context.IsAborted())
	{
		return;
	}

	// ── "a save never touches the project's source content" ─────────────────────────────────────
	CheckSourceContentUntouched(Context, ContentBefore, ContentRoot, "gameplay save/load");

	// ── the callback classification matrix ──────────────────────────────────────────────────────
	CheckCallbackClassification(Context, *Script, *Bindings, Scratch.Get());
	if (Context.IsAborted())
	{
		return;
	}

	// ── the module lifecycle + the teardown contract ────────────────────────────────────────────
	CheckArgumentForwarding(Context, *Script);
	if (Context.IsAborted())
	{
		return;
	}
	const std::filesystem::path ModulePath = WriteScript(Scratch.Get(), "ModuleFixture.lua", KModuleScript);
	MAHO_TEST_REQUIRE(Context, !ModulePath.empty());
	CheckModuleLifecycleAndTeardown(Context, *Script, *Bindings, ModulePath);
	if (Context.IsAborted())
	{
		return;
	}

	// ── a clean teardown: the world survives, the scripting layer does not ──────────────────────
	MAHO_TEST_CHECK_MSG(Context, World->GetEntityCount() == 1u,
		"nothing in the callback matrix may have mutated the world, got "
			+ std::to_string(World->GetEntityCount()) + " entities");

	Runtime.Shutdown();
	MAHO_TEST_CHECK_MSG(Context, ::Maho::GetScriptService() == nullptr,
		"an unloaded Script must not leave a dangling service pointer behind");
	MAHO_TEST_CHECK_MSG(Context, ::Maho::GetScriptBindings() == nullptr,
		"an unloaded ScriptBindings must not leave a dangling service pointer behind");
	MAHO_TEST_CHECK_MSG(Context, ::Maho::GetGameWorld() == nullptr,
		"an unloaded GameWorld must not leave a dangling service pointer behind");
}

} // namespace

MAHO_TEST_CASE("Script.GameplayContract", RunScriptGameplayContract)
