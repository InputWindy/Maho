/// @file
/// @brief `MASP/1` -- the BINARY, MULTIPLEXED wire protocol of `MahoAgentBus.dll`.
///
/// This header is the ONE shared description of the wire, used by the plugin's IOCP server, by the host
/// integration test (`MahoAgentHost --test-agent-bus`) and (later) by any external client. It therefore
/// holds the same purity bar as `Terrain/ITerrain.h`:
///   - **Zero `<Windows.h>`, zero `<winsock2.h>`, zero third-party header, zero engine type.**
///     Everything here is `std::cstdint` / `std::span` / `std::vector` value math, so a client can be a
///     standalone tool, a Python ctypes bridge or a JS process (no DLL is ever loaded to build a frame).
///   - **Explicit little-endian.** Every integer is packed / unpacked field by field, so the bytes on
///     the wire are identical on every host regardless of the compiler's struct layout. A `memcpy` of a
///     struct would be a different protocol on a big-endian machine.
///   - **One 28-byte fixed header, then an opaque payload.** A reader only needs `Magic` + `PayloadBytes`
///     to frame the stream, which is what makes arbitrary TCP split / coalesce handling trivial.
///
/// THE MULTIPLEXING CONTRACT
///   A connection is a request STREAM, not a request/response pair. Every request carries a
///   caller-chosen `std::uint64_t RequestId`, and the response echoes that exact id (plus the
///   `SessionId` the server assigned in `HelloResponse`). A client may therefore pipeline dozens of
///   requests back to back and match the answers out of order -- a slow terrain write never blocks the
///   sample request that followed it.
///
/// PAYLOAD LAYOUT SUMMARY (little-endian, byte-packed, no padding)
/// | Type                 | Payload                                                                       |
/// |----------------------|-------------------------------------------------------------------------------|
/// | `HelloRequest`       | `[u32 clientProtoVer][u16 nameLen][utf8 name][u16 tokenLen][utf8 token]`        |
/// | `HelloResponse`      | `[u16 status][u16 pad][u32 sessionId][u32 terrainRes][u32 cellSize]`            |
/// |                      | `[f32 worldSizeX][f32 worldSizeZ][f32 heightScale]`                             |
/// | `LeaseAcquireRequest`| `[u8 mode][u8 pad][u16 cellCount][u32 ttlMs][cellCount * (i32 cx, i32 cz)]`      |
/// | `LeaseReleaseRequest`| `[u16 cellCount][u16 pad][cellCount * (i32 cx, i32 cz)]`                        |
/// | `LeaseQueryRequest`  | empty                                                                           |
/// | `TerrainBrushDeltaReq`| `[u32 offsetX][u32 offsetZ][u32 width][u32 height][u8 hasSplat][u8 pad[3]]`    |
/// |                      | `[width*height f32 deltas][optional width*height*8 uint8 splats]`               |
/// | `TerrainSetHeightReq`| `[u64 expectedRev][u32 offsetX][u32 offsetZ][u32 width][u32 height][f32 ...]`   |
/// | `TerrainSampleReq`   | `[u32 pointCount][pointCount * (f32 worldX, f32 worldZ)]`                        |
/// | `EntityBatchCreateReq`| `[u32 count][count * FMaspEntityCreateRecord (56 B)]`                          |
/// | `EntityBatchPatchReq`| `[u32 count][count * FMaspEntityPatchRecord (44 B)]`                            |
/// |                      | reply: `[u32 appliedCount][count * FMaspEntityPatchResult (16 B)]`               |
/// | `EntityBatchDestroyReq`| `[u32 count][count * (u32 index, u32 generation)]`                            |
/// | `SceneSummaryReq`    | empty                                                                           |
/// | `PcgScatterCellReq`  | `[i32 cx][i32 cz][u32 seed][f32 minSpacing][f32 density][f32 minHeight]`         |
/// |                      | `[f32 maxHeight][f32 maxSlopeDeg][u8 spawnEntities][u8 pad[3]]`                  |
/// | `AgentUndoReq`       | `[u8 forceFlag]`                                                                 |
/// | `AgentRedoReq`       | `[u8 forceFlag]`                                                                 |
/// | `CaptureViewReq`     | `[f32 camPos[3]][f32 camTarget[3]][u32 width][u32 height][u8 format][u8 pad[3]]` |
/// | `CaptureSequenceReq` | `[u32 frameCount][f32 stepDt][u32 width][u32 height][u8 format][u8 pad[3]]`   |
/// |                      | `[u32 keyframeCount][count * (f32 t, f32 camPos[3], f32 camTarget[3])]`         |
/// |                      | reply: `[u32 frameCount][count * (u32 frameIndex, u32 width, u32 height,`       |
/// |                      | `u8 format, u8 pad[3], u32 dataBytes, dataBytes...)]`                           |
/// | `PlayControlReq`     | `[u8 actionType][u8 pad[3]][u32 frames][f32 dt]`                              |
/// | `PlayInjectInputReq` | `[u32 eventCount][count * FMaspInputEventRecord (20 B)]`                      |
/// | `ScriptExecReq`      | `[u8 modeType][u8 pad[3]][u32 textLen][utf8 codeOrPath]`                      |
/// | `InspectTelemetryReq`| empty                                                                         |
/// | (the three JSON ops) | reply: `[u32 jsonLen][utf8 json]`                                             |
/// | `StagingBeginReq`    | `[u16 labelLen][utf8 label]`                                                    |
/// | `StagingActionReq`   | `[u32 stagingId][u8 actionType][u8 pad[3]]`                                     |
/// | `StagingListReq`     | empty                                                                           |
/// | `EntityBatchSpawnPrefabReq`| `[u32 count][count * FMaspPrefabSpawnRecord (52 B)]`                     |
/// | `EntityComponentPatchJsonReq`| `[u32 index][u32 generation][u64 expectedRev][u16 compNameLen]`        |
/// |                      | `[utf8 compName][u32 jsonLen][utf8 patchJson]`                                  |
/// | `EntityListReq`      | `[u32 offset][u32 limit]`                                                       |
/// | `WorldSaveDirtyRegionsReq`| `[u16 dirLen][utf8 worldDir][u8 saveAllFlag][u8 pad[3]]`                  |
/// |                      | `[f32 cellSizeMetres][u16 layerLen][utf8 defaultLayerName]`                     |
/// | `WorldLoadDirectoryReq`| `[u16 dirLen][utf8 worldDir][u8 clearFirst][u8 pad[3]]`                       |
/// | `AssetScanContentReq`| `[u16 dirLen][utf8 dir]`                                                        |
/// | `AssetReloadReq`     | `[u64 guidHigh][u64 guidLow]`                                                   |
/// | `MaterialAssignSlotReq`| `[u32 index][u32 generation][u32 slotIndex][u64 matGuidHigh][u64 matGuidLow]` |
/// | `EngineShutdownReq`  | empty                                                                           |
/// | `GenericResponse`    | `[u16 status][u16 opType][u64 worldEpoch][u64 cellOrEntityRev][u32 bodyBytes][body]` |
/// | `WorldDeltaEvent`    | `[u64 worldEpoch][u32 changedCellCount][count * (i32 cx, i32 cz, u64 rev)]`      |
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::AgentBus
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Frozen wire constants
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `'MASP'` in little-endian byte order (`0x4D 0x41 0x53 0x50` on the wire).
inline constexpr std::uint32_t KMaspMagic = 0x5053414Du;

/// @brief Protocol revision this header describes (`MASP/1`).
inline constexpr std::uint16_t KMaspProtocolVersion = 1u;

/// @brief Size of ONE fixed frame header, in bytes (the reader frames the stream with it).
/// @note 外部格式/external byte format: the MASP WIRE frame header as written, never cast from a struct.
inline constexpr std::uint32_t KMaspHeaderBytes = 28u;

/// @brief Hard cap of ONE payload (8 MiB). A larger `PayloadBytes` closes the peer instead of allocating.
inline constexpr std::uint32_t KMaspMaxPayloadBytes = 8u * 1024u * 1024u;

