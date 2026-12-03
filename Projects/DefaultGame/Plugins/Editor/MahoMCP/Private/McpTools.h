/// @file
/// @brief The 6 tool groups (26 tools) and the 6 read-only resources of `MahoMCP.dll` -- the executable
///        half of the protocol (`MahoMCPModule.cpp` owns the JSON-RPC envelope and the frame pump).
///
/// Every tool here obeys the same two rules, and both of them are structural rather than a convention:
///   - **It runs at the frame safety point.** `PumpRequests` drains the transport queue after the host
///     waited its task system, so a tool body may create / destroy entities, enter play mode, load a
///     `.mscene` or read back a frame without racing the frame graph. No tool ever touches a socket,
///     and no transport thread ever touches the ECS.
///   - **Every scene WRITE is recorded in `ITransactionService` BEFORE it is committed.** The reflected
///     path is the one the engine already owns: `Archive` binary "before" image, the edit, `Archive`
///     binary "after" image, `RecordReflectedChangeRaw`. Structural edits (create / destroy / spawn)
///     record a generic command whose `DoFn` re-applies and whose `UndoFn` reverts, so an agent gets
///     multi-step Undo/Redo for free -- which is the entire safety story of an AI-driven editor.
///
/// The sixth group is the LIFECYCLE one: `engine.shutdown` is what lets a remote client (over `stdio` or
/// over TCP) end the session with a real, graceful `exit 0` instead of killing the process out from under
/// the renderer.
///
/// Services are resolved at CALL time through `GetService<T>()` (never cached in this plugin), so an
/// uninstalled `Transaction` / `RenderKit` / `Script` simply turns the matching tools into a clean
/// `isError` result instead of a crash or a stale pointer.
#pragma once

#include "MiniJson.h"

