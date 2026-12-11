/// @file
/// @brief The 8 tool groups (38 tools) and the 8 read-only resources of `MahoMCP.dll` -- the executable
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
/// The seventh group is the MATERIAL one (Stage 4): `material.*` is the AI-native control plane of
/// `Plugins/Rendering/Material` -- it authors a typed Master Material (`.mmat`), can create / update / compile-check
/// and inspect it without a GPU, derives zero-recompile Material Instances (`.mmatinst`) from it, and
/// binds those instances onto an ECS entity's `FMeshRenderComponent` material slots. The whole group is
/// still JSON-RPC + `ITransactionService`, so an agent that creates a material, patches an instance and
/// assigns it to a slot can undo the three steps in reverse order.
///
/// Services are resolved at CALL time through `GetService<T>()` (never cached in this plugin), so an
/// uninstalled `Transaction` / `RenderKit` / `Script` / `Material` simply turns the matching tools into
/// a clean `isError` result instead of a crash or a stale pointer.
#pragma once

#include "MiniJson.h"
#include "PerfCollector.h"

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
#include <Material/IMaterial.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <Script/IScript.h>
// F3-F7 / M1: the one GLSL -> SPIR-V funnel (`AcquireGlslStage`: content key + memory LRU + in-flight
// de-duplication + disk ShaderDDC), reached anonymously through `Maho::GetShaderProgramLibrary()`.
// HEADER-ONLY -- it arrives via `Render.Interfaces`' `ShaderProgram.Interfaces` -- so this tool grades the
// engine's REAL compile path and `dumpbin /DEPENDENTS MahoMCP.dll` still gains nothing.
#include <Shader/IShaderProgramLibrary.h>
#include <Transaction/ITransaction.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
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
	Result.Set("uploadedBytesTotal",
		FJsonValue::Integer(static_cast<std::int64_t>(Driven->GetUploadedBytesTotal())));
	// The cull ratio is what makes the number actionable: 1.0 means nothing was culled.
	Result.Set("culledRatio", FJsonValue::Number(Stats.Instances == 0u ? 0.0
		: 1.0 - static_cast<double>(Stats.Visible) / static_cast<double>(Stats.Instances)));
	return Result;
}

/// @brief `IDiagService::CopySnapshots()` as a per-subsystem JSON table (the ten frozen counters).
///
/// This is the MCP half of the diagnostic control plane: `inspect.diag_snapshot` and the
/// `maho://diag/counters` resource both render EXACTLY this document, so the tool and the resource can
/// never disagree about a counter name or an order. A process without `Diag.dll` answers
/// `available: false` instead of failing -- the same degradation contract every other inspect.* tool has.
[[nodiscard]] inline FJsonValue BuildDiagSnapshotJson()
{
	FJsonValue Result = FJsonValue::Object();
	IDiagService* Diag = GetDiagService();

	// The counter NAMES and the zero totals are ALWAYS present, even with no `Diag.dll` and even before a
	// subsystem has recorded anything: an agent that asks "what can I observe?" must get the closed
	// vocabulary and a stable shape, never an empty object it has to special-case.
	FJsonValue CounterNames = FJsonValue::Array();
	for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
	{
		CounterNames.Push(FJsonValue::String(
			ToDiagCounterTypeName(static_cast<EDiagCounterType>(Index))));
	}

	std::vector<FDiagSubsystemSnapshot> Snapshots;
	if (Diag != nullptr)
	{
		Diag->CopySnapshots(Snapshots);
	}

	std::array<std::uint64_t, KDiagCounterTypeCount> Totals{};
	for (const FDiagSubsystemSnapshot& Snapshot : Snapshots)
	{
		for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
		{
			Totals[Index] += Snapshot.Values[Index];
		}
	}

	FJsonValue TotalsJson = FJsonValue::Object();
	for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
	{
		TotalsJson.Set(ToDiagCounterTypeName(static_cast<EDiagCounterType>(Index)),
			FJsonValue::Integer(static_cast<std::int64_t>(Totals[Index])));
	}

	FJsonValue Subsystems = FJsonValue::Array();
	if (Diag == nullptr)
	{
		Result.Set("available", FJsonValue::Bool(false));
		Result.Set("reason", FJsonValue::String("Diag.dll is not installed"));
		Result.Set("counterNames", std::move(CounterNames));
		Result.Set("totals", std::move(TotalsJson));
		Result.Set("subsystemCount", FJsonValue::Integer(0));
		Result.Set("subsystems", std::move(Subsystems));
		return Result;
	}

	for (const FDiagSubsystemSnapshot& Snapshot : Snapshots)
	{
		FJsonValue Item = FJsonValue::Object();
		Item.Set("name", FJsonValue::String(Snapshot.Name));
		Item.Set("uploadedBytes", FJsonValue::Integer(
			static_cast<std::int64_t>(Snapshot[EDiagCounterType::UploadedBytes])));
		Item.Set("micros", FJsonValue::Integer(
			static_cast<std::int64_t>(Snapshot[EDiagCounterType::Micros])));
		Item.Set("occupancy", FJsonValue::Integer(
			static_cast<std::int64_t>(Snapshot[EDiagCounterType::Occupancy])));
		Item.Set("dirtyCount", FJsonValue::Integer(
			static_cast<std::int64_t>(Snapshot[EDiagCounterType::DirtyCount])));
		Item.Set("overflow", FJsonValue::Integer(
			static_cast<std::int64_t>(Snapshot[EDiagCounterType::Overflow])));
		Item.Set("lostPages", FJsonValue::Integer(
			static_cast<std::int64_t>(Snapshot[EDiagCounterType::LostPages])));
		Item.Set("deferredDrains", FJsonValue::Integer(
			static_cast<std::int64_t>(Snapshot[EDiagCounterType::DeferredDrains])));
		Item.Set("staleFeedback", FJsonValue::Integer(
			static_cast<std::int64_t>(Snapshot[EDiagCounterType::StaleFeedback])));
		Item.Set("stackOverflow", FJsonValue::Integer(
			static_cast<std::int64_t>(Snapshot[EDiagCounterType::StackOverflow])));
		Item.Set("evictedPages", FJsonValue::Integer(
			static_cast<std::int64_t>(Snapshot[EDiagCounterType::EvictedPages])));
		Subsystems.Push(std::move(Item));
	}

	Result.Set("available", FJsonValue::Bool(Diag->IsEnabled()));
	Result.Set("enabled", FJsonValue::Bool(Diag->IsEnabled()));
	Result.Set("counterNames", std::move(CounterNames));
	Result.Set("totals", std::move(TotalsJson));
	Result.Set("subsystemCount", FJsonValue::Integer(static_cast<std::int64_t>(Snapshots.size())));
	Result.Set("subsystems", std::move(Subsystems));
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Stage 4: the typed Material IR bridge shared by the seven `material.*` tools
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Everything below is a PURE value conversion (JSON <-> `Plugins/Rendering/Material`'s public IR structs). It
// lives at namespace scope, not inside the toolset, because both the tools and `ReadResource` may want
// it, and because a conversion is not an operation: it never touches a service, never mutates a world.
//
// The one rule every parser here keeps: a WRONG arg spelling is an `isError`-style failure with a human
// reason, never a silently ignored field. An Agent that misspells `shadingModel` must be told, or it
// will spend the next ten turns wondering why its Toon material renders as DefaultLit.

/// @brief How many material slots one `FMeshRenderComponent` exposes (`0..3`).
inline constexpr std::uint32_t KMcpMaterialSlotCount =
	Maho::FMeshRenderComponent::KMaxMaterialSlots;

/// @brief One `Name` / enumerator pair of the `material.list_shading_models` payload.
struct FMcpNamedEnum
{
	const char* Name  = "";
	std::uint32_t Value = 0;
};

/// @brief The seven built-in shading models, in their FROZEN enum order.
inline constexpr FMcpNamedEnum KMcpShadingModels[] = {
	{ "DefaultLit", 0u },        { "StylizedToon", 1u },  { "SubsurfaceFoliage", 2u },
	{ "WaterOptical", 3u },      { "TranslucentGlass", 4u }, { "Unlit", 5u },
	{ "CustomLighting", 6u },
};

/// @brief The five blend modes, in their FROZEN enum order.
inline constexpr FMcpNamedEnum KMcpBlendModes[] = {
	{ "Opaque", 0u }, { "Masked", 1u }, { "Translucent", 2u }, { "Additive", 3u },
	{ "PremultipliedAlpha", 4u },
};

/// @brief The four material domains (`Surface` is the only one the emitter fully implements today).
inline constexpr FMcpNamedEnum KMcpDomains[] = {
	{ "Surface", 0u }, { "PostProcess", 1u }, { "DeferredDecal", 2u }, { "UserInterface", 3u },
};

/// @brief The eight `EMaterialUsageFlags` bits an agent may name in `usageFlags`.
inline constexpr FMcpNamedEnum KMcpUsageFlagBits[] = {
	{ "LocalMesh", 1u << 0 },        { "GpuDrivenCluster", 1u << 1 },
	{ "Terrain", 1u << 2 },          { "Foliage", 1u << 3 },
	{ "Water", 1u << 4 },            { "SurfaceCache", 1u << 5 },
	{ "RvtBake", 1u << 6 },          { "SkinnedMesh", 1u << 7 },
};

/// @brief The parameter value types an agent may name in a `params` entry.
inline constexpr FMcpNamedEnum KMcpParamTypes[] = {
	{ "Float", 0u },      { "Float2", 1u },   { "Float3", 2u },  { "Float4", 3u },
	{ "Int", 4u },        { "Bool", 5u },     { "Mat4", 6u },    { "Texture2D", 7u },
	{ "TextureCube", 8u }, { "Texture2DArray", 9u }, { "VirtualTexture", 10u },
};

/// @brief The three parameter address spaces (`Uniform` is the only one that never recompiles).
inline constexpr FMcpNamedEnum KMcpParamSpaces[] = {
	{ "Uniform", 0u }, { "StaticSwitch", 1u }, { "CustomData", 2u },
};

/// @brief Resolves a NAME (case-sensitive, the spelling `ToString` prints) to its enumerator value.
/// @param OutValue Receives the value only when the name matched.
[[nodiscard]] inline bool FindNamedEnum(const FMcpNamedEnum* Table, std::size_t Count,
	std::string_view Name, std::uint32_t& OutValue) noexcept
{
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		if (Name == Table[Index].Name)
		{
			OutValue = Table[Index].Value;
			return true;
		}
	}
	return false;
}

/// @brief The stable name of a parameter VALUE type (`"Float3"`, `"Texture2D"`, ...).
///
/// `Plugins/Rendering/Material` publishes `ToString` for the classification enums a shader key carries, but not
/// for the parameter / layer enums (they never enter a hash), so the MCP surface spells them here --
/// one place, so `material.create`'s accepted names and the read-back names can never diverge.
[[nodiscard]] inline const char* MaterialParamTypeName(EMaterialParamType Type) noexcept
{
	switch (Type)
	{
	case EMaterialParamType::Float:          return "Float";
	case EMaterialParamType::Float2:         return "Float2";
	case EMaterialParamType::Float3:         return "Float3";
	case EMaterialParamType::Float4:         return "Float4";
	case EMaterialParamType::Int:            return "Int";
	case EMaterialParamType::Bool:           return "Bool";
	case EMaterialParamType::Mat4:           return "Mat4";
	case EMaterialParamType::Texture2D:      return "Texture2D";
	case EMaterialParamType::TextureCube:    return "TextureCube";
	case EMaterialParamType::Texture2DArray: return "Texture2DArray";
	case EMaterialParamType::VirtualTexture: return "VirtualTexture";
	}
	return "Unknown";
}

/// @brief The stable name of a parameter ADDRESS space (`"Uniform"` / `"StaticSwitch"` / `"CustomData"`).
[[nodiscard]] inline const char* MaterialParamSpaceName(EMaterialParamSpaceType Space) noexcept
{
	switch (Space)
	{
	case EMaterialParamSpaceType::Uniform:      return "Uniform";
	case EMaterialParamSpaceType::StaticSwitch: return "StaticSwitch";
	case EMaterialParamSpaceType::CustomData:   return "CustomData";
	}
	return "Unknown";
}

/// @brief The stable name of a micro-surface layer blend (`"HeightLerp"`, `"VerticalCoat"`, ...).
[[nodiscard]] inline const char* MaterialLayerBlendName(EMaterialLayerBlendType Blend) noexcept
{
	switch (Blend)
	{
	case EMaterialLayerBlendType::HeightLerp:     return "HeightLerp";
	case EMaterialLayerBlendType::WorldAlignedUp: return "WorldAlignedUp";
	case EMaterialLayerBlendType::VertexColor:    return "VertexColor";
	case EMaterialLayerBlendType::CurvatureAO:    return "CurvatureAO";
	case EMaterialLayerBlendType::VerticalCoat:   return "VerticalCoat";
	}
	return "Unknown";
}

/// @brief Renders one `FMcpNamedEnum` table as `[{"name":"..","value":N}, ...]`.
[[nodiscard]] inline FJsonValue MakeNamedEnumJson(const FMcpNamedEnum* Table, std::size_t Count)
{
	FJsonValue Array = FJsonValue::Array();
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		FJsonValue Item = FJsonValue::Object();
		Item.Set("name", FJsonValue::String(Table[Index].Name));
		Item.Set("value", FJsonValue::Integer(static_cast<std::int64_t>(Table[Index].Value)));
		Array.Push(std::move(Item));
	}
	return Array;
}

/// @brief `{ index, generation }` of an `FMaterialHandle` (the packed identity an agent passes back).
[[nodiscard]] inline FJsonValue MakeMaterialHandleJson(const FMaterialHandle& Handle)
{
	FJsonValue Out = FJsonValue::Object();
	Out.Set("index", FJsonValue::Integer(Handle.Index));
	Out.Set("generation", FJsonValue::Integer(Handle.Generation));
	return Out;
}