/// @brief Largest point count one `TerrainSampleReq` may ask for (bounds one frame's work).
inline constexpr std::uint32_t KMaspMaxSamplePoints = 65536u;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Message / status / lease enums (the `Type` suffix is the house style: never `Kind`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One wire message type. The numeric values are FROZEN by the protocol document.
enum class EMaspMessageType : std::uint16_t
{
	// ── Session handshake + keep-alive ────────────────────────────────────────────────────────────
	HelloRequest         = 0x0001,
	HelloResponse        = 0x0002,
	PingRequest          = 0x0003,
	PingResponse         = 0x0004,

	// ── Spatial lease + occupancy queries ─────────────────────────────────────────────────────────
	LeaseAcquireRequest  = 0x0010,
	LeaseReleaseRequest  = 0x0011,
	LeaseQueryRequest    = 0x0012,

	// ── M-F1: engine-level Staging (preview / merge / discard) ──────────────────────────────────
	//
	// A Staging is the protocol's answer to "let me build something without touching the world yet":
	// `StagingBeginReq` returns an id, every entity the SAME session creates afterwards is registered
	// into it, `PreviewOff/PreviewOn` flips their `FMeshRenderComponent::bVisible`, `Merge` publishes
	// them into that session's dirty set and `Discard` destroys them. The three ids are APPENDED after
	// the frozen `0x0010..0x0012` lease range, so every pre-existing opcode keeps its byte value.
	StagingBeginReq      = 0x0013,
	StagingActionReq     = 0x0014,
	StagingListReq       = 0x0015,

	// ── Concurrent terrain read / write ───────────────────────────────────────────────────────────
	TerrainBrushDeltaReq = 0x0020, ///< COMMUTATIVE additive brush (never lost, never overwrites)
	TerrainSetHeightReq  = 0x0021, ///< overwrite with an optimistic-concurrency check
	TerrainSampleReq     = 0x0022, ///< lock-free parallel read

	// ── ECS entity batch operations (per-worker recording + frame-safety-point commit) ────────────
	EntityBatchCreateReq = 0x0030,
	EntityBatchPatchReq  = 0x0031,
	EntityBatchDestroyReq = 0x0032,
	SceneSummaryReq      = 0x0033,

	// ── M-F1: prefab batch spawn / reflected component patch / paged list / OFPA partition save ──
	//
	// `0x0034..0x0038` extend the frozen entity range (`0x0030..0x0033`) by four capabilities and one
	// page reader. `EntityBatchSpawnPrefabReq` is the ONLY call that turns an asset identity into
	// entities; `EntityComponentPatchJsonReq` patches through `Reflect` + `Archive` so Undo is exact;
	// `EntityListReq` is the paged read model (72-byte records); `WorldSaveDirtyRegionsReq` writes only
	// what this session touched (two agents saving two regions never overwrite each other) and
	// `WorldLoadDirectoryReq` is its read-back half.
	EntityBatchSpawnPrefabReq    = 0x0034,
	EntityComponentPatchJsonReq  = 0x0035,
	EntityListReq                = 0x0036,
	WorldSaveDirtyRegionsReq     = 0x0037,
	WorldLoadDirectoryReq        = 0x0038,

	// ── PCG local scatter (pure CPU blue noise, fully parallel) ───────────────────────────────────
	PcgScatterCellReq    = 0x0040,

	// ── M-F1: asset content-root scan / hot reload / material slot binding ───────────────────────
	//
	// APPENDED inside the `0x0040` scatter range's block so the scatter opcode itself stays `0x0040`:
	// the three ids are new, they never reuse an existing value, and an old client simply never sends
	// them (`Unsupported` is the default answer for an unknown opcode, here it is `Ok`).
	AssetScanContentReq  = 0x0041,
	AssetReloadReq       = 0x0042,
	MaterialAssignSlotReq = 0x0043,

	// ── Per-Agent independent incremental undo / redo ─────────────────────────────────────────────
	AgentUndoReq         = 0x0050,
	AgentRedoReq         = 0x0051,

	// ── Asynchronous multi-viewport capture reservation (Phase 3 wires the real offscreen pool) ───
	CaptureViewReq       = 0x0060,

	// ── M-F2: headless auto-play QA + zero-blocking sequence capture + telemetry (0x0061..0x0065) ─
	//
	// APPENDED right after the frozen `CaptureViewReq`, so every pre-existing opcode keeps its byte
	// value. The five ids are the engine half of the M-F2 loop:
	//   - `CaptureSequenceReq` reserves a SEQUENCE of camera poses on the SAME asynchronous pool a single
	//     `CaptureViewReq` uses (one pose dispatched per host frame, zero `vkDeviceWaitIdle`), and answers
	//     once when every frame of the sequence is encoded;
	//   - `PlayControlReq` drives `IGameWorld::EnterPlayMode / ExitPlayMode` and the fixed-step latch the
	//     host honours on its next frame;
	//   - `PlayInjectInputReq` publishes a deterministic `Input.*` snapshot (no OS event involved);
	//   - `ScriptExecReq` runs a chunk / file through `IScriptService`;
	//   - `InspectTelemetryReq` aggregates the GPU / memory / log observables into one JSON document.
	CaptureSequenceReq   = 0x0061,
	PlayControlReq       = 0x0062,
	PlayInjectInputReq   = 0x0063,
	ScriptExecReq        = 0x0064,
	InspectTelemetryReq  = 0x0065,

	// ── M-F3: the automated performance-hotspot window (0x0066..0x0067) ──────────────────────────
	//
	// APPENDED after the frozen `0x0065`, so every pre-existing opcode keeps its byte value:
	//   - `PerfCaptureWindowReq` opens a BOUNDED multi-frame window (CPU task trace + GPU pass timings +
	//     `IDiag` deltas + GPU-Driven stats + memory) and answers ONCE, asynchronously, when the window is
	//     full -- exactly the `CaptureSequenceReq` model (the frame loop is never blocked);
	//   - `InspectDiagReq` is the synchronous read of `IDiagService`'s whole counter table.
	PerfCaptureWindowReq = 0x0066,
	InspectDiagReq       = 0x0067,

	// ── Server control / generic response / event push ────────────────────────────────────────────
	EngineShutdownReq    = 0x0070,
	GenericResponse      = 0x8000,
	WorldDeltaEvent      = 0x9000,
};

/// @brief The status code of every reply (`GenericResponse`) and of `HelloResponse`.
enum class EMaspStatusType : std::uint16_t
{
	Ok               = 0,
	BadRequest       = 1,
	Unauthorized     = 2,
	NotFound         = 3,
	Conflict         = 4, ///< OCC revision mismatch, or an exclusive lease held by another session
	BusyBackpressure = 5, ///< per-session queue or frame budget saturated; the client may retry
	Unsupported      = 6,
	InternalError    = 7,
};

/// @brief How a session claims a set of spatial cells.
enum class EMaspLeaseModeType : std::uint8_t
{
	Additive  = 0, ///< shared collaboration: many sessions may edit the same cells
	Exclusive = 1, ///< fine sculpting: only the owner may write the claimed cells
};

/// @brief What one `FMaspUndoRecord` reverses.
enum class EMaspUndoOpType : std::uint8_t
{
	None             = 0,
	TerrainBrush     = 1, ///< additive brush: the record stores the ACTUAL applied delta (`after - before`)
	TerrainSetHeight = 2, ///< overwrite: the record stores the before / after height blocks
	TerrainSplat     = 3, ///< splat overwrite: the record stores the before / after splat block
	EntityCreate     = 4, ///< the record stores the entities this session created
	EntityDestroy    = 5, ///< the record stores the transform + mesh snapshots needed to rebuild them
	EntityPatch      = 6, ///< the record stores the before / after transform + colour of each entity

	// ── M-F1 (APPENDED, so `0..6` keep their frozen byte values) ─────────────────────────────────
	PrefabSpawn        = 7, ///< the record stores the entities one prefab batch created (+ their snapshots)
	ComponentPatchJson = 8, ///< the record stores `ComponentName` + the reflected `Before`/`After` images
	MaterialAssign     = 9, ///< the record stores the entity, slot index and the before / after slot guid
};

/// @brief What a `StagingActionReq` asks the engine to do with one staging scope.
///
/// The ordinals are FROZEN by the protocol document: a preview toggle is `0` / `1` so a client can
/// express it as a boolean, while `Merge` (publish) and `Discard` (destroy) are the two terminal
/// actions and are therefore the larger values.
enum class EMaspStagingActionType : std::uint8_t
{
	PreviewOn  = 0, ///< make every entity of the staging visible again (`bVisible = true`)
	PreviewOff = 1, ///< hide every entity of the staging (`bVisible = false`), the world stays untouched
	Merge      = 2, ///< publish: status `Merged`, entities visible, binding released, entities dirty
	Discard    = 3, ///< throw away: destroy every live entity of the staging, status `Discarded`
};

/// @brief Lifecycle of one staging scope (`Active` is the only state that can be previewed).
enum class EMaspStagingStatusType : std::uint8_t
{
	Active    = 0, ///< the staging owns its entities and may be previewed / merged / discarded
	Merged    = 1, ///< published into the world; the binding is released and the entities are dirty
	Discarded = 2, ///< the entities were destroyed; the id is a tombstone a client may still list
};

/// @brief Human-readable name of a staging status (diagnostics / agent logs).
[[nodiscard]] constexpr const char* ToString(EMaspStagingStatusType Status) noexcept
{
	switch (Status)
	{
	case EMaspStagingStatusType::Active:    return "Active";
	case EMaspStagingStatusType::Merged:    return "Merged";
	case EMaspStagingStatusType::Discarded: return "Discarded";
	}
	return "Unknown";
}

/// @brief Human-readable name of a staging action (diagnostics / agent logs).
[[nodiscard]] constexpr const char* ToString(EMaspStagingActionType Action) noexcept
{
	switch (Action)
	{
	case EMaspStagingActionType::PreviewOn:  return "PreviewOn";
	case EMaspStagingActionType::PreviewOff: return "PreviewOff";
	case EMaspStagingActionType::Merge:      return "Merge";
	case EMaspStagingActionType::Discard:    return "Discard";
	}
	return "Unknown";
}

/// @brief Human-readable status name (diagnostics of the host integration test).
[[nodiscard]] constexpr const char* ToString(EMaspStatusType Status) noexcept
{
	switch (Status)
	{
	case EMaspStatusType::Ok:               return "Ok";
	case EMaspStatusType::BadRequest:       return "BadRequest";
	case EMaspStatusType::Unauthorized:     return "Unauthorized";
	case EMaspStatusType::NotFound:         return "NotFound";
	case EMaspStatusType::Conflict:         return "Conflict";
	case EMaspStatusType::BusyBackpressure: return "BusyBackpressure";
	case EMaspStatusType::Unsupported:      return "Unsupported";
	case EMaspStatusType::InternalError:    return "InternalError";
	}
	return "Unknown";
}

// ── M-F2 enums (APPENDED: the `Type` suffix is the house style, never `Kind`) ────────────────────

/// @brief What a `PlayControlReq (0x0062)` asks the game world to do.
///
/// The ordinals are FROZEN by the plan document: `EnterPlay` / `ExitPlay` are the two lifecycle verbs,
/// `StepFrames` arms the host's fixed-step latch and `QueryState` is the pure read-back (it changes
/// nothing, so a client may poll it as often as it likes).
enum class EMaspPlayActionType : std::uint8_t
{
	EnterPlay  = 0, ///< `IGameWorld::EnterPlayMode()`: clone the active container into `"PlayWorld"`
	ExitPlay   = 1, ///< `IGameWorld::ExitPlayMode()`: destroy the clone, restore the editing world
	StepFrames = 2, ///< arm `PendingStepFrames` with `dt`; the host pins `SimulationDelta` to it
	QueryState = 3, ///< report the play / step state without changing a byte of the world
};

/// @brief How a `ScriptExecReq (0x0064)` interprets its text payload.
enum class EMaspScriptModeType : std::uint8_t
{
	ExecString = 0, ///< the text IS source code (`IScriptService::ExecuteString`)
	ReloadFile = 1, ///< the text is a virtual / physical path (`IScriptService::ExecuteFile`)
};

/// @brief The input event a `PlayInjectInputReq (0x0063)` record carries.
///
/// The ordinals are deliberately IDENTICAL to `Maho::EInputEventType` (`Platform/IPlatform.h`), which is
/// why the plugin can forward a decoded record straight into an `FInputFrame` with one `static_cast` and
/// no translation table that could drift from the platform's own numbering.
enum class EMaspInputEventType : std::uint8_t
{
	KeyDown         = 1,
	KeyUp           = 2,
	MouseMove       = 4,
	MouseButtonDown = 5,
	MouseButtonUp   = 6,
	MouseWheel      = 7,
};

/// @brief Human-readable name of a play action (diagnostics / agent logs).
[[nodiscard]] constexpr const char* ToString(EMaspPlayActionType Action) noexcept
{
	switch (Action)
	{
	case EMaspPlayActionType::EnterPlay:  return "EnterPlay";
	case EMaspPlayActionType::ExitPlay:   return "ExitPlay";
	case EMaspPlayActionType::StepFrames: return "StepFrames";
	case EMaspPlayActionType::QueryState: return "QueryState";
	}
	return "Unknown";
}

/// @brief Human-readable name of a script execution mode (diagnostics / agent logs).
[[nodiscard]] constexpr const char* ToString(EMaspScriptModeType Mode) noexcept
{
	switch (Mode)
	{
	case EMaspScriptModeType::ExecString: return "ExecString";
	case EMaspScriptModeType::ReloadFile: return "ReloadFile";
	}
	return "Unknown";
}

/// @brief Human-readable name of one injected input event (diagnostics / agent logs).
[[nodiscard]] constexpr const char* ToString(EMaspInputEventType EventType) noexcept
{
	switch (EventType)
	{
	case EMaspInputEventType::KeyDown:         return "KeyDown";
	case EMaspInputEventType::KeyUp:           return "KeyUp";
	case EMaspInputEventType::MouseMove:       return "MouseMove";
	case EMaspInputEventType::MouseButtonDown: return "MouseButtonDown";
	case EMaspInputEventType::MouseButtonUp:   return "MouseButtonUp";
	case EMaspInputEventType::MouseWheel:      return "MouseWheel";
	}
	return "Unknown";
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The 28-byte frame header
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The value form of one fixed frame header (`4 + 2 + 2 + 4 + 8 + 8 == 28` bytes on the wire).
///
/// The struct is `#pragma pack(1)` on purpose: it MIRRORS the frozen 28-byte wire record, and a natural
/// (8-byte-aligned) layout would be padded to 32. The wire bytes are still produced field by field by
/// `MaspEncodeHeader` -- nothing ever casts this struct to a byte buffer, so the packed layout costs
/// nothing and cannot silently change the protocol on another compiler.
#pragma pack(push, 1)
struct FMaspFrameHeader
{
	std::uint32_t      Magic        = KMaspMagic;
	std::uint16_t      Version      = KMaspProtocolVersion;
	EMaspMessageType   MessageType  = EMaspMessageType::GenericResponse;
	std::uint32_t      PayloadBytes = 0;
	std::uint64_t      RequestId    = 0;
	std::uint64_t      SessionId    = 0;
};
#pragma pack(pop)

static_assert(sizeof(FMaspFrameHeader) == KMaspHeaderBytes,
	"the MASP/1 header is a frozen 28-byte wire record; the struct must not grow a padding byte");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Little-endian primitives
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Reads a little-endian `std::uint32_t` from 4 bytes (endianness-agnostic on the host).
[[nodiscard]] inline std::uint32_t MaspLoadU32(const std::byte* Bytes) noexcept
{
	return static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[0]))
		| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[1])) << 8u)
		| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[2])) << 16u)
		| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[3])) << 24u);
}

/// @brief Writes a little-endian `std::uint32_t` into 4 bytes.
inline void MaspStoreU32(std::byte* Bytes, std::uint32_t Value) noexcept
{
	Bytes[0] = static_cast<std::byte>(Value & 0xFFu);
	Bytes[1] = static_cast<std::byte>((Value >> 8u) & 0xFFu);
	Bytes[2] = static_cast<std::byte>((Value >> 16u) & 0xFFu);
	Bytes[3] = static_cast<std::byte>((Value >> 24u) & 0xFFu);
}

/// @brief Reads a little-endian `std::uint16_t` from 2 bytes.
[[nodiscard]] inline std::uint16_t MaspLoadU16(const std::byte* Bytes) noexcept
{
	return static_cast<std::uint16_t>(static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(Bytes[0]))
		| (static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(Bytes[1])) << 8u));
}

/// @brief Writes a little-endian `std::uint16_t` into 2 bytes.
inline void MaspStoreU16(std::byte* Bytes, std::uint16_t Value) noexcept
{
	Bytes[0] = static_cast<std::byte>(Value & 0xFFu);
	Bytes[1] = static_cast<std::byte>((Value >> 8u) & 0xFFu);
}

/// @brief Reads a little-endian `std::uint64_t` from 8 bytes.
[[nodiscard]] inline std::uint64_t MaspLoadU64(const std::byte* Bytes) noexcept
{
	return static_cast<std::uint64_t>(MaspLoadU32(Bytes))
		| (static_cast<std::uint64_t>(MaspLoadU32(Bytes + 4)) << 32u);
}

/// @brief Writes a little-endian `std::uint64_t` into 8 bytes.
inline void MaspStoreU64(std::byte* Bytes, std::uint64_t Value) noexcept
{
	MaspStoreU32(Bytes, static_cast<std::uint32_t>(Value & 0xFFFFFFFFull));
	MaspStoreU32(Bytes + 4, static_cast<std::uint32_t>((Value >> 32u) & 0xFFFFFFFFull));
}

/// @brief Reads an IEEE-754 binary32 from 4 little-endian bytes.
[[nodiscard]] inline float MaspLoadF32(const std::byte* Bytes) noexcept
{
	const std::uint32_t Bits = MaspLoadU32(Bytes);
	float               Value = 0.0f;
	std::memcpy(&Value, &Bits, sizeof(Value));
	return Value;
}

/// @brief Writes an IEEE-754 binary32 as 4 little-endian bytes.
inline void MaspStoreF32(std::byte* Bytes, float Value) noexcept
{
	std::uint32_t Bits = 0;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	MaspStoreU32(Bytes, Bits);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) A bounds-checked payload writer / reader
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Appends little-endian fields to a byte vector (the only way a payload is built).
class FMaspWriter
{
public:
	explicit FMaspWriter(std::vector<std::byte>& InOutBytes) noexcept
		: Out(InOutBytes)
	{
	}

	void U8(std::uint8_t Value) { Out.push_back(static_cast<std::byte>(Value)); }

	void U16(std::uint16_t Value)
	{
		const std::size_t Offset = Out.size();
		Out.resize(Offset + 2);
		MaspStoreU16(Out.data() + Offset, Value);
	}

	void U32(std::uint32_t Value)
	{
		const std::size_t Offset = Out.size();
		Out.resize(Offset + 4);
		MaspStoreU32(Out.data() + Offset, Value);
	}

	void U64(std::uint64_t Value)
	{
		const std::size_t Offset = Out.size();
		Out.resize(Offset + 8);
		MaspStoreU64(Out.data() + Offset, Value);
	}

	void F32(float Value)
	{
		const std::size_t Offset = Out.size();
		Out.resize(Offset + 4);
		MaspStoreF32(Out.data() + Offset, Value);
	}