#include <Archive/IArchive.h>
#include <Asset/IAsset.h>
#include <AssimpImporter/IAssimpImporter.h>
#include <GPUDriven/IGPUDriven.h>
#include <Components/StandardComponents.h>
#include <Core/Base/TypeToken.h>
#include <Core/Memory/Memory.h>
#include <ECS/IECS.h>
#include <GameWorld/IGameWorld.h>
#include <Log/ILog.h>
#include <MahoMCP/IMCP.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <Script/IScript.h>
#include <Transaction/ITransaction.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Maho::MCPDetail
{

/// @brief One entry of `tools/list`: a name, a description and a complete JSON Schema document.
struct FToolDescriptor
{
	std::string_view Name;
	std::string_view Description;
	std::string_view InputSchema;
};

/// @brief One entry of `resources/list`: the `maho://` URI, a display name and the payload type.
struct FResourceDescriptor
{
	std::string_view Uri;
	std::string_view Name;
	std::string_view Description;
	std::string_view MimeType;
};

/// @brief The component payload of one entity, gathered so it can be re-created by an Undo.
struct FEntityPayload
{
	bool                  bTransform = false;
	FTransformComponent   Transform{};
	bool                  bVelocity = false;
	FVelocityComponent    Velocity{};
	bool                  bMesh = false;
	FMeshRenderComponent  Mesh{};
	bool                  bCamera = false;
	FCameraComponent      Camera{};
};

/// @brief `std::filesystem::path` from a UTF-8 view, with the non-UTF-8 fallback the engine uses
///        everywhere else (a path handed over on the wire is UTF-8; a mojibake `.../中文目录/...` would
///        otherwise make a written file look absent).
[[nodiscard]] inline std::filesystem::path PathFromUtf8(std::string_view Text)
{
	if (Text.empty())
	{
		return {};
	}
	const std::u8string Utf8(reinterpret_cast<const char8_t*>(Text.data()), Text.size());
	try
	{
		return std::filesystem::path(Utf8);
	}
	catch (const std::exception&)
	{
		return std::filesystem::path(std::string(Text));
	}
}

/// @brief A 3-component vector as a JSON array (`[x, y, z]`) -- the shape the reflection JSON codec
///        reads and writes for `FVec3` fields, so a `scene.patch_component` payload is directly usable
///        as a component field value.
[[nodiscard]] inline FJsonValue MakeVec3Json(const FVec3& Value)
{
	FJsonValue Array = FJsonValue::Array();
	Array.Push(FJsonValue::Number(Value.X));
	Array.Push(FJsonValue::Number(Value.Y));
	Array.Push(FJsonValue::Number(Value.Z));
	return Array;
}

/// @brief A 4-component vector as a JSON array.
[[nodiscard]] inline FJsonValue MakeVec4Json(const FVec4& Value)
{
	FJsonValue Array = FJsonValue::Array();
	Array.Push(FJsonValue::Number(Value.X));
	Array.Push(FJsonValue::Number(Value.Y));
	Array.Push(FJsonValue::Number(Value.Z));
	Array.Push(FJsonValue::Number(Value.W));
	return Array;
}

/// @brief Reads a vector from `[x, y, z]` OR from `{ "X": .., "Y": .., "Z": .. }` (both spellings are
///        accepted, because a hand-written agent payload usually uses the second one).
[[nodiscard]] inline bool ReadVec3(const FJsonValue* Value, FVec3& Out)
{
	if (Value == nullptr)
	{
		return false;
	}
	if (Value->IsArray() && Value->GetSize() >= 3)
	{
		Out = FVec3{ static_cast<float>(Value->At(0)->AsNumber()),
			static_cast<float>(Value->At(1)->AsNumber()),
			static_cast<float>(Value->At(2)->AsNumber()) };
		return true;
	}
	if (Value->IsObject())
	{
		Out = FVec3{ static_cast<float>(Value->Find("X") != nullptr ? Value->Find("X")->AsNumber() : 0.0),
			static_cast<float>(Value->Find("Y") != nullptr ? Value->Find("Y")->AsNumber() : 0.0),
			static_cast<float>(Value->Find("Z") != nullptr ? Value->Find("Z")->AsNumber() : 0.0) };
		return true;
	}
	return false;
}

/// @brief Reads a 4-component vector from `[r, g, b, a]` or from an object with `X/Y/Z/W` keys.
[[nodiscard]] inline bool ReadVec4(const FJsonValue* Value, FVec4& Out)
{
	if (Value == nullptr)
	{
		return false;
	}
	if (Value->IsArray() && Value->GetSize() >= 3)
	{
		Out = FVec4{ static_cast<float>(Value->At(0)->AsNumber()),
			static_cast<float>(Value->At(1)->AsNumber()),
			static_cast<float>(Value->At(2)->AsNumber()),
			Value->GetSize() >= 4 ? static_cast<float>(Value->At(3)->AsNumber()) : 1.0f };
		return true;
	}
	if (Value->IsObject())
	{
		Out = FVec4{ static_cast<float>(Value->Find("X") != nullptr ? Value->Find("X")->AsNumber() : 0.0),
			static_cast<float>(Value->Find("Y") != nullptr ? Value->Find("Y")->AsNumber() : 0.0),
			static_cast<float>(Value->Find("Z") != nullptr ? Value->Find("Z")->AsNumber() : 0.0),
			Value->Find("W") != nullptr ? static_cast<float>(Value->Find("W")->AsNumber()) : 1.0f };
		return true;
	}
	return false;
}

/// @brief Maps the four component spellings an agent may use to their process-unique type token.
[[nodiscard]] inline const void* ResolveComponentTypeId(std::string_view Name)
{
	if (Name == "Transform")
	{
		return TypeToken<FTransformComponent>();
	}
	if (Name == "Velocity")
	{
		return TypeToken<FVelocityComponent>();
	}
	if (Name == "MeshRender" || Name == "Mesh")
	{
		return TypeToken<FMeshRenderComponent>();
	}
	if (Name == "Camera")
	{
		return TypeToken<FCameraComponent>();
	}
	return nullptr;
}

/// @brief The canonical spelling of a component token (the one `scene.get_entity` reports).
[[nodiscard]] inline std::string_view ComponentNameForTypeId(const void* TypeId)
{
	if (TypeId == TypeToken<FTransformComponent>())
	{
		return "Transform";
	}
	if (TypeId == TypeToken<FVelocityComponent>())
	{
		return "Velocity";
	}
	if (TypeId == TypeToken<FMeshRenderComponent>())
	{
		return "MeshRender";
	}
	if (TypeId == TypeToken<FCameraComponent>())
	{
		return "Camera";
	}
	return {};
}

/// @brief Every live entity of the ACTIVE container, in chunk sweep order.
///
/// An EMPTY query descriptor matches every archetype (including the zero-component one), which is what
/// makes this a true "all entities" walk rather than "all entities with a transform".
inline void CollectEntities(IGameWorld& World, std::vector<FEntity>& OutEntities)
{
	OutEntities.clear();
	IECSRegistry* Registry = World.GetRegistry();
	if (Registry == nullptr)
	{
		return;
	}
	FEntityQueryDesc             Query{};
	std::vector<FEntityChunkView> Chunks;
	Registry->QueryChunksRaw(Query, Chunks);
	for (const FEntityChunkView& Chunk : Chunks)
	{
		for (const FEntity& Entity : Chunk.GetEntities())
		{
			OutEntities.push_back(Entity);
		}
	}
}

/// @brief Re-creates one entity from a gathered payload (the Undo half of a structural edit).
[[nodiscard]] inline FEntity SpawnEntityFromPayload(IGameWorld& World, const FEntityPayload& Payload)
{
	IECSRegistry* Registry = World.GetRegistry();
	if (Registry == nullptr)
	{
		return KInvalidEntity;
	}

	std::array<FComponentTypeDesc, 4> Descs{};
	std::array<const void*, 4>        Data{};
	std::size_t                       Count = 0;
	if (Payload.bTransform)
	{
		Descs[Count] = MakeComponentDesc<FTransformComponent>();
		Data[Count]  = &Payload.Transform;
		++Count;
	}
	if (Payload.bVelocity)
	{
		Descs[Count] = MakeComponentDesc<FVelocityComponent>();
		Data[Count]  = &Payload.Velocity;
		++Count;
	}
	if (Payload.bMesh)
	{
		Descs[Count] = MakeComponentDesc<FMeshRenderComponent>();
		Data[Count]  = &Payload.Mesh;
		++Count;
	}
	if (Payload.bCamera)
	{
		Descs[Count] = MakeComponentDesc<FCameraComponent>();
		Data[Count]  = &Payload.Camera;
		++Count;
	}

	return Registry->CreateEntityRaw(
		std::span<const FComponentTypeDesc>(Descs.data(), Count),
		std::span<const void* const>(Data.data(), Count));
}

/// @brief Gathers every standard component an entity owns (the snapshot an Undo restores).
inline void GatherPayload(IGameWorld& World, FEntity Entity, FEntityPayload& OutPayload)
{
	OutPayload = FEntityPayload{};
	IECSRegistry* Registry = World.GetRegistry();
	if (Registry == nullptr)
	{
		return;
	}
	if (const auto* Transform = static_cast<const FTransformComponent*>(
			Registry->GetComponentConstRaw(Entity, TypeToken<FTransformComponent>())))
	{
		OutPayload.bTransform = true;
		OutPayload.Transform  = *Transform;
	}
	if (const auto* Velocity = static_cast<const FVelocityComponent*>(
			Registry->GetComponentConstRaw(Entity, TypeToken<FVelocityComponent>())))
	{
		OutPayload.bVelocity = true;
		OutPayload.Velocity  = *Velocity;
	}
	if (const auto* Mesh = static_cast<const FMeshRenderComponent*>(
			Registry->GetComponentConstRaw(Entity, TypeToken<FMeshRenderComponent>())))
	{
		OutPayload.bMesh = true;
		OutPayload.Mesh  = *Mesh;
	}
	if (const auto* Camera = static_cast<const FCameraComponent*>(
			Registry->GetComponentConstRaw(Entity, TypeToken<FCameraComponent>())))
	{
		OutPayload.bCamera = true;
		OutPayload.Camera  = *Camera;
	}
}

/// @brief Reads the extent of a real PNG (`IHDR`), so `inspect.capture_frame` reports what the FILE
///        says instead of what the code hoped it wrote.
[[nodiscard]] inline bool ReadPngHeader(std::string_view Path, std::uint32_t& OutWidth,
	std::uint32_t& OutHeight, std::uint64_t& OutBytes)
{
	OutWidth  = 0;
	OutHeight = 0;
	OutBytes  = 0;

	std::error_code ErrorCode;
	const std::filesystem::path Physical = PathFromUtf8(Path);
	if (!std::filesystem::exists(Physical, ErrorCode) || ErrorCode)
	{
		return false;
	}
	OutBytes = static_cast<std::uint64_t>(std::filesystem::file_size(Physical, ErrorCode));
	if (ErrorCode)
	{
		OutBytes = 0;
	}

	std::ifstream File(Physical, std::ios::binary);
	if (!File.is_open())
	{
		return false;
	}
	unsigned char Header[33] = {};
	File.read(reinterpret_cast<char*>(Header), sizeof(Header));
	if (File.gcount() != static_cast<std::streamsize>(sizeof(Header)))
	{
		return false;
	}
	static constexpr unsigned char KSignature[8] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
	for (std::size_t Index = 0; Index < 8; ++Index)
	{
		if (Header[Index] != KSignature[Index])
		{
			return false;
		}
	}
	if (Header[12] != 'I' || Header[13] != 'H' || Header[14] != 'D' || Header[15] != 'R')
	{
		return false;
	}
	const auto ReadBigEndian = [](const unsigned char* Bytes) -> std::uint32_t
	{
		return (static_cast<std::uint32_t>(Bytes[0]) << 24) | (static_cast<std::uint32_t>(Bytes[1]) << 16)
			| (static_cast<std::uint32_t>(Bytes[2]) << 8) | static_cast<std::uint32_t>(Bytes[3]);
	};
	OutWidth  = ReadBigEndian(Header + 16);
	OutHeight = ReadBigEndian(Header + 20);
	return OutWidth > 0 && OutHeight > 0;
}

/// @brief `ELogLevel` as the lowercase name an agent can filter on.
[[nodiscard]] inline std::string_view LogLevelName(ELogLevel Level) noexcept
{
	switch (Level)
	{
	case ELogLevel::Trace:    return "trace";
	case ELogLevel::Debug:    return "debug";
	case ELogLevel::Info:     return "info";
	case ELogLevel::Warn:     return "warn";
	case ELogLevel::Error:    return "error";
	case ELogLevel::Critical: return "critical";
	}
	return "info";
}

/// @brief Parses `Archive`'s JSON output into a DOM node so a tool can embed it as a STRUCTURE rather
///        than as a doubly-encoded string.
[[nodiscard]] inline FJsonValue ParseEmbeddedJson(std::string_view JsonText)
{
	FJsonValue  Value;
	std::string Error;
	if (ParseJson(JsonText, Value, Error))
	{
		return Value;
	}
	return FJsonValue::String(JsonText);
}

/// @brief One gathered render/timing/memory/log snapshot, shared by `inspect.*` and the resources.
/// @brief The GPU-Driven pipeline's per-frame counters, as one JSON object.
///
/// This is the observability half of the GPU-Driven plan: an agent driving the editor can ask "how many
/// instances are resident, how many survived the cull, how many draws did the CPU issue, and is the upload
/// path silent" WITHOUT the frame loop having to publish anything -- `FGPUDrivenFrameStats` is already the
/// authoritative snapshot of the last recorded frame, and `GetUploadedBytesTotal` is monotonic.
[[nodiscard]] inline FJsonValue BuildGpuDrivenJson()
{
	FJsonValue Result = FJsonValue::Object();
	IGPUDrivenService* Driven = GetGPUDriven();
	if (Driven == nullptr)
	{
		Result.Set("available", FJsonValue::Bool(false));
		Result.Set("reason", FJsonValue::String("GPUDriven.dll is not installed"));
		return Result;
	}

	const FGPUDrivenFrameStats Stats = Driven->GetLastFrameStats();
	Result.Set("available", FJsonValue::Bool(Driven->IsInitialized()));
	Result.Set("initialized", FJsonValue::Bool(Driven->IsInitialized()));
	Result.Set("views", FJsonValue::Integer(static_cast<std::int64_t>(Driven->GetViewCount())));
	Result.Set("instances", FJsonValue::Integer(static_cast<std::int64_t>(Stats.Instances)));
	Result.Set("visible", FJsonValue::Integer(static_cast<std::int64_t>(Stats.Visible)));
	Result.Set("scattered", FJsonValue::Integer(static_cast<std::int64_t>(Stats.Scattered)));
	Result.Set("drawCalls", FJsonValue::Integer(static_cast<std::int64_t>(Stats.DrawCalls)));
	Result.Set("meshRanges", FJsonValue::Integer(static_cast<std::int64_t>(Driven->GetMeshRangeCount())));
	Result.Set("poolVertices", FJsonValue::Integer(static_cast<std::int64_t>(Driven->GetPoolVertexCount())));
	Result.Set("poolVertices", FJsonValue::Integer(static_cast<std::int64_t>(Driven->GetPoolVertexCount())));
	Result.Set("uploadedBytesTotal",
		FJsonValue::Integer(static_cast<std::int64_t>(Driven->GetUploadedBytesTotal())));
	// The cull ratio is what makes the number actionable: 1.0 means nothing was culled.
	Result.Set("culledRatio", FJsonValue::Number(Stats.Instances == 0u ? 0.0
		: 1.0 - static_cast<double>(Stats.Visible) / static_cast<double>(Stats.Instances)));
	return Result;
}

[[nodiscard]] inline FJsonValue BuildGpuTimingsJson(IRenderService* Render)
{
	FJsonValue Result = FJsonValue::Object();
	if (Render == nullptr)
	{
		Result.Set("available", FJsonValue::Bool(false));
		Result.Set("reason", FJsonValue::String("Render.dll is not installed"));
		return Result;
	}

	std::vector<FRDGPassGpuTiming> Timings;
	const bool                     bAvailable = Render->GetLastFrameGpuTimings(Timings);
	double                         TotalMs    = 0.0;
	FJsonValue                     Passes     = FJsonValue::Array();
	for (const FRDGPassGpuTiming& Timing : Timings)
	{
		FJsonValue Pass = FJsonValue::Object();
		Pass.Set("name", FJsonValue::String(Timing.PassName));
		Pass.Set("durationMs", FJsonValue::Number(Timing.DurationMs));
		Passes.Push(std::move(Pass));
		TotalMs += Timing.DurationMs;
	}

	Result.Set("available", FJsonValue::Bool(bAvailable));
	Result.Set("passCount", FJsonValue::Integer(static_cast<std::int64_t>(Timings.size())));
	Result.Set("totalMs", FJsonValue::Number(TotalMs));
	Result.Set("passes", std::move(Passes));
	return Result;
}

/// @brief `FMemory::CaptureSnapshot()` as a per-tag JSON table (current / peak bytes, alloc counts).
[[nodiscard]] inline FJsonValue BuildMemorySnapshotJson()
{
	const FMemorySnapshot Snapshot = FMemory::CaptureSnapshot();

	FJsonValue Tags = FJsonValue::Array();
	for (std::size_t Index = 0; Index < Snapshot.Tags.size(); ++Index)
	{
		const FMemoryTagStats& Stats = Snapshot.Tags[Index];
		FJsonValue             Tag   = FJsonValue::Object();
		Tag.Set("tag", FJsonValue::String(FMemory::GetTagName(static_cast<EMemoryTag>(Index))));
		Tag.Set("currentBytes", FJsonValue::Integer(static_cast<std::int64_t>(Stats.CurrentBytes)));
		Tag.Set("peakBytes", FJsonValue::Integer(static_cast<std::int64_t>(Stats.PeakBytes)));
		Tag.Set("allocCount", FJsonValue::Integer(static_cast<std::int64_t>(Stats.AllocCount)));
		Tag.Set("freeCount", FJsonValue::Integer(static_cast<std::int64_t>(Stats.FreeCount)));
		Tags.Push(std::move(Tag));
	}

	FJsonValue Result = FJsonValue::Object();
	Result.Set("tags", std::move(Tags));
	Result.Set("totalCurrentBytes", FJsonValue::Integer(static_cast<std::int64_t>(Snapshot.TotalCurrentBytes)));
	Result.Set("totalPeakBytes", FJsonValue::Integer(static_cast<std::int64_t>(Snapshot.TotalPeakBytes)));
	Result.Set("totalAllocCount", FJsonValue::Integer(static_cast<std::int64_t>(Snapshot.TotalAllocCount)));
	Result.Set("totalFreeCount", FJsonValue::Integer(static_cast<std::int64_t>(Snapshot.TotalFreeCount)));
	return Result;
}

/// @brief The most recent `MaxCount` log entries, newest last (an agent reads the tail).
[[nodiscard]] inline FJsonValue BuildRecentLogsJson(ILog* Log, std::size_t MaxCount)
{
	FJsonValue Result = FJsonValue::Object();
	if (Log == nullptr)
	{
		Result.Set("available", FJsonValue::Bool(false));
		Result.Set("reason", FJsonValue::String("Log.dll is not installed"));
		return Result;
	}

	std::vector<FLogEntry> Entries;
	Log->CopyRecentEntries(0, Entries);
	const std::size_t Begin = Entries.size() > MaxCount ? Entries.size() - MaxCount : 0u;

	FJsonValue List = FJsonValue::Array();
	for (std::size_t Index = Begin; Index < Entries.size(); ++Index)
	{
		const FLogEntry& Entry    = Entries[Index];
		FJsonValue       EntryObj = FJsonValue::Object();
		EntryObj.Set("sequence", FJsonValue::Integer(static_cast<std::int64_t>(Entry.Sequence)));
		EntryObj.Set("level", FJsonValue::String(LogLevelName(Entry.Level)));
		EntryObj.Set("timestamp", FJsonValue::String(Entry.Timestamp));
		EntryObj.Set("category", FJsonValue::String(Entry.Category));
		EntryObj.Set("message", FJsonValue::String(Entry.Message));
		List.Push(std::move(EntryObj));
	}

	Result.Set("available", FJsonValue::Bool(true));
	Result.Set("count", FJsonValue::Integer(static_cast<std::int64_t>(List.GetSize())));
	Result.Set("entries", std::move(List));
	return Result;
}

/// @brief The toolset: one instance per `tools/call` / `resources/read`, holding the frame control the
///        call may write (`sim.step_frames`).
class FMcpToolset
{
public:
	explicit FMcpToolset(FMCPFrameControl& InFrameControl) noexcept : Control(InFrameControl) {}

	FMcpToolset(const FMcpToolset&)            = delete;
	FMcpToolset& operator=(const FMcpToolset&) = delete;

	// ── Catalogue ──────────────────────────────────────────────────────────────────────────

	[[nodiscard]] static const std::vector<FToolDescriptor>& GetTools()
	{
		static const std::vector<FToolDescriptor> Tools = BuildToolCatalogue();
		return Tools;
	}

	[[nodiscard]] static const std::vector<FResourceDescriptor>& GetResources()
	{
		static const std::vector<FResourceDescriptor> Resources = {
			{ "maho://scene/summary", "Scene summary",
				"Entity count, play-mode flag and every live entity id of the ACTIVE container.",
				"application/json" },
			{ "maho://scene/document", "Scene document",
				"The ACTIVE container serialized as a `.mscene` document (the same bytes `scene.save` writes).",
				"application/json" },
			{ "maho://assets/registry", "Asset registry",
				"Every indexed `.masset`: guid, type name, physical/virtual path and dependency edges.",
				"application/json" },
			{ "maho://profiler/gpu_timings", "GPU timings",
				"Per-RDG-pass GPU milliseconds of the most recently completed profiled frame.",
				"application/json" },
			{ "maho://memory/snapshot", "Memory snapshot",
				"`FMemory::CaptureSnapshot()`: current/peak bytes per allocation tag.",
				"application/json" },
			{ "maho://history/transactions", "Transaction history",
				"`ITransactionService::ExportHistoryJson()`: the multi-step undo/redo audit trail.",
				"application/json" },
		};
		return Resources;
	}

	// ── `tools/call` ───────────────────────────────────────────────────────────────────────

	/// @brief Executes one tool.
	/// @param[out] OutResult   The JSON payload embedded in the MCP `content[0].text`.
	/// @param[out] OutError    A JSON-RPC `-32602` reason (invalid arguments) when this returns `false`.
	/// @param[out] bOutIsError The MCP `isError` flag (the tool RAN but failed).
	/// @return `false` when the call itself is malformed (unknown tool / missing required argument).
	[[nodiscard]] bool CallTool(std::string_view Name, const FJsonValue& Arguments,
		FJsonValue& OutResult, std::string& OutError, bool& bOutIsError)
	{
		bOutIsError = false;

		if (Name == "scene.list_entities")   { return Guard([&] { return ToolSceneListEntities(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "scene.get_entity")      { return Guard([&] { return ToolSceneGetEntity(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "scene.create_entity")   { return Guard([&] { return ToolSceneCreateEntity(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "scene.patch_component") { return Guard([&] { return ToolScenePatchComponent(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "scene.destroy_entity")  { return Guard([&] { return ToolSceneDestroyEntity(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "scene.spawn_prefab")    { return Guard([&] { return ToolSceneSpawnPrefab(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "scene.save")            { return Guard([&] { return ToolSceneSave(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "scene.load")            { return Guard([&] { return ToolSceneLoad(Arguments, OutResult, bOutIsError); }, OutError); }

		if (Name == "asset.import_dcc")      { return Guard([&] { return ToolAssetImportDcc(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "asset.import_image")    { return Guard([&] { return ToolAssetImportImage(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "asset.scan_content")    { return Guard([&] { return ToolAssetScanContent(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "asset.list_registry")   { return Guard([&] { return ToolAssetListRegistry(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "asset.reload")          { return Guard([&] { return ToolAssetReload(Arguments, OutResult, bOutIsError); }, OutError); }

		if (Name == "script.exec_lua")       { return Guard([&] { return ToolScriptExecLua(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "script.reload_file")    { return Guard([&] { return ToolScriptReloadFile(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "sim.enter_play")        { return Guard([&] { return ToolSimEnterPlay(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "sim.exit_play")         { return Guard([&] { return ToolSimExitPlay(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "sim.step_frames")       { return Guard([&] { return ToolSimStepFrames(Arguments, OutResult, bOutIsError); }, OutError); }

		if (Name == "inspect.capture_frame") { return Guard([&] { return ToolInspectCaptureFrame(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "inspect.gpu_timings")   { return Guard([&] { return ToolInspectGpuTimings(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "inspect.gpu_driven")    { return Guard([&] { return ToolInspectGpuDriven(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "inspect.memory_snapshot") { return Guard([&] { return ToolInspectMemorySnapshot(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "inspect.recent_logs")   { return Guard([&] { return ToolInspectRecentLogs(Arguments, OutResult, bOutIsError); }, OutError); }

		if (Name == "history.undo")          { return Guard([&] { return ToolHistoryUndo(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "history.redo")          { return Guard([&] { return ToolHistoryRedo(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "history.list")          { return Guard([&] { return ToolHistoryList(Arguments, OutResult, bOutIsError); }, OutError); }

		if (Name == "engine.shutdown")       { return Guard([&] { return ToolEngineShutdown(Arguments, OutResult, bOutIsError); }, OutError); }

		OutError = "unknown tool '" + std::string(Name) + "'";
		return false;
	}

	// ── `resources/read` ──────────────────────────────────────────────────────────────────

	/// @brief Renders one `maho://` resource as pretty JSON text.
	/// @return `false` (with `OutError`) for an unknown URI or a missing service.
	[[nodiscard]] bool ReadResource(std::string_view Uri, std::string& OutText, std::string& OutError)
	{
		FJsonValue Result = FJsonValue::Object();
		if (Uri == "maho://scene/summary")
		{
			IGameWorld* World = GetGameWorld();
			if (World == nullptr)
			{
				OutError = "GameWorld.dll is not installed";
				return false;
			}
			std::vector<FEntity> Entities;
			CollectEntities(*World, Entities);
			Result.Set("playMode", FJsonValue::Bool(World->IsInPlayMode()));
			Result.Set("entityCount", FJsonValue::Integer(static_cast<std::int64_t>(Entities.size())));
			FJsonValue Ids = FJsonValue::Array();
			for (const FEntity& Entity : Entities)
			{
				FJsonValue Id = FJsonValue::Object();
				Id.Set("index", FJsonValue::Integer(Entity.Index));
				Id.Set("generation", FJsonValue::Integer(Entity.Generation));
				Ids.Push(std::move(Id));
			}
			Result.Set("entities", std::move(Ids));
		}
		else if (Uri == "maho://scene/document")
		{
			IGameWorld* World = GetGameWorld();
			if (World == nullptr)
			{
				OutError = "GameWorld.dll is not installed";
				return false;
			}
			std::string Document;
			if (!World->SaveSceneToString(Document))
			{
				OutError = "the active scene could not be serialized (Archive.dll / Reflect.dll missing?)";
				return false;
			}
			OutText = Document;
			return true;
		}
		else if (Uri == "maho://assets/registry")
		{
			IAssetService* Asset = GetAssetService();
			if (Asset == nullptr)
			{
				OutError = "Asset.dll is not installed";
				return false;
			}
			FJsonValue Entries = FJsonValue::Array();
			for (const FAssetRegistryEntry& Entry : Asset->ListRegistryEntries())
			{
				FJsonValue Item = FJsonValue::Object();
				Item.Set("guid", FJsonValue::String(GuidToString(Entry.Guid)));
				Item.Set("typeName", FJsonValue::String(Entry.TypeName));
				Item.Set("physicalPath", FJsonValue::String(Entry.PhysicalPath));
				Item.Set("virtualPath", FJsonValue::String(Entry.VirtualPath));
				FJsonValue Dependencies = FJsonValue::Array();
				for (const FAssetGuid& Dependency : Entry.Dependencies)
				{
					Dependencies.Push(FJsonValue::String(GuidToString(Dependency)));
				}
				Item.Set("dependencies", std::move(Dependencies));
				Entries.Push(std::move(Item));
			}
			Result.Set("count", FJsonValue::Integer(static_cast<std::int64_t>(Entries.GetSize())));
			Result.Set("entries", std::move(Entries));
		}
		else if (Uri == "maho://profiler/gpu_timings")
		{
			Result = BuildGpuTimingsJson(GetRenderService());
		}
		else if (Uri == "maho://memory/snapshot")
		{
			Result = BuildMemorySnapshotJson();
		}
		else if (Uri == "maho://history/transactions")
		{
			ITransactionService* Transaction = GetTransactionService();
			if (Transaction == nullptr)
			{
				OutError = "Transaction.dll is not installed";
				return false;
			}
			const std::string History = Transaction->ExportHistoryJson();
			OutText = ParseEmbeddedJson(History).Serialize(2);
			return true;
		}
		else
		{
			OutError = "unknown resource uri '" + std::string(Uri) + "'";
			return false;
		}

		OutText = Result.Serialize(2);
		return true;
	}

private:
	// ── Argument helpers ─────────────────────────────────────────────────────────────────

	/// @brief Runs one tool, translating "invalid arguments" into a `false` return plus `OutError`.
	///        A tool that rejects its arguments leaves the human reason in `ArgumentError`.
	template <typename TFunc>
	[[nodiscard]] bool Guard(TFunc&& Body, std::string& OutError)
	{
		ArgumentError.clear();
		if (Body())
		{
			return true;
		}
		OutError = ArgumentError.empty() ? std::string("invalid arguments") : ArgumentError;
		return false;
	}

	[[nodiscard]] static const FJsonValue* GetArgument(const FJsonValue& Arguments, std::string_view Key)
	{
		return Arguments.IsObject() ? Arguments.Find(Key) : nullptr;
	}

	[[nodiscard]] static std::string GetStringArgument(const FJsonValue& Arguments, std::string_view Key,
		std::string_view Default = {})
	{
		const FJsonValue* Value = GetArgument(Arguments, Key);
		return Value != nullptr ? std::string(Value->AsString(Default)) : std::string(Default);
	}

	/// @brief Resolves `{ index, generation? }` to a live entity.
	/// @return `false` with `OutError` when the handle is malformed or dead.
	[[nodiscard]] static bool ResolveEntityArgument(IGameWorld& World, const FJsonValue& Arguments,
		FEntity& OutEntity, std::string& OutError)
	{
		const FJsonValue* Index = GetArgument(Arguments, "index");
		if (Index == nullptr || !Index->IsNumber())
		{
			OutError = "'index' is required and must be an integer";
			return false;
		}
		const auto EntityIndex = static_cast<std::uint32_t>((std::max)(std::int64_t{ 0 }, Index->AsInt()));

		const FJsonValue* Generation = GetArgument(Arguments, "generation");
		if (Generation != nullptr && Generation->IsNumber())
		{
			OutEntity = FEntity{ EntityIndex,
				static_cast<std::uint32_t>((std::max)(std::int64_t{ 0 }, Generation->AsInt())) };
			if (!World.IsAlive(OutEntity))
			{
				OutError = "entity is not alive (stale index/generation)";
				return false;
			}
			return true;
		}

		// No generation given: accept the first LIVE slot with that index (a friendlier spelling for an
		// agent that just read `scene.list_entities`).
		std::vector<FEntity> Entities;
		CollectEntities(World, Entities);
		for (const FEntity& Candidate : Entities)
		{
			if (Candidate.Index == EntityIndex)
			{
				OutEntity = Candidate;
				return true;
			}
		}
		OutError = "no live entity carries that index";
		return false;
	}

	/// @brief Marks a tool-level failure (executed, but the operation did not succeed).
	static void Fail(FJsonValue& OutResult, bool& bOutIsError, std::string_view Reason)
	{
		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(false));
		Result.Set("error", FJsonValue::String(Reason));
		OutResult   = std::move(Result);
		bOutIsError = true;
	}

	// ── Group 1: scene / ECS ─────────────────────────────────────────────────────────────

	[[nodiscard]] bool ToolSceneListEntities(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		IGameWorld* World = GetGameWorld();
		if (World == nullptr)
		{
			Fail(OutResult, bOutIsError, "GameWorld.dll is not installed");
			return true;
		}

		std::vector<FEntity> Entities;
		CollectEntities(*World, Entities);

		FJsonValue List = FJsonValue::Array();
		for (const FEntity& Entity : Entities)
		{
			FJsonValue Item = FJsonValue::Object();
			Item.Set("index", FJsonValue::Integer(Entity.Index));
			Item.Set("generation", FJsonValue::Integer(Entity.Generation));

			IECSRegistry* Registry = World->GetRegistry();
			const bool    bTransform = Registry != nullptr
				&& Registry->HasComponentRaw(Entity, TypeToken<FTransformComponent>());
			const bool bVelocity = Registry != nullptr
				&& Registry->HasComponentRaw(Entity, TypeToken<FVelocityComponent>());
			const bool bMesh = Registry != nullptr
				&& Registry->HasComponentRaw(Entity, TypeToken<FMeshRenderComponent>());
			const bool bCamera = Registry != nullptr
				&& Registry->HasComponentRaw(Entity, TypeToken<FCameraComponent>());

			Item.Set("hasTransform", FJsonValue::Bool(bTransform));
			Item.Set("hasVelocity", FJsonValue::Bool(bVelocity));
			Item.Set("hasMesh", FJsonValue::Bool(bMesh));
			Item.Set("hasCamera", FJsonValue::Bool(bCamera));
			if (bTransform)
			{
				const auto* Transform = static_cast<const FTransformComponent*>(
					Registry->GetComponentConstRaw(Entity, TypeToken<FTransformComponent>()));
				Item.Set("position", MakeVec3Json(Transform->Position));
			}
			else
			{
				Item.Set("position", FJsonValue::Null());
			}
			List.Push(std::move(Item));
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("entityCount", FJsonValue::Integer(static_cast<std::int64_t>(Entities.size())));
		Result.Set("playMode", FJsonValue::Bool(World->IsInPlayMode()));
		Result.Set("entities", std::move(List));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolSceneGetEntity(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IGameWorld* World = GetGameWorld();
		if (World == nullptr)
		{
			Fail(OutResult, bOutIsError, "GameWorld.dll is not installed");
			return true;
		}
		IArchiveService* Archive = GetArchiveService();

		FEntity     Entity{};
		std::string Error;
		if (!ResolveEntityArgument(*World, Arguments, Entity, Error))
		{
			Fail(OutResult, bOutIsError, Error);
			return true;
		}

		FJsonValue Components = FJsonValue::Object();
		IECSRegistry* Registry = World->GetRegistry();
		if (Registry != nullptr && Archive != nullptr)
		{
			for (const void* TypeId : { TypeToken<FTransformComponent>(), TypeToken<FVelocityComponent>(),
					 TypeToken<FMeshRenderComponent>(), TypeToken<FCameraComponent>() })
			{
				const void* Component = Registry->GetComponentConstRaw(Entity, TypeId);
				if (Component == nullptr)
				{
					continue;
				}
				std::vector<std::byte> Bytes;
				const FArchiveResult   Result =
					Archive->SerializeRaw(Component, TypeId, EArchiveFormatType::Json, Bytes);
				if (!Result.bSucceeded)
				{
					continue;
				}
				const std::string_view Text(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
				Components.Set(ComponentNameForTypeId(TypeId), ParseEmbeddedJson(Text));
			}
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("index", FJsonValue::Integer(Entity.Index));
		Result.Set("generation", FJsonValue::Integer(Entity.Generation));
		Result.Set("components", std::move(Components));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolSceneCreateEntity(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IGameWorld* World = GetGameWorld();
		if (World == nullptr)
		{
			Fail(OutResult, bOutIsError, "GameWorld.dll is not installed");
			return true;
		}
		IECSRegistry* Registry = World->GetRegistry();
		if (Registry == nullptr)
		{
			Fail(OutResult, bOutIsError, "the active ECS container is gone");
			return true;
		}

		FEntityPayload Payload;
		Payload.bTransform = true;
		if (const FJsonValue* Position = GetArgument(Arguments, "position"))
		{
			if (!ReadVec3(Position, Payload.Transform.Position))
			{
				ArgumentError = "'position' must be [x, y, z] (or {X,Y,Z})";
				return false;
			}
		}
		if (const FJsonValue* Rotation = GetArgument(Arguments, "rotation"))
		{
			(void)ReadVec3(Rotation, Payload.Transform.RotationEuler);
		}
		if (const FJsonValue* Scale = GetArgument(Arguments, "scale"))
		{
			(void)ReadVec3(Scale, Payload.Transform.Scale);
		}

		// `meshId` / `color` / `visible` add a mesh-render component; `camera` adds a camera component.
		const bool bHasMesh = GetArgument(Arguments, "meshId") != nullptr
			|| GetArgument(Arguments, "color") != nullptr;
		if (bHasMesh)
		{
			Payload.bMesh = true;
			Payload.Mesh.MeshId = static_cast<std::uint32_t>(EBuiltinMesh::Cube);
			if (const FJsonValue* MeshId = GetArgument(Arguments, "meshId"))
			{
				Payload.Mesh.MeshId = static_cast<std::uint32_t>((std::max)(std::int64_t{ 0 }, MeshId->AsInt()));
			}
			if (const FJsonValue* Color = GetArgument(Arguments, "color"))
			{
				(void)ReadVec4(Color, Payload.Mesh.BaseColor);
			}
			if (const FJsonValue* Visible = GetArgument(Arguments, "visible"))
			{
				Payload.Mesh.bVisible = Visible->AsBool(true);
			}
		}

		const FJsonValue* CameraArgument = GetArgument(Arguments, "camera");
		if (CameraArgument != nullptr && CameraArgument->AsBool(true))
		{
			Payload.bCamera = true;
			if (CameraArgument->IsObject())
			{
				const FJsonValue* Target = CameraArgument->Find("target");
				if (Target != nullptr)
				{
					(void)ReadVec3(Target, Payload.Camera.Target);
				}
				const FJsonValue* Fov = CameraArgument->Find("fovYRadians");
				if (Fov != nullptr)
				{
					Payload.Camera.FovYRadians = static_cast<float>(Fov->AsNumber(Payload.Camera.FovYRadians));
				}
			}
		}

		// Register every component the payload will carry (idempotent; a bare registry still works).
		(void)Registry->RegisterComponent<FTransformComponent>();
		if (Payload.bMesh)
		{
			(void)Registry->RegisterComponent<FMeshRenderComponent>();
		}
		if (Payload.bCamera)
		{
			(void)Registry->RegisterComponent<FCameraComponent>();
		}

		ITransactionService* Transaction = GetTransactionService();
		const bool           bRecording  = Transaction != nullptr
			&& Transaction->BeginTransaction("MCP scene.create_entity");

		const FEntity Created = SpawnEntityFromPayload(*World, Payload);
		if (!Created.IsValid())
		{
			if (bRecording)
			{
				(void)Transaction->CancelTransaction();
			}
			Fail(OutResult, bOutIsError, "the ECS refused to create the entity");
			return true;
		}

		bool bRecorded = false;
		if (bRecording)
		{
			// The action's two halves own the SAME slot, so a redo re-creates into the handle the next
			// undo would destroy (an entity handle is only valid inside the container that issued it).
			struct FSlot
			{
				FEntity       Handle{};
				FEntityPayload Payload;
			};
			auto Slot        = std::make_shared<FSlot>();
			Slot->Handle     = Created;
			Slot->Payload    = Payload;

			FTransactionAction Action;
			Action.Description = "MCP scene.create_entity";
			Action.DoFn = [World, Slot]()
			{
				if (Slot->Handle.IsValid() && World->IsAlive(Slot->Handle))
				{
					return;
				}
				Slot->Handle = SpawnEntityFromPayload(*World, Slot->Payload);
			};
			Action.UndoFn = [World, Slot]()
			{
				if (Slot->Handle.IsValid() && World->IsAlive(Slot->Handle))
				{
					(void)World->DestroyEntity(Slot->Handle);
				}
				Slot->Handle = KInvalidEntity;
			};
			bRecorded = Transaction->RecordAction(std::move(Action));
			bRecorded = Transaction->CommitTransaction() && bRecorded;
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("index", FJsonValue::Integer(Created.Index));
		Result.Set("generation", FJsonValue::Integer(Created.Generation));
		Result.Set("recorded", FJsonValue::Bool(bRecorded));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolScenePatchComponent(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IGameWorld* World = GetGameWorld();
		if (World == nullptr)
		{
			Fail(OutResult, bOutIsError, "GameWorld.dll is not installed");
			return true;
		}

		const std::string  ComponentName = GetStringArgument(Arguments, "component");
		const std::string_view NameView(ComponentName);
		const void*        TypeId = ResolveComponentTypeId(NameView);
		if (TypeId == nullptr)
		{
			ArgumentError = "'component' must be one of Transform / Velocity / MeshRender / Camera";
			return false; // -32602: an unknown component name is a malformed argument
		}
		const FJsonValue* Patch = GetArgument(Arguments, "patch");
		if (Patch == nullptr || !Patch->IsObject())
		{
			ArgumentError = "'patch' must be a JSON object of component fields";
			return false; // -32602: 'patch' must be an object
		}

		FEntity     Entity{};
		std::string Error;
		if (!ResolveEntityArgument(*World, Arguments, Entity, Error))
		{
			Fail(OutResult, bOutIsError, Error);
			return true;
		}

		IArchiveService* Archive = GetArchiveService();
		if (Archive == nullptr)
		{
			Fail(OutResult, bOutIsError, "Archive.dll is not installed (no reflected patch possible)");
			return true;
		}
		IECSRegistry* Registry = World->GetRegistry();
		if (Registry == nullptr || !Registry->HasComponentRaw(Entity, TypeId))
		{
			Fail(OutResult, bOutIsError,
				"the entity does not own a '" + ComponentName + "' component");
			return true;
		}

		void* Component = Registry->GetComponentRaw(Entity, TypeId, true);
		if (Component == nullptr)
		{
			Fail(OutResult, bOutIsError, "the component column disappeared during the patch");
			return true;
		}

		std::vector<std::byte> Before;
		if (!Archive->SerializeRaw(Component, TypeId, EArchiveFormatType::Binary, Before).bSucceeded)
		{
			Fail(OutResult, bOutIsError, "the 'before' snapshot could not be serialized");
			return true;
		}

		ITransactionService* Transaction = GetTransactionService();
		const bool           bRecording  = Transaction != nullptr
			&& Transaction->BeginTransaction("MCP scene.patch_component " + ComponentName);

		const std::string  PatchText = Patch->Serialize(0);
		const auto*        PatchBytes = reinterpret_cast<const std::byte*>(PatchText.data());
		const FArchiveResult Applied  = Archive->DeserializeRaw(Component, TypeId,
			EArchiveFormatType::Json, std::span<const std::byte>(PatchBytes, PatchText.size()));
		if (!Applied.bSucceeded)
		{
			if (bRecording)
			{
				(void)Transaction->CancelTransaction();
			}
			Fail(OutResult, bOutIsError,
				"the patch was rejected by the reflection codec: "
					+ (Applied.ErrorMessage.empty() ? std::string("no reason given") : Applied.ErrorMessage));
			return true;
		}

		bool bRecorded = false;
		if (bRecording)
		{
			std::vector<std::byte> After;
			if (Archive->SerializeRaw(Component, TypeId, EArchiveFormatType::Binary, After).bSucceeded)
			{
				bRecorded = Transaction->RecordReflectedChangeRaw(Component, TypeId,
					std::span<const std::byte>(Before.data(), Before.size()),
					std::span<const std::byte>(After.data(), After.size()),
					"scene.patch_component " + ComponentName);
			}
			bRecorded = Transaction->CommitTransaction() && bRecorded;
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("index", FJsonValue::Integer(Entity.Index));
		Result.Set("generation", FJsonValue::Integer(Entity.Generation));
		Result.Set("component", FJsonValue::String(ComponentName));
		Result.Set("recorded", FJsonValue::Bool(bRecorded));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolSceneDestroyEntity(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IGameWorld* World = GetGameWorld();
		if (World == nullptr)
		{
			Fail(OutResult, bOutIsError, "GameWorld.dll is not installed");
			return true;
		}

		FEntity     Entity{};
		std::string Error;
		if (!ResolveEntityArgument(*World, Arguments, Entity, Error))
		{
			Fail(OutResult, bOutIsError, Error);
			return true;
		}

		FEntityPayload Payload;
		GatherPayload(*World, Entity, Payload);

		ITransactionService* Transaction = GetTransactionService();
		const bool           bRecording  = Transaction != nullptr
			&& Transaction->BeginTransaction("MCP scene.destroy_entity");

		const bool bDestroyed = World->DestroyEntity(Entity);
		if (!bDestroyed)
		{
			if (bRecording)
			{
				(void)Transaction->CancelTransaction();
			}
			Fail(OutResult, bOutIsError, "the ECS refused to destroy the entity");
			return true;
		}

		bool bRecorded = false;
		if (bRecording)
		{
			struct FSlot
			{
				FEntity        Handle{};
				FEntityPayload Payload;
			};
			auto Slot     = std::make_shared<FSlot>();
			Slot->Handle  = KInvalidEntity; // already destroyed: the Undo half re-creates it
			Slot->Payload = Payload;

			FTransactionAction Action;
			Action.Description = "MCP scene.destroy_entity";
			Action.DoFn = [World, Slot]()
			{
				if (Slot->Handle.IsValid() && World->IsAlive(Slot->Handle))
				{
					(void)World->DestroyEntity(Slot->Handle);
				}
				Slot->Handle = KInvalidEntity;
			};
			Action.UndoFn = [World, Slot]()
			{
				if (Slot->Handle.IsValid() && World->IsAlive(Slot->Handle))
				{
					return;
				}
				Slot->Handle = SpawnEntityFromPayload(*World, Slot->Payload);
			};
			bRecorded = Transaction->RecordAction(std::move(Action));
			bRecorded = Transaction->CommitTransaction() && bRecorded;
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("destroyed", FJsonValue::Bool(true));
		Result.Set("recorded", FJsonValue::Bool(bRecorded));
		Result.Set("entityCount", FJsonValue::Integer(static_cast<std::int64_t>(World->GetEntityCount())));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolSceneSpawnPrefab(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IGameWorld*    World = GetGameWorld();
		IAssetService* Asset = GetAssetService();
		if (World == nullptr || Asset == nullptr)
		{
			Fail(OutResult, bOutIsError, "GameWorld.dll / Asset.dll is not installed");
			return true;
		}

		const std::string GuidText = GetStringArgument(Arguments, "guid");
		FAssetGuid        Guid{};
		if (GuidText.empty() || !ParseGuid(GuidText, Guid))
		{
			ArgumentError = "'guid' must be 32 hex characters (a PF_*.masset identity)";
			return false; // -32602: 'guid' must be 32 hex characters
		}

		FVec3 Origin{ 0.0f, 0.0f, 0.0f };
		if (const FJsonValue* Position = GetArgument(Arguments, "position"))
		{
			(void)ReadVec3(Position, Origin);
		}

		// Streaming entry point: if the prefab is not resident yet, pull its whole closure and wait.
		bool bStormed = false;
		if (!Asset->ResolveGuidHandle(Guid).IsValid())
		{
			const FAssetRequestHandle Request = Asset->RequestLoadAsync(Guid);
			if (Request.IsValid())
			{
				Asset->WaitForAll();
				bStormed = true;
			}
		}

		std::vector<FEntity> Spawned;
		const bool           bSpawned = World->SpawnPrefabByGuid(Guid, Origin, &Spawned);
		if (!bSpawned)
		{
			Fail(OutResult, bOutIsError,
				"the prefab could not be instantiated (is the guid a resident PF_*.masset?)");
			return true;
		}

		ITransactionService* Transaction = GetTransactionService();
		bool                 bRecorded   = false;
		if (Transaction != nullptr && Transaction->BeginTransaction("MCP scene.spawn_prefab"))
		{
			struct FSlot
			{
				std::vector<FEntity> Entities;
				FAssetGuid           Guid{};
				FVec3                Origin{};
			};
			auto Slot      = std::make_shared<FSlot>();
			Slot->Entities = Spawned;
			Slot->Guid     = Guid;
			Slot->Origin   = Origin;

			FTransactionAction Action;
			Action.Description = "MCP scene.spawn_prefab";
			Action.DoFn = [World, Slot]()
			{
				std::vector<FEntity> Again;
				if (World->SpawnPrefabByGuid(Slot->Guid, Slot->Origin, &Again))
				{
					Slot->Entities = std::move(Again);
				}
			};
			Action.UndoFn = [World, Slot]()
			{
				for (const FEntity& Entity : Slot->Entities)
				{
					if (Entity.IsValid() && World->IsAlive(Entity))
					{
						(void)World->DestroyEntity(Entity);
					}
				}
				Slot->Entities.clear();
			};
			bRecorded = Transaction->RecordAction(std::move(Action));
			bRecorded = Transaction->CommitTransaction() && bRecorded;
		}

		FJsonValue Entities = FJsonValue::Array();
		for (const FEntity& Entity : Spawned)
		{
			FJsonValue Item = FJsonValue::Object();
			Item.Set("index", FJsonValue::Integer(Entity.Index));
			Item.Set("generation", FJsonValue::Integer(Entity.Generation));
			Entities.Push(std::move(Item));
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("guid", FJsonValue::String(GuidText));
		Result.Set("streamed", FJsonValue::Bool(bStormed));
		Result.Set("spawnedCount", FJsonValue::Integer(static_cast<std::int64_t>(Spawned.size())));
		Result.Set("entities", std::move(Entities));
		Result.Set("recorded", FJsonValue::Bool(bRecorded));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolSceneSave(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IGameWorld* World = GetGameWorld();
		if (World == nullptr)
		{
			Fail(OutResult, bOutIsError, "GameWorld.dll is not installed");
			return true;
		}
		const std::string Path = GetStringArgument(Arguments, "path");
		if (Path.empty())
		{
			ArgumentError = "'path' is required";
			return false;
		}

		if (!World->SaveSceneFile(Path))
		{
			Fail(OutResult, bOutIsError, "SaveSceneFile failed (path VFS-rooted? Archive.dll missing?)");
			return true;
		}

		std::error_code ErrorCode;
		const auto      Bytes = std::filesystem::file_size(PathFromUtf8(Path), ErrorCode);
		FJsonValue      Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("path", FJsonValue::String(Path));
		Result.Set("bytes", FJsonValue::Integer(ErrorCode ? 0 : static_cast<std::int64_t>(Bytes)));
		Result.Set("entityCount", FJsonValue::Integer(static_cast<std::int64_t>(World->GetEntityCount())));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolSceneLoad(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IGameWorld* World = GetGameWorld();
		if (World == nullptr)
		{
			Fail(OutResult, bOutIsError, "GameWorld.dll is not installed");
			return true;
		}
		const std::string Path = GetStringArgument(Arguments, "path");
		if (Path.empty())
		{
			ArgumentError = "'path' is required";
			return false;
		}
		bool bClearFirst = true;
		if (const FJsonValue* Clear = GetArgument(Arguments, "clearFirst"))
		{
			bClearFirst = Clear->AsBool(true);
		}

		if (!World->LoadSceneFile(Path, bClearFirst))
		{
			Fail(OutResult, bOutIsError, "LoadSceneFile failed (missing file? invalid .mscene?)");
			return true;
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("path", FJsonValue::String(Path));
		Result.Set("clearFirst", FJsonValue::Bool(bClearFirst));
		Result.Set("entityCount", FJsonValue::Integer(static_cast<std::int64_t>(World->GetEntityCount())));
		OutResult = std::move(Result);
		return true;
	}

	// ── Group 2: asset / import ──────────────────────────────────────────────────────────

	[[nodiscard]] static FJsonValue MakeImportResultJson(const FAssimpImportResult& Import)
	{
		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(Import.bSucceeded));
		Result.Set("succeeded", FJsonValue::Bool(Import.bSucceeded));
		Result.Set("error", FJsonValue::String(Import.ErrorMessage));
		Result.Set("prefabGuid", FJsonValue::String(GuidToString(Import.PrefabGuid)));
		const auto MakeGuidArray = [](const std::vector<FAssetGuid>& Guids)
		{
			FJsonValue Array = FJsonValue::Array();
			for (const FAssetGuid& Guid : Guids)
			{
				Array.Push(FJsonValue::String(GuidToString(Guid)));
			}
			return Array;
		};
		Result.Set("textureGuids", MakeGuidArray(Import.TextureGuids));
		Result.Set("materialGuids", MakeGuidArray(Import.MaterialGuids));
		Result.Set("meshGuids", MakeGuidArray(Import.MeshGuids));

		FJsonValue Files = FJsonValue::Array();
		for (const std::string& File : Import.WrittenFiles)
		{
			Files.Push(FJsonValue::String(File));
		}
		Result.Set("writtenFiles", std::move(Files));
		return Result;
	}

	[[nodiscard]] bool ToolAssetImportDcc(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IAssimpImporterService* Importer = GetAssimpImporter();
		if (Importer == nullptr)
		{
			Fail(OutResult, bOutIsError, "AssimpImporter.dll is not installed");
			return true;
		}
		const std::string SourcePath = GetStringArgument(Arguments, "sourcePath");
		const std::string OutputDir  = GetStringArgument(Arguments, "outputDir");
		if (SourcePath.empty() || OutputDir.empty())
		{
			ArgumentError = "'sourcePath' and 'outputDir' are required";
			return false;
		}

		FAssimpImportOptions Options;
		if (const FJsonValue* Scale = GetArgument(Arguments, "uniformScale"))
		{
			Options.UniformScale = static_cast<float>(Scale->AsNumber(1.0));
		}
		if (const FJsonValue* Flip = GetArgument(Arguments, "flipUVs"))
		{
			Options.bFlipUVs = Flip->AsBool(true);
		}

		OutResult = MakeImportResultJson(Importer->ImportModelToContent(SourcePath, OutputDir, Options));
		bOutIsError = !OutResult.Find("succeeded")->AsBool(false);
		return true;
	}

	[[nodiscard]] bool ToolAssetImportImage(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IAssimpImporterService* Importer = GetAssimpImporter();
		if (Importer == nullptr)
		{
			Fail(OutResult, bOutIsError, "AssimpImporter.dll is not installed");
			return true;
		}
		const std::string SourcePath = GetStringArgument(Arguments, "sourcePath");
		const std::string OutputDir  = GetStringArgument(Arguments, "outputDir");
		if (SourcePath.empty() || OutputDir.empty())
		{
			ArgumentError = "'sourcePath' and 'outputDir' are required";
			return false;
		}

		OutResult   = MakeImportResultJson(Importer->ImportImageToContent(SourcePath, OutputDir));
		bOutIsError = !OutResult.Find("succeeded")->AsBool(false);
		return true;
	}

	[[nodiscard]] bool ToolAssetScanContent(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IAssetService* Asset = GetAssetService();
		if (Asset == nullptr)
		{
			Fail(OutResult, bOutIsError, "Asset.dll is not installed");
			return true;
		}
		const std::string Directory = GetStringArgument(Arguments, "dir");
		if (Directory.empty())
		{
			ArgumentError = "'dir' is required";
			return false;
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("dir", FJsonValue::String(Directory));
		Result.Set("scanned", FJsonValue::Integer(static_cast<std::int64_t>(Asset->ScanContentRoot(Directory))));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolAssetListRegistry(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IAssetService* Asset = GetAssetService();
		if (Asset == nullptr)
		{
			Fail(OutResult, bOutIsError, "Asset.dll is not installed");
			return true;
		}
		const std::string Filter = GetStringArgument(Arguments, "filterType");

		FJsonValue Entries = FJsonValue::Array();
		for (const FAssetRegistryEntry& Entry : Asset->ListRegistryEntries(Filter))
		{
			FJsonValue Item = FJsonValue::Object();
			Item.Set("guid", FJsonValue::String(GuidToString(Entry.Guid)));
			Item.Set("typeName", FJsonValue::String(Entry.TypeName));
			Item.Set("virtualPath", FJsonValue::String(Entry.VirtualPath));
			Item.Set("physicalPath", FJsonValue::String(Entry.PhysicalPath));
			FJsonValue Dependencies = FJsonValue::Array();
			for (const FAssetGuid& Dependency : Entry.Dependencies)
			{
				Dependencies.Push(FJsonValue::String(GuidToString(Dependency)));
			}
			Item.Set("dependencies", std::move(Dependencies));
			Entries.Push(std::move(Item));
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("count", FJsonValue::Integer(static_cast<std::int64_t>(Entries.GetSize())));
		Result.Set("entries", std::move(Entries));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolAssetReload(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IAssetService* Asset = GetAssetService();
		if (Asset == nullptr)
		{
			Fail(OutResult, bOutIsError, "Asset.dll is not installed");
			return true;
		}
		const std::string GuidText = GetStringArgument(Arguments, "guid");
		FAssetGuid        Guid{};
		if (GuidText.empty() || !ParseGuid(GuidText, Guid))
		{
			ArgumentError = "'guid' must be 32 hex characters";
			return false;
		}

		const FAssetHandle Handle = Asset->ResolveGuidHandle(Guid);
		if (!Handle.IsValid())
		{
			Fail(OutResult, bOutIsError, "the guid is not resident (call asset.scan_content first)");
			return true;
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(Asset->ReloadAssetAsync(Handle)));
		Result.Set("guid", FJsonValue::String(GuidText));
		Result.Set("reloading", FJsonValue::Bool(true));
		OutResult = std::move(Result);
		return true;
	}

	// ── Group 3: script / simulation ─────────────────────────────────────────────────────

	[[nodiscard]] static FJsonValue MakeScriptResultJson(const FScriptCallResult& Call)
	{
		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(Call.bSucceeded));
		Result.Set("succeeded", FJsonValue::Bool(Call.bSucceeded));
		switch (Call.ReturnValue.Type)
		{
		case EScriptValueType::Nil:
			Result.Set("type", FJsonValue::String("nil"));
			Result.Set("value", FJsonValue::Null());
			break;
		case EScriptValueType::Bool:
			Result.Set("type", FJsonValue::String("bool"));
			Result.Set("value", FJsonValue::Bool(Call.ReturnValue.BoolValue));
			break;
		case EScriptValueType::Int64:
			Result.Set("type", FJsonValue::String("int"));
			Result.Set("value", FJsonValue::Integer(Call.ReturnValue.IntValue));
			break;
		case EScriptValueType::Double:
			Result.Set("type", FJsonValue::String("double"));
			Result.Set("value", FJsonValue::Number(Call.ReturnValue.DoubleValue));
			break;
		case EScriptValueType::String:
			Result.Set("type", FJsonValue::String("string"));
			Result.Set("value", FJsonValue::String(Call.ReturnValue.StringValue));
			break;
		}
		Result.Set("error", FJsonValue::String(Call.ErrorMessage));
		return Result;
	}

	[[nodiscard]] bool ToolScriptExecLua(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IScriptService* Script = GetScriptService();
		if (Script == nullptr)
		{
			Fail(OutResult, bOutIsError, "Script.dll is not installed");
			return true;
		}
		const FJsonValue* Code = GetArgument(Arguments, "code");
		if (Code == nullptr || !Code->IsString() || Code->Text.empty())
		{
			ArgumentError = "'code' is required and must be a non-empty string";
			return false;
		}

		OutResult   = MakeScriptResultJson(Script->ExecuteString(Code->Text, "mcp"));
		bOutIsError = !OutResult.Find("succeeded")->AsBool(false);
		return true;
	}

	[[nodiscard]] bool ToolScriptReloadFile(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IScriptService* Script = GetScriptService();
		if (Script == nullptr)
		{
			Fail(OutResult, bOutIsError, "Script.dll is not installed");
			return true;
		}
		const std::string Path = GetStringArgument(Arguments, "path");
		if (Path.empty())
		{
			ArgumentError = "'path' is required";
			return false;
		}

		OutResult   = MakeScriptResultJson(Script->ExecuteFile(Path));
		bOutIsError = !OutResult.Find("succeeded")->AsBool(false);
		return true;
	}

	[[nodiscard]] bool ToolSimEnterPlay(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		IGameWorld* World = GetGameWorld();
		if (World == nullptr)
		{
			Fail(OutResult, bOutIsError, "GameWorld.dll is not installed");
			return true;
		}
		const bool bEntered = World->EnterPlayMode();
		if (!bEntered)
		{
			Fail(OutResult, bOutIsError, "EnterPlayMode failed (no active container / already shutting down)");
			return true;
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("playMode", FJsonValue::Bool(World->IsInPlayMode()));
		Result.Set("entityCount", FJsonValue::Integer(static_cast<std::int64_t>(World->GetEntityCount())));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolSimExitPlay(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		IGameWorld* World = GetGameWorld();
		if (World == nullptr)
		{
			Fail(OutResult, bOutIsError, "GameWorld.dll is not installed");
			return true;
		}
		const bool bExited = World->ExitPlayMode();
		if (!bExited)
		{
			Fail(OutResult, bOutIsError, "ExitPlayMode failed (play mode was not on)");
			return true;
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("playMode", FJsonValue::Bool(World->IsInPlayMode()));
		Result.Set("entityCount", FJsonValue::Integer(static_cast<std::int64_t>(World->GetEntityCount())));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolSimStepFrames(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)bOutIsError; // a rejected argument is a JSON-RPC -32602, never a tool-level `isError`
		const FJsonValue* Frames = GetArgument(Arguments, "frames");
		if (Frames == nullptr || !Frames->IsNumber())
		{
			ArgumentError = "'frames' is required and must be a positive integer";
			return false;
		}
		const auto Requested = static_cast<std::uint32_t>(
			(std::min)(std::int64_t{ 100000 }, (std::max)(std::int64_t{ 1 }, Frames->AsInt(1))));

		double Dt = 0.0;
		if (const FJsonValue* Step = GetArgument(Arguments, "dt"))
		{
			Dt = Step->AsNumber(0.0);
		}

		Control.PendingStepFrames = Requested;
		Control.FixedStepDt       = Dt > 0.0 ? Dt : 0.0;

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("accepted", FJsonValue::Bool(true));
		Result.Set("pendingStepFrames", FJsonValue::Integer(Control.PendingStepFrames));
		Result.Set("fixedStepDt", FJsonValue::Number(Control.FixedStepDt));
		OutResult = std::move(Result);
		return true;
	}

	// ── Group 4: visual / profiler ───────────────────────────────────────────────────────

	[[nodiscard]] bool ToolInspectCaptureFrame(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IRenderKitService* Kit = GetRenderKit();
		if (Kit == nullptr)
		{
			Fail(OutResult, bOutIsError, "RenderKit.dll is not installed (no AI eye in this process)");
			return true;
		}
		const std::string OutputPath = GetStringArgument(Arguments, "outputPath");
		if (OutputPath.empty())
		{
			ArgumentError = "'outputPath' is required";
			return false;
		}

		// ── Optional camera pose: "capture from ANY viewpoint, right now" ─────────────────────────────
		//
		// A pose in the arguments means the caller wants a picture that does not exist yet. The primary
		// camera is temporarily re-posed, the HOST is asked to render exactly one frame (`RenderOneFrameFn`,
		// which advances the ring so the new image owns a fresh slot), that slot is captured, and the pose
		// is restored no matter how the capture went -- so an agent can take as many viewpoint shots as it
		// likes without ever leaving a trace in the scene.
		IGameWorld* World = GetGameWorld();
		FEntity     PrimaryCamera{};
		FVec3       SavedPosition{};
		FVec3       SavedTarget{};
		bool        bPoseSaved        = false;
		bool        bCameraOverridden = false;
		bool        bRenderedNow      = false;

		const FJsonValue* CameraPositionArg = GetArgument(Arguments, "cameraPosition");
		const FJsonValue* CameraTargetArg   = GetArgument(Arguments, "cameraTarget");
		const bool bPoseRequested = CameraPositionArg != nullptr || CameraTargetArg != nullptr;

		if (bPoseRequested && World != nullptr)
		{
			std::vector<FEntity> Entities;
			CollectEntities(*World, Entities);
			for (const FEntity& Entity : Entities)
			{
				FTransformComponent* Transform = World->GetComponent<FTransformComponent>(Entity);
				FCameraComponent*    Lens      = World->GetComponent<FCameraComponent>(Entity);
				if (Transform == nullptr || Lens == nullptr || !Lens->bPrimary)
				{
					continue;
				}
				PrimaryCamera = Entity;
				SavedPosition = Transform->Position;
				SavedTarget   = Lens->Target;
				bPoseSaved    = true;
				break;
			}

			if (!bPoseSaved)
			{
				Fail(OutResult, bOutIsError, "cameraPose: the active world has no primary camera entity");
				return true;
			}

			FVec3 Position = SavedPosition;
			FVec3 Target   = SavedTarget;
			FVec3 Candidate{};
			if (CameraPositionArg != nullptr && ReadVec3(CameraPositionArg, Candidate))
			{
				Position = Candidate;
			}
			if (CameraTargetArg != nullptr && ReadVec3(CameraTargetArg, Candidate))
			{
				Target = Candidate;
			}

			if (FTransformComponent* Transform = World->GetComponent<FTransformComponent>(PrimaryCamera))
			{
				Transform->Position = Position;
			}
			if (FCameraComponent* Lens = World->GetComponent<FCameraComponent>(PrimaryCamera))
			{
				Lens->Target = Target;
			}
			bCameraOverridden = true;

			// The render hook is what makes the picture the NEW viewpoint instead of the previous frame.
			// A host that never installed it still gets a capture (of the last completed frame) and the
			// payload reports `renderedNow: false`, so the caller can tell the two cases apart.
			if (Control.RenderOneFrameFn != nullptr)
			{
				bRenderedNow = Control.RenderOneFrameFn(Control.RenderOneFrameUserData);
			}
		}

		const std::size_t Slot     = Control.LastRenderedSlot;
		const bool        bWritten = Kit->CaptureFrameToPng(Slot, OutputPath);

		// Restore the camera BEFORE anything can early-return: an agent's viewpoint request must never be
		// able to leave the primary camera somewhere else.
		if (bCameraOverridden && World != nullptr)
		{
			if (FTransformComponent* Transform = World->GetComponent<FTransformComponent>(PrimaryCamera))
			{
				Transform->Position = SavedPosition;
			}
			if (FCameraComponent* Lens = World->GetComponent<FCameraComponent>(PrimaryCamera))
			{
				Lens->Target = SavedTarget;
			}
		}

		if (!bWritten)
		{
			Fail(OutResult, bOutIsError,
				"CaptureFrameToPng failed (no live target for that slot, or the path is not writable)");
			return true;
		}

		std::uint32_t Width  = 0;
		std::uint32_t Height = 0;
		std::uint64_t Bytes  = 0;
		const bool    bReal  = ReadPngHeader(OutputPath, Width, Height, Bytes);

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(bReal));
		Result.Set("path", FJsonValue::String(OutputPath));
		Result.Set("width", FJsonValue::Integer(Width));
		Result.Set("height", FJsonValue::Integer(Height));
		Result.Set("bytes", FJsonValue::Integer(static_cast<std::int64_t>(Bytes)));
		Result.Set("slot", FJsonValue::Integer(static_cast<std::int64_t>(Slot)));
		Result.Set("cameraOverridden", FJsonValue::Bool(bCameraOverridden));
		Result.Set("renderedNow", FJsonValue::Bool(bRenderedNow));
		OutResult   = std::move(Result);
		bOutIsError = !bReal;
		return true;
	}

	[[nodiscard]] bool ToolInspectGpuTimings(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		OutResult = BuildGpuTimingsJson(GetRenderService());
		bOutIsError = false;
		return true;
	}

	[[nodiscard]] bool ToolInspectGpuDriven(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		OutResult   = BuildGpuDrivenJson();
		bOutIsError = false;
		return true;
	}

	[[nodiscard]] bool ToolInspectMemorySnapshot(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		OutResult   = BuildMemorySnapshotJson();
		bOutIsError = false;
		return true;
	}

	[[nodiscard]] bool ToolInspectRecentLogs(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		std::size_t MaxCount = 50;
		if (const FJsonValue* Value = GetArgument(Arguments, "maxCount"))
		{
			MaxCount = static_cast<std::size_t>(
				(std::min)(std::int64_t{ 5000 }, (std::max)(std::int64_t{ 1 }, Value->AsInt(50))));
		}
		OutResult   = BuildRecentLogsJson(GetLog(), MaxCount);
		bOutIsError = false;
		return true;
	}

	// ── Group 5: safety / history ────────────────────────────────────────────────────────

	[[nodiscard]] static FJsonValue MakeHistoryStateJson(ITransactionService& Transaction)
	{
		FJsonValue Result = FJsonValue::Object();
		Result.Set("canUndo", FJsonValue::Bool(Transaction.CanUndo()));
		Result.Set("canRedo", FJsonValue::Bool(Transaction.CanRedo()));
		Result.Set("undoCount", FJsonValue::Integer(static_cast<std::int64_t>(Transaction.GetUndoCount())));
		Result.Set("redoCount", FJsonValue::Integer(static_cast<std::int64_t>(Transaction.GetRedoCount())));
		Result.Set("nestingDepth", FJsonValue::Integer(Transaction.GetNestingDepth()));
		return Result;
	}

	[[nodiscard]] bool ToolHistoryUndo(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		ITransactionService* Transaction = GetTransactionService();
		if (Transaction == nullptr)
		{
			Fail(OutResult, bOutIsError, "Transaction.dll is not installed");
			return true;
		}
		const bool bUndone = Transaction->Undo();
		if (!bUndone)
		{
			Fail(OutResult, bOutIsError, "the undo stack is empty (or Archive could not restore the diff)");
			return true;
		}
		FJsonValue Result = MakeHistoryStateJson(*Transaction);
		Result.Set("ok", FJsonValue::Bool(true));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolHistoryRedo(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		ITransactionService* Transaction = GetTransactionService();
		if (Transaction == nullptr)
		{
			Fail(OutResult, bOutIsError, "Transaction.dll is not installed");
			return true;
		}
		const bool bRedone = Transaction->Redo();
		if (!bRedone)
		{
			Fail(OutResult, bOutIsError, "the redo stack is empty");
			return true;
		}
		FJsonValue Result = MakeHistoryStateJson(*Transaction);
		Result.Set("ok", FJsonValue::Bool(true));
		OutResult = std::move(Result);
		return true;
	}

	[[nodiscard]] bool ToolHistoryList(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		ITransactionService* Transaction = GetTransactionService();
		if (Transaction == nullptr)
		{
			Fail(OutResult, bOutIsError, "Transaction.dll is not installed");
			return true;
		}

		const auto MakeStack = [](const std::vector<FTransactionSummary>& Stack)
		{
			FJsonValue Array = FJsonValue::Array();
			for (const FTransactionSummary& Entry : Stack)
			{
				FJsonValue Item = FJsonValue::Object();
				Item.Set("id", FJsonValue::Integer(static_cast<std::int64_t>(Entry.Id)));
				Item.Set("label", FJsonValue::String(Entry.Label));
				Item.Set("actionCount", FJsonValue::Integer(static_cast<std::int64_t>(Entry.ActionCount)));
				Array.Push(std::move(Item));
			}
			return Array;
		};

		FJsonValue Result = MakeHistoryStateJson(*Transaction);
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("undoStack", MakeStack(Transaction->ListUndoStack()));
		Result.Set("redoStack", MakeStack(Transaction->ListRedoStack()));
		Result.Set("history", ParseEmbeddedJson(Transaction->ExportHistoryJson()));
		OutResult = std::move(Result);
		return true;
	}

	// ── Group 6: engine lifecycle ────────────────────────────────────────────────────────

	/// @brief `engine.shutdown`: asks the HOST to leave its frame loop (the protocol answer is still sent).
	///
	/// The tool only raises a flag -- it never touches the runtime, the renderer or the module table,
	/// because all of that belongs to the host. The host observes `FMCPFrameControl::bExitRequested` at the
	/// end of the frame, lets the transport flush the answer, and shuts down in the normal order.
	[[nodiscard]] bool ToolEngineShutdown(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		Control.bExitRequested = true;

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("shuttingDown", FJsonValue::Bool(true));
		Result.Set("message",
			FJsonValue::String("the host will leave its frame loop after this answer has been flushed"));
		OutResult   = std::move(Result);
		bOutIsError = false;
		return true;
	}

	// ── The catalogue (names, descriptions, complete JSON Schemas) ───────────────────────

	[[nodiscard]] static std::vector<FToolDescriptor> BuildToolCatalogue()
	{
		return {
			// ── scene.* ──────────────────────────────────────────────────────────────────
			{ "scene.list_entities",
				"Lists every live entity of the ACTIVE ECS container with its component flags and position.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "scene.get_entity",
				"Exports one entity's owned components as reflection JSON (Transform/Velocity/MeshRender/Camera).",
				R"({"type":"object","properties":{"index":{"type":"integer","minimum":0},"generation":{"type":"integer","minimum":0}},"required":["index"],"additionalProperties":false})" },
			{ "scene.create_entity",
				"Creates an entity (transform, and optionally a mesh render + camera) inside a Transaction, so Undo destroys it and Redo restores it.",
				R"({"type":"object","properties":{"position":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},"rotation":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},"scale":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},"meshId":{"type":"integer","minimum":0},"color":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":4},"visible":{"type":"boolean"},"camera":{"oneOf":[{"type":"boolean"},{"type":"object","properties":{"target":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},"fovYRadians":{"type":"number"}}}]}},"additionalProperties":false})" },
			{ "scene.patch_component",
				"Overwrites a SUBSET of one component's fields through the reflection codec (Archive), recorded as a Transaction reflected diff so Undo/Redo are exact.",
				R"({"type":"object","properties":{"index":{"type":"integer","minimum":0},"generation":{"type":"integer","minimum":0},"component":{"type":"string","enum":["Transform","Velocity","MeshRender","Mesh","Camera"]},"patch":{"type":"object"}},"required":["index","component","patch"],"additionalProperties":false})" },
			{ "scene.destroy_entity",
				"Destroys an entity after snapshotting its components into a Transaction, so Undo re-creates it.",
				R"({"type":"object","properties":{"index":{"type":"integer","minimum":0},"generation":{"type":"integer","minimum":0}},"required":["index"],"additionalProperties":false})" },
			{ "scene.spawn_prefab",
				"Instantiates a PF_*.masset prefab by guid (streaming it in when it is not resident) and records the spawn in a Transaction.",
				R"({"type":"object","properties":{"guid":{"type":"string","pattern":"^[0-9a-fA-F]{32}$"},"position":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3}},"required":["guid"],"additionalProperties":false})" },
			{ "scene.save",
				"Writes the ACTIVE container to a `.mscene` file (a leading '/' selects the VFS).",
				R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"],"additionalProperties":false})" },
			{ "scene.load",
				"Reads a `.mscene` file into the ACTIVE container (clearFirst=true replaces, false merges).",
				R"({"type":"object","properties":{"path":{"type":"string"},"clearFirst":{"type":"boolean","default":true}},"required":["path"],"additionalProperties":false})" },

			// ── asset.* ──────────────────────────────────────────────────────────────────
			{ "asset.import_dcc",
				"Decomposes an external .glb/.gltf/.fbx/.obj/.stl/.ply model into engine-native .masset assets.",
				R"({"type":"object","properties":{"sourcePath":{"type":"string"},"outputDir":{"type":"string"},"uniformScale":{"type":"number","exclusiveMinimum":0},"flipUVs":{"type":"boolean"}},"required":["sourcePath","outputDir"],"additionalProperties":false})" },
			{ "asset.import_image",
				"Decodes an external .png/.jpg/.tga/.bmp/.hdr image into a T_*.masset texture asset.",
				R"({"type":"object","properties":{"sourcePath":{"type":"string"},"outputDir":{"type":"string"}},"required":["sourcePath","outputDir"],"additionalProperties":false})" },
			{ "asset.scan_content",
				"Indexes every *.masset under a content root (header-only reads) into the asset registry.",
				R"({"type":"object","properties":{"dir":{"type":"string"}},"required":["dir"],"additionalProperties":false})" },
			{ "asset.list_registry",
				"Lists the indexed .masset registry (guid, type name, paths, dependencies), optionally by exact type name.",
				R"({"type":"object","properties":{"filterType":{"type":"string"}},"additionalProperties":false})" },
			{ "asset.reload",
				"Re-imports one resident asset BY GUID (a hot-reload of the bytes behind a stable handle).",
				R"({"type":"object","properties":{"guid":{"type":"string","pattern":"^[0-9a-fA-F]{32}$"}},"required":["guid"],"additionalProperties":false})" },

			// ── script.* / sim.* ────────────────────────────────────────────────────────
			{ "script.exec_lua",
				"Executes a Lua source string in the active script backend and returns its typed result.",
				R"({"type":"object","properties":{"code":{"type":"string"}},"required":["code"],"additionalProperties":false})" },
			{ "script.reload_file",
				"Executes (re-loads) a Lua script FILE through the language-agnostic script service.",
				R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"],"additionalProperties":false})" },
			{ "sim.enter_play",
				"Clones the edit state into an isolated PlayWorld and switches to it (the editor's Play button).",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "sim.exit_play",
				"Destroys the PlayWorld clone and restores the untouched edit state.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "sim.step_frames",
				"Requests deterministic frame stepping: a frame count and an optional fixed dt override.",
				R"({"type":"object","properties":{"frames":{"type":"integer","minimum":1},"dt":{"type":"number","exclusiveMinimum":0}},"required":["frames"],"additionalProperties":false})" },

			// ── inspect.* ───────────────────────────────────────────────────────────────
			{ "inspect.capture_frame",
				"Captures a REAL PNG. With cameraPosition/cameraTarget it re-poses the primary camera, renders ONE frame immediately and captures THAT viewpoint, then restores the camera.",
				R"({"type":"object","properties":{"outputPath":{"type":"string"},"cameraPosition":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},"cameraTarget":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3}},"required":["outputPath"],"additionalProperties":false})" },
			{ "inspect.gpu_timings",
				"Returns the per-RDG-pass GPU milliseconds of the last completed profiled frame.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "inspect.gpu_driven",
				"Returns the GPU-Driven pipeline state of the last recorded frame: resident/visible instance counts, scatter count, CPU draw calls, pool sizes and the total uploaded bytes.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "inspect.memory_snapshot",
				"Returns FMemory::CaptureSnapshot(): current/peak bytes and allocation counts per tag.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "inspect.recent_logs",
				"Returns the newest log entries (sequence, level, timestamp, category, message).",
				R"({"type":"object","properties":{"maxCount":{"type":"integer","minimum":1,"maximum":5000,"default":50}},"additionalProperties":false})" },

			// ── history.* ───────────────────────────────────────────────────────────────
			{ "history.undo",
				"Reverts the newest committed transaction (reflected diffs and structural commands alike).",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "history.redo",
				"Re-applies the newest undone transaction.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "history.list",
				"Returns the undo/redo stacks plus the full audit JSON of the transaction history.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },

			// ── engine.* ────────────────────────────────────────────────────────────────
			{ "engine.shutdown",
				"Asks the host to leave its frame loop and exit gracefully (the answer is flushed before it does); over stdio closing stdin does the same thing.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
		};
	}

	FMCPFrameControl& Control;
	/// @brief The human reason one tool rejected its arguments (consumed by `Guard`).
	std::string ArgumentError;
};

} // namespace Maho::MCPDetail