/// @brief `{ index, generation }` of an `FMaterialInstanceHandle`.
[[nodiscard]] inline FJsonValue MakeMaterialInstanceHandleJson(const FMaterialInstanceHandle& Handle)
{
	FJsonValue Out = FJsonValue::Object();
	Out.Set("index", FJsonValue::Integer(Handle.Index));
	Out.Set("generation", FJsonValue::Integer(Handle.Generation));
	return Out;
}

/// @brief Reads `{ index, generation }` (or a bare `index`) into an `FMaterialHandle`.
[[nodiscard]] inline bool ReadMaterialHandle(const FJsonValue& Arguments, FMaterialHandle& Out)
{
	const FJsonValue* Index = Arguments.IsObject() ? Arguments.Find("index") : nullptr;
	if (Index == nullptr || !Index->IsNumber())
	{
		return false;
	}
	std::uint32_t Generation = 1u;
	if (const FJsonValue* GenerationValue = Arguments.Find("generation"))
	{
		if (GenerationValue->IsNumber())
		{
			const std::int64_t GenerationText = GenerationValue->AsInt();
			Generation = static_cast<std::uint32_t>((std::max)(std::int64_t{ 0 }, GenerationText));
		}
	}
	Out.Index      = static_cast<std::uint32_t>((std::max)(std::int64_t{ 0 }, Index->AsInt()));
	Out.Generation = Generation;
	return true;
}

/// @brief Reads `{ index, generation }` (or a bare `index`) into an `FMaterialInstanceHandle`.
[[nodiscard]] inline bool ReadMaterialInstanceHandle(const FJsonValue& Arguments,
	FMaterialInstanceHandle& Out)
{
	const FJsonValue* Index = Arguments.IsObject() ? Arguments.Find("index") : nullptr;
	if (Index == nullptr || !Index->IsNumber())
	{
		return false;
	}
	std::uint32_t Generation = 1u;
	if (const FJsonValue* GenerationValue = Arguments.Find("generation"))
	{
		if (GenerationValue->IsNumber())
		{
			const std::int64_t GenerationText = GenerationValue->AsInt();
			Generation = static_cast<std::uint32_t>((std::max)(std::int64_t{ 0 }, GenerationText));
		}
	}
	Out.Index      = static_cast<std::uint32_t>((std::max)(std::int64_t{ 0 }, Index->AsInt()));
	Out.Generation = Generation;
	return true;
}

/// @brief The structured compile outcome every `material.*` tool embeds (the Agent's repair loop input).
///
/// `section` + `line` are the WHOLE point: the `Material` analyzer / emitter maps a failure back onto the
/// author's block, so an Agent reads "SurfaceCode line 4" and edits exactly that line instead of being
/// handed 900 lines of generated GLSL.
[[nodiscard]] inline FJsonValue MakeMaterialDiagnosticJson(const FMaterialCompileDiagnostic& Diag)
{
	FJsonValue Out = FJsonValue::Object();
	Out.Set("success", FJsonValue::Bool(Diag.bSuccess));
	Out.Set("section", FJsonValue::String(Diag.Section));
	Out.Set("line", FJsonValue::Integer(static_cast<std::int64_t>(Diag.Line)));
	Out.Set("column", FJsonValue::Integer(static_cast<std::int64_t>(Diag.Column)));
	Out.Set("message", FJsonValue::String(Diag.Message));
	if (!Diag.RawCompilerLog.empty())
	{
		Out.Set("rawCompilerLog", FJsonValue::String(Diag.RawCompilerLog));
	}
	return Out;
}

/// @brief The one-bit static-analysis product as JSON (`bUsesWPO`, required UV sets, ...).
[[nodiscard]] inline FJsonValue MakeMaterialAnalysisJson(const FMaterialStaticAnalysisResult& Analysis)
{
	FJsonValue Out = FJsonValue::Object();
	Out.Set("usesWpo", FJsonValue::Bool(Analysis.bUsesWPO));
	Out.Set("usesPixelDepthOffset", FJsonValue::Bool(Analysis.bUsesPixelDepthOffset));
	Out.Set("readsSceneColor", FJsonValue::Bool(Analysis.bReadsSceneColor));
	Out.Set("readsSceneDepth", FJsonValue::Bool(Analysis.bReadsSceneDepth));
	Out.Set("usesAnisotropy", FJsonValue::Bool(Analysis.bUsesAnisotropy));
	Out.Set("usesClearCoat", FJsonValue::Bool(Analysis.bUsesClearCoat));
	Out.Set("usesFuzz", FJsonValue::Bool(Analysis.bUsesFuzz));
	Out.Set("usesRvtTerrainBlend", FJsonValue::Bool(Analysis.bUsesRvtTerrainBlend));
	Out.Set("usesCustomData", FJsonValue::Bool(Analysis.bUsesCustomData));
	Out.Set("needsDerivatives", FJsonValue::Bool(Analysis.bNeedsDerivatives));
	Out.Set("usesVirtualTexture", FJsonValue::Bool(Analysis.bUsesVirtualTexture));
	Out.Set("isMasked", FJsonValue::Bool(Analysis.bIsMasked));
	Out.Set("writesEveryPixel", FJsonValue::Bool(Analysis.bWritesEveryPixel));
	Out.Set("usedTexCoordMask", FJsonValue::Integer(Analysis.UsedTexCoordMask));
	Out.Set("texCoordCount",
		FJsonValue::Integer(static_cast<std::int64_t>(Analysis.GetTexCoordCount())));
	Out.Set("requiredVertexAttrMask", FJsonValue::Integer(Analysis.RequiredVertexAttrMask));
	Out.Set("paramVec4Count", FJsonValue::Integer(Analysis.ParamVec4Count));
	Out.Set("textureParamCount", FJsonValue::Integer(Analysis.TextureParamCount));
	Out.Set("boolParamCount", FJsonValue::Integer(Analysis.BoolParamCount));
	return Out;
}

/// @brief The frozen parameter layout as JSON (slot name -> type / space / SSBO address).
[[nodiscard]] inline FJsonValue MakeMaterialLayoutJson(const FMaterialParamLayout& Layout)
{
	FJsonValue Slots = FJsonValue::Array();
	for (const FMaterialParamSlot& Slot : Layout.Slots)
	{
		FJsonValue Item = FJsonValue::Object();
		Item.Set("name", FJsonValue::String(Slot.Name));
		Item.Set("type", FJsonValue::String(MaterialParamTypeName(Slot.Type)));
		Item.Set("spaceType", FJsonValue::String(MaterialParamSpaceName(Slot.SpaceType)));
		Item.Set("vec4Offset", FJsonValue::Integer(Slot.Vec4Offset));
		Item.Set("componentOffset", FJsonValue::Integer(Slot.ComponentOffset));
		Item.Set("componentCount",
			FJsonValue::Integer(static_cast<std::int64_t>(Slot.GetComponentCount())));
		if (Slot.TextureSlotIndex != KMaterialInvalidSlot)
		{
			Item.Set("textureSlotIndex", FJsonValue::Integer(Slot.TextureSlotIndex));
		}
		if (Slot.BoolBitIndex != KMaterialInvalidSlot)
		{
			Item.Set("boolBitIndex", FJsonValue::Integer(Slot.BoolBitIndex));
		}
		Slots.Push(std::move(Item));
	}

	FJsonValue Out = FJsonValue::Object();
	Out.Set("slots", std::move(Slots));
	Out.Set("paramVec4Count", FJsonValue::Integer(Layout.ParamVec4Count));
	Out.Set("textureParamCount", FJsonValue::Integer(Layout.TextureParamCount));
	Out.Set("boolParamCount", FJsonValue::Integer(Layout.BoolParamCount));
	Out.Set("layoutHash",
		FJsonValue::String(std::to_string(static_cast<unsigned long long>(Layout.LayoutHash))));
	return Out;
}

/// @brief The outline descriptor as JSON (so an Agent can read back what it authored).
[[nodiscard]] inline FJsonValue MakeOutlineJson(const FMaterialOutlineDesc& Outline)
{
	FJsonValue Out = FJsonValue::Object();
	Out.Set("enabled", FJsonValue::Bool(Outline.bEnabled));
	Out.Set("widthMeters", FJsonValue::Number(Outline.WidthMeters));
	Out.Set("color", MakeVec4Json(Outline.ColorLinear));
	Out.Set("nearDistanceScale", FJsonValue::Number(Outline.NearDistanceScale));
	Out.Set("farDistanceScale", FJsonValue::Number(Outline.FarDistanceScale));
	Out.Set("farDistanceMeters", FJsonValue::Number(Outline.FarDistanceMeters));
	Out.Set("useSmoothedNormal", FJsonValue::Bool(Outline.bUseSmoothedNormal));
	Out.Set("screenOutlineMaskId", FJsonValue::Integer(Outline.ScreenOutlineMaskId));
	return Out;
}

/// @brief Reads a `FVec4` from a 2/3/4-element array (a `vec3` keeps `W` at its previous value).
[[nodiscard]] inline bool ReadFloat4(const FJsonValue* Value, FVec4& Out)
{
	if (Value == nullptr || !Value->IsArray())
	{
		return false;
	}
	const std::size_t Count = Value->GetSize();
	if (Count < 2u || Count > 4u)
	{
		return false;
	}
	float Components[4] = { Out.X, Out.Y, Out.Z, Out.W };
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FJsonValue* Component = Value->At(Index);
		if (Component == nullptr || !Component->IsNumber())
		{
			return false;
		}
		Components[Index] = static_cast<float>(Component->AsNumber());
	}
	if (Count < 4u)
	{
		Components[3] = (Count == 3u) ? Out.W : 1.0f;
	}
	Out = FVec4{ Components[0], Components[1], Components[2], Components[3] };
	return true;
}

/// @brief The default value of one declared parameter, as JSON (the `params` read-back shape).
[[nodiscard]] inline FJsonValue MakeParamDefaultJson(const FMaterialParamDesc& Param)
{
	switch (Param.Type)
	{
	case EMaterialParamType::Bool:
		return FJsonValue::Bool(Param.DefaultBool);
	case EMaterialParamType::Int:
		return FJsonValue::Integer(Param.DefaultInt);
	case EMaterialParamType::Texture2D:
	case EMaterialParamType::TextureCube:
	case EMaterialParamType::Texture2DArray:
	case EMaterialParamType::VirtualTexture:
		return FJsonValue::String(GuidToString(Param.DefaultTextureGuid));
	case EMaterialParamType::Mat4:
	case EMaterialParamType::Float4:
		return MakeVec4Json(Param.DefaultFloat4);
	case EMaterialParamType::Float3:
	{
		FJsonValue Array = FJsonValue::Array();
		Array.Push(FJsonValue::Number(Param.DefaultFloat4.X));
		Array.Push(FJsonValue::Number(Param.DefaultFloat4.Y));
		Array.Push(FJsonValue::Number(Param.DefaultFloat4.Z));
		return Array;
	}
	case EMaterialParamType::Float2:
	{
		FJsonValue Array = FJsonValue::Array();
		Array.Push(FJsonValue::Number(Param.DefaultFloat4.X));
		Array.Push(FJsonValue::Number(Param.DefaultFloat4.Y));
		return Array;
	}
	case EMaterialParamType::Float:
	default:
		return FJsonValue::Number(Param.DefaultFloat4.X);
	}
}

/// @brief One declared parameter as JSON (schema read-back, for `material.update`'s AI diff loop).
[[nodiscard]] inline FJsonValue MakeParamDescJson(const FMaterialParamDesc& Param)
{
	FJsonValue Out = FJsonValue::Object();
	Out.Set("name", FJsonValue::String(Param.Name));
	Out.Set("type", FJsonValue::String(MaterialParamTypeName(Param.Type)));
	Out.Set("spaceType", FJsonValue::String(MaterialParamSpaceName(Param.SpaceType)));
	Out.Set("default", MakeParamDefaultJson(Param));
	if (!Param.UiGroup.empty())
	{
		Out.Set("uiGroup", FJsonValue::String(Param.UiGroup));
	}
	if (Param.bDeprecated)
	{
		Out.Set("deprecated", FJsonValue::Bool(true));
	}
	return Out;
}

/// @brief The whole Master Material as JSON (what `material.create` / `material.update` answer).
[[nodiscard]] inline FJsonValue MakeMaterialAssetJson(const FMaterialAsset& Master)
{
	FJsonValue Params = FJsonValue::Array();
	for (const FMaterialParamDesc& Param : Master.Params)
	{
		Params.Push(MakeParamDescJson(Param));
	}

	FJsonValue Layers = FJsonValue::Array();
	for (const FMaterialLayerSlot& Slot : Master.Layers)
	{
		FJsonValue Item = FJsonValue::Object();
		Item.Set("layerGuid", FJsonValue::String(GuidToString(Slot.LayerGuid)));
		Item.Set("layerName", FJsonValue::String(Slot.LayerName));
		Item.Set("blendType", FJsonValue::String(MaterialLayerBlendName(Slot.BlendType)));
		Item.Set("weight", FJsonValue::Number(Slot.Weight));
		Item.Set("heightBias", FJsonValue::Number(Slot.HeightBias));
		Item.Set("heightBlendWidth", FJsonValue::Number(Slot.HeightBlendWidth));
		Item.Set("contrast", FJsonValue::Number(Slot.Contrast));
		Layers.Push(std::move(Item));
	}

	FJsonValue Out = FJsonValue::Object();
	Out.Set("name", FJsonValue::String(Master.Name));
	Out.Set("guid", FJsonValue::String(GuidToString(Master.Guid)));
	Out.Set("version", FJsonValue::Integer(Master.Version));
	Out.Set("domain", FJsonValue::String(ToString(Master.Domain)));
	Out.Set("shadingModel", FJsonValue::String(ToString(Master.ShadingModel)));
	Out.Set("blendMode", FJsonValue::String(ToString(Master.BlendMode)));
	Out.Set("twoSided", FJsonValue::Bool(Master.bTwoSided));
	Out.Set("depthTest", FJsonValue::Bool(Master.bDepthTest));
	Out.Set("depthWrite", FJsonValue::Bool(Master.bDepthWrite));
	Out.Set("alphaClipValue", FJsonValue::Number(Master.AlphaClipValue));
	Out.Set("castShadow", FJsonValue::Bool(Master.bCastShadow));
	Out.Set("receiveShadow", FJsonValue::Bool(Master.bReceiveShadow));
	Out.Set("enableRvtTerrainBlend", FJsonValue::Bool(Master.bEnableRvtTerrainBlend));
	Out.Set("usageFlags", FJsonValue::Integer(static_cast<std::int64_t>(Master.UsageFlags)));
	Out.Set("outline", MakeOutlineJson(Master.Outline));
	Out.Set("surfaceCode", FJsonValue::String(Master.SurfaceCode));
	Out.Set("vertexOffsetCode", FJsonValue::String(Master.VertexOffsetCode));
	Out.Set("customLightingCode", FJsonValue::String(Master.CustomLightingCode));
	Out.Set("params", std::move(Params));
	Out.Set("layers", std::move(Layers));
	return Out;
}