	void Raw(const void* Data, std::size_t Count)
	{
		if (Count == 0u || Data == nullptr)
		{
			return;
		}
		const auto* Bytes = static_cast<const std::byte*>(Data);
		Out.insert(Out.end(), Bytes, Bytes + Count);
	}

	void Text(std::string_view Value) { Raw(Value.data(), Value.size()); }

	[[nodiscard]] std::size_t Size() const noexcept { return Out.size(); }

private:
	std::vector<std::byte>& Out;
};

/// @brief Reads little-endian fields out of a payload, refusing to run past its end.
///
/// Every accessor returns `false` on truncation and leaves the cursor untouched, so a malformed frame
/// becomes a clean `BadRequest` instead of a read past the buffer.
class FMaspReader
{
public:
	explicit FMaspReader(std::span<const std::byte> InBytes) noexcept
		: Bytes(InBytes)
	{
	}

	[[nodiscard]] bool U8(std::uint8_t& OutValue) noexcept
	{
		if (!Has(1))
		{
			return false;
		}
		OutValue = std::to_integer<std::uint8_t>(Bytes[Cursor]);
		++Cursor;
		return true;
	}

	[[nodiscard]] bool U16(std::uint16_t& OutValue) noexcept
	{
		if (!Has(2))
		{
			return false;
		}
		OutValue = MaspLoadU16(Bytes.data() + Cursor);
		Cursor += 2;
		return true;
	}

	[[nodiscard]] bool U32(std::uint32_t& OutValue) noexcept
	{
		if (!Has(4))
		{
			return false;
		}
		OutValue = MaspLoadU32(Bytes.data() + Cursor);
		Cursor += 4;
		return true;
	}

	[[nodiscard]] bool U64(std::uint64_t& OutValue) noexcept
	{
		if (!Has(8))
		{
			return false;
		}
		OutValue = MaspLoadU64(Bytes.data() + Cursor);
		Cursor += 8;
		return true;
	}

	[[nodiscard]] bool F32(float& OutValue) noexcept
	{
		if (!Has(4))
		{
			return false;
		}
		OutValue = MaspLoadF32(Bytes.data() + Cursor);
		Cursor += 4;
		return true;
	}

	[[nodiscard]] bool Skip(std::size_t Count) noexcept
	{
		if (!Has(Count))
		{
			return false;
		}
		Cursor += Count;
		return true;
	}

	[[nodiscard]] std::span<const std::byte> Take(std::size_t Count) noexcept
	{
		if (!Has(Count))
		{
			return {};
		}
		const std::span<const std::byte> Slice = Bytes.subspan(Cursor, Count);
		Cursor += Count;
		return Slice;
	}

	[[nodiscard]] std::size_t Remaining() const noexcept { return Bytes.size() - Cursor; }
	[[nodiscard]] std::size_t GetCursor() const noexcept { return Cursor; }
	[[nodiscard]] bool AtEnd() const noexcept { return Cursor == Bytes.size(); }

private:
	[[nodiscard]] bool Has(std::size_t Count) const noexcept
	{
		return Count <= Bytes.size() - Cursor;
	}

	std::span<const std::byte> Bytes;
	std::size_t                Cursor = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) Frame encode / decode
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Serializes one header into its 28 frozen wire bytes.
inline void MaspEncodeHeader(const FMaspFrameHeader& Header, std::byte* OutBytes) noexcept
{
	MaspStoreU32(OutBytes + 0, Header.Magic);
	MaspStoreU16(OutBytes + 4, Header.Version);
	MaspStoreU16(OutBytes + 6, static_cast<std::uint16_t>(Header.MessageType));
	MaspStoreU32(OutBytes + 8, Header.PayloadBytes);
	MaspStoreU64(OutBytes + 12, Header.RequestId);
	MaspStoreU64(OutBytes + 20, Header.SessionId);
}

/// @brief Decodes one header from its 28 frozen wire bytes.
[[nodiscard]] inline FMaspFrameHeader MaspDecodeHeader(const std::byte* InBytes) noexcept
{
	FMaspFrameHeader Header;
	Header.Magic        = MaspLoadU32(InBytes + 0);
	Header.Version      = MaspLoadU16(InBytes + 4);
	Header.MessageType  = static_cast<EMaspMessageType>(MaspLoadU16(InBytes + 6));
	Header.PayloadBytes = MaspLoadU32(InBytes + 8);
	Header.RequestId    = MaspLoadU64(InBytes + 12);
	Header.SessionId    = MaspLoadU64(InBytes + 20);
	return Header;
}

/// @brief Builds one COMPLETE frame (header + payload) ready for a socket.
[[nodiscard]] inline std::vector<std::byte> MaspEncodeFrame(EMaspMessageType MessageType,
	std::uint64_t RequestId, std::uint64_t SessionId, std::span<const std::byte> Payload)
{
	FMaspFrameHeader Header;
	Header.MessageType  = MessageType;
	Header.PayloadBytes = static_cast<std::uint32_t>(Payload.size());
	Header.RequestId    = RequestId;
	Header.SessionId    = SessionId;

	std::vector<std::byte> Frame(KMaspHeaderBytes + Payload.size());
	MaspEncodeHeader(Header, Frame.data());
	if (!Payload.empty())
	{
		std::memcpy(Frame.data() + KMaspHeaderBytes, Payload.data(), Payload.size());
	}
	return Frame;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The generic response envelope
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The value form of one `GenericResponse` (`24` control bytes + the operation's own body).
struct FMaspGenericResponse
{
	EMaspStatusType  Status         = EMaspStatusType::Ok;
	EMaspMessageType OpType         = EMaspMessageType::GenericResponse;
	std::uint64_t    WorldEpoch     = 0;
	/// @brief The cell / entity revision the reply refers to (0 when the op has no revision).
	std::uint64_t    CellOrEntityRev = 0;
	std::vector<std::byte> Body;
};

/// @brief Serializes a `GenericResponse` payload (WITHOUT the frame header).
inline void MaspEncodeGenericResponse(const FMaspGenericResponse& Response, std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	OutPayload.reserve(24u + Response.Body.size());
	FMaspWriter Writer(OutPayload);
	Writer.U16(static_cast<std::uint16_t>(Response.Status));
	Writer.U16(static_cast<std::uint16_t>(Response.OpType));
	Writer.U64(Response.WorldEpoch);
	Writer.U64(Response.CellOrEntityRev);
	Writer.U32(static_cast<std::uint32_t>(Response.Body.size()));
	if (!Response.Body.empty())
	{
		Writer.Raw(Response.Body.data(), Response.Body.size());
	}
}

/// @brief Parses a `GenericResponse` payload.
[[nodiscard]] inline bool MaspDecodeGenericResponse(std::span<const std::byte> Payload,
	FMaspGenericResponse& OutResponse)
{
	FMaspReader Reader(Payload);
	std::uint16_t Status = 0;
	std::uint16_t OpType = 0;
	std::uint32_t BodyBytes = 0;
	if (!Reader.U16(Status) || !Reader.U16(OpType) || !Reader.U64(OutResponse.WorldEpoch)
		|| !Reader.U64(OutResponse.CellOrEntityRev) || !Reader.U32(BodyBytes))
	{
		return false;
	}
	if (Reader.Remaining() < BodyBytes)
	{
		return false;
	}
	OutResponse.Status = static_cast<EMaspStatusType>(Status);
	OutResponse.OpType = static_cast<EMaspMessageType>(OpType);
	const std::span<const std::byte> Body = Reader.Take(BodyBytes);
	OutResponse.Body.assign(Body.begin(), Body.end());
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8) Handshake payloads
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One decoded `HelloRequest`.
struct FMaspHelloRequest
{
	std::uint32_t   ClientProtocolVersion = KMaspProtocolVersion;
	std::string     AgentName;
	std::string     Token;
};

/// @brief Parses a `HelloRequest` payload (`name` / `token` are UTF-8, bounded by the payload itself).
[[nodiscard]] inline bool MaspDecodeHelloRequest(std::span<const std::byte> Payload, FMaspHelloRequest& Out)
{
	FMaspReader Reader(Payload);
	std::uint16_t NameLength = 0;
	std::uint16_t TokenLength = 0;
	if (!Reader.U32(Out.ClientProtocolVersion) || !Reader.U16(NameLength))
	{
		return false;
	}
	const std::span<const std::byte> Name = Reader.Take(NameLength);
	if (Name.size() != NameLength || !Reader.U16(TokenLength))
	{
		return false;
	}
	const std::span<const std::byte> Token = Reader.Take(TokenLength);
	if (Token.size() != TokenLength)
	{
		return false;
	}
	Out.AgentName.assign(reinterpret_cast<const char*>(Name.data()), Name.size());
	Out.Token.assign(reinterpret_cast<const char*>(Token.data()), Token.size());
	return true;
}

/// @brief Serializes a `HelloRequest` payload.
inline void MaspEncodeHelloRequest(std::string_view AgentName, std::string_view Token,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	Writer.U32(KMaspProtocolVersion);
	Writer.U16(static_cast<std::uint16_t>(AgentName.size()));
	Writer.Text(AgentName);
	Writer.U16(static_cast<std::uint16_t>(Token.size()));
	Writer.Text(Token);
}

/// @brief The world shape a freshly accepted session is told about in `HelloResponse`.
struct FMaspHelloResponse
{
	EMaspStatusType Status            = EMaspStatusType::Ok;
	std::uint32_t   SessionId         = 0;
	std::uint32_t   TerrainResolution = 0;
	std::uint32_t   CellTexels        = 0;
	float           WorldSizeX        = 0.0f;
	float           WorldSizeZ        = 0.0f;
	float           HeightScale       = 0.0f;
};

/// @brief Serializes a `HelloResponse` payload.
inline void MaspEncodeHelloResponse(const FMaspHelloResponse& Response, std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	Writer.U16(static_cast<std::uint16_t>(Response.Status));
	Writer.U16(0u);
	Writer.U32(Response.SessionId);
	Writer.U32(Response.TerrainResolution);
	Writer.U32(Response.CellTexels);
	Writer.F32(Response.WorldSizeX);
	Writer.F32(Response.WorldSizeZ);
	Writer.F32(Response.HeightScale);
}

/// @brief Parses a `HelloResponse` payload.
[[nodiscard]] inline bool MaspDecodeHelloResponse(std::span<const std::byte> Payload, FMaspHelloResponse& Out)
{
	FMaspReader Reader(Payload);
	std::uint16_t Status = 0;
	std::uint16_t Padding = 0;
	if (!Reader.U16(Status) || !Reader.U16(Padding) || !Reader.U32(Out.SessionId)
		|| !Reader.U32(Out.TerrainResolution) || !Reader.U32(Out.CellTexels) || !Reader.F32(Out.WorldSizeX)
		|| !Reader.F32(Out.WorldSizeZ) || !Reader.F32(Out.HeightScale))
	{
		return false;
	}
	Out.Status = static_cast<EMaspStatusType>(Status);
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 9) The two frozen per-entity records shared by the plugin and every client
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Bytes of one `EntityBatchCreateReq` record on the wire (`9 + 1 + 4` floats / ints == 56 B).
/// @note 外部格式/external byte format: a MASP wire record encoded field by field (never a `memcpy`).
inline constexpr std::uint32_t KMaspEntityCreateRecordBytes = 56u;

/// @brief Bytes of one `EntityBatchPatchReq` record on the wire (`44` B).
/// @note 外部格式/external byte format: a MASP wire record encoded field by field.
inline constexpr std::uint32_t KMaspEntityPatchRecordBytes = 44u;

/// @brief One entity to create: full transform, mesh id and linear RGBA colour.
struct FMaspEntityCreateRecord
{
	float         Position[3]  = { 0.0f, 0.0f, 0.0f };
	float         Rotation[3]  = { 0.0f, 0.0f, 0.0f };
	float         Scale[3]     = { 1.0f, 1.0f, 1.0f };
	std::uint32_t MeshId       = 0;
	float         Color[4]     = { 1.0f, 1.0f, 1.0f, 1.0f };
};

/// @brief Appends one encoded create record.
inline void MaspWriteEntityCreateRecord(FMaspWriter& Writer, const FMaspEntityCreateRecord& Record)
{
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Writer.F32(Record.Position[Axis]);
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Writer.F32(Record.Rotation[Axis]);
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Writer.F32(Record.Scale[Axis]);
	}
	Writer.U32(Record.MeshId);
	for (int Channel = 0; Channel < 4; ++Channel)
	{
		Writer.F32(Record.Color[Channel]);
	}
}

/// @brief Reads one encoded create record.
[[nodiscard]] inline bool MaspReadEntityCreateRecord(FMaspReader& Reader, FMaspEntityCreateRecord& Out)
{
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (!Reader.F32(Out.Position[Axis]))
		{
			return false;
		}
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (!Reader.F32(Out.Rotation[Axis]))
		{
			return false;
		}
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (!Reader.F32(Out.Scale[Axis]))
		{
			return false;
		}
	}
	if (!Reader.U32(Out.MeshId))
	{
		return false;
	}
	for (int Channel = 0; Channel < 4; ++Channel)
	{
		if (!Reader.F32(Out.Color[Channel]))
		{
			return false;
		}
	}
	return true;
}

/// @brief One `EntityBatchPatchReq` record: an OCC-guarded transform + colour write.
struct FMaspEntityPatchRecord
{
	std::uint32_t Index       = 0;
	std::uint32_t Generation  = 0;
	std::uint64_t ExpectedRev = 0; ///< 0 == force
	float         Position[3] = { 0.0f, 0.0f, 0.0f };
	float         Color[4]    = { 1.0f, 1.0f, 1.0f, 1.0f };
};

/// @brief Appends one encoded patch record.
inline void MaspWriteEntityPatchRecord(FMaspWriter& Writer, const FMaspEntityPatchRecord& Record)
{
	Writer.U32(Record.Index);
	Writer.U32(Record.Generation);
	Writer.U64(Record.ExpectedRev);
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Writer.F32(Record.Position[Axis]);
	}
	for (int Channel = 0; Channel < 4; ++Channel)
	{
		Writer.F32(Record.Color[Channel]);
	}
}

/// @brief Reads one encoded patch record.
[[nodiscard]] inline bool MaspReadEntityPatchRecord(FMaspReader& Reader, FMaspEntityPatchRecord& Out)
{
	if (!Reader.U32(Out.Index) || !Reader.U32(Out.Generation) || !Reader.U64(Out.ExpectedRev))
	{
		return false;
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (!Reader.F32(Out.Position[Axis]))
		{
			return false;
		}
	}
	for (int Channel = 0; Channel < 4; ++Channel)
	{
		if (!Reader.F32(Out.Color[Channel]))
		{
			return false;
		}
	}
	return true;
}

/// @brief Bytes of one `EntityBatchPatchReq` REPLY record on the wire (`16` B).
/// @note 外部格式/external byte format: a MASP wire record encoded field by field.
inline constexpr std::uint32_t KMaspEntityPatchResultBytes = 16u;

/// @brief One APPLIED `EntityBatchPatchReq` record: the handle and the revision the write left behind.
///
/// The reply body is `[u32 appliedCount][appliedCount * FMaspEntityPatchResult]`. That layout is
/// APPEND-ONLY over the pre-T08 body (`[u32 count]` alone), so a client that only reads the count keeps
/// working, while a client that wants the receipt reads the records after it.
///
/// Why the revision has to travel per record: one batch may touch N objects and each one has its own
/// revision, so a single number in the frame header can only ever be a summary (`GenericResponse::
/// CellOrEntityRev` carries the HIGHEST of them). Returning `0` -- the pre-fix behaviour, where the
/// header field was never filled -- is unrepresentable here: an applied write always advances its object.
struct FMaspEntityPatchResult
{
	std::uint32_t Index       = 0;
	std::uint32_t Generation  = 0;
	std::uint64_t NewRevision = 0; ///< the object's post-write revision (`>= 2`; never `0`)
};

/// @brief Appends one encoded patch-reply record.
inline void MaspWriteEntityPatchResult(FMaspWriter& Writer, const FMaspEntityPatchResult& Result)
{
	Writer.U32(Result.Index);
	Writer.U32(Result.Generation);
	Writer.U64(Result.NewRevision);
}

/// @brief Reads one encoded patch-reply record.
[[nodiscard]] inline bool MaspReadEntityPatchResult(FMaspReader& Reader,
	FMaspEntityPatchResult& Out)
{
	return Reader.U32(Out.Index) && Reader.U32(Out.Generation) && Reader.U64(Out.NewRevision);
}

/// @brief The entity handle the server returns for each created entity (`(index, generation)`).
struct FMaspEntityHandleRecord
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;
};

/// @brief Packs an entity handle into the `(index << 32) | generation` key the revision table uses.
[[nodiscard]] constexpr std::uint64_t MaspEntityKey(std::uint32_t Index, std::uint32_t Generation) noexcept
{
	return (static_cast<std::uint64_t>(Index) << 32u) | static_cast<std::uint64_t>(Generation);
}

/// @brief Unpacks `MaspEntityKey` back into the `(Index, Generation)` pair (never a struct cast).
[[nodiscard]] constexpr void MaspUnpackEntityKey(std::uint64_t Key, std::uint32_t& OutIndex,
	std::uint32_t& OutGeneration) noexcept
{
	OutIndex      = static_cast<std::uint32_t>(Key >> 32u);
	OutGeneration = static_cast<std::uint32_t>(Key & 0xFFFFFFFFull);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 10) M-F1 records: staging, prefab spawn, reflected component patch, paged entity list, partition
//     save / load, asset scan / reload and material slot binding
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Every record below is a PLAIN VALUE decoded / encoded field by field through `FMaspReader` /
// `FMaspWriter`: no struct is ever cast to a byte buffer, so the wire stays identical on any compiler
// and any endianness. The bounds (`K*Max*Bytes`) exist so a hostile frame is a clean `BadRequest`
// instead of a 1 GiB allocation.

/// @brief Bytes of one `EntityBatchSpawnPrefabReq` record on the wire (`8 + 8 + 9 * 4 == 52`).
/// @note 外部格式/external byte format: a MASP wire record, encoded field by field.
inline constexpr std::uint32_t KMaspPrefabSpawnRecordBytes = 52u;

/// @brief Bytes of ONE `EntityListReq` reply record, as ENCODED (field by field, no padding).
///
/// @warning The plan document's prose says "72 bytes" and then lists twelve fields that encode to
///          **84**: `4 + 4 + 8 + 4 + 4 + 12 + 12 + 16 + 1 + 3 + 8 + 8`. The FIELD LIST is the
///          authority (it is what a client must read to get correct values), so the wire record is 84
///          bytes and a client MUST use this constant as its stride instead of a hard-coded literal.
///          A client that wants to be robust against a future change can also derive the stride from
///          the reply itself: `stride == (bodyBytes - 8) / returnedCount` whenever `returnedCount > 0`.
/// @note 外部格式/external byte format: the ENCODED stride of a wire record (no struct is ever cast).
inline constexpr std::uint32_t KMaspEntityListRecordBytes = 84u;

/// @brief `EntityListReq` paging defaults / hard caps (`limit == 0` means the default).
inline constexpr std::uint32_t KMaspDefaultEntityListLimit = 256u;
inline constexpr std::uint32_t KMaspMaxEntityListLimit     = 2048u;

/// @brief Hard cap of ONE reflected component patch JSON document (1 MiB).
inline constexpr std::uint32_t KMaspMaxComponentPatchJsonBytes = 1u * 1024u * 1024u;

/// @brief Hard cap of one staging label / one world directory path on the wire, in UTF-8 bytes.
/// @note 外部格式/预算: a WIRE-imposed UTF-8 byte cap (a hostile frame bound), not a record layout.
inline constexpr std::uint32_t KMaspMaxStagingLabelBytes = 256u;
/// @note 外部格式/预算: a WIRE-imposed UTF-8 byte cap on a directory path.
inline constexpr std::uint32_t KMaspMaxDirectoryPathBytes = 1024u;

/// @brief Hard cap of ONE `StagingListReq` reply (a bound on one frame's work).
inline constexpr std::uint32_t KMaspMaxStagingRecords = 4096u;

/// @brief `true` when `Action` is one of the four frozen ordinals (a hostile byte is rejected).
[[nodiscard]] constexpr bool MaspIsValidStagingAction(std::uint8_t Action) noexcept
{
	return Action <= static_cast<std::uint8_t>(EMaspStagingActionType::Discard);
}

// ── A length-prefixed UTF-8 string (the `[u16 len][utf8]` shape every M-F1 request uses) ──────────

/// @brief Appends `[u16 byteLength][utf8 bytes]` (truncated to `65535` bytes).
inline void MaspWriteText16(FMaspWriter& Writer, std::string_view Value)
{
	const std::size_t Bytes = (std::min)(Value.size(), static_cast<std::size_t>(0xFFFFu));
	Writer.U16(static_cast<std::uint16_t>(Bytes));
	Writer.Text(Value.substr(0, Bytes));
}

/// @brief Reads `[u16 byteLength][utf8 bytes]`; a truncated payload returns `false`.
[[nodiscard]] inline bool MaspReadText16(FMaspReader& Reader, std::string& OutText)
{
	std::uint16_t Bytes = 0;
	if (!Reader.U16(Bytes))
	{
		return false;
	}
	const std::span<const std::byte> Slice = Reader.Take(Bytes);
	if (Slice.size() != Bytes)
	{
		return false;
	}
	OutText.assign(reinterpret_cast<const char*>(Slice.data()), Slice.size());
	return true;
}

// ── 1) `StagingBeginReq (0x0013)` ───────────────────────────────────────────────────────────────

/// @brief `[u16 labelLen][utf8 label]` -- opens one staging scope owned by the calling session.
struct FMaspStagingBeginRequest
{
	std::string Label;
};

/// @brief Serializes one `StagingBeginReq` payload.
inline void MaspEncodeStagingBeginRequest(const FMaspStagingBeginRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	MaspWriteText16(Writer, Request.Label.substr(0, KMaspMaxStagingLabelBytes));
}

/// @brief Parses one `StagingBeginReq` payload.
[[nodiscard]] inline bool MaspDecodeStagingBeginRequest(std::span<const std::byte> Payload,
	FMaspStagingBeginRequest& OutRequest)
{
	FMaspReader Reader(Payload);
	if (!MaspReadText16(Reader, OutRequest.Label))
	{
		return false;
	}
	if (OutRequest.Label.size() > KMaspMaxStagingLabelBytes)
	{
		return false;
	}
	return true;
}

// ── 2) `StagingActionReq (0x0014)` ──────────────────────────────────────────────────────────────

/// @brief `[u32 stagingId][u8 actionType][u8 pad[3]]`.
struct FMaspStagingActionRequest
{
	std::uint32_t          StagingId  = 0;
	EMaspStagingActionType ActionType = EMaspStagingActionType::PreviewOn;
};

/// @brief Serializes one `StagingActionReq` payload.
inline void MaspEncodeStagingActionRequest(const FMaspStagingActionRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	Writer.U32(Request.StagingId);
	Writer.U8(static_cast<std::uint8_t>(Request.ActionType));
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
}

/// @brief Parses one `StagingActionReq` payload (an out-of-range action byte is rejected).
[[nodiscard]] inline bool MaspDecodeStagingActionRequest(std::span<const std::byte> Payload,
	FMaspStagingActionRequest& OutRequest)
{
	FMaspReader  Reader(Payload);
	std::uint8_t Action = 0;
	std::uint8_t Pad0   = 0;
	std::uint8_t Pad1   = 0;
	std::uint8_t Pad2   = 0;
	if (!Reader.U32(OutRequest.StagingId) || !Reader.U8(Action) || !Reader.U8(Pad0)
		|| !Reader.U8(Pad1) || !Reader.U8(Pad2))
	{
		return false;
	}
	if (!MaspIsValidStagingAction(Action))
	{
		return false;
	}
	OutRequest.ActionType = static_cast<EMaspStagingActionType>(Action);
	return true;
}

/// @brief `[u32 stagingId][u8 newStatusType][u8 previewVisible][u16 affectedEntityCount]`.
struct FMaspStagingActionResult
{
	std::uint32_t           StagingId           = 0;
	EMaspStagingStatusType  StatusType          = EMaspStagingStatusType::Active;
	bool                    bPreviewVisible     = true;
	std::uint16_t           AffectedEntityCount = 0;
};

/// @brief Appends one encoded `StagingActionReq` reply body.
inline void MaspWriteStagingActionResult(FMaspWriter& Writer, const FMaspStagingActionResult& Result)
{
	Writer.U32(Result.StagingId);
	Writer.U8(static_cast<std::uint8_t>(Result.StatusType));
	Writer.U8(Result.bPreviewVisible ? 1u : 0u);
	Writer.U16(Result.AffectedEntityCount);
}

/// @brief Reads one encoded `StagingActionReq` reply body.
[[nodiscard]] inline bool MaspReadStagingActionResult(FMaspReader& Reader, FMaspStagingActionResult& Out)
{
	std::uint8_t StatusType     = 0;
	std::uint8_t PreviewVisible = 0;
	if (!Reader.U32(Out.StagingId) || !Reader.U8(StatusType) || !Reader.U8(PreviewVisible)
		|| !Reader.U16(Out.AffectedEntityCount))
	{
		return false;
	}
	Out.StatusType      = static_cast<EMaspStagingStatusType>(StatusType);
	Out.bPreviewVisible = PreviewVisible != 0u;
	return true;
}

// ── 3) `StagingListReq (0x0015)` ───────────────────────────────────────────────────────────────

/// @brief One entry of a `StagingListReq` reply:
///        `[u32 stagingId][u32 ownerSessionId][u8 statusType][u8 previewVisible][u16 labelLen]`
///        `[utf8 label][u32 entityCount]`.
struct FMaspStagingInfoRecord
{
	std::uint32_t          StagingId      = 0;
	std::uint32_t          OwnerSessionId = 0;
	EMaspStagingStatusType StatusType     = EMaspStagingStatusType::Active;
	bool                   bPreviewVisible = true;
	std::string            Label;
	std::uint32_t          EntityCount    = 0;
};

/// @brief Appends one encoded staging info record.
inline void MaspWriteStagingInfoRecord(FMaspWriter& Writer, const FMaspStagingInfoRecord& Record)
{
	Writer.U32(Record.StagingId);
	Writer.U32(Record.OwnerSessionId);
	Writer.U8(static_cast<std::uint8_t>(Record.StatusType));
	Writer.U8(Record.bPreviewVisible ? 1u : 0u);
	MaspWriteText16(Writer, Record.Label.substr(0, KMaspMaxStagingLabelBytes));
	Writer.U32(Record.EntityCount);
}

/// @brief Reads one encoded staging info record.
[[nodiscard]] inline bool MaspReadStagingInfoRecord(FMaspReader& Reader, FMaspStagingInfoRecord& Out)
{
	std::uint8_t StatusType     = 0;
	std::uint8_t PreviewVisible = 0;
	if (!Reader.U32(Out.StagingId) || !Reader.U32(Out.OwnerSessionId) || !Reader.U8(StatusType)
		|| !Reader.U8(PreviewVisible) || !MaspReadText16(Reader, Out.Label)
		|| !Reader.U32(Out.EntityCount))
	{
		return false;
	}
	Out.StatusType      = static_cast<EMaspStagingStatusType>(StatusType);
	Out.bPreviewVisible = PreviewVisible != 0u;
	return true;
}