/// @brief Applies ONE `params` entry (an object spelling) onto `Master.Params`.
[[nodiscard]] inline bool ApplyParamObject(const FJsonValue& Entry, FMaterialAsset& Master,
	std::string& OutReason)
{
	if (!Entry.IsObject())
	{
		OutReason = "'params' entries must be objects ({name, type, spaceType?, default?})";
		return false;
	}
	const FJsonValue* Name = Entry.Find("name");
	if (Name == nullptr || !Name->IsString() || Name->Text.empty())
	{
		OutReason = "every 'params' entry needs a non-empty 'name'";
		return false;
	}

	FMaterialParamDesc Param;
	Param.Name = Name->Text;

	if (const FJsonValue* TypeName = Entry.Find("type"))
	{
		std::uint32_t TypeValue = 0;
		if (!TypeName->IsString()
			|| !FindNamedEnum(KMcpParamTypes, std::size(KMcpParamTypes), TypeName->AsString(),
				TypeValue))
		{
			OutReason = "parameter '" + Param.Name + "': 'type' must be one of Float/Float2/Float3/"
				"Float4/Int/Bool/Mat4/Texture2D/TextureCube/Texture2DArray/VirtualTexture";
			return false;
		}
		Param.Type = static_cast<EMaterialParamType>(TypeValue);
	}
	if (const FJsonValue* SpaceName = Entry.Find("spaceType"))
	{
		std::uint32_t SpaceValue = 0;
		if (!SpaceName->IsString()
			|| !FindNamedEnum(KMcpParamSpaces, std::size(KMcpParamSpaces), SpaceName->AsString(),
				SpaceValue))
		{
			OutReason = "parameter '" + Param.Name + "': 'spaceType' must be Uniform / StaticSwitch / "
				"CustomData";
			return false;
		}
		Param.SpaceType = static_cast<EMaterialParamSpaceType>(SpaceValue);
	}

	// The DEFAULT value: its shape follows the declared type, so a `Float3` gets an [x,y,z] array.
	if (const FJsonValue* Default = Entry.Find("default"))
	{
		switch (Param.Type)
		{
		case EMaterialParamType::Bool:
			Param.DefaultBool = Default->AsBool(Param.DefaultBool);
			break;
		case EMaterialParamType::Int:
			Param.DefaultInt = static_cast<std::int32_t>(Default->AsInt(Param.DefaultInt));
			break;
		case EMaterialParamType::Texture2D:
		case EMaterialParamType::TextureCube:
		case EMaterialParamType::Texture2DArray:
		case EMaterialParamType::VirtualTexture:
		{
			FAssetGuid TextureGuid{};
			if (Default->IsString() && !Default->Text.empty()
				&& !ParseGuid(Default->Text, TextureGuid))
			{
				OutReason = "parameter '" + Param.Name + "': a texture default must be a 32-hex guid";
				return false;
			}
			Param.DefaultTextureGuid = TextureGuid;
			break;
		}
		default:
		{
			// A bare number is the `Float` / `Int` spelling; an array is the vector spelling.
			if (Default->IsNumber())
			{
				Param.DefaultFloat4 = FVec4{ static_cast<float>(Default->AsNumber()), 0.0f, 0.0f, 1.0f };
				break;
			}
			if (!ReadFloat4(Default, Param.DefaultFloat4))
			{
				OutReason = "parameter '" + Param.Name
					+ "': a numeric default must be a number or [x, y(, z(, w))]";
				return false;
			}
			break;
		}
		}
	}
	if (const FJsonValue* Group = Entry.Find("uiGroup"))
	{
		if (Group->IsString())
		{
			Param.UiGroup = Group->Text;
		}
	}

	// Declaring the same name twice is an authoring error: the layout pass would have to pick one.
	for (const FMaterialParamDesc& Existing : Master.Params)
	{
		if (Existing.Name == Param.Name)
		{
			OutReason = "parameter '" + Param.Name + "' is declared twice";
			return false;
		}
	}
	Master.Params.push_back(std::move(Param));
	return true;
}

/// @brief Applies the whole `params` argument (an array of objects OR a name -> value object).
[[nodiscard]] inline bool ApplyParamsArgument(const FJsonValue& Params, FMaterialAsset& Master,
	std::string& OutReason)
{
	if (Params.IsArray())
	{
		for (std::size_t Index = 0; Index < Params.GetSize(); ++Index)
		{
			const FJsonValue* Entry = Params.At(Index);
			if (Entry == nullptr || !ApplyParamObject(*Entry, Master, OutReason))
			{
				return false;
			}
		}
		return true;
	}
	if (!Params.IsObject())
	{
		OutReason = "'params' must be an array of {name, type, default} objects or a name -> value map";
		return false;
	}

	// The shorthand map: the value's JSON shape INFERS the type (number -> Float, [a,b,c] -> Float3,
	// bool -> Bool, a 32-hex string -> Texture2D). This is the spelling a model reaches for first.
	for (const auto& Member : Params.Members)
	{
		FJsonValue Entry = FJsonValue::Object();
		Entry.Set("name", FJsonValue::String(Member.first));
		const FJsonValue& Value = Member.second;
		if (Value.IsBool())
		{
			Entry.Set("type", FJsonValue::String("Bool"));
			Entry.Set("default", FJsonValue::Bool(Value.AsBool()));
		}
		else if (Value.IsNumber())
		{
			Entry.Set("type", FJsonValue::String("Float"));
			Entry.Set("default", FJsonValue::Number(Value.AsNumber()));
		}
		else if (Value.IsArray())
		{
			const std::size_t Count = Value.GetSize();
			if (Count < 2u || Count > 4u)
			{
				OutReason = "parameter '" + Member.first
					+ "': a vector default needs 2, 3 or 4 components";
				return false;
			}
			const char* TypeName = (Count == 2u) ? "Float2" : ((Count == 3u) ? "Float3" : "Float4");
			Entry.Set("type", FJsonValue::String(TypeName));
			Entry.Set("default", Value);
		}
		else if (Value.IsString())
		{
			FAssetGuid TextureGuid{};
			if (!ParseGuid(Value.Text, TextureGuid))
			{
				OutReason = "parameter '" + Member.first
					+ "': a string default must be a 32-hex texture guid";
				return false;
			}
			Entry.Set("type", FJsonValue::String("Texture2D"));
			Entry.Set("default", FJsonValue::String(Value.Text));
		}
		else
		{
			OutReason = "parameter '" + Member.first + "': the value type is not supported";
			return false;
		}
		if (!ApplyParamObject(Entry, Master, OutReason))
		{
			return false;
		}
	}
	return true;
}

/// @brief Applies every RECOGNIZED field of an agent payload onto `InOut` (the one IR parser).
///
/// Only the fields present in `Arguments` are touched, which is what makes the same routine serve
/// `material.create` (a full document) and `material.update` (a sparse patch). An unknown key is NOT
/// an error -- JSON schemas evolve and an older agent may still send a removed field -- but a
/// MIS-SPELLED VALUE of a recognized key always is.
/// @param[out] OutReason A human explanation when this returns `false`.
[[nodiscard]] inline bool ApplyMaterialJson(const FJsonValue& Arguments, FMaterialAsset& InOut,
	std::string& OutReason)
{
	if (!Arguments.IsObject())
	{
		OutReason = "the arguments must be a JSON object";
		return false;
	}

	if (const FJsonValue* Name = Arguments.Find("name"))
	{
		if (!Name->IsString() || Name->Text.empty())
		{
			OutReason = "'name' must be a non-empty string";
			return false;
		}
		InOut.Name = Name->Text;
	}
	if (const FJsonValue* Guid = Arguments.Find("guid"))
	{
		FAssetGuid Parsed{};
		if (!Guid->IsString() || !ParseGuid(Guid->Text, Parsed))
		{
			OutReason = "'guid' must be 32 hex characters";
			return false;
		}
		InOut.Guid = Parsed;
	}

	// ── Pipeline state ────────────────────────────────────────────────────────────────────────
	const auto ReadEnumField = [&](std::string_view Key, const FMcpNamedEnum* Table, std::size_t Count,
								   const char* Expected, std::uint32_t& OutValue) -> bool
	{
		const FJsonValue* Value = Arguments.Find(Key);
		if (Value == nullptr)
		{
			return true;
		}
		if (!Value->IsString() || !FindNamedEnum(Table, Count, Value->AsString(), OutValue))
		{
			OutReason = "'" + std::string(Key) + "' must be one of " + Expected;
			return false;
		}
		return true;
	};

	std::uint32_t EnumValue = 0;
	if (!ReadEnumField("shadingModel", KMcpShadingModels, std::size(KMcpShadingModels),
			"DefaultLit / StylizedToon / SubsurfaceFoliage / WaterOptical / TranslucentGlass / Unlit / "
			"CustomLighting",
			EnumValue))
	{
		return false;
	}
	if (Arguments.Find("shadingModel") != nullptr)
	{
		InOut.ShadingModel = static_cast<EShadingModelType>(EnumValue);
	}
	if (!ReadEnumField("blendMode", KMcpBlendModes, std::size(KMcpBlendModes),
			"Opaque / Masked / Translucent / Additive / PremultipliedAlpha", EnumValue))
	{
		return false;
	}
	if (Arguments.Find("blendMode") != nullptr)
	{
		InOut.BlendMode = static_cast<EMaterialBlendModeType>(EnumValue);
	}
	if (!ReadEnumField("domain", KMcpDomains, std::size(KMcpDomains),
			"Surface / PostProcess / DeferredDecal / UserInterface", EnumValue))
	{
		return false;
	}
	if (Arguments.Find("domain") != nullptr)
	{
		InOut.Domain = static_cast<EMaterialDomainType>(EnumValue);
	}

	if (const FJsonValue* TwoSided = Arguments.Find("twoSided"))
	{
		InOut.bTwoSided = TwoSided->AsBool(InOut.bTwoSided);
	}
	if (const FJsonValue* DepthTest = Arguments.Find("depthTest"))
	{
		InOut.bDepthTest = DepthTest->AsBool(InOut.bDepthTest);
	}
	if (const FJsonValue* DepthWrite = Arguments.Find("depthWrite"))
	{
		InOut.bDepthWrite = DepthWrite->AsBool(InOut.bDepthWrite);
	}
	if (const FJsonValue* CastShadow = Arguments.Find("castShadow"))
	{
		InOut.bCastShadow = CastShadow->AsBool(InOut.bCastShadow);
	}
	if (const FJsonValue* ReceiveShadow = Arguments.Find("receiveShadow"))
	{
		InOut.bReceiveShadow = ReceiveShadow->AsBool(InOut.bReceiveShadow);
	}
	if (const FJsonValue* AlphaClip = Arguments.Find("alphaClipValue"))
	{
		if (!AlphaClip->IsNumber())
		{
			OutReason = "'alphaClipValue' must be a number";
			return false;
		}
		InOut.AlphaClipValue = static_cast<float>(AlphaClip->AsNumber());
	}
	if (const FJsonValue* Rvt = Arguments.Find("enableRvtTerrainBlend"))
	{
		InOut.bEnableRvtTerrainBlend = Rvt->AsBool(InOut.bEnableRvtTerrainBlend);
	}

	// ── Author code (the sandbox validates it at registration time, with an exact line) ───────
	if (const FJsonValue* SurfaceCode = Arguments.Find("surfaceCode"))
	{
		if (SurfaceCode->IsString())
		{
			InOut.SurfaceCode = SurfaceCode->Text;
		}
		else
		{
			OutReason = "'surfaceCode' must be a string (a function BODY, not a whole shader)";
			return false;
		}
	}
	if (const FJsonValue* VertexOffsetCode = Arguments.Find("vertexOffsetCode"))
	{
		if (VertexOffsetCode->IsString())
		{
			InOut.VertexOffsetCode = VertexOffsetCode->Text;
		}
		else
		{
			OutReason = "'vertexOffsetCode' must be a string (a function BODY)";
			return false;
		}
	}
	if (const FJsonValue* CustomLightingCode = Arguments.Find("customLightingCode"))
	{
		if (CustomLightingCode->IsString())
		{
			InOut.CustomLightingCode = CustomLightingCode->Text;
		}
		else
		{
			OutReason = "'customLightingCode' must be a string (a function BODY)";
			return false;
		}
	}

	// ── Outline (`true` is the shorthand for "default outline, enabled") ─────────────────────
	if (const FJsonValue* Outline = Arguments.Find("outline"))
	{
		if (Outline->IsBool())
		{
			InOut.Outline.bEnabled = Outline->AsBool();
		}
		else if (Outline->IsObject())
		{
			if (Outline->Find("enabled") != nullptr)
			{
				InOut.Outline.bEnabled = Outline->Find("enabled")->AsBool(true);
			}
			if (const FJsonValue* Width = Outline->Find("widthMeters"))
			{
				InOut.Outline.WidthMeters = static_cast<float>(Width->AsNumber(0.0));
			}
			if (const FJsonValue* Color = Outline->Find("color"))
			{
				(void)ReadFloat4(Color, InOut.Outline.ColorLinear);
			}
			if (const FJsonValue* NearScale = Outline->Find("nearDistanceScale"))
			{
				InOut.Outline.NearDistanceScale = static_cast<float>(NearScale->AsNumber(1.0));
			}
			if (const FJsonValue* FarScale = Outline->Find("farDistanceScale"))
			{
				InOut.Outline.FarDistanceScale = static_cast<float>(FarScale->AsNumber(0.35));
			}
			if (const FJsonValue* FarMeters = Outline->Find("farDistanceMeters"))
			{
				InOut.Outline.FarDistanceMeters = static_cast<float>(FarMeters->AsNumber(200.0));
			}
			if (Outline->Find("useSmoothedNormal") != nullptr)
			{
				InOut.Outline.bUseSmoothedNormal = Outline->Find("useSmoothedNormal")->AsBool(true);
			}
			if (const FJsonValue* MaskId = Outline->Find("screenOutlineMaskId"))
			{
				InOut.Outline.ScreenOutlineMaskId =
					static_cast<std::uint32_t>((std::max)(std::int64_t{ 0 }, MaskId->AsInt()));
			}
		}
		else
		{
			OutReason = "'outline' must be a boolean or an object {enabled, widthMeters, color, ...}";
			return false;
		}
	}

	// ── Usage flags: names (the readable form) or a raw bitmask (the exact form) ─────────────
	if (const FJsonValue* UsageFlags = Arguments.Find("usageFlags"))
	{
		if (UsageFlags->IsNumber())
		{
			InOut.UsageFlags =
				static_cast<EMaterialUsageFlags>(static_cast<std::uint32_t>(UsageFlags->AsInt()));
		}
		else if (UsageFlags->IsArray())
		{
			std::uint32_t Bits = 0u;
			for (std::size_t Index = 0; Index < UsageFlags->GetSize(); ++Index)
			{
				const FJsonValue* Entry = UsageFlags->At(Index);
				std::uint32_t     Flag  = 0u;
				if (Entry == nullptr || !Entry->IsString()
					|| !FindNamedEnum(KMcpUsageFlagBits, std::size(KMcpUsageFlagBits),
						Entry->AsString(), Flag))
				{
					OutReason = "'usageFlags' entries must be LocalMesh / GpuDrivenCluster / Terrain / "
							   "Foliage / Water / SurfaceCache / RvtBake / SkinnedMesh";
					return false;
				}
				Bits |= Flag;
			}
			InOut.UsageFlags = static_cast<EMaterialUsageFlags>(Bits);
		}
		else
		{
			OutReason = "'usageFlags' must be an array of names or an integer bitmask";
			return false;
		}
	}

	// ── The parameter schema ─────────────────────────────────────────────────────────────────
	if (const FJsonValue* Params = Arguments.Find("params"))
	{
		InOut.Params.clear(); // a patch REPLACES the schema: it is the material's identity, not a value
		if (!ApplyParamsArgument(*Params, InOut, OutReason))
		{
			return false;
		}
	}
	return true;
}

/// @brief The permutation `material.compile_check` compiles for ONE Master Material.
///
/// The pass is not a free choice: `ShouldCompileMaterialPermutation` prunes `MaterialShading` for a
/// TRANSLUCENT material (only `ForwardTranslucent` exists there) and prunes `ForwardTranslucent` for an
/// opaque one, so the check has to ask for the pass the renderer would actually build. Both branches are
/// a `LocalMesh` permutation, i.e. the plainest geometry family there is.
[[nodiscard]] inline EMaterialPassType PickMaterialCompileCheckPass(const FMaterialAsset& Master) noexcept
{
	return Master.IsTranslucent() ? EMaterialPassType::ForwardTranslucent
								  : EMaterialPassType::MaterialShading;
}

/// @brief Runs the CPU half of a compile check on ONE Master Material (no device needed).
///
/// Two stages, both reported separately so an Agent can tell "the sandbox rejected my code" from "the
/// generator rejected my schema" from "shaderc rejected the emitted GLSL":
///   1. `AnalyzeMaterial` -- sandbox + usage analysis + frozen layout;
///   2. `CompileCheck`    -- generates the GLSL of ONE permutation;
///   3. when `Render` is installed, the GLSL is handed to the REAL `GLSL -> SPIR-V` bridge and a
///      failure is mapped back onto the author's block by `MapCompilerDiagnostic`.
/// @param[out] OutDiag     The structured outcome (`bSuccess == true` only when every stage passed).
/// @param[out] OutAnalysis The static analysis product when stage 1 succeeded.
/// @param[out] OutLayout   The frozen layout when stage 1 succeeded.
/// @param[out] OutSpirvWords How many SPIR-V words the device-side compiler produced (`0` == not run).
/// @param[out] bOutSpirvChecked `true` when the `GLSL -> SPIR-V` bridge really ran.
/// @return `true` when the material compiles end to end.
[[nodiscard]] inline bool RunMaterialCompileCheck(IMaterialService& Service, const FMaterialAsset& Master,
	EMaterialPassType PassType, FMaterialCompileDiagnostic& OutDiag,
	FMaterialStaticAnalysisResult& OutAnalysis, FMaterialParamLayout& OutLayout,
	std::uint32_t& OutSpirvWords, bool& bOutSpirvChecked)
{
	OutDiag         = FMaterialCompileDiagnostic{};
	OutAnalysis     = FMaterialStaticAnalysisResult{};
	OutLayout       = FMaterialParamLayout{};
	OutSpirvWords   = 0;
	bOutSpirvChecked = false;

	if (!Service.AnalyzeMaterial(Master, OutAnalysis, OutLayout, OutDiag))
	{
		return false;
	}

	std::string GeneratedGlsl;
	FMaterialCompileDiagnostic GenerateDiag;
	if (!Service.CompileCheck(Master, EVertexFactoryType::LocalMesh, PassType, GenerateDiag,
			&GeneratedGlsl))
	{
		OutDiag = std::move(GenerateDiag);
		return false;
	}

	IRenderService* Render = GetRenderService();
	if (Render == nullptr)
	{
		// No device-side compile in this process (`Render` not installed): the CPU half still passed, and
		// the diagnostic says so instead of pretending a SPIR-V compile happened.
		OutDiag.bSuccess = true;
		OutDiag.Section  = "Template";
		OutDiag.Line     = 0;
		OutDiag.Column   = 0;
		OutDiag.Message  = "CPU analysis + GLSL generation passed (no Render service: SPIR-V not "
						   "attempted)";
		return true;
	}
	if (GeneratedGlsl.empty())
	{
		OutDiag.bSuccess = false;
		OutDiag.Section  = "Template";
		OutDiag.Line     = 0;
		OutDiag.Message  = "the emitter returned no GLSL for LocalMesh x MaterialShading";
		return false;
	}

	bOutSpirvChecked = true;
	std::string                CompilerLog;
	std::vector<std::uint32_t> Spirv;
	const std::string DebugName = Master.Name.empty() ? std::string("M_MCP") : Master.Name;

	// WHICH stage a pass produces is a property of the pass, and `MaterialShading` is the tile-binned
	// COMPUTE resolve (it writes the shading output through `imageStore`), NOT a fragment shader:
	// handing its GLSL to the fragment compiler would fail with a template-level error that has
	// nothing to do with the author's code. `ForwardTranslucent` / depth / outline are fragment stages.
	const bool        bComputeStage = (PassType == EMaterialPassType::MaterialShading);
	const EShaderStageType Stage = bComputeStage ? EShaderStageType::Compute
												 : EShaderStageType::Fragment;
	const char* const StageSuffix = bComputeStage ? ".comp" : ".frag";

	// F3-F7 / M1: the compile is the SAME call the engine itself makes -- `IShaderProgramLibrary::
	// AcquireGlslStage`, i.e. the unified content key + memory LRU + in-flight de-duplication + disk
	// ShaderDDC. That is what makes this tool honest: a green `material.compile_check` here is the
	// identical code path (and the identical cache entry) the frame's PSO will use.
	//
	// A missing SERVICE is a failure with its own diagnostic, exactly like a missing device: the tool must
	// never report "compiled" for a stage nobody compiled.
	Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		CompilerLog = "the ShaderProgram service is not installed";
	}
	else if (ShaderLib->AcquireGlslStage(GeneratedGlsl, Stage, DebugName, Spirv, &CompilerLog))
	{
		OutSpirvWords    = static_cast<std::uint32_t>(Spirv.size());
		OutDiag.bSuccess = true;
		OutDiag.Section  = "Template";
		OutDiag.Line     = 0;
		OutDiag.Message  = "SPIR-V compiled: " + std::to_string(Spirv.size()) + " words";
		return true;
	}

	// Map the raw `shaderc` text back onto `<Section>:<Line>` so this is actionable for an Agent.
	FMaterialCompileDiagnostic Mapped;
	if (!Service.MapCompilerDiagnostic(CompilerLog, DebugName + StageSuffix, Mapped))
	{
		Mapped.bSuccess       = false;
		Mapped.Section        = "Template";
		Mapped.Line           = 0;
		Mapped.Column         = 0;
		Mapped.Message        = CompilerLog.empty() ? std::string("GLSL -> SPIR-V failed")
													: CompilerLog;
	}
	Mapped.RawCompilerLog = CompilerLog;
	OutDiag               = std::move(Mapped);
	return false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// `material.patch_instance`: the value journal that makes Undo/Redo EXACT
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `IMaterialService` deliberately has no "read one instance parameter back" accessor: an instance is a
// PURE VALUE sink (`SetInstanceScalar` / `Vector` / ... -> the unified `MaterialParamSSBO`), and the
// whole zero-recompile story would be pointless if the CPU had to shadow the GPU table. Undo, however,
// needs the PREVIOUS value -- so this small journal records the last value each `material.patch_instance`
// wrote, keyed by the packed instance id. The first patch of a name falls back to the Master's DECLARED
// default (which is exactly the value the instance was created with), so the chain
// "create -> patch -> undo -> redo" is exact without the service ever growing a read-back API.
//
// The journal is process-per-MCP-server state, guarded by one mutex because `ProcessJsonRpc` (the
// in-process transport) may be driven from a different thread than the frame pump.

/// @brief Which setter restores one journaled parameter (the four L2 value types + textures).
enum class EMcpParamValueType : std::uint8_t
{
	Scalar  = 0,
	Vector  = 1,
	Int     = 2,
	Bool    = 3,
	Texture = 4,
};

/// @brief One parameter's value, in the shape its setter takes (`Number.xyzw` / `Texture`).
struct FMcpParamValue
{
	std::string         Name;
	EMcpParamValueType  Type    = EMcpParamValueType::Scalar;
	FVec4               Number  = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
	FMaterialTextureRef Texture = FMaterialTextureRef::MakeDefault();
};

/// @brief Writes one journaled value through the matching `IMaterialService::SetInstance*` call.
[[nodiscard]] inline bool ApplyMcpParamValue(IMaterialService& Service,
	FMaterialInstanceHandle Handle, const FMcpParamValue& Value)
{
	switch (Value.Type)
	{
	case EMcpParamValueType::Scalar:
		return Service.SetInstanceScalar(Handle, Value.Name, Value.Number.X);
	case EMcpParamValueType::Vector:
		return Service.SetInstanceVector(Handle, Value.Name, Value.Number);
	case EMcpParamValueType::Int:
		return Service.SetInstanceInt(Handle, Value.Name,
			static_cast<std::int32_t>(Value.Number.X));
	case EMcpParamValueType::Bool:
		return Service.SetInstanceBool(Handle, Value.Name, Value.Number.X != 0.0f);
	case EMcpParamValueType::Texture:
		return Service.SetInstanceTexture(Handle, Value.Name, Value.Texture);
	}
	return false;
}

/// @brief The process-wide journal storage (`packed instance id -> last written values`).
[[nodiscard]] inline std::map<std::uint64_t, std::vector<FMcpParamValue>>& McpParamJournal()
{
	static std::map<std::uint64_t, std::vector<FMcpParamValue>> Journal;
	return Journal;
}

[[nodiscard]] inline std::mutex& McpParamJournalMutex()
{
	static std::mutex Mutex;
	return Mutex;
}

/// @brief Looks one parameter's last MCP-written value up (`false` when it was never patched).
[[nodiscard]] inline bool FindMcpParamJournalValue(std::uint64_t InstanceId, std::string_view ParamName,
	FMcpParamValue& OutValue)
{
	std::lock_guard Lock(McpParamJournalMutex());
	auto&           Journal = McpParamJournal();
	const auto      Iter    = Journal.find(InstanceId);
	if (Iter == Journal.end())
	{
		return false;
	}
	for (const FMcpParamValue& Value : Iter->second)
	{
		if (Value.Name == ParamName)
		{
			OutValue = Value;
			return true;
		}
	}
	return false;
}

/// @brief Records (or replaces) one parameter's last MCP-written value for an instance.
inline void SetMcpParamJournalValue(std::uint64_t InstanceId, const FMcpParamValue& Value)
{
	std::lock_guard Lock(McpParamJournalMutex());
	auto&           Entry = McpParamJournal()[InstanceId];
	for (FMcpParamValue& Existing : Entry)
	{
		if (Existing.Name == Value.Name)
		{
			Existing = Value;
			return;
		}
	}
	Entry.push_back(Value);
}

/// @brief Drops one instance's journal (`material.create_instance` starts from a clean slate).
inline void ResetMcpParamJournal(std::uint64_t InstanceId)
{
	std::lock_guard Lock(McpParamJournalMutex());
	(void)McpParamJournal().erase(InstanceId);
}