// ── 4) `EntityBatchSpawnPrefabReq (0x0034)` ────────────────────────────────────────────────────

/// @brief One prefab instance to create:
///        `[u64 guidHigh][u64 guidLow][f32 pos[3]][f32 rot[3]][f32 scale[3]]` (52 B).
struct FMaspPrefabSpawnRecord
{
	std::uint64_t GuidHigh  = 0;
	std::uint64_t GuidLow   = 0;
	float         Position[3] = { 0.0f, 0.0f, 0.0f };
	float         Rotation[3] = { 0.0f, 0.0f, 0.0f };
	float         Scale[3]    = { 1.0f, 1.0f, 1.0f };

	/// @brief `false` for the all-zero guid, which the protocol rejects with `BadRequest`.
	[[nodiscard]] constexpr bool HasGuid() const noexcept { return GuidHigh != 0u || GuidLow != 0u; }
};

/// @brief Appends one encoded prefab spawn record.
inline void MaspWritePrefabSpawnRecord(FMaspWriter& Writer, const FMaspPrefabSpawnRecord& Record)
{
	Writer.U64(Record.GuidHigh);
	Writer.U64(Record.GuidLow);
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Writer.F32(Record.Position[Axis]);
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Writer.F32(Record.Rotation[Axis]);
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Writer.F32(Record.Scale[Axis]);
	}
}

/// @brief Reads one encoded prefab spawn record.
[[nodiscard]] inline bool MaspReadPrefabSpawnRecord(FMaspReader& Reader, FMaspPrefabSpawnRecord& Out)
{
	if (!Reader.U64(Out.GuidHigh) || !Reader.U64(Out.GuidLow))
	{
		return false;
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (!Reader.F32(Out.Position[Axis]))
		{
			return false;
		}
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (!Reader.F32(Out.Rotation[Axis]))
		{
			return false;
		}
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (!Reader.F32(Out.Scale[Axis]))
		{
			return false;
		}
	}
	return true;
}

// ── 5) `EntityComponentPatchJsonReq (0x0035)` ──────────────────────────────────────────────────

/// @brief `[u32 index][u32 generation][u64 expectedRev][u16 compNameLen][utf8 compName]`
///        `[u32 jsonLen][utf8 patchJson]`.
struct FMaspComponentPatchJsonRequest
{
	std::uint32_t Index         = 0;
	std::uint32_t Generation    = 0;
	std::uint64_t ExpectedRev   = 0; ///< 0 == force
	std::string   ComponentName;
	std::string   PatchJson;
};

/// @brief Serializes one reflected patch request payload.
inline void MaspEncodeComponentPatchJsonRequest(const FMaspComponentPatchJsonRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	Writer.U32(Request.Index);
	Writer.U32(Request.Generation);
	Writer.U64(Request.ExpectedRev);
	MaspWriteText16(Writer, Request.ComponentName);
	Writer.U32(static_cast<std::uint32_t>((std::min)(Request.PatchJson.size(),
		static_cast<std::size_t>(KMaspMaxComponentPatchJsonBytes))));
	Writer.Text(Request.PatchJson.substr(0, KMaspMaxComponentPatchJsonBytes));
}

/// @brief Parses one reflected patch request payload.
[[nodiscard]] inline bool MaspDecodeComponentPatchJsonRequest(std::span<const std::byte> Payload,
	FMaspComponentPatchJsonRequest& OutRequest)
{
	FMaspReader   Reader(Payload);
	std::uint32_t JsonBytes = 0;
	if (!Reader.U32(OutRequest.Index) || !Reader.U32(OutRequest.Generation)
		|| !Reader.U64(OutRequest.ExpectedRev) || !MaspReadText16(Reader, OutRequest.ComponentName)
		|| !Reader.U32(JsonBytes))
	{
		return false;
	}
	if (JsonBytes == 0u || JsonBytes > KMaspMaxComponentPatchJsonBytes)
	{
		return false;
	}
	const std::span<const std::byte> Json = Reader.Take(JsonBytes);
	if (Json.size() != JsonBytes)
	{
		return false;
	}
	OutRequest.PatchJson.assign(reinterpret_cast<const char*>(Json.data()), Json.size());
	return true;
}

/// @brief `[u32 index][u32 generation][u64 newRevision]` -- the reply of a reflected patch.
struct FMaspComponentPatchJsonResult
{
	std::uint32_t Index       = 0;
	std::uint32_t Generation  = 0;
	std::uint64_t NewRevision = 0;
};

/// @brief Appends one encoded reflected patch reply body.
inline void MaspWriteComponentPatchJsonResult(FMaspWriter& Writer,
	const FMaspComponentPatchJsonResult& Result)
{
	Writer.U32(Result.Index);
	Writer.U32(Result.Generation);
	Writer.U64(Result.NewRevision);
}

/// @brief Reads one encoded reflected patch reply body.
[[nodiscard]] inline bool MaspReadComponentPatchJsonResult(FMaspReader& Reader,
	FMaspComponentPatchJsonResult& Out)
{
	return Reader.U32(Out.Index) && Reader.U32(Out.Generation) && Reader.U64(Out.NewRevision);
}

// ── 6) `EntityListReq (0x0036)` ────────────────────────────────────────────────────────────────

/// @brief `[u32 offset][u32 limit]` -- a page of the live entity read model.
struct FMaspEntityListRequest
{
	std::uint32_t Offset = 0;
	std::uint32_t Limit  = 0; ///< 0 == `KMaspDefaultEntityListLimit`, clamped to `KMaspMaxEntityListLimit`
};

/// @brief Serializes one `EntityListReq` payload.
inline void MaspEncodeEntityListRequest(const FMaspEntityListRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	Writer.U32(Request.Offset);
	Writer.U32(Request.Limit);
}

/// @brief Parses one `EntityListReq` payload.
[[nodiscard]] inline bool MaspDecodeEntityListRequest(std::span<const std::byte> Payload,
	FMaspEntityListRequest& OutRequest)
{
	FMaspReader Reader(Payload);
	return Reader.U32(OutRequest.Offset) && Reader.U32(OutRequest.Limit);
}

/// @brief One 84-byte `EntityListReq` reply record (see `KMaspEntityListRecordBytes`).
///
/// A record is deliberately FLAT: a client can render a whole scene from this one array without a
/// second round trip, and a missing component is expressed by the documented sentinel values
/// (`MeshId == 0xFFFFFFFF`, `bVisible == false`, `StagingId == 0`) instead of an optional field.
struct FMaspEntityListRecord
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;
	std::uint64_t Revision   = 0;
	std::uint32_t StagingId  = 0;          ///< 0 == not bound to a staging
	std::uint32_t MeshId     = 0xFFFFFFFFu; ///< `0xFFFFFFFF` == the entity owns no MeshRender component
	float         Position[3] = { 0.0f, 0.0f, 0.0f };
	float         Scale[3]    = { 1.0f, 1.0f, 1.0f };
	float         Color[4]    = { 1.0f, 1.0f, 1.0f, 1.0f };
	bool          bVisible    = false;      ///< `false` when there is no MeshRender component
	std::uint64_t GuidHigh    = 0;
	std::uint64_t GuidLow     = 0;
};

/// @brief Appends one encoded entity-list record (84 bytes on the wire).
inline void MaspWriteEntityListRecord(FMaspWriter& Writer, const FMaspEntityListRecord& Record)
{
	Writer.U32(Record.Index);
	Writer.U32(Record.Generation);
	Writer.U64(Record.Revision);
	Writer.U32(Record.StagingId);
	Writer.U32(Record.MeshId);
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Writer.F32(Record.Position[Axis]);
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Writer.F32(Record.Scale[Axis]);
	}
	for (int Channel = 0; Channel < 4; ++Channel)
	{
		Writer.F32(Record.Color[Channel]);
	}
	Writer.U8(Record.bVisible ? 1u : 0u);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U64(Record.GuidHigh);
	Writer.U64(Record.GuidLow);
}

/// @brief Reads one encoded entity-list record.
[[nodiscard]] inline bool MaspReadEntityListRecord(FMaspReader& Reader, FMaspEntityListRecord& Out)
{
	std::uint8_t Visible = 0;
	std::uint8_t Pad0    = 0;
	std::uint8_t Pad1    = 0;
	std::uint8_t Pad2    = 0;
	if (!Reader.U32(Out.Index) || !Reader.U32(Out.Generation) || !Reader.U64(Out.Revision)
		|| !Reader.U32(Out.StagingId) || !Reader.U32(Out.MeshId))
	{
		return false;
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (!Reader.F32(Out.Position[Axis]))
		{
			return false;
		}
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (!Reader.F32(Out.Scale[Axis]))
		{
			return false;
		}
	}
	for (int Channel = 0; Channel < 4; ++Channel)
	{
		if (!Reader.F32(Out.Color[Channel]))
		{
			return false;
		}
	}
	if (!Reader.U8(Visible) || !Reader.U8(Pad0) || !Reader.U8(Pad1) || !Reader.U8(Pad2)
		|| !Reader.U64(Out.GuidHigh) || !Reader.U64(Out.GuidLow))
	{
		return false;
	}
	Out.bVisible = Visible != 0u;
	return true;
}

// ── 7) `WorldSaveDirtyRegionsReq (0x0037)` ────────────────────────────────────────────────────

/// @brief `[u16 dirLen][utf8 worldDir][u8 saveAllFlag][u8 pad[3]][f32 cellSizeMetres]`
///        `[u16 layerLen][utf8 defaultLayerName]`.
struct FMaspWorldSaveDirtyRegionsRequest
{
	std::string WorldDir;
	bool        bSaveAll         = false;
	float       CellSizeMetres   = 64.0f;
	std::string DefaultLayerName; ///< empty == the writer's own default (`"Default"`)
};

/// @brief Serializes one `WorldSaveDirtyRegionsReq` payload.
inline void MaspEncodeWorldSaveDirtyRegionsRequest(const FMaspWorldSaveDirtyRegionsRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	MaspWriteText16(Writer, Request.WorldDir.substr(0, KMaspMaxDirectoryPathBytes));
	Writer.U8(Request.bSaveAll ? 1u : 0u);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.F32(Request.CellSizeMetres);
	MaspWriteText16(Writer, Request.DefaultLayerName.substr(0, KMaspMaxStagingLabelBytes));
}

/// @brief Parses one `WorldSaveDirtyRegionsReq` payload.
[[nodiscard]] inline bool MaspDecodeWorldSaveDirtyRegionsRequest(std::span<const std::byte> Payload,
	FMaspWorldSaveDirtyRegionsRequest& OutRequest)
{
	FMaspReader  Reader(Payload);
	std::uint8_t SaveAll = 0;
	std::uint8_t Pad0    = 0;
	std::uint8_t Pad1    = 0;
	std::uint8_t Pad2    = 0;
	if (!MaspReadText16(Reader, OutRequest.WorldDir) || !Reader.U8(SaveAll) || !Reader.U8(Pad0)
		|| !Reader.U8(Pad1) || !Reader.U8(Pad2) || !Reader.F32(OutRequest.CellSizeMetres)
		|| !MaspReadText16(Reader, OutRequest.DefaultLayerName))
	{
		return false;
	}
	if (OutRequest.WorldDir.size() > KMaspMaxDirectoryPathBytes)
	{
		return false;
	}
	OutRequest.bSaveAll = SaveAll != 0u;
	return true;
}

/// @brief `[u32 savedEntities][u32 savedRegions][u32 savedLayers][u32 jsonLen][utf8 writtenFilesJson]`.
struct FMaspWorldSaveDirtyRegionsResult
{
	std::uint32_t SavedEntities = 0;
	std::uint32_t SavedRegions  = 0;
	std::uint32_t SavedLayers   = 0;
	std::string   WrittenFilesJson = "[]";
};

/// @brief Appends one encoded `WorldSaveDirtyRegionsReq` reply body.
inline void MaspWriteWorldSaveDirtyRegionsResult(FMaspWriter& Writer,
	const FMaspWorldSaveDirtyRegionsResult& Result)
{
	Writer.U32(Result.SavedEntities);
	Writer.U32(Result.SavedRegions);
	Writer.U32(Result.SavedLayers);
	Writer.U32(static_cast<std::uint32_t>(Result.WrittenFilesJson.size()));
	Writer.Text(Result.WrittenFilesJson);
}

/// @brief Parses one encoded `WorldSaveDirtyRegionsReq` reply body.
[[nodiscard]] inline bool MaspReadWorldSaveDirtyRegionsResult(FMaspReader& Reader,
	FMaspWorldSaveDirtyRegionsResult& Out)
{
	std::uint32_t JsonBytes = 0;
	if (!Reader.U32(Out.SavedEntities) || !Reader.U32(Out.SavedRegions) || !Reader.U32(Out.SavedLayers)
		|| !Reader.U32(JsonBytes) || Reader.Remaining() < JsonBytes)
	{
		return false;
	}
	const std::span<const std::byte> Json = Reader.Take(JsonBytes);
	Out.WrittenFilesJson.assign(reinterpret_cast<const char*>(Json.data()), Json.size());
	return true;
}

// ── 8) `WorldLoadDirectoryReq (0x0038)` ───────────────────────────────────────────────────────

/// @brief `[u16 dirLen][utf8 worldDir][u8 clearFirst][u8 pad[3]]`.
struct FMaspWorldLoadDirectoryRequest
{
	std::string WorldDir;
	bool        bClearFirst = true;
};