/// @brief Resolves the DECLARED default of one parameter of the instance's parent Master.
///
/// This is the value an instance starts with (the `.mmat` schema seeds every L2 slot), so it is the
/// correct "previous value" for the FIRST patch of a name. It is also the typo gate: a name that the
/// Master does not declare is rejected here, before a single byte reaches the parameter buffer.
/// @param Template The value being written (its `Type` / `Name` drive the lookup).
[[nodiscard]] inline bool FindDeclaredMcpParamDefault(IMaterialService& Service,
	FMaterialInstanceHandle Instance, const FMcpParamValue& Template, FMcpParamValue& OutDefault)
{
	FMaterialHandle Parent{};
	if (!Service.GetInstanceParent(Instance, Parent))
	{
		return false;
	}
	FMaterialAsset Master;
	if (!Service.GetMaterial(Parent, Master))
	{
		return false;
	}
	const FMaterialParamDesc* Declared = Master.FindParam(Template.Name);
	if (Declared == nullptr)
	{
		return false;
	}

	OutDefault        = Template;
	OutDefault.Number = Declared->DefaultFloat4;
	if (Declared->Type == EMaterialParamType::Bool)
	{
		OutDefault.Number.X = Declared->DefaultBool ? 1.0f : 0.0f;
	}
	else if (Declared->Type == EMaterialParamType::Int)
	{
		OutDefault.Number.X = static_cast<float>(Declared->DefaultInt);
	}
	else if (Declared->Type == EMaterialParamType::Texture2D
		|| Declared->Type == EMaterialParamType::TextureCube
		|| Declared->Type == EMaterialParamType::Texture2DArray
		|| Declared->Type == EMaterialParamType::VirtualTexture)
	{
		OutDefault.Texture = FMaterialTextureRef::MakeDefault();
	}
	return true;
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
			{ "maho://diag/counters", "Diag counters",
				"`IDiagService::CopySnapshots()`: every subsystem's ten counters (uploaded bytes, micros, "
				"occupancy, overflow, lost pages, deferred drains, stale feedback, stack overflow, evictions).",
				"application/json" },
			{ "maho://profiler/perf_report", "Performance report",
				"The structured hotspot summary of the most recent `perf.capture_window` (bottleneck, "
				"frameStats, CPU/GPU hotspots, critical path, parallelism, diag anomalies, memory delta).",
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
		if (Name == "inspect.diag_snapshot") { return Guard([&] { return ToolInspectDiagSnapshot(Arguments, OutResult, bOutIsError); }, OutError); }

		// ── The performance-window group (`perf.*`): the automated hotspot pipeline's control plane ──
		if (Name == "perf.capture_window")   { return Guard([&] { return ToolPerfCaptureWindow(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "perf.get_report")       { return Guard([&] { return ToolPerfGetReport(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "perf.reset")            { return Guard([&] { return ToolPerfReset(Arguments, OutResult, bOutIsError); }, OutError); }

		if (Name == "history.undo")          { return Guard([&] { return ToolHistoryUndo(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "history.redo")          { return Guard([&] { return ToolHistoryRedo(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "history.list")          { return Guard([&] { return ToolHistoryList(Arguments, OutResult, bOutIsError); }, OutError); }

		// ── Group 7: material (Stage 4, `Plugins/Rendering/Material`'s AI-native control plane) ───────────
		if (Name == "material.list_shading_models") { return Guard([&] { return ToolMaterialListShadingModels(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "material.create")       { return Guard([&] { return ToolMaterialCreate(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "material.update")       { return Guard([&] { return ToolMaterialUpdate(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "material.compile_check") { return Guard([&] { return ToolMaterialCompileCheck(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "material.create_instance") { return Guard([&] { return ToolMaterialCreateInstance(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "material.patch_instance") { return Guard([&] { return ToolMaterialPatchInstance(Arguments, OutResult, bOutIsError); }, OutError); }
		if (Name == "material.assign_slot")  { return Guard([&] { return ToolMaterialAssignSlot(Arguments, OutResult, bOutIsError); }, OutError); }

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
		else if (Uri == "maho://diag/counters")
		{
			Result = BuildDiagSnapshotJson();
		}
		else if (Uri == "maho://profiler/perf_report")
		{
			const FMcpPerfCollector& Collector = McpPerfCollector();
			FJsonValue               Report    = Collector.BuildStatusJson();
			Report.Set("summary", Collector.BuildSummaryJson(10u));
			OutText = Report.Serialize(2);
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
		// Stage 4: the typed-material half of the import (empty when `Material.dll` is not installed).
		Result.Set("materialInstanceGuids", MakeGuidArray(Import.MaterialInstanceGuids));

		FJsonValue Slots = FJsonValue::Array();
		for (const FAssimpMaterialSlotBinding& Binding : Import.MaterialSlots)
		{
			FJsonValue Item = FJsonValue::Object();
			Item.Set("meshIndex", FJsonValue::Integer(Binding.MeshIndex));
			Item.Set("materialIndex", FJsonValue::Integer(Binding.MaterialIndex));
			Item.Set("materialGuid", FJsonValue::String(GuidToString(Binding.MaterialGuid)));
			Item.Set("materialInstanceGuid",
				FJsonValue::String(GuidToString(Binding.MaterialInstanceGuid)));
			Slots.Push(std::move(Item));
		}
		Result.Set("materialSlots", std::move(Slots));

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

	// ── Group 4b: the performance window (`perf.*`) + the diag snapshot ──────────────────

	[[nodiscard]] bool ToolInspectDiagSnapshot(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		OutResult   = BuildDiagSnapshotJson();
		bOutIsError = false;
		return true;
	}

	/// @brief Reads one optional integer argument, clamped into `[Min, Max]`.
	[[nodiscard]] static std::uint32_t GetClampedCountArgument(const FJsonValue& Arguments,
		std::string_view Key, std::int64_t Default, std::int64_t Min, std::int64_t Max)
	{
		std::int64_t Value = Default;
		if (const FJsonValue* Entry = GetArgument(Arguments, Key))
		{
			if (Entry->IsNumber())
			{
				Value = Entry->AsInt(Default);
			}
		}
		Value = (std::max)(Min, (std::min)(Max, Value));
		return static_cast<std::uint32_t>(Value);
	}

	[[nodiscard]] static bool GetBoolArgument(const FJsonValue& Arguments, std::string_view Key,
		bool bDefault)
	{
		const FJsonValue* Entry = GetArgument(Arguments, Key);
		return (Entry != nullptr && Entry->IsBool()) ? Entry->AsBool(bDefault) : bDefault;
	}

	/// @brief `perf.capture_window`: opens a bounded window (non-blocking) or drives it to completion.
	///
	/// The two modes exist because the MCP transport has two shapes:
	///   - `renderFramesNow == false`: the call registers the window and returns `capturing`; the host's
	///     own frame loop feeds it through `IMCPService::PumpRequests`, and `perf.get_report` reads the
	///     result (or `outputPath` is written when the window closes);
	///   - `renderFramesNow == true`: the call drives `warmupFrames + frames` frames itself through
	///     `FMCPFrameControl::RenderOneFrameFn` and answers the COMPLETE report in one round trip, which
	///     is what a single-shot agent / CLI capture wants. It is capped at
	///     `KPerfMaxSynchronousFrames` so one call can never stall a session.
	[[nodiscard]] bool ToolPerfCaptureWindow(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		FMcpPerfCollector::FOptions Options;
		Options.Frames       = GetClampedCountArgument(Arguments, "frames", 30, 1, KPerfMaxFrames);
		Options.WarmupFrames = GetClampedCountArgument(Arguments, "warmupFrames", 2, 0, 60);
		Options.TopK         = GetClampedCountArgument(Arguments, "topK", 10, 1, KPerfMaxTopK);
		Options.OutputPath   = GetStringArgument(Arguments, "outputPath");
		Options.bIncludeRawTrace = GetBoolArgument(Arguments, "includeRawTrace", false);
		const bool bRenderNow    = GetBoolArgument(Arguments, "renderFramesNow", false);

		if (!bRenderNow)
		{
			McpPerfCollector().Start(Options);

			FJsonValue Result = McpPerfCollector().BuildStatusJson();
			Result.Set("ok", FJsonValue::Bool(true));
			Result.Set("mode", FJsonValue::String("async"));
			Result.Set("requestedFrames", FJsonValue::Integer(Options.Frames));
			Result.Set("requestedWarmupFrames", FJsonValue::Integer(Options.WarmupFrames));
			Result.Set("hint", FJsonValue::String(
				"capture window opened: it samples once per frame at the MCP frame safety point; call "
				"perf.get_report once status == completed"));
			OutResult   = std::move(Result);
			bOutIsError = false;
			return true;
		}

		// ── the synchronous form: drive the frames ourselves ─────────────────────────────────────────
		if (Control.RenderOneFrameFn == nullptr)
		{
			Fail(OutResult, bOutIsError,
				"renderFramesNow requires the host's FMCPFrameControl::RenderOneFrameFn hook (this host "
				"cannot re-render on demand); use renderFramesNow=false instead");
			return true;
		}
		if (Options.WarmupFrames + Options.Frames > KPerfMaxSynchronousFrames)
		{
			const std::uint32_t Budget = (Options.WarmupFrames < KPerfMaxSynchronousFrames)
				? (KPerfMaxSynchronousFrames - Options.WarmupFrames)
				: 1u;
			Options.Frames = (std::max)(1u, (std::min)(Options.Frames, Budget));
		}

		McpPerfCollector().Start(Options);

		const std::uint32_t TotalTarget = Options.WarmupFrames + Options.Frames;
		std::uint32_t       Rendered    = 0;
		for (std::uint32_t Index = 0; Index < TotalTarget; ++Index)
		{
			if (!Control.RenderOneFrameFn(Control.RenderOneFrameUserData))
			{
				break;
			}
			++Rendered;
			McpPerfCollector().SampleFrame(GetTaskTrace().GetCurrentFrame());
			if (McpPerfCollector().IsCompleted())
			{
				break;
			}
		}
		McpPerfCollector().Stop();

		FJsonValue Result = McpPerfCollector().BuildReportJson(Options.TopK, true);
		Result.Set("mode", FJsonValue::String("synchronous"));
		Result.Set("renderedNow", FJsonValue::Bool(true));
		Result.Set("renderedFrames", FJsonValue::Integer(static_cast<std::int64_t>(Rendered)));
		Result.Set("currentFrameIndex",
			FJsonValue::Integer(static_cast<std::int64_t>(Control.CurrentFrameIndex)));
		AppendPerfExports(Result, Arguments, Options.TopK);
		OutResult   = std::move(Result);
		bOutIsError = McpPerfCollector().CapturedFrames() == 0u;
		return true;
	}

	/// @brief `perf.get_report`: the structured hotspot summary of the current / last window.
	[[nodiscard]] bool ToolPerfGetReport(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		const std::uint32_t TopK = GetClampedCountArgument(Arguments, "topK", 10, 1, KPerfMaxTopK);
		const bool bIncludeFrames = GetBoolArgument(Arguments, "includeFrames", false);

		FJsonValue Report = McpPerfCollector().BuildReportJson(TopK, bIncludeFrames);
		Report.Set("currentFrameIndex",
			FJsonValue::Integer(static_cast<std::int64_t>(Control.CurrentFrameIndex)));
		AppendPerfExports(Report, Arguments, TopK);
		OutResult   = std::move(Report);
		bOutIsError = false;
		return true;
	}

	/// @brief `perf.reset`: stops the window and drops every buffer (a clean slate for the next capture).
	[[nodiscard]] bool ToolPerfReset(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;
		McpPerfCollector().Reset();

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("status", FJsonValue::String("idle"));
		Result.Set("capturedFrames", FJsonValue::Integer(0));
		Result.Set("spanCount", FJsonValue::Integer(0));
		OutResult   = std::move(Result);
		bOutIsError = false;
		return true;
	}

	/// @brief Applies `outputPath` / `exportBundlePath` / `exportChromeTracePath` to one report.
	void AppendPerfExports(FJsonValue& InOutResult, const FJsonValue& Arguments, std::uint32_t TopK)
	{
		const std::string OutputPath = GetStringArgument(Arguments, "outputPath");
		if (!OutputPath.empty())
		{
			InOutResult.Set("outputPath", FJsonValue::String(OutputPath));
			InOutResult.Set("bundleWritten",
				FJsonValue::Bool(McpPerfCollector().WriteBundle(OutputPath, TopK)));
		}

		const std::string BundlePath = GetStringArgument(Arguments, "exportBundlePath");
		if (!BundlePath.empty())
		{
			InOutResult.Set("exportBundlePath", FJsonValue::String(BundlePath));
			InOutResult.Set("bundleExported",
				FJsonValue::Bool(McpPerfCollector().WriteBundle(BundlePath, TopK)));
		}

		const std::string ChromePath = GetStringArgument(Arguments, "exportChromeTracePath");
		if (!ChromePath.empty())
		{
			InOutResult.Set("exportChromeTracePath", FJsonValue::String(ChromePath));
			InOutResult.Set("chromeTraceExported",
				FJsonValue::Bool(McpPerfCollector().WriteChromeTrace(ChromePath)));
		}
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

	// ── Group 7: material (the AI-native typed Material IR control plane) ────────────────

	/// @brief `material.list_shading_models`: the built-in shading models, blend modes and authoring vocab.
	///
	/// Answered from COMPILE-TIME tables, so it works in a process where `Material.dll` is absent: the
	/// vocabulary is the engine's, and an agent that asks "what may I write?" gets the answer even when
	/// the plugin is uninstalled (the `available` flag then says why creation will fail).
	[[nodiscard]] bool ToolMaterialListShadingModels(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		(void)Arguments;

		IMaterialService* Service = GetMaterialService();

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("available", FJsonValue::Bool(Service != nullptr));
		if (Service == nullptr)
		{
			Result.Set("reason", FJsonValue::String(
				"Material.dll is not installed: the vocabulary below is still authoritative, but "
				"material.create / create_instance need the plugin"));
		}
		Result.Set("count",
			FJsonValue::Integer(static_cast<std::int64_t>(std::size(KMcpShadingModels))));
		Result.Set("shadingModels",
			MakeNamedEnumJson(KMcpShadingModels, std::size(KMcpShadingModels)));
		Result.Set("blendModeCount",
			FJsonValue::Integer(static_cast<std::int64_t>(std::size(KMcpBlendModes))));
		Result.Set("blendModes", MakeNamedEnumJson(KMcpBlendModes, std::size(KMcpBlendModes)));
		Result.Set("domains", MakeNamedEnumJson(KMcpDomains, std::size(KMcpDomains)));
		Result.Set("usageFlags", MakeNamedEnumJson(KMcpUsageFlagBits, std::size(KMcpUsageFlagBits)));
		Result.Set("paramTypes", MakeNamedEnumJson(KMcpParamTypes, std::size(KMcpParamTypes)));
		Result.Set("paramSpaces", MakeNamedEnumJson(KMcpParamSpaces, std::size(KMcpParamSpaces)));
		Result.Set("materialSlotCount", FJsonValue::Integer(KMcpMaterialSlotCount));

		if (Service != nullptr)
		{
			const FMaterialServiceStats Stats = Service->GetStats();
			Result.Set("gpuReady", FJsonValue::Bool(Service->IsGpuReady()));
			Result.Set("materialCount", FJsonValue::Integer(Stats.MaterialCount));
			Result.Set("layerCount", FJsonValue::Integer(Stats.LayerCount));
			Result.Set("instanceCount", FJsonValue::Integer(Stats.InstanceCount));
		}

		OutResult   = std::move(Result);
		bOutIsError = false;
		return true;
	}

	/// @brief `material.create`: registers a Master Material (`.mmat`) from JSON, inside a Transaction.
	///
	/// The registration is the compile step: the analyzer sandboxes the three code blocks (with an exact
	/// `Section` + `Line` on a rejection) and freezes the parameter layout. A rejection is a TOOL failure
	/// (`isError`) whose payload is the structured diagnostic -- which is the AI repair loop's input, not
	/// a transport error.
	[[nodiscard]] bool ToolMaterialCreate(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IMaterialService* Service = GetMaterialService();
		if (Service == nullptr)
		{
			Fail(OutResult, bOutIsError, "Material.dll is not installed (no material can be created)");
			return true;
		}

		FMaterialAsset Master;
		std::string    Reason;
		if (!ApplyMaterialJson(Arguments, Master, Reason))
		{
			ArgumentError = Reason;
			return false; // -32602: a malformed argument is the caller's mistake, not a compile failure
		}
		if (Master.Name.empty())
		{
			ArgumentError = "'name' is required (the stable name of the Master Material)";
			return false;
		}
		if (!Master.Guid.IsValid())
		{
			// A deterministic identity: creating the same name twice yields the same guid, so a re-run
			// of an agent's script does not leave two "Brick" materials behind.
			Master.Guid = MakeDeterministicGuid("mmat/" + Master.Name);
		}

		FMaterialCompileDiagnostic Diagnostic;
		const FMaterialHandle      Handle = Service->RegisterMaterial(Master, &Diagnostic);

		bool bRecorded = false;
		if (Handle.IsValid())
		{
			ITransactionService* Transaction = GetTransactionService();
			if (Transaction != nullptr && Transaction->BeginTransaction("MCP material.create"))
			{
				// The action owns the asset AND the handle, so a redo re-registers the SAME material and
				// stores whatever new handle the service issues (an undo bumps the generation).
				struct FSlot
				{
					FMaterialAsset  Master;
					FMaterialHandle Handle{};
				};
				auto Slot     = std::make_shared<FSlot>();
				Slot->Master  = Master;
				Slot->Handle  = Handle;

				FTransactionAction Action;
				Action.Description = "MCP material.create " + Master.Name;
				Action.DoFn = [Slot]()
				{
					IMaterialService* Material = GetMaterialService();
					if (Material != nullptr)
					{
						Slot->Handle = Material->RegisterMaterial(Slot->Master);
					}
				};
				Action.UndoFn = [Slot]()
				{
					IMaterialService* Material = GetMaterialService();
					if (Material != nullptr && Slot->Handle.IsValid())
					{
						(void)Material->UnregisterMaterial(Slot->Handle);
						Slot->Handle = FMaterialHandle{};
					}
				};
				bRecorded = Transaction->RecordAction(std::move(Action));
				bRecorded = Transaction->CommitTransaction() && bRecorded;
			}
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(Handle.IsValid()));
		Result.Set("recorded", FJsonValue::Bool(bRecorded));
		Result.Set("handle", MakeMaterialHandleJson(Handle));
		Result.Set("name", FJsonValue::String(Master.Name));
		Result.Set("guid", FJsonValue::String(GuidToString(Master.Guid)));
		Result.Set("compile", MakeMaterialDiagnosticJson(Diagnostic));
		if (!Handle.IsValid())
		{
			Result.Set("error", FJsonValue::String(Diagnostic.Message.empty()
					? std::string("the material service rejected the Master Material")
					: Diagnostic.Message));
		}

		// The frozen layout is the schema an instance may override: hand it back so an Agent does not
		// have to guess a parameter name (the slot table IS the .mmat's L0 contract).
		FMaterialParamLayout Layout;
		if (Handle.IsValid() && Service->GetMaterialParamLayout(Handle, Layout))
		{
			Result.Set("layout", MakeMaterialLayoutJson(Layout));
		}
		Result.Set("material", MakeMaterialAssetJson(Master));

		OutResult   = std::move(Result);
		bOutIsError = !Handle.IsValid();
		return true;
	}

	/// @brief `material.update`: patches an existing Master Material and re-runs the compile check.
	///
	/// The Undo/Redo pair captures the WHOLE `FMaterialAsset` before and after, so a multi-field edit
	/// (new surface code + a new parameter + a blend-mode change) is ONE undo step and restores all three.
	[[nodiscard]] bool ToolMaterialUpdate(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IMaterialService* Service = GetMaterialService();
		if (Service == nullptr)
		{
			Fail(OutResult, bOutIsError, "Material.dll is not installed (no material can be updated)");
			return true;
		}

		FMaterialHandle Handle;
		if (!ReadMaterialHandle(Arguments, Handle))
		{
			ArgumentError = "'index' is required (the handle `material.create` returned)";
			return false;
		}

		FMaterialAsset Before;
		if (!Service->GetMaterial(Handle, Before))
		{
			Fail(OutResult, bOutIsError, "stale material handle (no live Master at that index/generation)");
			return true;
		}

		FMaterialAsset After = Before;
		std::string    Reason;
		if (!ApplyMaterialJson(Arguments, After, Reason))
		{
			ArgumentError = Reason;
			return false;
		}
		if (!After.Guid.IsValid())
		{
			After.Guid = Before.Guid; // the identity of a registered material never moves
		}

		FMaterialCompileDiagnostic Diagnostic;
		const bool                 bUpdated = Service->UpdateMaterial(Handle, After, &Diagnostic);

		bool bRecorded = false;
		if (bUpdated)
		{
			ITransactionService* Transaction = GetTransactionService();
			if (Transaction != nullptr && Transaction->BeginTransaction("MCP material.update"))
			{
				struct FSlot
				{
					FMaterialHandle Handle{};
					FMaterialAsset  Before;
					FMaterialAsset  After;
				};
				auto Slot    = std::make_shared<FSlot>();
				Slot->Handle = Handle;
				Slot->Before = Before;
				Slot->After  = After;

				FTransactionAction Action;
				Action.Description = "MCP material.update " + After.Name;
				Action.DoFn = [Slot]()
				{
					IMaterialService* Material = GetMaterialService();
					if (Material != nullptr)
					{
						(void)Material->UpdateMaterial(Slot->Handle, Slot->After);
					}
				};
				Action.UndoFn = [Slot]()
				{
					IMaterialService* Material = GetMaterialService();
					if (Material != nullptr)
					{
						(void)Material->UpdateMaterial(Slot->Handle, Slot->Before);
					}
				};
				bRecorded = Transaction->RecordAction(std::move(Action));
				bRecorded = Transaction->CommitTransaction() && bRecorded;
			}
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(bUpdated));
		Result.Set("recorded", FJsonValue::Bool(bRecorded));
		Result.Set("handle", MakeMaterialHandleJson(Handle));
		Result.Set("compile", MakeMaterialDiagnosticJson(Diagnostic));
		if (!bUpdated)
		{
			Result.Set("error", FJsonValue::String(Diagnostic.Message.empty()
					? std::string("the material service rejected the update")
					: Diagnostic.Message));
		}

		FMaterialParamLayout Layout;
		if (bUpdated && Service->GetMaterialParamLayout(Handle, Layout))
		{
			Result.Set("layout", MakeMaterialLayoutJson(Layout));
		}
		Result.Set("material", MakeMaterialAssetJson(After));

		OutResult   = std::move(Result);
		bOutIsError = !bUpdated;
		return true;
	}

	/// @brief `material.compile_check`: the CPU analysis + the REAL GLSL -> SPIR-V diagnostics bridge.
	///
	/// Two ways in, both useful:
	///   - `{ "index": N, "generation": G }` checks a REGISTERED material (no side effects at all);
	///   - an inline document (`name` / `shadingModel` / `surfaceCode` / `params` / ...) checks a
	///     candidate BEFORE it is registered, which is what an Agent uses to iterate on a shader body.
	/// The payload carries `success` / `section` / `line` / `column` / `message` at the top level, so a
	/// one-line Agent assertion reads them without walking a nested object.
	[[nodiscard]] bool ToolMaterialCompileCheck(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IMaterialService* Service = GetMaterialService();
		if (Service == nullptr)
		{
			Fail(OutResult, bOutIsError, "Material.dll is not installed (nothing can be compiled)");
			return true;
		}

		FMaterialAsset Master;
		if (Arguments.IsObject() && Arguments.Find("index") != nullptr)
		{
			FMaterialHandle Handle;
			if (!ReadMaterialHandle(Arguments, Handle) || !Service->GetMaterial(Handle, Master))
			{
				Fail(OutResult, bOutIsError,
					"stale material handle (no live Master at that index/generation)");
				return true;
			}
		}
		else
		{
			std::string Reason;
			if (!ApplyMaterialJson(Arguments, Master, Reason))
			{
				ArgumentError = Reason;
				return false;
			}
			if (Master.Name.empty())
			{
				Master.Name = "M_CompileCheck";
			}
			if (!Master.Guid.IsValid())
			{
				Master.Guid = MakeDeterministicGuid("mmat/" + Master.Name);
			}
		}

		FMaterialCompileDiagnostic Diagnostics;
		FMaterialStaticAnalysisResult Analysis;
		FMaterialParamLayout          Layout;
		std::uint32_t                 SpirvWords    = 0;
		bool                          bSpirvChecked = false;
		const EMaterialPassType       PassType      = PickMaterialCompileCheckPass(Master);
		const bool                    bSuccess      = RunMaterialCompileCheck(*Service, Master, PassType,
			Diagnostics, Analysis, Layout, SpirvWords, bSpirvChecked);

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("success", FJsonValue::Bool(bSuccess));
		Result.Set("section", FJsonValue::String(Diagnostics.Section));
		Result.Set("line", FJsonValue::Integer(static_cast<std::int64_t>(Diagnostics.Line)));
		Result.Set("column", FJsonValue::Integer(static_cast<std::int64_t>(Diagnostics.Column)));
		Result.Set("message", FJsonValue::String(Diagnostics.Message));
		Result.Set("name", FJsonValue::String(Master.Name));
		Result.Set("vertexFactory", FJsonValue::String(ToString(EVertexFactoryType::LocalMesh)));
		Result.Set("pass", FJsonValue::String(ToString(PassType)));
		Result.Set("spirvChecked", FJsonValue::Bool(bSpirvChecked));
		Result.Set("spirvWords", FJsonValue::Integer(static_cast<std::int64_t>(SpirvWords)));
		Result.Set("gpuReady", FJsonValue::Bool(Service->IsGpuReady()));
		Result.Set("compile", MakeMaterialDiagnosticJson(Diagnostics));
		if (bSuccess)
		{
			Result.Set("analysis", MakeMaterialAnalysisJson(Analysis));
			Result.Set("layout", MakeMaterialLayoutJson(Layout));
		}

		OutResult   = std::move(Result);
		bOutIsError = !bSuccess;
		return true;
	}

	/// @brief `material.create_instance`: derives a zero-recompile `.mmatinst` from a Master Material.
	[[nodiscard]] bool ToolMaterialCreateInstance(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IMaterialService* Service = GetMaterialService();
		if (Service == nullptr)
		{
			Fail(OutResult, bOutIsError,
				"Material.dll is not installed (no Material Instance can be created)");
			return true;
		}

		FMaterialHandle Parent;
		FAssetGuid      ParentGuid{};
		bool            bHaveParent = false;
		if (Arguments.IsObject() && Arguments.Find("index") != nullptr)
		{
			if (!ReadMaterialHandle(Arguments, Parent))
			{
				ArgumentError = "'index' must be an integer";
				return false;
			}
			bHaveParent = true;
		}
		if (const FJsonValue* ParentGuidValue = GetArgument(Arguments, "parentGuid"))
		{
			if (!ParentGuidValue->IsString() || !ParseGuid(ParentGuidValue->Text, ParentGuid))
			{
				ArgumentError = "'parentGuid' must be 32 hex characters";
				return false;
			}
			bHaveParent = true;
		}
		if (!bHaveParent)
		{
			ArgumentError = "'index' (a Master handle) or 'parentGuid' is required";
			return false;
		}

		FMaterialInstanceAsset InstanceDesc;
		InstanceDesc.Name                 = GetStringArgument(Arguments, "name");
		InstanceDesc.ParentMaterialHandle = Parent;
		InstanceDesc.ParentGuid           = ParentGuid;
		if (const FJsonValue* GuidValue = GetArgument(Arguments, "guid"))
		{
			FAssetGuid Parsed{};
			if (!GuidValue->IsString() || !ParseGuid(GuidValue->Text, Parsed))
			{
				ArgumentError = "'guid' must be 32 hex characters";
				return false;
			}
			InstanceDesc.Guid = Parsed;
		}
		if (InstanceDesc.Name.empty())
		{
			InstanceDesc.Name = "MI_" + std::to_string(Parent.Index) + "_"
				+ std::to_string(Service->GetStats().InstanceCount);
		}
		if (!InstanceDesc.Guid.IsValid())
		{
			InstanceDesc.Guid = MakeDeterministicGuid("mmatinst/" + InstanceDesc.Name);
		}

		const FMaterialInstanceHandle Handle = Service->CreateInstance(InstanceDesc);
		if (!Handle.IsValid())
		{
			Fail(OutResult, bOutIsError,
				"the material service refused the instance (a stale parent handle, or the instance table "
				"is full)");
			return true;
		}

		// The instance starts with its parent's declared defaults: that is the journal baseline.
		const std::uint64_t PackedId =
			PackMaterialInstanceId(Handle.Index, Handle.Generation);
		ResetMcpParamJournal(PackedId);

		bool bRecorded = false;
		ITransactionService* Transaction = GetTransactionService();
		if (Transaction != nullptr && Transaction->BeginTransaction("MCP material.create_instance"))
		{
			struct FSlot
			{
				FMaterialInstanceAsset  Desc;
				FMaterialInstanceHandle Handle{};
			};
			auto Slot    = std::make_shared<FSlot>();
			Slot->Desc   = InstanceDesc;
			Slot->Handle = Handle;

			FTransactionAction Action;
			Action.Description = "MCP material.create_instance " + InstanceDesc.Name;
			Action.DoFn = [Slot]()
			{
				IMaterialService* Material = GetMaterialService();
				if (Material != nullptr)
				{
					Slot->Handle = Material->CreateInstance(Slot->Desc);
					ResetMcpParamJournal(PackMaterialInstanceId(Slot->Handle.Index,
						Slot->Handle.Generation));
				}
			};
			Action.UndoFn = [Slot]()
			{
				IMaterialService* Material = GetMaterialService();
				if (Material != nullptr && Slot->Handle.IsValid())
				{
					ResetMcpParamJournal(PackMaterialInstanceId(Slot->Handle.Index,
						Slot->Handle.Generation));
					(void)Material->DestroyInstance(Slot->Handle);
					Slot->Handle = FMaterialInstanceHandle{};
				}
			};
			bRecorded = Transaction->RecordAction(std::move(Action));
			bRecorded = Transaction->CommitTransaction() && bRecorded;
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("recorded", FJsonValue::Bool(bRecorded));
		Result.Set("handle", MakeMaterialInstanceHandleJson(Handle));
		Result.Set("name", FJsonValue::String(InstanceDesc.Name));
		Result.Set("guid", FJsonValue::String(GuidToString(InstanceDesc.Guid)));
		Result.Set("parent", FJsonValue::String(GuidToString(InstanceDesc.ParentGuid)));
		Result.Set("instanceId",
			FJsonValue::Integer(static_cast<std::int64_t>(Service->GetInstanceIndex(Handle))));
		Result.Set("primaryMaterialInstanceId", FJsonValue::Integer(PackedId));
		Result.Set("shadingBinId",
			FJsonValue::Integer(static_cast<std::int64_t>(Service->GetShadingBinId(Handle))));

		OutResult   = std::move(Result);
		bOutIsError = false;
		return true;
	}

	/// @brief `material.patch_instance`: overwrites L2 values with ZERO recompiles, inside a Transaction.
	///
	/// The accepted shapes (all optional, at least one required):
	/// ```json
	/// { "index":0, "generation":1,
	///   "scalars":  { "Roughness": 0.35 },
	///   "vectors":  { "BaseColor": [0.8,0.2,0.1,1.0] },
	///   "ints":     { "PatternId": 2 },
	///   "bools":    { "bUseDetailNormal": true },
	///   "textures": { "AlbedoTexture": "0123...cdef" },
	///   "customData": [[0,0,0,0]] }
	/// ```
	/// A name the Master does not declare is REJECTED (with the parameter name in the reason), because a
	/// silently ignored override is the single most expensive failure mode for an Agent.
	[[nodiscard]] bool ToolMaterialPatchInstance(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IMaterialService* Service = GetMaterialService();
		if (Service == nullptr)
		{
			Fail(OutResult, bOutIsError,
				"Material.dll is not installed (no Material Instance can be patched)");
			return true;
		}

		FMaterialInstanceHandle Handle;
		if (!ReadMaterialInstanceHandle(Arguments, Handle))
		{
			ArgumentError = "'index' is required (the handle `material.create_instance` returned)";
			return false;
		}

		// ── 1) Read the requested overrides into journal values (and validate every name) ───────
		std::vector<FMcpParamValue>                 Requested;
		std::vector<FMcpParamValue>                 Previous;
		bool                                        bAnyWritten = false;
		const auto                                  ReadGroup = [&](const char* Key,
			EMcpParamValueType Type) -> bool
		{
			const FJsonValue* Group = GetArgument(Arguments, Key);
			if (Group == nullptr || Group->IsNull())
			{
				return true;
			}
			if (!Group->IsObject())
			{
				ArgumentError = "'" + std::string(Key) + "' must be an object of name -> value";
				return false;
			}
			for (const auto& Member : Group->Members)
			{
				FMcpParamValue Value;
				Value.Name = Member.first;
				Value.Type = Type;
				switch (Type)
				{
				case EMcpParamValueType::Scalar:
					if (!Member.second.IsNumber())
					{
						ArgumentError = "'scalars." + Member.first + "' must be a number";
						return false;
					}
					Value.Number = FVec4{ static_cast<float>(Member.second.AsNumber()), 0.0f, 0.0f,
						0.0f };
					break;
				case EMcpParamValueType::Vector:
					if (!ReadFloat4(&Member.second, Value.Number))
					{
						ArgumentError = "'vectors." + Member.first + "' must be [x, y(, z(, w))]";
						return false;
					}
					break;
				case EMcpParamValueType::Int:
					if (!Member.second.IsNumber())
					{
						ArgumentError = "'ints." + Member.first + "' must be an integer";
						return false;
					}
					Value.Number = FVec4{ static_cast<float>(Member.second.AsInt()), 0.0f, 0.0f, 0.0f };
					break;
				case EMcpParamValueType::Bool:
					if (!Member.second.IsBool() && !Member.second.IsNumber())
					{
						ArgumentError = "'bools." + Member.first + "' must be a boolean";
						return false;
					}
					Value.Number = FVec4{ Member.second.AsBool() ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };
					break;
				case EMcpParamValueType::Texture:
				{
					FAssetGuid TextureGuid{};
					if (!Member.second.IsString() || !ParseGuid(Member.second.Text, TextureGuid))
					{
						ArgumentError = "'textures." + Member.first
							+ "' must be a 32-hex texture guid";
						return false;
					}
					// A `.masset` texture guid travels as a bindless reference: the asset layer resolves
					// it, so the low 20 bits stay 0 here and the SampleTexture path takes the default.
					Value.Texture = FMaterialTextureRef::MakeDefault();
					break;
				}
				default:
					break;
				}
				Requested.push_back(std::move(Value));
			}
			return true;
		};

		if (!ReadGroup("scalars", EMcpParamValueType::Scalar)
			|| !ReadGroup("vectors", EMcpParamValueType::Vector)
			|| !ReadGroup("ints", EMcpParamValueType::Int)
			|| !ReadGroup("bools", EMcpParamValueType::Bool)
			|| !ReadGroup("textures", EMcpParamValueType::Texture))
		{
			return false; // -32602: ArgumentError is already set
		}

		const std::uint64_t PackedId = PackMaterialInstanceId(Handle.Index, Handle.Generation);

		// Every name must be declared, and its "previous" value is the journal's last write (or the
		// Master's declared default for the very first patch).
		for (const FMcpParamValue& Value : Requested)
		{
			FMcpParamValue PreviousValue;
			if (!FindMcpParamJournalValue(PackedId, Value.Name, PreviousValue)
				&& !FindDeclaredMcpParamDefault(*Service, Handle, Value, PreviousValue))
			{
				Fail(OutResult, bOutIsError, "the Master Material does not declare the parameter '"
						+ Value.Name + "' (see material.create's 'layout')");
				return true;
			}
			Previous.push_back(std::move(PreviousValue));
		}

		// `customData` (L3) is not a named parameter: it is the per-render-instance vec4 block.
		std::vector<FVec4> CustomData;
		bool               bCustomDataRequested = false;
		if (const FJsonValue* CustomDataValue = GetArgument(Arguments, "customData"))
		{
			if (!CustomDataValue->IsArray())
			{
				ArgumentError = "'customData' must be an array of [x,y,z,w] rows";
				return false;
			}
			bCustomDataRequested = true;
			for (std::size_t Index = 0; Index < CustomDataValue->GetSize(); ++Index)
			{
				FVec4 Row{ 0.0f, 0.0f, 0.0f, 0.0f };
				if (!ReadFloat4(CustomDataValue->At(Index), Row))
				{
					ArgumentError = "'customData' rows must be [x, y, z, w]";
					return false;
				}
				CustomData.push_back(Row);
			}
		}

		if (Requested.empty() && !bCustomDataRequested)
		{
			ArgumentError = "at least one of scalars / vectors / ints / bools / textures / customData "
							"is required";
			return false;
		}

		// ── 2) Apply, then journal + record ──────────────────────────────────────────────────────
		for (std::size_t Index = 0; Index < Requested.size(); ++Index)
		{
			if (!ApplyMcpParamValue(*Service, Handle, Requested[Index]))
			{
				Fail(OutResult, bOutIsError,
					"the material service rejected the value of '" + Requested[Index].Name + "'");
				return true;
			}
			bAnyWritten = true;
		}
		if (bCustomDataRequested)
		{
			FVec4 Rows[4] = { FVec4{ 0.0f, 0.0f, 0.0f, 0.0f }, FVec4{ 0.0f, 0.0f, 0.0f, 0.0f },
				FVec4{ 0.0f, 0.0f, 0.0f, 0.0f }, FVec4{ 0.0f, 0.0f, 0.0f, 0.0f } };
			for (std::size_t Index = 0; Index < CustomData.size() && Index < 4u; ++Index)
			{
				Rows[Index] = CustomData[Index];
			}
			bAnyWritten = Service->SetInstanceCustomData(Handle, Rows[0], Rows[1], Rows[2], Rows[3])
				|| bAnyWritten;
		}

		for (const FMcpParamValue& Value : Requested)
		{
			SetMcpParamJournalValue(PackedId, Value);
		}

		bool bRecorded = false;
		ITransactionService* Transaction = GetTransactionService();
		if (Transaction != nullptr && Transaction->BeginTransaction("MCP material.patch_instance"))
		{
			struct FSlot
			{
				FMaterialInstanceHandle      Handle{};
				std::vector<FMcpParamValue>  Requested;
				std::vector<FMcpParamValue>  Previous;
			};
			auto Slot     = std::make_shared<FSlot>();
			Slot->Handle  = Handle;
			Slot->Requested = Requested;
			Slot->Previous  = Previous;

			FTransactionAction Action;
			Action.Description = "MCP material.patch_instance";
			Action.DoFn = [Slot, PackedId]()
			{
				IMaterialService* Material = GetMaterialService();
				if (Material == nullptr)
				{
					return;
				}
				for (const FMcpParamValue& Value : Slot->Requested)
				{
					(void)ApplyMcpParamValue(*Material, Slot->Handle, Value);
					SetMcpParamJournalValue(PackedId, Value);
				}
			};
			Action.UndoFn = [Slot, PackedId]()
			{
				IMaterialService* Material = GetMaterialService();
				if (Material == nullptr)
				{
					return;
				}
				for (const FMcpParamValue& Value : Slot->Previous)
				{
					(void)ApplyMcpParamValue(*Material, Slot->Handle, Value);
					SetMcpParamJournalValue(PackedId, Value);
				}
			};
			bRecorded = Transaction->RecordAction(std::move(Action));
			bRecorded = Transaction->CommitTransaction() && bRecorded;
		}

		FJsonValue Written = FJsonValue::Array();
		for (const FMcpParamValue& Value : Requested)
		{
			Written.Push(FJsonValue::String(Value.Name));
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(bAnyWritten));
		Result.Set("recorded", FJsonValue::Bool(bRecorded));
		Result.Set("handle", MakeMaterialInstanceHandleJson(Handle));
		Result.Set("instanceId",
			FJsonValue::Integer(static_cast<std::int64_t>(Service->GetInstanceIndex(Handle))));
		Result.Set("written", std::move(Written));
		Result.Set("compiled", FJsonValue::Bool(false)); // L2 values NEVER recompile: that is the contract
		Result.Set("shaderCompileCount",
			FJsonValue::Integer(Service->GetStats().ShaderCompileCount));

		OutResult   = std::move(Result);
		bOutIsError = !bAnyWritten;
		return true;
	}

	/// @brief `material.assign_slot`: binds an instance / material guid to an entity's material slot.
	///
	/// Writes `FMeshRenderComponent::MaterialSlotGuids[slot]` (the PERSISTENT identity, so a `.mscene`
	/// carries it) and, for slot `0`, `PrimaryMaterialInstanceId` (the packed RUNTIME handle the render
	/// bridge reads). The change is recorded as a REFLECTED diff of the component, so Undo restores the
	/// previous slot contents byte-exactly -- the same mechanism `scene.patch_component` uses.
	[[nodiscard]] bool ToolMaterialAssignSlot(const FJsonValue& Arguments, FJsonValue& OutResult,
		bool& bOutIsError)
	{
		IGameWorld* World = GetGameWorld();
		if (World == nullptr)
		{
			Fail(OutResult, bOutIsError, "GameWorld.dll is not installed (no entity to bind to)");
			return true;
		}

		FEntity     Entity{};
		std::string Error;
		if (!ResolveEntityArgument(*World, Arguments, Entity, Error))
		{
			Fail(OutResult, bOutIsError, Error);
			return true;
		}

		std::uint32_t Slot = 0;
		if (const FJsonValue* SlotValue = GetArgument(Arguments, "slot"))
		{
			const std::int64_t Requested = SlotValue->AsInt(0);
			if (!SlotValue->IsNumber() || Requested < 0
				|| Requested >= static_cast<std::int64_t>(KMcpMaterialSlotCount))
			{
				ArgumentError = "'slot' must be an integer in 0.." + std::to_string(
					KMcpMaterialSlotCount - 1u);
				return false;
			}
			Slot = static_cast<std::uint32_t>(Requested);
		}

		// Two independent identities: the PERSISTENT guid (a file value) and the RUNTIME instance
		// handle (a device value). At least one must be present, and neither is mandatory on its own --
		// an agent that only has the guid still binds a slot, and an agent mid-session may only have
		// the handle.
		FAssetGuid MaterialGuid{};
		bool       bHaveGuid = false;
		if (const FJsonValue* GuidValue = GetArgument(Arguments, "materialGuid"))
		{
			if (!GuidValue->IsString() || !ParseGuid(GuidValue->Text, MaterialGuid))
			{
				ArgumentError = "'materialGuid' must be 32 hex characters";
				return false;
			}
			bHaveGuid = true;
		}

		FMaterialInstanceHandle Instance;
		bool                    bHaveInstance = false;
		if (const FJsonValue* InstanceValue = GetArgument(Arguments, "instance"))
		{
			if (!InstanceValue->IsObject() || !ReadMaterialInstanceHandle(*InstanceValue, Instance))
			{
				ArgumentError = "'instance' must be an object { index, generation }";
				return false;
			}
			bHaveInstance = true;
		}

		if (!bHaveGuid && !bHaveInstance)
		{
			ArgumentError = "'materialGuid' or 'instance' is required (an asset guid and/or a live "
							"instance handle)";
			return false;
		}
		if (bHaveInstance && GetMaterialService() == nullptr)
		{
			Fail(OutResult, bOutIsError,
				"Material.dll is not installed (an instance handle cannot be packed without it)");
			return true;
		}

		IArchiveService* Archive = GetArchiveService();
		IECSRegistry*    Registry = World->GetRegistry();
		if (Registry == nullptr || !Registry->HasComponentRaw(Entity,
				TypeToken<FMeshRenderComponent>()))
		{
			Fail(OutResult, bOutIsError,
				"the entity does not own a MeshRender component (create it with scene.create_entity "
				"+ meshId first)");
			return true;
		}
		if (Archive == nullptr)
		{
			Fail(OutResult, bOutIsError,
				"Archive.dll is not installed (no reflected Undo snapshot possible)");
			return true;
		}

		auto* Component = static_cast<FMeshRenderComponent*>(
			Registry->GetComponentRaw(Entity, TypeToken<FMeshRenderComponent>(), true));
		if (Component == nullptr)
		{
			Fail(OutResult, bOutIsError, "the MeshRender column disappeared during the bind");
			return true;
		}

		std::vector<std::byte> Before;
		if (!Archive->SerializeRaw(Component, TypeToken<FMeshRenderComponent>(),
				EArchiveFormatType::Binary, Before).bSucceeded)
		{
			Fail(OutResult, bOutIsError, "the 'before' snapshot of MeshRender could not be serialized");
			return true;
		}

		// Patch the POD value locally, then commit it: the component stays a plain value copy.
		FMeshRenderComponent Updated = *Component;
		if (bHaveGuid)
		{
			Updated.MaterialSlotGuids[Slot] = MaterialGuid;
		}
		if (Updated.MaterialSlotCount <= Slot)
		{
			Updated.MaterialSlotCount = Slot + 1u;
		}
		if (bHaveInstance && Slot == 0u)
		{
			Updated.PrimaryMaterialInstanceId = PackMaterialInstanceId(Instance.Index,
				Instance.Generation);
		}
		*Component = Updated;

		ITransactionService* Transaction = GetTransactionService();
		const bool           bRecording  = Transaction != nullptr
			&& Transaction->BeginTransaction("MCP material.assign_slot");

		bool bRecorded = false;
		if (bRecording)
		{
			std::vector<std::byte> After;
			if (Archive->SerializeRaw(Component, TypeToken<FMeshRenderComponent>(),
					EArchiveFormatType::Binary, After).bSucceeded)
			{
				bRecorded = Transaction->RecordReflectedChangeRaw(Component,
					TypeToken<FMeshRenderComponent>(),
					std::span<const std::byte>(Before.data(), Before.size()),
					std::span<const std::byte>(After.data(), After.size()),
					"material.assign_slot " + std::to_string(Slot));
			}
			bRecorded = Transaction->CommitTransaction() && bRecorded;
		}

		FJsonValue GuidArray = FJsonValue::Array();
		for (std::uint32_t Index = 0; Index < KMcpMaterialSlotCount; ++Index)
		{
			GuidArray.Push(FJsonValue::String(GuidToString(
				Component->MaterialSlotGuids[Index])));
		}

		FJsonValue Result = FJsonValue::Object();
		Result.Set("ok", FJsonValue::Bool(true));
		Result.Set("recorded", FJsonValue::Bool(bRecorded));
		Result.Set("index", FJsonValue::Integer(Entity.Index));
		Result.Set("generation", FJsonValue::Integer(Entity.Generation));
		Result.Set("slot", FJsonValue::Integer(Slot));
		Result.Set("materialGuid", FJsonValue::String(GuidToString(MaterialGuid)));
		Result.Set("materialSlotCount", FJsonValue::Integer(Component->MaterialSlotCount));
		Result.Set("primaryMaterialInstanceId",
			FJsonValue::Integer(Component->PrimaryMaterialInstanceId));
		Result.Set("materialSlotGuids", std::move(GuidArray));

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
			{ "inspect.diag_snapshot",
				"Returns IDiagService::CopySnapshots(): every subsystem's ten counters (uploadedBytes, micros, occupancy, dirtyCount, overflow, lostPages, deferredDrains, staleFeedback, stackOverflow, evictedPages).",
				R"({"type":"object","properties":{},"additionalProperties":false})" },

			// ── perf.* ──────────────────────────────────────────────────────────────────
			{ "perf.capture_window",
				"Opens a BOUNDED performance capture window over N frames: the CPU task trace, the GPU pass timings (deduplicated by frame), the IDiag counter deltas, the GPU-Driven frame stats and the memory delta. With renderFramesNow=true the call drives warmupFrames+frames frames itself and answers the complete hotspot report in this one call (capped at 120 frames); otherwise it returns immediately with status=capturing.",
				R"({"type":"object","properties":{"frames":{"type":"integer","minimum":1,"maximum":240,"default":30},"warmupFrames":{"type":"integer","minimum":0,"maximum":60,"default":2},"topK":{"type":"integer","minimum":1,"maximum":50,"default":10},"outputPath":{"type":"string"},"includeRawTrace":{"type":"boolean","default":false},"renderFramesNow":{"type":"boolean","default":false}},"additionalProperties":false})" },
			{ "perf.get_report",
				"Returns the structured hotspot summary of the current/last capture window: bottleneck + reasons, frameStats (avg/p50/p95/p99/max/spikes), cpuHotspots, gpuHotspots, a DAG critical path with the largest dispatch bubble, parallelism, diagAnomalies, gpuDrivenSummary and memoryDelta. Optionally exports the full perf_bundle.json and/or the Chrome Trace JSON.",
				R"({"type":"object","properties":{"topK":{"type":"integer","minimum":1,"maximum":50,"default":10},"includeFrames":{"type":"boolean","default":false},"includeRawTrace":{"type":"boolean","default":false},"exportBundlePath":{"type":"string"},"exportChromeTracePath":{"type":"string"},"outputPath":{"type":"string"}},"additionalProperties":false})" },
			{ "perf.reset",
				"Stops the current performance capture window and clears the FTaskTrace buffers, so the next capture starts from a clean slate.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },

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

			// ── material.* ──────────────────────────────────────────────────────────────
			{ "material.list_shading_models",
				"Lists the 7 built-in shading models, the 5 blend modes and the authoring vocabulary a material.create payload may use.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "material.create",
				"Registers a Master Material (.mmat) from JSON (name/shadingModel/blendMode/surfaceCode/vertexOffsetCode/outline/usageFlags/params) and returns its handle, content identity and compile diagnostics. Recorded in a Transaction, so Undo unregisters it and Redo re-registers it.",
				R"({"type":"object","properties":{"name":{"type":"string"},"guid":{"type":"string","pattern":"^[0-9a-fA-F]{32}$"},"shadingModel":{"type":"string","enum":["DefaultLit","StylizedToon","SubsurfaceFoliage","WaterOptical","TranslucentGlass","Unlit","CustomLighting"]},"blendMode":{"type":"string","enum":["Opaque","Masked","Translucent","Additive","PremultipliedAlpha"]},"domain":{"type":"string","enum":["Surface","PostProcess","DeferredDecal","UserInterface"]},"surfaceCode":{"type":"string"},"vertexOffsetCode":{"type":"string"},"customLightingCode":{"type":"string"},"twoSided":{"type":"boolean"},"depthTest":{"type":"boolean"},"depthWrite":{"type":"boolean"},"castShadow":{"type":"boolean"},"receiveShadow":{"type":"boolean"},"alphaClipValue":{"type":"number"},"enableRvtTerrainBlend":{"type":"boolean"},"outline":{"oneOf":[{"type":"boolean"},{"type":"object","properties":{"enabled":{"type":"boolean"},"widthMeters":{"type":"number"},"color":{"type":"array","items":{"type":"number"},"minItems":2,"maxItems":4},"nearDistanceScale":{"type":"number"},"farDistanceScale":{"type":"number"},"farDistanceMeters":{"type":"number"},"useSmoothedNormal":{"type":"boolean"},"screenOutlineMaskId":{"type":"integer","minimum":0}},"additionalProperties":false}]},"usageFlags":{"oneOf":[{"type":"integer","minimum":0},{"type":"array","items":{"type":"string","enum":["LocalMesh","GpuDrivenCluster","Terrain","Foliage","Water","SurfaceCache","RvtBake","SkinnedMesh"]}}]},"params":{"oneOf":[{"type":"array","items":{"type":"object","properties":{"name":{"type":"string"},"type":{"type":"string","enum":["Float","Float2","Float3","Float4","Int","Bool","Mat4","Texture2D","TextureCube","Texture2DArray","VirtualTexture"]},"spaceType":{"type":"string","enum":["Uniform","StaticSwitch","CustomData"]},"default":{},"uiGroup":{"type":"string"}},"required":["name"]}},{"type":"object"}]}},"required":["name"],"additionalProperties":false})" },
			{ "material.update",
				"Patches an existing Master Material (any field material.create accepts) and re-runs the compile check. The whole before/after asset is captured, so one Undo restores every field the call touched.",
				R"({"type":"object","properties":{"index":{"type":"integer","minimum":0},"generation":{"type":"integer","minimum":0},"name":{"type":"string"},"shadingModel":{"type":"string","enum":["DefaultLit","StylizedToon","SubsurfaceFoliage","WaterOptical","TranslucentGlass","Unlit","CustomLighting"]},"blendMode":{"type":"string","enum":["Opaque","Masked","Translucent","Additive","PremultipliedAlpha"]},"surfaceCode":{"type":"string"},"vertexOffsetCode":{"type":"string"},"customLightingCode":{"type":"string"},"twoSided":{"type":"boolean"},"depthWrite":{"type":"boolean"},"castShadow":{"type":"boolean"},"alphaClipValue":{"type":"number"},"enableRvtTerrainBlend":{"type":"boolean"},"outline":{"oneOf":[{"type":"boolean"},{"type":"object"}]},"usageFlags":{"oneOf":[{"type":"integer","minimum":0},{"type":"array","items":{"type":"string"}}]},"params":{"oneOf":[{"type":"array","items":{"type":"object"}},{"type":"object"}]}},"required":["index"],"additionalProperties":false})" },
			{ "material.compile_check",
				"Runs the static sandbox analysis, generates the GLSL of one permutation and (when Render is installed) compiles it to SPIR-V, returning { success, section, line, column, message } mapped back onto the author's code block. Accepts a registered handle or an inline document, so an Agent can iterate before registering.",
				R"({"type":"object","properties":{"index":{"type":"integer","minimum":0},"generation":{"type":"integer","minimum":0},"name":{"type":"string"},"shadingModel":{"type":"string","enum":["DefaultLit","StylizedToon","SubsurfaceFoliage","WaterOptical","TranslucentGlass","Unlit","CustomLighting"]},"blendMode":{"type":"string","enum":["Opaque","Masked","Translucent","Additive","PremultipliedAlpha"]},"surfaceCode":{"type":"string"},"vertexOffsetCode":{"type":"string"},"customLightingCode":{"type":"string"},"params":{"oneOf":[{"type":"array","items":{"type":"object"}},{"type":"object"}]}},"additionalProperties":false})" },
			{ "material.create_instance",
				"Creates a zero-recompile Material Instance (.mmatinst) from a Master Material and returns its handle plus the SSBO instance index. Recorded in a Transaction, so Undo destroys the instance and Redo re-creates it.",
				R"({"type":"object","properties":{"index":{"type":"integer","minimum":0},"generation":{"type":"integer","minimum":0},"parentGuid":{"type":"string","pattern":"^[0-9a-fA-F]{32}$"},"name":{"type":"string"},"guid":{"type":"string","pattern":"^[0-9a-fA-F]{32}$"}},"additionalProperties":false})" },
			{ "material.patch_instance",
				"Overwrites Material Instance values (scalars / vectors / ints / bools / textures / customData) with ZERO recompiles, recorded in a Transaction so Undo restores the previous values exactly.",
				R"({"type":"object","properties":{"index":{"type":"integer","minimum":0},"generation":{"type":"integer","minimum":0},"scalars":{"type":"object"},"vectors":{"type":"object"},"ints":{"type":"object"},"bools":{"type":"object"},"textures":{"type":"object"},"customData":{"type":"array","items":{"type":"array","items":{"type":"number"},"minItems":4,"maxItems":4},"maxItems":4}},"required":["index"],"additionalProperties":false})" },
			{ "material.assign_slot",
				"Binds a Material Instance handle and/or a material asset guid to one material slot (0..3) of an ECS entity's FMeshRenderComponent, recorded as a reflected Transaction diff so Undo restores the previous slot contents.",
				R"({"type":"object","properties":{"index":{"type":"integer","minimum":0},"generation":{"type":"integer","minimum":0},"slot":{"type":"integer","minimum":0,"maximum":3,"default":0},"materialGuid":{"type":"string","pattern":"^[0-9a-fA-F]{32}$"},"instance":{"type":"object","properties":{"index":{"type":"integer","minimum":0},"generation":{"type":"integer","minimum":0}},"required":["index"]}},"required":["index"],"additionalProperties":false})" },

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