/// @brief Serializes one `WorldLoadDirectoryReq` payload.
inline void MaspEncodeWorldLoadDirectoryRequest(const FMaspWorldLoadDirectoryRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	MaspWriteText16(Writer, Request.WorldDir.substr(0, KMaspMaxDirectoryPathBytes));
	Writer.U8(Request.bClearFirst ? 1u : 0u);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
}

/// @brief Parses one `WorldLoadDirectoryReq` payload.
[[nodiscard]] inline bool MaspDecodeWorldLoadDirectoryRequest(std::span<const std::byte> Payload,
	FMaspWorldLoadDirectoryRequest& OutRequest)
{
	FMaspReader  Reader(Payload);
	std::uint8_t ClearFirst = 0;
	std::uint8_t Pad0       = 0;
	std::uint8_t Pad1       = 0;
	std::uint8_t Pad2       = 0;
	if (!MaspReadText16(Reader, OutRequest.WorldDir) || !Reader.U8(ClearFirst) || !Reader.U8(Pad0)
		|| !Reader.U8(Pad1) || !Reader.U8(Pad2))
	{
		return false;
	}
	if (OutRequest.WorldDir.size() > KMaspMaxDirectoryPathBytes)
	{
		return false;
	}
	OutRequest.bClearFirst = ClearFirst != 0u;
	return true;
}

/// @brief `[u32 spawnedEntities][u32 loadedRegions][u32 loadedLayers]`.
struct FMaspWorldLoadDirectoryResult
{
	std::uint32_t SpawnedEntities = 0;
	std::uint32_t LoadedRegions   = 0;
	std::uint32_t LoadedLayers    = 0;
};

/// @brief Appends one encoded `WorldLoadDirectoryReq` reply body.
inline void MaspWriteWorldLoadDirectoryResult(FMaspWriter& Writer,
	const FMaspWorldLoadDirectoryResult& Result)
{
	Writer.U32(Result.SpawnedEntities);
	Writer.U32(Result.LoadedRegions);
	Writer.U32(Result.LoadedLayers);
}

/// @brief Parses one encoded `WorldLoadDirectoryReq` reply body.
[[nodiscard]] inline bool MaspReadWorldLoadDirectoryResult(FMaspReader& Reader,
	FMaspWorldLoadDirectoryResult& Out)
{
	return Reader.U32(Out.SpawnedEntities) && Reader.U32(Out.LoadedRegions)
		&& Reader.U32(Out.LoadedLayers);
}

// ── 9) `AssetScanContentReq (0x0041)` / `AssetReloadReq (0x0042)` ─────────────────────────────

/// @brief `[u16 dirLen][utf8 dir]` -- index every `*.masset` under a content root.
struct FMaspAssetScanContentRequest
{
	std::string Directory;
};

/// @brief Serializes one `AssetScanContentReq` payload.
inline void MaspEncodeAssetScanContentRequest(const FMaspAssetScanContentRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	MaspWriteText16(Writer, Request.Directory.substr(0, KMaspMaxDirectoryPathBytes));
}

/// @brief Parses one `AssetScanContentReq` payload.
[[nodiscard]] inline bool MaspDecodeAssetScanContentRequest(std::span<const std::byte> Payload,
	FMaspAssetScanContentRequest& OutRequest)
{
	FMaspReader Reader(Payload);
	if (!MaspReadText16(Reader, OutRequest.Directory))
	{
		return false;
	}
	return OutRequest.Directory.size() <= KMaspMaxDirectoryPathBytes;
}

/// @brief `[u32 indexedCount]` -- how many `.masset` headers the scan parsed.
struct FMaspAssetScanContentResult
{
	std::uint32_t IndexedCount = 0;
};

/// @brief `[u64 guidHigh][u64 guidLow]` -- hot-reload one resident asset by its stable identity.
struct FMaspAssetReloadRequest
{
	std::uint64_t GuidHigh = 0;
	std::uint64_t GuidLow  = 0;

	[[nodiscard]] constexpr bool HasGuid() const noexcept { return GuidHigh != 0u || GuidLow != 0u; }
};

/// @brief Serializes one `AssetReloadReq` payload.
inline void MaspEncodeAssetReloadRequest(const FMaspAssetReloadRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	Writer.U64(Request.GuidHigh);
	Writer.U64(Request.GuidLow);
}

/// @brief Parses one `AssetReloadReq` payload.
[[nodiscard]] inline bool MaspDecodeAssetReloadRequest(std::span<const std::byte> Payload,
	FMaspAssetReloadRequest& OutRequest)
{
	FMaspReader Reader(Payload);
	return Reader.U64(OutRequest.GuidHigh) && Reader.U64(OutRequest.GuidLow);
}

/// @brief `[u8 reloadedFlag][u8 pad[3]]` -- the reply of one `AssetReloadReq`.
struct FMaspAssetReloadResult
{
	bool bReloaded = false;
};

// ── 10) `MaterialAssignSlotReq (0x0043)` ──────────────────────────────────────────────────────

/// @brief `[u32 index][u32 generation][u32 slotIndex][u64 matGuidHigh][u64 matGuidLow]`.
struct FMaspMaterialAssignSlotRequest
{
	std::uint32_t Index       = 0;
	std::uint32_t Generation  = 0;
	std::uint32_t SlotIndex   = 0;
	std::uint64_t GuidHigh    = 0;
	std::uint64_t GuidLow     = 0;
};

/// @brief Serializes one `MaterialAssignSlotReq` payload.
inline void MaspEncodeMaterialAssignSlotRequest(const FMaspMaterialAssignSlotRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	Writer.U32(Request.Index);
	Writer.U32(Request.Generation);
	Writer.U32(Request.SlotIndex);
	Writer.U64(Request.GuidHigh);
	Writer.U64(Request.GuidLow);
}

/// @brief Parses one `MaterialAssignSlotReq` payload.
[[nodiscard]] inline bool MaspDecodeMaterialAssignSlotRequest(std::span<const std::byte> Payload,
	FMaspMaterialAssignSlotRequest& OutRequest)
{
	FMaspReader Reader(Payload);
	return Reader.U32(OutRequest.Index) && Reader.U32(OutRequest.Generation)
		&& Reader.U32(OutRequest.SlotIndex) && Reader.U64(OutRequest.GuidHigh)
		&& Reader.U64(OutRequest.GuidLow);
}

/// @brief `[u32 index][u32 generation][u32 slotIndex][u64 newRevision]`.
struct FMaspMaterialAssignSlotResult
{
	std::uint32_t Index       = 0;
	std::uint32_t Generation  = 0;
	std::uint32_t SlotIndex   = 0;
	std::uint64_t NewRevision = 0;
};

/// @brief Appends one encoded material slot reply body.
inline void MaspWriteMaterialAssignSlotResult(FMaspWriter& Writer,
	const FMaspMaterialAssignSlotResult& Result)
{
	Writer.U32(Result.Index);
	Writer.U32(Result.Generation);
	Writer.U32(Result.SlotIndex);
	Writer.U64(Result.NewRevision);
}

/// @brief Reads one encoded material slot reply body.
[[nodiscard]] inline bool MaspReadMaterialAssignSlotResult(FMaspReader& Reader,
	FMaspMaterialAssignSlotResult& Out)
{
	return Reader.U32(Out.Index) && Reader.U32(Out.Generation) && Reader.U32(Out.SlotIndex)
		&& Reader.U64(Out.NewRevision);
}

// ── 11) `WorldDeltaEvent (0x9000)` ────────────────────────────────────────────────────────────

/// @brief One changed spatial cell of a `WorldDeltaEvent` (`i32 cx, i32 cz, u64 rev`, 16 bytes).
struct FMaspChangedCellRecord
{
	std::int32_t  CellX    = 0;
	std::int32_t  CellZ    = 0;
	std::uint64_t Revision = 0;
};

/// @brief The value form of one `WorldDeltaEvent` broadcast
///        (`[u64 worldEpoch][u32 changedCellCount][count * FMaspChangedCellRecord]`).
///
/// A pure entity edit (a spawn, a patch, a material bind, a staging merge) legitimately carries
/// `ChangedCells.empty()`: the epoch still advanced, so a client knows to re-read `EntityListReq`
/// without being told which terrain cell moved.
struct FMaspWorldDeltaEvent
{
	std::uint64_t                    WorldEpoch = 0;
	std::vector<FMaspChangedCellRecord> ChangedCells;
};

/// @brief Serializes one `WorldDeltaEvent` payload.
inline void MaspEncodeWorldDeltaEvent(const FMaspWorldDeltaEvent& Event,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	OutPayload.reserve(12u + Event.ChangedCells.size() * 16u);
	FMaspWriter Writer(OutPayload);
	Writer.U64(Event.WorldEpoch);
	Writer.U32(static_cast<std::uint32_t>(Event.ChangedCells.size()));
	for (const FMaspChangedCellRecord& Cell : Event.ChangedCells)
	{
		Writer.U32(static_cast<std::uint32_t>(Cell.CellX));
		Writer.U32(static_cast<std::uint32_t>(Cell.CellZ));
		Writer.U64(Cell.Revision);
	}
}

/// @brief Parses one `WorldDeltaEvent` payload.
[[nodiscard]] inline bool MaspDecodeWorldDeltaEvent(std::span<const std::byte> Payload,
	FMaspWorldDeltaEvent& OutEvent)
{
	FMaspReader   Reader(Payload);
	std::uint32_t Count = 0;
	if (!Reader.U64(OutEvent.WorldEpoch) || !Reader.U32(Count))
	{
		return false;
	}
	if (Reader.Remaining() < static_cast<std::size_t>(Count) * 16u)
	{
		return false;
	}
	OutEvent.ChangedCells.resize(Count);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		std::uint32_t RawX = 0;
		std::uint32_t RawZ = 0;
		if (!Reader.U32(RawX) || !Reader.U32(RawZ) || !Reader.U64(OutEvent.ChangedCells[Index].Revision))
		{
			OutEvent.ChangedCells.clear();
			return false;
		}
		OutEvent.ChangedCells[Index].CellX = static_cast<std::int32_t>(RawX);
		OutEvent.ChangedCells[Index].CellZ = static_cast<std::int32_t>(RawZ);
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 12) M-F2 records: sequence capture, play control, deterministic input injection, script execution
//     and the aggregated telemetry document
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Same rules as section 10: every record is a PLAIN VALUE encoded / decoded field by field through
// `FMaspWriter` / `FMaspReader`, so no struct is ever cast to a byte buffer and the wire is identical on
// any compiler and any endianness. Every bound below turns a hostile frame into a clean `BadRequest`.

/// @brief Largest `frameCount` one `CaptureSequenceReq` may ask for (72 MiB of PNGs would be antisocial).
inline constexpr std::uint32_t KMaspCaptureSequenceMaxFrames = 60u;

/// @brief Smallest / largest image extent a `CaptureSequenceReq` may ask for.
///
/// The upper bound is the pool's FIXED offscreen slot (`512 x 288`), so a sequence can never make the
/// host allocate a render target: a larger request is a protocol error, never a silent rescale.
inline constexpr std::uint32_t KMaspCaptureSequenceMinSize   = 16u;
inline constexpr std::uint32_t KMaspCaptureSequenceMaxWidth  = 512u;
inline constexpr std::uint32_t KMaspCaptureSequenceMaxHeight = 288u;

/// @brief Largest number of camera keyframes one `CaptureSequenceReq` may carry.
inline constexpr std::uint32_t KMaspCaptureSequenceMaxKeyframes = 16u;

/// @brief Bytes of ONE camera keyframe on the wire (`f32 t` + `f32 pos[3]` + `f32 target[3]`).
/// @note 外部格式/external byte format: a MASP wire record, encoded field by field.
inline constexpr std::uint32_t KMaspCaptureKeyframeRecordBytes = 28u;

/// @brief Bytes of ONE reply frame PREFIX (before its data): `u32 index + u32 w + u32 h + u8 fmt + pad3`.
/// @note 外部格式/external byte format: a MASP wire prefix, including the format's 3 explicit pad bytes.
inline constexpr std::uint32_t KMaspCaptureSequenceFramePrefixBytes = 20u;

/// @brief Largest number of input events one `PlayInjectInputReq` may carry.
inline constexpr std::uint32_t KMaspMaxInputEvents = 256u;

/// @brief Bytes of ONE `FMaspInputEventRecord` on the wire:
///        `u8 eventType + u8 button + u16 pad + u32 keyCode + f32 x + f32 y + f32 wheelDelta`.
/// @note 外部格式/external byte format: a MASP wire record with its format-defined pad word.
inline constexpr std::uint32_t KMaspInputEventRecordBytes = 20u;

/// @brief Hard cap of ONE `ScriptExecReq` text payload (source code or a file path), in UTF-8 bytes.
inline constexpr std::uint32_t KMaspMaxScriptTextBytes = 1u * 1024u * 1024u;

/// @brief `true` when `Action` is one of the four frozen `EMaspPlayActionType` ordinals.
[[nodiscard]] constexpr bool MaspIsValidPlayAction(std::uint8_t Action) noexcept
{
	return Action <= static_cast<std::uint8_t>(EMaspPlayActionType::QueryState);
}

/// @brief `true` when `Mode` is one of the two frozen `EMaspScriptModeType` ordinals.
[[nodiscard]] constexpr bool MaspIsValidScriptMode(std::uint8_t Mode) noexcept
{
	return Mode <= static_cast<std::uint8_t>(EMaspScriptModeType::ReloadFile);
}

/// @brief `true` for the six event ids a `PlayInjectInputReq` may carry (a hostile byte is rejected).
///
/// The set is deliberately NOT `0..N`: the ordinals are `Maho::EInputEventType`'s, so `CharInput (3)`,
/// `WindowResize (8)` and `WindowFocus (9)` are not injectable state an agent may author.
[[nodiscard]] constexpr bool MaspIsValidInputEvent(std::uint8_t EventType) noexcept
{
	switch (EventType)
	{
	case static_cast<std::uint8_t>(EMaspInputEventType::KeyDown):
	case static_cast<std::uint8_t>(EMaspInputEventType::KeyUp):
	case static_cast<std::uint8_t>(EMaspInputEventType::MouseMove):
	case static_cast<std::uint8_t>(EMaspInputEventType::MouseButtonDown):
	case static_cast<std::uint8_t>(EMaspInputEventType::MouseButtonUp):
	case static_cast<std::uint8_t>(EMaspInputEventType::MouseWheel):
		return true;
	default:
		return false;
	}
}

// ── The `[u32 jsonLen][utf8 json]` reply envelope shared by 0x0062 / 0x0064 / 0x0065 ─────────────

/// @brief Appends a JSON reply body: `[u32 byteLength][utf8 document]`.
inline void MaspWriteJsonReply(FMaspWriter& Writer, std::string_view Json)
{
	Writer.U32(static_cast<std::uint32_t>(Json.size()));
	Writer.Text(Json);
}

/// @brief Parses a JSON reply body; a truncated / over-long document returns `false`.
[[nodiscard]] inline bool MaspReadJsonReply(FMaspReader& Reader, std::string& OutJson)
{
	std::uint32_t JsonBytes = 0;
	if (!Reader.U32(JsonBytes))
	{
		return false;
	}
	const std::span<const std::byte> Json = Reader.Take(JsonBytes);
	if (Json.size() != JsonBytes)
	{
		return false;
	}
	OutJson.assign(reinterpret_cast<const char*>(Json.data()), Json.size());
	return true;
}

// ── 1) `CaptureSequenceReq (0x0061)` ────────────────────────────────────────────────────────────

/// @brief One camera keyframe of a sequence: the normalised time and the pose at that time.
///
/// `Time` is `0..1` across the whole sequence (`0` == the first requested frame), so the request never
/// has to name a frame index: the engine interpolates the pose of frame `i` at `i / (frameCount - 1)`.
struct FMaspCaptureKeyframeRecord
{
	float Time         = 0.0f; ///< `0..1` (an out-of-range time is a `BadRequest`)
	float CameraPos[3]    = { 0.0f, 0.0f, 0.0f };
	float CameraTarget[3] = { 0.0f, 0.0f, 0.0f };
};

/// @brief Appends one encoded camera keyframe (28 bytes on the wire).
inline void MaspWriteCaptureKeyframe(FMaspWriter& Writer, const FMaspCaptureKeyframeRecord& Record)
{
	Writer.F32(Record.Time);
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Writer.F32(Record.CameraPos[Axis]);
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Writer.F32(Record.CameraTarget[Axis]);
	}
}

/// @brief Reads one encoded camera keyframe.
[[nodiscard]] inline bool MaspReadCaptureKeyframe(FMaspReader& Reader, FMaspCaptureKeyframeRecord& Out)
{
	if (!Reader.F32(Out.Time))
	{
		return false;
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (!Reader.F32(Out.CameraPos[Axis]))
		{
			return false;
		}
	}
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		if (!Reader.F32(Out.CameraTarget[Axis]))
		{
			return false;
		}
	}
	return true;
}

/// @brief `[u32 frameCount][f32 stepDt][u32 width][u32 height][u8 format][u8 pad[3]]`
///        `[u32 keyframeCount][keyframeCount * FMaspCaptureKeyframeRecord]`.
struct FMaspCaptureSequenceRequest
{
	std::uint32_t FrameCount = 0; ///< `1..KMaspCaptureSequenceMaxFrames`
	float         StepDt     = 0.0f; ///< `> 0` also advances the world one `FixedStepDt` frame per image
	std::uint32_t Width      = 0;
	std::uint32_t Height     = 0;
	std::uint8_t  Format     = 0; ///< `0 == PNG`, `1 == raw RGBA8`
	std::vector<FMaspCaptureKeyframeRecord> Keyframes;

	/// @brief `true` when every field (and every keyframe time) is inside its documented range.
	[[nodiscard]] bool IsWellFormed() const noexcept
	{
		if (FrameCount == 0u || FrameCount > KMaspCaptureSequenceMaxFrames)
		{
			return false;
		}
		if (Width < KMaspCaptureSequenceMinSize || Height < KMaspCaptureSequenceMinSize
			|| Width > KMaspCaptureSequenceMaxWidth || Height > KMaspCaptureSequenceMaxHeight)
		{
			return false;
		}
		if (Format > 1u || Keyframes.empty() || Keyframes.size() > KMaspCaptureSequenceMaxKeyframes)
		{
			return false;
		}
		for (const FMaspCaptureKeyframeRecord& Keyframe : Keyframes)
		{
			if (Keyframe.Time < 0.0f || Keyframe.Time > 1.0f)
			{
				return false;
			}
		}
		return true;
	}
};

/// @brief Serializes one `CaptureSequenceReq` payload.
inline void MaspEncodeCaptureSequenceRequest(const FMaspCaptureSequenceRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	OutPayload.reserve(20u + Request.Keyframes.size() * KMaspCaptureKeyframeRecordBytes);
	FMaspWriter Writer(OutPayload);
	Writer.U32(Request.FrameCount);
	Writer.F32(Request.StepDt);
	Writer.U32(Request.Width);
	Writer.U32(Request.Height);
	Writer.U8(Request.Format);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U32(static_cast<std::uint32_t>(Request.Keyframes.size()));
	for (const FMaspCaptureKeyframeRecord& Keyframe : Request.Keyframes)
	{
		MaspWriteCaptureKeyframe(Writer, Keyframe);
	}
}

/// @brief Parses one `CaptureSequenceReq` payload (a truncated / over-long request returns `false`).
[[nodiscard]] inline bool MaspDecodeCaptureSequenceRequest(std::span<const std::byte> Payload,
	FMaspCaptureSequenceRequest& OutRequest)
{
	FMaspReader   Reader(Payload);
	std::uint8_t  Pad0          = 0;
	std::uint8_t  Pad1          = 0;
	std::uint8_t  Pad2          = 0;
	std::uint32_t KeyframeCount = 0;
	if (!Reader.U32(OutRequest.FrameCount) || !Reader.F32(OutRequest.StepDt)
		|| !Reader.U32(OutRequest.Width) || !Reader.U32(OutRequest.Height) || !Reader.U8(OutRequest.Format)
		|| !Reader.U8(Pad0) || !Reader.U8(Pad1) || !Reader.U8(Pad2) || !Reader.U32(KeyframeCount))
	{
		return false;
	}
	if (KeyframeCount == 0u || KeyframeCount > KMaspCaptureSequenceMaxKeyframes)
	{
		return false;
	}
	if (Reader.Remaining() < static_cast<std::size_t>(KeyframeCount) * KMaspCaptureKeyframeRecordBytes)
	{
		return false;
	}
	OutRequest.Keyframes.resize(KeyframeCount);
	for (std::uint32_t Index = 0; Index < KeyframeCount; ++Index)
	{
		if (!MaspReadCaptureKeyframe(Reader, OutRequest.Keyframes[Index]))
		{
			OutRequest.Keyframes.clear();
			return false;
		}
	}
	return true;
}

/// @brief One decoded reply frame of a `CaptureSequenceReq`.
struct FMaspCaptureSequenceFrame
{
	std::uint32_t          FrameIndex = 0;
	std::uint32_t          Width      = 0;
	std::uint32_t          Height     = 0;
	std::uint8_t           Format     = 0;
	std::vector<std::byte> Data;
};

/// @brief `[u32 frameCount]` followed by `frameCount` frames, IN FRAME ORDER:
///        `[u32 frameIndex][u32 width][u32 height][u8 format][u8 pad[3]][u32 dataBytes][dataBytes...]`.
struct FMaspCaptureSequenceResult
{
	std::vector<FMaspCaptureSequenceFrame> Frames;
};

/// @brief Appends one encoded sequence-reply frame prefix + its bytes.
inline void MaspWriteCaptureSequenceFrame(FMaspWriter& Writer, const FMaspCaptureSequenceFrame& Frame)
{
	Writer.U32(Frame.FrameIndex);
	Writer.U32(Frame.Width);
	Writer.U32(Frame.Height);
	Writer.U8(Frame.Format);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U32(static_cast<std::uint32_t>(Frame.Data.size()));
	if (!Frame.Data.empty())
	{
		Writer.Raw(Frame.Data.data(), Frame.Data.size());
	}
}

/// @brief Serializes one `CaptureSequenceReq` reply body.
inline void MaspEncodeCaptureSequenceResult(const FMaspCaptureSequenceResult& Result,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	Writer.U32(static_cast<std::uint32_t>(Result.Frames.size()));
	for (const FMaspCaptureSequenceFrame& Frame : Result.Frames)
	{
		MaspWriteCaptureSequenceFrame(Writer, Frame);
	}
}

/// @brief Parses one `CaptureSequenceReq` reply body (a truncated / inconsistent body returns `false`).
[[nodiscard]] inline bool MaspDecodeCaptureSequenceResult(std::span<const std::byte> Payload,
	FMaspCaptureSequenceResult& OutResult)
{
	FMaspReader   Reader(Payload);
	std::uint32_t FrameCount = 0;
	if (!Reader.U32(FrameCount) || FrameCount > KMaspCaptureSequenceMaxFrames)
	{
		return false;
	}
	OutResult.Frames.resize(FrameCount);
	for (std::uint32_t Index = 0; Index < FrameCount; ++Index)
	{
		FMaspCaptureSequenceFrame& Frame = OutResult.Frames[Index];
		std::uint8_t               Pad0  = 0;
		std::uint8_t               Pad1  = 0;
		std::uint8_t               Pad2  = 0;
		std::uint32_t              Bytes = 0;
		if (!Reader.U32(Frame.FrameIndex) || !Reader.U32(Frame.Width) || !Reader.U32(Frame.Height)
			|| !Reader.U8(Frame.Format) || !Reader.U8(Pad0) || !Reader.U8(Pad1) || !Reader.U8(Pad2)
			|| !Reader.U32(Bytes))
		{
			OutResult.Frames.clear();
			return false;
		}
		const std::span<const std::byte> Data = Reader.Take(Bytes);
		if (Data.size() != Bytes)
		{
			OutResult.Frames.clear();
			return false;
		}
		Frame.Data.assign(Data.begin(), Data.end());
	}
	return true;
}

// ── 2) `PlayControlReq (0x0062)` ────────────────────────────────────────────────────────────────

/// @brief `[u8 actionType][u8 pad[3]][u32 frames][f32 dt]`.
struct FMaspPlayControlRequest
{
	EMaspPlayActionType ActionType = EMaspPlayActionType::QueryState;
	std::uint32_t       Frames     = 0;   ///< `StepFrames` only: how many fixed steps to arm
	float               Dt         = 0.0f; ///< `StepFrames` only: `<= 0` means "the host's 1/60 default"
};

/// @brief Serializes one `PlayControlReq` payload.
inline void MaspEncodePlayControlRequest(const FMaspPlayControlRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	FMaspWriter Writer(OutPayload);
	Writer.U8(static_cast<std::uint8_t>(Request.ActionType));
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U32(Request.Frames);
	Writer.F32(Request.Dt);
}

/// @brief Parses one `PlayControlReq` payload (an out-of-range action byte is rejected).
[[nodiscard]] inline bool MaspDecodePlayControlRequest(std::span<const std::byte> Payload,
	FMaspPlayControlRequest& OutRequest)
{
	FMaspReader  Reader(Payload);
	std::uint8_t Action = 0;
	std::uint8_t Pad0   = 0;
	std::uint8_t Pad1   = 0;
	std::uint8_t Pad2   = 0;
	if (!Reader.U8(Action) || !Reader.U8(Pad0) || !Reader.U8(Pad1) || !Reader.U8(Pad2)
		|| !Reader.U32(OutRequest.Frames) || !Reader.F32(OutRequest.Dt))
	{
		return false;
	}
	if (!MaspIsValidPlayAction(Action))
	{
		return false;
	}
	OutRequest.ActionType = static_cast<EMaspPlayActionType>(Action);
	return true;
}

// ── 3) `PlayInjectInputReq (0x0063)` ────────────────────────────────────────────────────────────

/// @brief One injected input event:
///        `[u8 eventType][u8 button][u16 pad][u32 keyCode][f32 x][f32 y][f32 wheelDelta]` (20 B).
struct FMaspInputEventRecord
{
	EMaspInputEventType EventType  = EMaspInputEventType::KeyDown;
	std::uint8_t        Button     = 0;
	std::uint32_t       KeyCode    = 0;
	float               X          = 0.0f;
	float               Y          = 0.0f;
	float               WheelDelta = 0.0f;
};

/// @brief Appends one encoded input event record.
inline void MaspWriteInputEventRecord(FMaspWriter& Writer, const FMaspInputEventRecord& Record)
{
	Writer.U8(static_cast<std::uint8_t>(Record.EventType));
	Writer.U8(Record.Button);
	Writer.U16(0u);
	Writer.U32(Record.KeyCode);
	Writer.F32(Record.X);
	Writer.F32(Record.Y);
	Writer.F32(Record.WheelDelta);
}

/// @brief Reads one encoded input event record (an invalid event type is rejected).
[[nodiscard]] inline bool MaspReadInputEventRecord(FMaspReader& Reader, FMaspInputEventRecord& Out)
{
	std::uint8_t  EventType  = 0;
	std::uint8_t  Button     = 0;
	std::uint16_t Pad        = 0;
	if (!Reader.U8(EventType) || !Reader.U8(Button) || !Reader.U16(Pad) || !Reader.U32(Out.KeyCode)
		|| !Reader.F32(Out.X) || !Reader.F32(Out.Y) || !Reader.F32(Out.WheelDelta))
	{
		return false;
	}
	if (!MaspIsValidInputEvent(EventType))
	{
		return false;
	}
	Out.EventType = static_cast<EMaspInputEventType>(EventType);
	Out.Button    = Button;
	return true;
}

/// @brief `[u32 eventCount][eventCount * FMaspInputEventRecord]`.
struct FMaspPlayInjectInputRequest
{
	std::vector<FMaspInputEventRecord> Events;
};

/// @brief Serializes one `PlayInjectInputReq` payload.
inline void MaspEncodePlayInjectInputRequest(const FMaspPlayInjectInputRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	OutPayload.reserve(4u + Request.Events.size() * KMaspInputEventRecordBytes);
	FMaspWriter Writer(OutPayload);
	Writer.U32(static_cast<std::uint32_t>(Request.Events.size()));
	for (const FMaspInputEventRecord& Event : Request.Events)
	{
		MaspWriteInputEventRecord(Writer, Event);
	}
}

/// @brief Parses one `PlayInjectInputReq` payload (`eventCount > KMaspMaxInputEvents` is rejected).
[[nodiscard]] inline bool MaspDecodePlayInjectInputRequest(std::span<const std::byte> Payload,
	FMaspPlayInjectInputRequest& OutRequest)
{
	FMaspReader   Reader(Payload);
	std::uint32_t Count = 0;
	if (!Reader.U32(Count) || Count > KMaspMaxInputEvents)
	{
		return false;
	}
	if (Reader.Remaining() < static_cast<std::size_t>(Count) * KMaspInputEventRecordBytes)
	{
		return false;
	}
	OutRequest.Events.resize(Count);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		if (!MaspReadInputEventRecord(Reader, OutRequest.Events[Index]))
		{
			OutRequest.Events.clear();
			return false;
		}
	}
	return true;
}

/// @brief `[u32 injectedCount]` -- how many events of the request reached the input snapshot.
struct FMaspPlayInjectInputResult
{
	std::uint32_t InjectedCount = 0;
};

/// @brief Appends one encoded `PlayInjectInputReq` reply body.
inline void MaspWritePlayInjectInputResult(FMaspWriter& Writer, const FMaspPlayInjectInputResult& Result)
{
	Writer.U32(Result.InjectedCount);
}

/// @brief Reads one encoded `PlayInjectInputReq` reply body.
[[nodiscard]] inline bool MaspReadPlayInjectInputResult(FMaspReader& Reader,
	FMaspPlayInjectInputResult& Out)
{
	return Reader.U32(Out.InjectedCount);
}

// ── 4) `ScriptExecReq (0x0064)` ────────────────────────────────────────────────────────────────

/// @brief `[u8 modeType][u8 pad[3]][u32 textLen][utf8 codeOrPath]`.
struct FMaspScriptExecRequest
{
	EMaspScriptModeType ModeType = EMaspScriptModeType::ExecString;
	std::string         Text; ///< UTF-8 source code (`ExecString`) or a virtual / physical path
};

/// @brief Serializes one `ScriptExecReq` payload.
inline void MaspEncodeScriptExecRequest(const FMaspScriptExecRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	const std::size_t TextBytes =
		(std::min)(Request.Text.size(), static_cast<std::size_t>(KMaspMaxScriptTextBytes));
	OutPayload.reserve(8u + TextBytes);
	FMaspWriter Writer(OutPayload);
	Writer.U8(static_cast<std::uint8_t>(Request.ModeType));
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U32(static_cast<std::uint32_t>(TextBytes));
	Writer.Text(std::string_view(Request.Text).substr(0, TextBytes));
}

/// @brief Parses one `ScriptExecReq` payload (an empty / over-long text is rejected).
[[nodiscard]] inline bool MaspDecodeScriptExecRequest(std::span<const std::byte> Payload,
	FMaspScriptExecRequest& OutRequest)
{
	FMaspReader   Reader(Payload);
	std::uint8_t  Mode  = 0;
	std::uint8_t  Pad0  = 0;
	std::uint8_t  Pad1  = 0;
	std::uint8_t  Pad2  = 0;
	std::uint32_t Bytes = 0;
	if (!Reader.U8(Mode) || !Reader.U8(Pad0) || !Reader.U8(Pad1) || !Reader.U8(Pad2)
		|| !Reader.U32(Bytes))
	{
		return false;
	}
	if (!MaspIsValidScriptMode(Mode) || Bytes == 0u || Bytes > KMaspMaxScriptTextBytes)
	{
		return false;
	}
	const std::span<const std::byte> Text = Reader.Take(Bytes);
	if (Text.size() != Bytes)
	{
		return false;
	}
	OutRequest.ModeType = static_cast<EMaspScriptModeType>(Mode);
	OutRequest.Text.assign(reinterpret_cast<const char*>(Text.data()), Text.size());
	return true;
}

// ── 5) `InspectTelemetryReq (0x0065)` ──────────────────────────────────────────────────────────

/// @brief `InspectTelemetryReq` carries NO payload at all: the document is the whole request.
///
/// The reply is a `[u32 jsonLen][utf8 json]` body holding
/// `{"worldEpoch","entityCount","activeSessions","playMode","frameIndex","elapsedSeconds",`
/// `"gpuTimings":{"available","totalMs","passes":[{"name","durationMs"}]},`
/// `"memory":{"currentBytes","peakBytes","tagCount"},`
/// `"recentLogs":[{"sequence","level","timestamp","category","message"}]}`.
///
/// M-F3 APPENDS two fields (`"diag"` and `"perfCapture"`) and changes nothing else, so every pre-existing
/// client (`qa_runner.mjs`, `maho_masp.py`) keeps parsing the same document.

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 11) M-F3: the automated performance-hotspot window (`0x0066` / `0x0067`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Hard cap on one perf window's frames (a frame-budget bound, not a style choice).
inline constexpr std::uint32_t KMaspPerfMaxFrames = 240u;

/// @brief Hard cap on `warmupFrames` of one perf window.
inline constexpr std::uint32_t KMaspPerfMaxWarmupFrames = 60u;

/// @brief Hard cap on one Top-K table of a perf report.
inline constexpr std::uint32_t KMaspPerfMaxTopK = 50u;

/// @brief Hard cap on one `outputPath` of a perf window request, in UTF-8 bytes.
/// @note 外部格式/预算: a WIRE-imposed UTF-8 byte cap on a path field, not a record layout.
inline constexpr std::uint32_t KMaspPerfMaxOutputPathBytes = 1024u;

/// @brief One decoded `PerfCaptureWindowReq (0x0066)`.
///
/// The payload is a JSON OBJECT (`{"frames":30,"warmupFrames":2,"outputPath":"...","topK":10,`
/// `"includeRawTrace":false}`), which is what makes the op self-describing on the wire for a JS / Python
/// client that never links a header. It is decoded by the small flat scanner below -- NOT by a general
/// JSON parser -- because every field is an optional scalar and the protocol refuses to grow a
/// third-party dependency for four numbers and a path.
struct FMaspPerfCaptureRequest
{
	std::uint32_t Frames           = 30;
	std::uint32_t WarmupFrames     = 2;
	std::uint32_t TopK             = 10;
	bool          bIncludeRawTrace = false;
	std::string   OutputPath;

	[[nodiscard]] bool IsWellFormed() const noexcept
	{
		return Frames != 0u && Frames <= KMaspPerfMaxFrames && WarmupFrames <= KMaspPerfMaxWarmupFrames
			&& TopK != 0u && TopK <= KMaspPerfMaxTopK
			&& OutputPath.size() <= KMaspPerfMaxOutputPathBytes;
	}
};

/// @brief Returns the raw text of the value of `"Key"` inside `Json`, or an empty view.
///
/// Deliberately flat: it finds `"Key"` at any depth, skips the `:`, and returns everything up to the next
/// structural separator (`,` / `}`) for a scalar, or the whole quoted literal for a string. That is
/// exactly enough for a request whose fields are four numbers, one boolean and one path, and it cannot
/// recurse (so a hostile 200-level document cannot overflow the stack here).
[[nodiscard]] inline std::string_view MaspJsonFindFlatValue(std::string_view Json, std::string_view Key)
{
	std::string Needle;
	Needle.reserve(Key.size() + 2u);
	Needle.push_back('"');
	Needle.append(Key);
	Needle.push_back('"');

	std::size_t Cursor = 0;
	while (Cursor < Json.size())
	{
		const std::size_t At = Json.find(Needle, Cursor);
		if (At == std::string_view::npos)
		{
			return {};
		}
		std::size_t After = At + Needle.size();
		while (After < Json.size()
			&& (Json[After] == ' ' || Json[After] == '\t' || Json[After] == '\n' || Json[After] == '\r'))
		{
			++After;
		}
		if (After >= Json.size() || Json[After] != ':')
		{
			// The needle appeared inside another string value: keep scanning.
			Cursor = After;
			continue;
		}
		++After;
		while (After < Json.size()
			&& (Json[After] == ' ' || Json[After] == '\t' || Json[After] == '\n' || Json[After] == '\r'))
		{
			++After;
		}
		if (After >= Json.size())
		{
			return {};
		}
		if (Json[After] == '"')
		{
			const std::size_t End = Json.find('"', After + 1u);
			if (End == std::string_view::npos)
			{
				return {};
			}
			return Json.substr(After + 1u, End - After - 1u);
		}
		std::size_t End = After;
		while (End < Json.size() && Json[End] != ',' && Json[End] != '}' && Json[End] != ']')
		{
			++End;
		}
		return Json.substr(After, End - After);
	}
	return {};
}

/// @brief Parses a decimal unsigned integer out of a flat value view (`0` when it is not a number).
[[nodiscard]] inline std::uint64_t MaspJsonParseUint(std::string_view Text) noexcept
{
	std::uint64_t Value = 0;
	bool          bAny  = false;
	for (const char Character : Text)
	{
		if (Character < '0' || Character > '9')
		{
			if (!bAny)
			{
				continue; // leading whitespace / a sign are tolerated, anything else stops the scan
			}
			break;
		}
		bAny = true;
		Value = Value * 10u + static_cast<std::uint64_t>(Character - '0');
		if (Value > 0xFFFFFFFFull)
		{
			return 0xFFFFFFFFull; // saturate: the caller clamps per field
		}
	}
	return Value;
}

/// @brief Decodes one `PerfCaptureWindowReq` payload (an empty payload means "all defaults").
[[nodiscard]] inline bool MaspDecodePerfCaptureRequest(std::span<const std::byte> Payload,
	FMaspPerfCaptureRequest& OutRequest)
{
	if (Payload.empty())
	{
		OutRequest = FMaspPerfCaptureRequest{};
		return OutRequest.IsWellFormed();
	}
	if (Payload.size() > KMaspMaxPayloadBytes)
	{
		return false;
	}

	const std::string_view Json(reinterpret_cast<const char*>(Payload.data()), Payload.size());
	FMaspPerfCaptureRequest Request;

	if (const std::string_view Value = MaspJsonFindFlatValue(Json, "frames"); !Value.empty())
	{
		Request.Frames = static_cast<std::uint32_t>((std::min)(
			MaspJsonParseUint(Value), static_cast<std::uint64_t>(KMaspPerfMaxFrames)));
	}
	if (const std::string_view Value = MaspJsonFindFlatValue(Json, "warmupFrames"); !Value.empty())
	{
		Request.WarmupFrames = static_cast<std::uint32_t>((std::min)(
			MaspJsonParseUint(Value), static_cast<std::uint64_t>(KMaspPerfMaxWarmupFrames)));
	}
	if (const std::string_view Value = MaspJsonFindFlatValue(Json, "topK"); !Value.empty())
	{
		Request.TopK = static_cast<std::uint32_t>((std::min)(
			MaspJsonParseUint(Value), static_cast<std::uint64_t>(KMaspPerfMaxTopK)));
	}
	if (const std::string_view Value = MaspJsonFindFlatValue(Json, "includeRawTrace"); !Value.empty())
	{
		Request.bIncludeRawTrace = (Value == "true");
	}
	if (const std::string_view Value = MaspJsonFindFlatValue(Json, "outputPath"); !Value.empty())
	{
		if (Value.size() > KMaspPerfMaxOutputPathBytes)
		{
			return false;
		}
		Request.OutputPath.assign(Value);
	}

	if (!Request.IsWellFormed())
	{
		return false;
	}
	OutRequest = std::move(Request);
	return true;
}

/// @brief Serializes one `PerfCaptureWindowReq` payload (the shape a client / test sends).
inline void MaspEncodePerfCaptureRequest(const FMaspPerfCaptureRequest& Request,
	std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	std::string Json;
	Json.reserve(160u + Request.OutputPath.size());
	Json += "{\"frames\":";
	Json += std::to_string(Request.Frames);
	Json += ",\"warmupFrames\":";
	Json += std::to_string(Request.WarmupFrames);
	Json += ",\"topK\":";
	Json += std::to_string(Request.TopK);
	Json += ",\"includeRawTrace\":";
	Json += Request.bIncludeRawTrace ? "true" : "false";
	if (!Request.OutputPath.empty())
	{
		Json += ",\"outputPath\":\"";
		for (const char Character : Request.OutputPath)
		{
			if (Character == '"' || Character == '\\')
			{
				Json.push_back('\\');
			}
			Json.push_back(Character);
		}
		Json.push_back('"');
	}
	Json.push_back('}');

	OutPayload.resize(Json.size());
	std::memcpy(OutPayload.data(), Json.data(), Json.size());
}

} // namespace Maho::AgentBus