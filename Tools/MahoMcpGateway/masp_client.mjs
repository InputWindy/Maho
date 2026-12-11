/// @file
/// @brief `MASP/1` -- the zero-dependency Node.js client of the Maho engine's binary agent bus.
///
/// This module is the JavaScript mirror of `MahoAgentBus/MaspProtocol.h`, field for field. It is
/// deliberately built on `node:net` alone (no `node_modules`, no native addon, no WASM): the wire is a
/// 28-byte little-endian header plus an opaque payload, so the whole protocol fits in one file.
///
/// THE FRAME (28 bytes, little-endian, byte-packed):
///
///     offset  size  field
///          0     4  magic        == 0x5053414D ('M','A','S','P' on the wire)
///          4     2  version      == 1
///          6     2  messageType  (EMaspMessageType)
///          8     4  payloadBytes
///         12     8  requestId
///         20     8  sessionId
///
/// THE MULTIPLEXING CONTRACT
///   A connection is a request STREAM. Every request carries a caller-chosen `requestId` (a BigInt,
///   because the field is `uint64`), the server echoes it, and answers may arrive in ANY order: a
///   capture that needs 2-3 GPU frames does not block the sample sent after it. `MaspSession` therefore
///   keeps a `Map<bigint, {resolve, reject, timer}>` and never serializes requests.
///
/// THE REPLY ENVELOPE (`GenericResponse`):
///
///     [u16 status][u16 opType][u64 worldEpoch][u64 cellOrEntityRev][u32 bodyBytes][body]
///
/// Every convenience method below decodes its own body on top of that envelope.

import net from 'node:net';

/** @brief The frozen 28-byte header size. */
export const HEADER_BYTES = 28;

/** @brief `'MASP'` as the little-endian `uint32` the header carries. */
export const MAGIC = 0x5053414d;

/** @brief The protocol revision this client speaks. */
export const PROTOCOL_VERSION = 1;

/** @brief The largest payload the server will ever accept (8 MiB). */
export const MAX_PAYLOAD_BYTES = 8 * 1024 * 1024;

/** @brief `EMaspMessageType`, frozen by the protocol document. */
export const MessageType = Object.freeze({
  HelloRequest: 0x0001,
  HelloResponse: 0x0002,
  PingRequest: 0x0003,
  PingResponse: 0x0004,
  LeaseAcquireRequest: 0x0010,
  LeaseReleaseRequest: 0x0011,
  LeaseQueryRequest: 0x0012,
  // ── M-F1: engine-level staging (preview / merge / discard) ──────────────────────────────────
  StagingBeginReq: 0x0013,
  StagingActionReq: 0x0014,
  StagingListReq: 0x0015,
  TerrainBrushDeltaReq: 0x0020,
  TerrainSetHeightReq: 0x0021,
  TerrainSampleReq: 0x0022,
  EntityBatchCreateReq: 0x0030,
  EntityBatchPatchReq: 0x0031,
  EntityBatchDestroyReq: 0x0032,
  SceneSummaryReq: 0x0033,
  // ── M-F1: prefab spawn / reflected patch / paged list / OFPA partition save + load ──────────
  EntityBatchSpawnPrefabReq: 0x0034,
  EntityComponentPatchJsonReq: 0x0035,
  EntityListReq: 0x0036,
  WorldSaveDirtyRegionsReq: 0x0037,
  WorldLoadDirectoryReq: 0x0038,
  PcgScatterCellReq: 0x0040,
  // ── M-F1: asset content-root scan / hot reload / material slot binding ──────────────────────
  AssetScanContentReq: 0x0041,
  AssetReloadReq: 0x0042,
  MaterialAssignSlotReq: 0x0043,
  AgentUndoReq: 0x0050,
  AgentRedoReq: 0x0051,
  CaptureViewReq: 0x0060,
  // ── M-F2: sequence capture / play control / deterministic input / script / telemetry ────────
  CaptureSequenceReq: 0x0061,
  PlayControlReq: 0x0062,
  PlayInjectInputReq: 0x0063,
  ScriptExecReq: 0x0064,
  InspectTelemetryReq: 0x0065,
  // ── M-F3: the automated performance-hotspot window (`0x0066` / `0x0067`) ─────────────────────
  //
  // APPENDED after the frozen `0x0065`, so every pre-existing opcode keeps its byte value:
  //   - `PerfCaptureWindowReq` opens a bounded multi-frame window (CPU task trace + GPU pass timings +
  //     `IDiag` deltas + GPU-Driven stats + memory) and answers ONCE, asynchronously, when the window
  //     is full -- exactly the `CaptureSequenceReq` model (the frame loop is never blocked);
  //   - `InspectDiagReq` is the synchronous read of `IDiagService`'s whole counter table.
  PerfCaptureWindowReq: 0x0066,
  InspectDiagReq: 0x0067,
  EngineShutdownReq: 0x0070,
  GenericResponse: 0x8000,
  WorldDeltaEvent: 0x9000,
});

/** @brief `EMaspMessageType` name for diagnostics (the numeric value is what goes on the wire). */
export const MessageTypeName = Object.freeze(
  Object.fromEntries(Object.entries(MessageType).map(([name, value]) => [value, name])),
);

/** @brief `EMaspStatusType`. */
export const StatusType = Object.freeze({
  Ok: 0,
  BadRequest: 1,
  Unauthorized: 2,
  NotFound: 3,
  Conflict: 4,
  BusyBackpressure: 5,
  Unsupported: 6,
  InternalError: 7,
});

/** @brief `EMaspStatusType` name for diagnostics. */
export const StatusName = Object.freeze(
  Object.fromEntries(Object.entries(StatusType).map(([name, value]) => [value, name])),
);

/** @brief `EMaspLeaseModeType`. */
export const LeaseMode = Object.freeze({ Additive: 0, Exclusive: 1 });

/**
 * @brief `EMaspStagingActionType` -- what a `StagingActionReq (0x0014)` asks for.
 *
 * The ordinals are FROZEN: a preview toggle is `0` / `1` so a client can express it as a boolean, while
 * `Merge` (publish) and `Discard` (destroy) are the two terminal actions.
 */
export const StagingActionType = Object.freeze({
  PreviewOn: 0,
  PreviewOff: 1,
  Merge: 2,
  Discard: 3,
});

/** @brief `EMaspStagingActionType` name for diagnostics (the ordinal is what goes on the wire). */
export const StagingActionName = Object.freeze(
  Object.fromEntries(Object.entries(StagingActionType).map(([name, value]) => [value, name])),
);

/** @brief `EMaspStagingStatusType`: the lifecycle of one staging scope. */
export const StagingStatusType = Object.freeze({ Active: 0, Merged: 1, Discarded: 2 });

/** @brief `EMaspStagingStatusType` name for diagnostics. */
export const StagingStatusName = Object.freeze(
  Object.fromEntries(Object.entries(StagingStatusType).map(([name, value]) => [value, name])),
);

/**
 * @brief `EMaspPlayActionType` -- what a `PlayControlReq (0x0062)` asks the game world to do.
 *
 * The ordinals are FROZEN by `MaspProtocol.h`: `EnterPlay` / `ExitPlay` are the two lifecycle verbs,
 * `StepFrames` arms the host's fixed-step latch and `QueryState` is the pure read-back (it changes
 * nothing, so a client may poll it as often as it likes).
 */
export const PlayActionType = Object.freeze({
  EnterPlay: 0,
  ExitPlay: 1,
  StepFrames: 2,
  QueryState: 3,
});

/** @brief `EMaspPlayActionType` name for diagnostics (the ordinal is what goes on the wire). */
export const PlayActionName = Object.freeze(
  Object.fromEntries(Object.entries(PlayActionType).map(([name, value]) => [value, name])),
);

/** @brief `EMaspScriptModeType`: how a `ScriptExecReq (0x0064)` interprets its text payload. */
export const ScriptModeType = Object.freeze({ ExecString: 0, ReloadFile: 1 });

/** @brief `EMaspScriptModeType` name for diagnostics. */
export const ScriptModeName = Object.freeze(
  Object.fromEntries(Object.entries(ScriptModeType).map(([name, value]) => [value, name])),
);

/**
 * @brief `EMaspInputEventType` -- the input event one `PlayInjectInputReq (0x0063)` record carries.
 *
 * The ordinals are deliberately IDENTICAL to `Maho::EInputEventType` (`Platform/IPlatform.h`), so the
 * plugin forwards a decoded record straight into an `FInputFrame` with one `static_cast`. The set is
 * NOT `0..N`: `CharInput (3)`, `WindowResize (8)` and `WindowFocus (9)` are not injectable state.
 */
export const InputEventType = Object.freeze({
  KeyDown: 1,
  KeyUp: 2,
  MouseMove: 4,
  MouseButtonDown: 5,
  MouseButtonUp: 6,
  MouseWheel: 7,
});

/** @brief `EMaspInputEventType` name for diagnostics. */
export const InputEventName = Object.freeze(
  Object.fromEntries(Object.entries(InputEventType).map(([name, value]) => [value, name])),
);

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M-F1 wire constants + bounds (the JS mirror of the `K*Bytes` block of `MaspProtocol.h`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/** @brief `KMaspPrefabSpawnRecordBytes`: one `EntityBatchSpawnPrefabReq` record (`8 + 8 + 9 * 4`). */
export const PREFAB_SPAWN_RECORD_BYTES = 52;

/**
 * @brief `KMaspEntityListRecordBytes` -- the stride of ONE `EntityListReq` reply record.
 *
 * The plan prose says "72 bytes" but lists twelve fields that encode to **84**
 * (`4 + 4 + 8 + 4 + 4 + 12 + 12 + 16 + 1 + 3 + 8 + 8`). The FIELD LIST is the authority, and a robust
 * client can cross-check the stride against the reply itself (`(bodyBytes - 8) / returnedCount`).
 */
export const ENTITY_LIST_RECORD_BYTES = 84;

/** @brief `KMaspDefaultEntityListLimit` (`limit == 0` means "the default"). */
export const DEFAULT_ENTITY_LIST_LIMIT = 256;

/** @brief `KMaspMaxEntityListLimit` (a larger `limit` is clamped server-side). */
export const MAX_ENTITY_LIST_LIMIT = 2048;

/** @brief `KMaspMaxComponentPatchJsonBytes` -- the hard cap of ONE reflected patch document. */
export const MAX_COMPONENT_PATCH_JSON_BYTES = 1024 * 1024;

/** @brief `KMaspMaxStagingLabelBytes` -- the hard cap of one staging label, in UTF-8 bytes. */
export const MAX_STAGING_LABEL_BYTES = 256;

/** @brief `KMaspMaxDirectoryPathBytes` -- the hard cap of one world / content directory path. */
export const MAX_DIRECTORY_PATH_BYTES = 1024;

/** @brief `KMaspMaxStagingRecords` -- the hard cap of one `StagingListReq` reply. */
export const MAX_STAGING_RECORDS = 4096;

/** @brief The fixed size of one `WorldDeltaEvent` changed-cell record (`i32 cx, i32 cz, u64 rev`). */
export const CHANGED_CELL_RECORD_BYTES = 16;

/** @brief The largest value a `[u16 byteLength][utf8 ...]` field can address. */
export const MAX_TEXT16_BYTES = 0xffff;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M-F2 wire constants + bounds (the JS mirror of the `0x0061..0x0065` block of `MaspProtocol.h`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/** @brief `KMaspCaptureSequenceMaxFrames`: the hard cap of ONE `CaptureSequenceReq`. */
export const CAPTURE_SEQUENCE_MAX_FRAMES = 60;

/** @brief `KMaspCaptureSequenceMinSize`: the smallest extent a sequence may ask for. */
export const CAPTURE_SEQUENCE_MIN_SIZE = 16;

/** @brief `KMaspCaptureSequenceMaxWidth`: the pool's fixed offscreen slot width. */
export const CAPTURE_SEQUENCE_MAX_WIDTH = 512;

/** @brief `KMaspCaptureSequenceMaxHeight`: the pool's fixed offscreen slot height. */
export const CAPTURE_SEQUENCE_MAX_HEIGHT = 288;

/** @brief `KMaspCaptureSequenceMaxKeyframes`: the hard cap of one keyframe list. */
export const CAPTURE_SEQUENCE_MAX_KEYFRAMES = 16;

/** @brief `KMaspCaptureKeyframeRecordBytes`: `f32 t` + `f32 pos[3]` + `f32 target[3]`. */
export const CAPTURE_KEYFRAME_RECORD_BYTES = 28;

/** @brief `KMaspCaptureSequenceFramePrefixBytes`: `u32 index + u32 w + u32 h + u8 fmt + pad[3]`. */
export const CAPTURE_SEQUENCE_FRAME_PREFIX_BYTES = 20;

/** @brief `KMaspMaxInputEvents`: the hard cap of one `PlayInjectInputReq`. */
export const MAX_INPUT_EVENTS = 256;

/** @brief `KMaspInputEventRecordBytes`: `u8 type + u8 button + u16 pad + u32 key + f32 x/y/wheel`. */
export const INPUT_EVENT_RECORD_BYTES = 20;

/** @brief `KMaspMaxScriptTextBytes`: the hard cap of one script chunk / path (1 MiB). */
export const MAX_SCRIPT_TEXT_BYTES = 1024 * 1024;

/** @brief `KMaspPerfMaxFrames`: the hard cap on one perf window's frames. */
export const PERF_MAX_FRAMES = 240;

/** @brief `KMaspPerfMaxWarmupFrames`: the hard cap on `warmupFrames` of one perf window. */
export const PERF_MAX_WARMUP_FRAMES = 60;

/** @brief `KMaspPerfMaxTopK`: the hard cap on one Top-K table of a perf report. */
export const PERF_MAX_TOP_K = 50;

/** @brief `KMaspPerfMaxOutputPathBytes`: the cap on one `outputPath`, in UTF-8 bytes. */
export const PERF_MAX_OUTPUT_PATH_BYTES = 1024;

/** @brief An error carrying the `EMaspStatusType` the server answered with. */
export class MaspStatusError extends Error {
  constructor(status, messageType, detail) {
    const statusName = StatusName[status] ?? `Status(${status})`;
    const typeName = MessageTypeName[messageType] ?? `Type(${messageType})`;
    super(`MASP ${typeName} failed: ${statusName}${detail ? ` (${detail})` : ''}`);
    this.name = 'MaspStatusError';
    this.status = status;
    this.messageType = messageType;
  }
}

/** @brief A transport-level failure (socket closed / timed out / malformed frame). */
export class MaspTransportError extends Error {
  constructor(message) {
    super(message);
    this.name = 'MaspTransportError';
  }
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Little-endian payload writer / reader (the JS mirror of FMaspWriter / FMaspReader)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/** @brief Appends little-endian fields to a list of buffers. */
export class PayloadWriter {
  constructor() {
    this.chunks = [];
    this.length = 0;
  }

  _push(buffer) {
    this.chunks.push(buffer);
    this.length += buffer.length;
    return this;
  }

  u8(value) {
    const b = Buffer.alloc(1);
    b.writeUInt8(value & 0xff, 0);
    return this._push(b);
  }

  u16(value) {
    const b = Buffer.alloc(2);
    b.writeUInt16LE(value & 0xffff, 0);
    return this._push(b);
  }

  u32(value) {
    const b = Buffer.alloc(4);
    b.writeUInt32LE(value >>> 0, 0);
    return this._push(b);
  }

  i32(value) {
    const b = Buffer.alloc(4);
    b.writeInt32LE(value | 0, 0);
    return this._push(b);
  }

  u64(value) {
    const b = Buffer.alloc(8);
    b.writeBigUInt64LE(BigInt(value), 0);
    return this._push(b);
  }

  f32(value) {
    const b = Buffer.alloc(4);
    b.writeFloatLE(Number(value), 0);
    return this._push(b);
  }

  raw(buffer) {
    if (buffer && buffer.length > 0) {
      this._push(Buffer.from(buffer));
    }
    return this;
  }

  utf8(text) {
    return this.raw(Buffer.from(String(text), 'utf8'));
  }

  toBuffer() {
    return this.chunks.length === 1 ? this.chunks[0] : Buffer.concat(this.chunks, this.length);
  }
}

/** @brief Bounds-checked little-endian reader (a malformed reply is an exception, never a read past). */
export class PayloadReader {
  constructor(buffer) {
    this.buffer = buffer;
    this.cursor = 0;
  }

  get remaining() {
    return this.buffer.length - this.cursor;
  }

  _take(size) {
    if (this.remaining < size) {
      throw new MaspTransportError(
        `MASP payload truncated: need ${size} bytes at ${this.cursor}, have ${this.remaining}`,
      );
    }
    const slice = this.buffer.subarray(this.cursor, this.cursor + size);
    this.cursor += size;
    return slice;
  }

  u8() {
    return this._take(1).readUInt8(0);
  }

  u16() {
    return this._take(2).readUInt16LE(0);
  }

  u32() {
    return this._take(4).readUInt32LE(0);
  }

  i32() {
    return this._take(4).readInt32LE(0);
  }

  u64() {
    return this._take(8).readBigUInt64LE(0);
  }

  f32() {
    return this._take(4).readFloatLE(0);
  }

  raw(size) {
    return this._take(size);
  }
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Frame encode / decode
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/** @brief Serializes one 28-byte header exactly like `MaspEncodeHeader`. */
export function encodeHeader({ messageType, requestId = 0n, sessionId = 0n, payloadBytes = 0 }) {
  const header = Buffer.alloc(HEADER_BYTES);
  header.writeUInt32LE(MAGIC, 0);
  header.writeUInt16LE(PROTOCOL_VERSION, 4);
  header.writeUInt16LE(messageType & 0xffff, 6);
  header.writeUInt32LE(payloadBytes >>> 0, 8);
  header.writeBigUInt64LE(BigInt(requestId), 12);
  header.writeBigUInt64LE(BigInt(sessionId), 20);
  return header;
}

/** @brief Decodes one 28-byte header exactly like `MaspDecodeHeader`. */
export function decodeHeader(buffer) {
  if (buffer.length < HEADER_BYTES) {
    throw new MaspTransportError('MASP header truncated');
  }
  return {
    magic: buffer.readUInt32LE(0),
    version: buffer.readUInt16LE(4),
    messageType: buffer.readUInt16LE(6),
    payloadBytes: buffer.readUInt32LE(8),
    requestId: buffer.readBigUInt64LE(12),
    sessionId: buffer.readBigUInt64LE(20),
  };
}

/** @brief Builds one COMPLETE frame (header + payload). */
export function encodeFrame(messageType, requestId, sessionId, payload) {
  const body = payload ?? Buffer.alloc(0);
  return Buffer.concat([encodeHeader({
    messageType,
    requestId,
    sessionId,
    payloadBytes: body.length,
  }), body]);
}

/** @brief Parses one `GenericResponse` payload (WITHOUT the frame header). */
export function decodeGenericResponse(payload) {
  const reader = new PayloadReader(payload);
  const status = reader.u16();
  const opType = reader.u16();
  const worldEpoch = reader.u64();
  const revision = reader.u64();
  const bodyBytes = reader.u32();
  if (reader.remaining < bodyBytes) {
    throw new MaspTransportError('MASP GenericResponse body truncated');
  }
  return { status, opType, worldEpoch, revision, body: reader.raw(bodyBytes) };
}

/**
 * @brief Parses one `WorldDeltaEvent (0x9000)` payload (WITHOUT the frame header).
 *
 * The frozen shape is `[u64 worldEpoch][u32 changedCellCount][count * (i32 cx, i32 cz, u64 rev)]`.
 * A pure entity edit legitimately carries `changedCells: []`: the epoch still advanced, so a client
 * knows to re-read `EntityListReq` without being told which terrain cell moved.
 *
 * @param {Buffer} payload The frame payload.
 * @returns {{worldEpoch: bigint, changedCells: Array<{cx: number, cz: number, revision: bigint}>}}
 * @throws {MaspTransportError} On a truncated cell list (never a silent partial read).
 */
export function decodeWorldDeltaEvent(payload) {
  const reader = new PayloadReader(payload);
  const worldEpoch = reader.u64();
  const changedCellCount = reader.u32();
  if (reader.remaining < changedCellCount * CHANGED_CELL_RECORD_BYTES) {
    throw new MaspTransportError(
      `MASP WorldDeltaEvent truncated: ${changedCellCount} cells need ` +
        `${changedCellCount * CHANGED_CELL_RECORD_BYTES} bytes, have ${reader.remaining}`,
    );
  }
  const changedCells = [];
  for (let index = 0; index < changedCellCount; index += 1) {
    changedCells.push({ cx: reader.i32(), cz: reader.i32(), revision: reader.u64() });
  }
  return { worldEpoch, changedCells };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M-F1 payload helpers (the JS mirror of `MaspWriteText16` / `MaspReadText16` and friends)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/**
 * @brief Appends `[u16 byteLength][utf8 bytes]`, truncated to `capBytes` exactly like
 *        `MaspWriteText16` + the caller's `substr(0, KMaspMax*Bytes)` does.
 * @param {PayloadWriter} writer
 * @param {*} value Anything stringifiable (`null` / `undefined` become the empty string).
 * @param {number} [capBytes=MAX_TEXT16_BYTES] The per-field cap from `MaspProtocol.h`.
 * @returns {number} The number of bytes actually written.
 */
export function writeText16(writer, value, capBytes = MAX_TEXT16_BYTES) {
  const cap = Math.min(capBytes, MAX_TEXT16_BYTES);
  let bytes = Buffer.from(String(value ?? ''), 'utf8');
  if (bytes.length > cap) {
    bytes = bytes.subarray(0, cap);
  }
  writer.u16(bytes.length).raw(bytes);
  return bytes.length;
}

/**
 * @brief Reads one `[u16 byteLength][utf8 bytes]` field (a truncated payload throws).
 * @param {PayloadReader} reader
 * @returns {string}
 */
export function readText16(reader) {
  return reader.raw(reader.u16()).toString('utf8');
}

/**
 * @brief Coerces a caller-supplied `uint64` to a `BigInt` without silent precision loss.
 *
 * `number` is accepted for convenience (it must be a non-negative integer); anything above
 * `Number.MAX_SAFE_INTEGER` should be passed as a decimal string or a `BigInt`.
 *
 * @param {*} value
 * @param {string} [field='value'] Field name used in the error message.
 * @returns {bigint}
 */
export function toU64(value, field = 'value') {
  if (typeof value === 'bigint') {
    if (value < 0n) {
      throw new RangeError(`MASP ${field}: uint64 must be non-negative (got ${value})`);
    }
    return value;
  }
  if (typeof value === 'number') {
    if (!Number.isInteger(value) || value < 0) {
      throw new RangeError(`MASP ${field}: expected a non-negative integer (got ${value})`);
    }
    return BigInt(value);
  }
  if (typeof value === 'string' && value.trim().length > 0) {
    try {
      const parsed = BigInt(value.trim());
      if (parsed < 0n) {
        throw new RangeError(`MASP ${field}: uint64 must be non-negative (got ${value})`);
      }
      return parsed;
    } catch (error) {
      if (error instanceof RangeError && error.message.startsWith('MASP ')) {
        throw error;
      }
      throw new RangeError(`MASP ${field}: "${value}" is not a uint64`);
    }
  }
  return 0n;
}

/** @brief Appends three `f32` values, defaulting each missing axis to `fallback`. */
function writeVec3(writer, values, fallback) {
  const vector = values && typeof values.length === 'number' ? values : null;
  for (let axis = 0; axis < 3; axis += 1) {
    writer.f32(vector?.[axis] ?? fallback);
  }
}

/**
 * @brief Resolves a staging action from an ordinal OR one of the four documented names.
 * @param {number|string} action `0..3`, or `'PreviewOn'` / `'preview_on'` / `'merge'` / `'discard'`.
 * @returns {number}
 */
export function stagingActionFrom(action) {
  if (typeof action === 'number') {
    if (!Number.isInteger(action) || action < StagingActionType.PreviewOn || action > StagingActionType.Discard) {
      throw new RangeError(`MASP stagingAction: ${action} is not a valid EMaspStagingActionType`);
    }
    return action;
  }
  const normalized = String(action ?? '')
    .replace(/[^a-z0-9]/gi, '')
    .toLowerCase();
  for (const [name, ordinal] of Object.entries(StagingActionType)) {
    if (name.toLowerCase() === normalized) {
      return ordinal;
    }
  }
  throw new RangeError(
    `MASP stagingAction: "${action}" is not one of ${Object.keys(StagingActionType).join(', ')}`,
  );
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M-F2 payload helpers (the JS mirror of the `0x0061..0x0065` codec helpers)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/**
 * @brief Resolves a play action from an ordinal OR one of the four documented names.
 * @param {number|string} action `0..3`, or `'EnterPlay'` / `'enter_play'` / `'step'` / `'query'`.
 * @returns {number}
 */
export function playActionFrom(action) {
  if (typeof action === 'number') {
    if (!Number.isInteger(action) || action < PlayActionType.EnterPlay || action > PlayActionType.QueryState) {
      throw new RangeError(`MASP playAction: ${action} is not a valid EMaspPlayActionType`);
    }
    return action;
  }
  const normalized = String(action ?? '')
    .replace(/[^a-z0-9]/gi, '')
    .toLowerCase();
  if (normalized === 'play' || normalized === 'enter') {
    return PlayActionType.EnterPlay;
  }
  if (normalized === 'stop' || normalized === 'exit') {
    return PlayActionType.ExitPlay;
  }
  if (normalized === 'step' || normalized === 'stepframes') {
    return PlayActionType.StepFrames;
  }
  if (normalized === 'query' || normalized === 'querystate' || normalized === 'state') {
    return PlayActionType.QueryState;
  }
  for (const [name, ordinal] of Object.entries(PlayActionType)) {
    if (name.toLowerCase() === normalized) {
      return ordinal;
    }
  }
  throw new RangeError(
    `MASP playAction: "${action}" is not one of ${Object.keys(PlayActionType).join(', ')}`,
  );
}

/**
 * @brief Resolves a script mode from an ordinal OR one of the two documented names.
 * @param {number|string} mode `0..1`, or `'ExecString'` / `'exec_string'` / `'reload'`.
 * @returns {number}
 */
export function scriptModeFrom(mode) {
  if (typeof mode === 'number') {
    if (!Number.isInteger(mode) || mode < ScriptModeType.ExecString || mode > ScriptModeType.ReloadFile) {
      throw new RangeError(`MASP scriptMode: ${mode} is not a valid EMaspScriptModeType`);
    }
    return mode;
  }
  const normalized = String(mode ?? '')
    .replace(/[^a-z0-9]/gi, '')
    .toLowerCase();
  if (normalized === 'exec' || normalized === 'execstring' || normalized === 'string' || normalized === '') {
    return ScriptModeType.ExecString;
  }
  if (normalized === 'reload' || normalized === 'reloadfile' || normalized === 'file') {
    return ScriptModeType.ReloadFile;
  }
  for (const [name, ordinal] of Object.entries(ScriptModeType)) {
    if (name.toLowerCase() === normalized) {
      return ordinal;
    }
  }
  throw new RangeError(
    `MASP scriptMode: "${mode}" is not one of ${Object.keys(ScriptModeType).join(', ')}`,
  );
}

/**
 * @brief Resolves one input event type from an ordinal OR one of the six documented names.
 *
 * The set is deliberately NOT an ordinal RANGE (`CharInput = 3` is not injectable), so an out-of-set id
 * is rejected here exactly like `MaspIsValidInputEvent` rejects it on the server.
 *
 * @param {number|string} eventType `1,2,4,5,6,7`, or `'KeyDown'` / `'key_down'` / `'mousemove'` / ...
 * @returns {number}
 */
export function inputEventFrom(eventType) {
  const valid = new Set(Object.values(InputEventType));
  if (typeof eventType === 'number') {
    if (!valid.has(eventType)) {
      throw new RangeError(`MASP inputEvent: ${eventType} is not a valid EMaspInputEventType ordinal`);
    }
    return eventType;
  }
  const normalized = String(eventType ?? '')
    .replace(/[^a-z0-9]/gi, '')
    .toLowerCase();
  for (const [name, ordinal] of Object.entries(InputEventType)) {
    if (name.toLowerCase() === normalized) {
      return ordinal;
    }
  }
  throw new RangeError(
    `MASP inputEvent: "${eventType}" is not one of ${Object.keys(InputEventType).join(', ')}`,
  );
}

/**
 * @brief Appends the `[u32 jsonLen][utf8 json]` reply/request envelope every JSON op uses.
 * @param {PayloadWriter} writer
 * @param {string|object} value A JSON document string, or an object to serialize.
 * @returns {number} The byte length written.
 */
export function writeJsonReply(writer, value) {
  const json = typeof value === 'string' ? value : JSON.stringify(value ?? {});
  const bytes = Buffer.from(json, 'utf8');
  writer.u32(bytes.length).raw(bytes);
  return bytes.length;
}

/**
 * @brief Reads one `[u32 jsonLen][utf8 json]` envelope and parses it.
 * @param {PayloadReader} reader
 * @returns {*} The parsed document (`{}` when the server answered an empty / non-JSON body).
 */
export function readJsonReply(reader) {
  const bytes = reader.u32();
  const text = reader.raw(bytes).toString('utf8');
  if (text.length === 0) {
    return {};
  }
  try {
    return JSON.parse(text);
  } catch (error) {
    throw new MaspTransportError(`MASP JSON reply is not valid JSON: ${error.message} (${text.slice(0, 200)})`);
  }
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// MaspSession -- one multiplexed connection
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/**
 * @brief One `MASP/1` connection with arbitrary request pipelining.
 *
 * Usage:
 * ```js
 * const session = await MaspSession.connect({ port: 19900, name: 'claude' });
 * const [summary, sample] = await Promise.all([session.sceneSummary(), session.terrainSample([{ x: 0, z: 0 }])]);
 * session.close();
 * ```
 */
export class MaspSession {
  /**
   * @param {object} options
   * @param {string} [options.host='127.0.0.1']
   * @param {number} options.port
   * @param {string} [options.name='maho-agent']
   * @param {string} [options.token='']
   * @param {number} [options.connectTimeoutMs=5000]
   * @param {number} [options.requestTimeoutMs=30000]
   */
  constructor(options) {
    this.host = options.host ?? '127.0.0.1';
    this.port = options.port;
    this.name = options.name ?? 'maho-agent';
    this.token = options.token ?? '';
    this.connectTimeoutMs = options.connectTimeoutMs ?? 5000;
    this.requestTimeoutMs = options.requestTimeoutMs ?? 30000;

    this.sessionId = 0;
    this.hello = null;
    this.closed = false;
    this.pending = new Map();
    this.nextRequestId = 1n;
    this.accumulator = Buffer.alloc(0);
    this.socket = null;
    this.eventListeners = new Set();
    this.worldDeltaListeners = new Set();
    this.closeListeners = new Set();
    /** @type {{worldEpoch: bigint, changedCells: Array<{cx:number,cz:number,revision:bigint}>}|null} */
    this.lastWorldDelta = null;
  }

  /**
   * @brief Connects, performs the `HelloRequest` handshake and resolves with the live session.
   * @returns {Promise<MaspSession>}
   */
  static async connect(options) {
    const session = new MaspSession(options);
    await session._open();
    session.hello = await session.helloHandshake();
    return session;
  }

  _open() {
    return new Promise((resolve, reject) => {
      const socket = net.createConnection({ host: this.host, port: this.port });
      socket.setNoDelay(true);
      this.socket = socket;

      const connectTimer = setTimeout(() => {
        socket.destroy();
        reject(new MaspTransportError(`MASP connect to ${this.host}:${this.port} timed out`));
      }, this.connectTimeoutMs);

      socket.once('connect', () => {
        clearTimeout(connectTimer);
        resolve();
      });
      socket.on('data', (chunk) => this._onData(chunk));
      socket.on('error', (error) => {
        clearTimeout(connectTimer);
        reject(new MaspTransportError(`MASP socket error: ${error.message}`));
      });
      socket.on('close', () => this._onClose());
    });
  }

  _onClose() {
    if (this.closed) {
      return;
    }
    this.closed = true;
    for (const [, entry] of this.pending) {
      clearTimeout(entry.timer);
      entry.reject(new MaspTransportError('MASP connection closed before the reply arrived'));
    }
    this.pending.clear();
    for (const listener of this.closeListeners) {
      try {
        listener();
      } catch {
        // A listener must never break the transport's own bookkeeping.
      }
    }
  }

  _onData(chunk) {
    this.accumulator =
      this.accumulator.length === 0 ? chunk : Buffer.concat([this.accumulator, chunk]);

    while (this.accumulator.length >= HEADER_BYTES) {
      const header = decodeHeader(this.accumulator);
      if (header.magic !== MAGIC) {
        this.socket?.destroy();
        this._onClose();
        return;
      }
      if (header.payloadBytes > MAX_PAYLOAD_BYTES) {
        this.socket?.destroy();
        this._onClose();
        return;
      }
      const frameBytes = HEADER_BYTES + header.payloadBytes;
      if (this.accumulator.length < frameBytes) {
        return;
      }
      const payload = this.accumulator.subarray(HEADER_BYTES, frameBytes);
      this.accumulator = this.accumulator.subarray(frameBytes);
      this._dispatch(header, Buffer.from(payload));
    }
  }

  _dispatch(header, payload) {
    if (header.messageType === MessageType.WorldDeltaEvent) {
      // An event is NOT a reply: it carries `RequestId == 0` and must never be matched against the
      // pending table (doing so would either drop it or mis-resolve an unrelated request).
      const event = {
        sessionId: header.sessionId,
        messageType: header.messageType,
        payload,
        worldEpoch: 0n,
        changedCells: [],
      };
      try {
        const decoded = decodeWorldDeltaEvent(payload);
        event.worldEpoch = decoded.worldEpoch;
        event.changedCells = decoded.changedCells;
      } catch {
        // A malformed broadcast must never break the read loop; `payload` stays available as raw bytes.
        event.decodeError = true;
      }
      this.lastWorldDelta = { worldEpoch: event.worldEpoch, changedCells: event.changedCells };
      for (const listener of this.worldDeltaListeners) {
        try {
          listener(event);
        } catch {
          // Never let a subscriber break the read loop.
        }
      }
      for (const listener of this.eventListeners) {
        try {
          listener(event);
        } catch {
          // Never let a subscriber break the read loop.
        }
      }
      return;
    }
    const entry = this.pending.get(header.requestId);
    if (entry === undefined) {
      return;
    }
    this.pending.delete(header.requestId);
    clearTimeout(entry.timer);
    try {
      if (header.messageType === MessageType.GenericResponse) {
        entry.resolve({
          ...decodeGenericResponse(payload),
          messageType: header.messageType,
          sessionId: header.sessionId,
        });
      } else {
        // `HelloResponse` is its OWN envelope (24 bytes of session / world shape), NOT a
        // `GenericResponse`: decoding it as one would read the trailing `heightScale` float as a body
        // length. Every non-generic reply is therefore handed over verbatim.
        entry.resolve({
          status: StatusType.Ok,
          opType: header.messageType,
          worldEpoch: 0n,
          revision: 0n,
          body: payload,
          messageType: header.messageType,
          sessionId: header.sessionId,
        });
      }
    } catch (error) {
      entry.reject(error);
    }
  }

  /** @brief Sends one raw request and resolves with the decoded `GenericResponse`. */
  request(messageType, payload = Buffer.alloc(0), { timeoutMs } = {}) {
    if (this.closed) {
      return Promise.reject(new MaspTransportError('MASP session is closed'));
    }
    const requestId = this.nextRequestId++;
    const frame = encodeFrame(messageType, requestId, 0n, payload);
    return new Promise((resolve, reject) => {
      const effectiveTimeout = timeoutMs ?? this.requestTimeoutMs;
      const timer = setTimeout(() => {
        this.pending.delete(requestId);
        reject(new MaspTransportError(
          `MASP ${MessageTypeName[messageType] ?? messageType} #${requestId} timed out after ${effectiveTimeout} ms`,
        ));
      }, effectiveTimeout);
      if (typeof timer.unref === 'function') {
        timer.unref();
      }
      this.pending.set(requestId, { resolve, reject, timer, messageType });
      this.socket.write(frame);
    });
  }

  /** @brief Like `request`, but throws `MaspStatusError` unless the server answered `Ok`. */
  async call(messageType, payload = Buffer.alloc(0), options = {}) {
    const response = await this.request(messageType, payload, options);
    if (response.status !== StatusType.Ok) {
      throw new MaspStatusError(response.status, messageType);
    }
    return response;
  }

  close() {
    if (this.socket) {
      this.socket.end();
      this.socket.destroy();
    }
    this._onClose();
  }

  onEvent(listener) {
    this.eventListeners.add(listener);
    return () => this.eventListeners.delete(listener);
  }

  /**
   * @brief Subscribes to the decoded `WorldDeltaEvent (0x9000)` broadcast.
   *
   * The listener receives `{ sessionId, messageType, worldEpoch, changedCells, payload }`, where
   * `changedCells` is `[{ cx, cz, revision }]` and `revision` is a `BigInt`. A pure entity edit
   * legitimately yields `changedCells: []` -- the epoch is the "something changed, re-read" signal.
   *
   * @param {(event: {worldEpoch: bigint, changedCells: Array<{cx:number,cz:number,revision:bigint}>, sessionId: bigint, payload: Buffer}) => void} listener
   * @returns {() => void} The unsubscribe function.
   */
  onWorldDelta(listener) {
    this.worldDeltaListeners.add(listener);
    return () => {
      this.worldDeltaListeners.delete(listener);
    };
  }

  onClose(listener) {
    this.closeListeners.add(listener);
    return () => this.closeListeners.delete(listener);
  }

  // ── Handshake + keep-alive ───────────────────────────────────────────────────────────────────

  /** @brief `HelloRequest` -> `HelloResponse`; fills `this.sessionId` / `this.hello`. */
  async helloHandshake() {
    const nameBytes = Buffer.from(this.name, 'utf8');
    const tokenBytes = Buffer.from(this.token, 'utf8');
    const writer = new PayloadWriter();
    writer.u32(PROTOCOL_VERSION);
    writer.u16(nameBytes.length).raw(nameBytes);
    writer.u16(tokenBytes.length).raw(tokenBytes);

    const response = await this.call(MessageType.HelloRequest, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    const status = reader.u16();
    reader.u16(); // padding
    const sessionId = reader.u32();
    const terrainResolution = reader.u32();
    const cellTexels = reader.u32();
    const worldSizeX = reader.f32();
    const worldSizeZ = reader.f32();
    const heightScale = reader.f32();
    if (status !== StatusType.Ok) {
      throw new MaspStatusError(status, MessageType.HelloRequest);
    }
    this.sessionId = sessionId;
    return { sessionId, terrainResolution, cellTexels, worldSizeX, worldSizeZ, heightScale };
  }

  /** @brief `PingRequest`: the reply body echoes the token (round-trip integrity probe). */
  async ping(token = 'ping') {
    const body = Buffer.from(String(token), 'utf8');
    const response = await this.call(MessageType.PingRequest, body);
    return response.body.toString('utf8');
  }

  // ── Spatial leases ───────────────────────────────────────────────────────────────────────────

  /** @brief Claims `cells` (`[{cx, cz}]`) for `ttlMs` in `Additive` or `Exclusive` mode. */
  async acquireLease({ cells, mode = LeaseMode.Additive, ttlMs = 30000 }) {
    const writer = new PayloadWriter();
    writer.u8(mode).u8(0).u16(cells.length).u32(ttlMs);
    for (const cell of cells) {
      writer.i32(cell.cx).i32(cell.cz);
    }
    const response = await this.call(MessageType.LeaseAcquireRequest, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return { cellCount: reader.remaining >= 4 ? reader.u32() : cells.length };
  }

  /** @brief Releases the given cells (a lease the session does not hold is simply ignored). */
  async releaseLease(cells) {
    const writer = new PayloadWriter();
    writer.u16(cells.length).u16(0);
    for (const cell of cells) {
      writer.i32(cell.cx).i32(cell.cz);
    }
    const response = await this.call(MessageType.LeaseReleaseRequest, writer.toBuffer());
    return { released: response.body.length >= 4 ? new PayloadReader(response.body).u32() : 0 };
  }

  /** @brief The live lease table. */
  async queryLeases() {
    const response = await this.call(MessageType.LeaseQueryRequest, Buffer.alloc(0));
    const reader = new PayloadReader(response.body);
    const count = reader.u32();
    const leases = [];
    for (let index = 0; index < count; index += 1) {
      leases.push({
        sessionId: reader.u32(),
        mode: reader.u8(),
        padding: reader.u8(),
        cellCount: reader.u16(),
        expireMs: Number(reader.u64()),
        cells: [],
      });
    }
    for (const lease of leases) {
      for (let index = 0; index < lease.cellCount; index += 1) {
        lease.cells.push({ cx: reader.i32(), cz: reader.i32() });
      }
    }
    return { leases };
  }

  // ── Terrain ──────────────────────────────────────────────────────────────────────────────────

  /**
   * @brief `TerrainBrushDeltaReq`: an additive brush over a texel rectangle.
   * @param {object} options
   * @param {number} options.offsetX
   * @param {number} options.offsetZ
   * @param {number} options.width
   * @param {number} options.height
   * @param {number|number[]|Float32Array} options.deltas A scalar, or `width * height` values.
   * @param {Uint8Array|null} [options.splats] Optional `width * height * 8` ecology weights.
   */
  async terrainBrushDelta({ offsetX, offsetZ, width, height, deltas, splats = null }) {
    const texels = width * height;
    const values = typeof deltas === 'number'
      ? new Float32Array(texels).fill(deltas)
      : deltas.length === texels
        ? Float32Array.from(deltas)
        : (() => { throw new RangeError(`terrainBrushDelta: expected ${texels} deltas`); })();

    const writer = new PayloadWriter();
    writer.u32(offsetX).u32(offsetZ).u32(width).u32(height);
    writer.u8(splats ? 1 : 0).u8(0).u8(0).u8(0);
    writer.raw(Buffer.from(values.buffer, values.byteOffset, values.byteLength));
    if (splats) {
      writer.raw(Buffer.from(splats.buffer, splats.byteOffset, splats.byteLength));
    }
    const response = await this.call(MessageType.TerrainBrushDeltaReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return {
      texels: reader.remaining >= 4 ? reader.u32() : texels,
      revision: reader.remaining >= 8 ? reader.u64() : response.revision,
    };
  }

  /** @brief `TerrainSetHeightReq`: an OCC-guarded overwrite (`expectedRevision === 0n` forces). */
  async terrainSetHeight({ expectedRevision = 0n, offsetX, offsetZ, width, height, heights }) {
    const texels = width * height;
    const values = typeof heights === 'number'
      ? new Float32Array(texels).fill(heights)
      : heights.length === texels
        ? Float32Array.from(heights)
        : (() => { throw new RangeError(`terrainSetHeight: expected ${texels} heights`); })();

    const writer = new PayloadWriter();
    writer.u64(expectedRevision).u32(offsetX).u32(offsetZ).u32(width).u32(height);
    writer.raw(Buffer.from(values.buffer, values.byteOffset, values.byteLength));
    const response = await this.call(MessageType.TerrainSetHeightReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return {
      texels: reader.remaining >= 4 ? reader.u32() : texels,
      revision: reader.remaining >= 8 ? reader.u64() : response.revision,
    };
  }

  /** @brief `TerrainSampleReq`: lock-free parallel read of `points` (`[{x, z}]`). */
  async terrainSample(points) {
    const writer = new PayloadWriter();
    writer.u32(points.length);
    for (const point of points) {
      writer.f32(point.x).f32(point.z);
    }
    const response = await this.call(MessageType.TerrainSampleReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    const samples = [];
    for (let index = 0; index < points.length; index += 1) {
      samples.push({
        height: reader.f32(),
        normal: [reader.f32(), reader.f32(), reader.f32()],
        x: points[index].x,
        z: points[index].z,
      });
    }
    return samples;
  }

  // ── ECS ──────────────────────────────────────────────────────────────────────────────────────

  /** @brief `EntityBatchCreateReq`. Each record: `{position,[rotation],[scale],meshId,[color]}`. */
  async entityBatchCreate(records) {
    const writer = new PayloadWriter();
    writer.u32(records.length);
    for (const record of records) {
      const position = record.position ?? [0, 0, 0];
      const rotation = record.rotation ?? [0, 0, 0];
      const scale = record.scale ?? [1, 1, 1];
      const color = record.color ?? [1, 1, 1, 1];
      for (let axis = 0; axis < 3; axis += 1) writer.f32(position[axis] ?? 0);
      for (let axis = 0; axis < 3; axis += 1) writer.f32(rotation[axis] ?? 0);
      for (let axis = 0; axis < 3; axis += 1) writer.f32(scale[axis] ?? 1);
      writer.u32(record.meshId ?? 0);
      for (let channel = 0; channel < 4; channel += 1) writer.f32(color[channel] ?? 1);
    }
    const response = await this.call(MessageType.EntityBatchCreateReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    const count = reader.u32();
    const handles = [];
    for (let index = 0; index < count; index += 1) {
      handles.push({ index: reader.u32(), generation: reader.u32() });
    }
    return { count, handles };
  }

  /** @brief `EntityBatchPatchReq`: OCC-guarded transform / colour writes. */
  async entityBatchPatch(records) {
    const writer = new PayloadWriter();
    writer.u32(records.length);
    for (const record of records) {
      const position = record.position ?? [0, 0, 0];
      const color = record.color ?? [1, 1, 1, 1];
      writer.u32(record.index ?? 0).u32(record.generation ?? 0).u64(record.expectedRevision ?? 0n);
      for (let axis = 0; axis < 3; axis += 1) writer.f32(position[axis] ?? 0);
      for (let channel = 0; channel < 4; channel += 1) writer.f32(color[channel] ?? 1);
    }
    const response = await this.call(MessageType.EntityBatchPatchReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return { count: reader.remaining >= 4 ? reader.u32() : records.length, revision: response.revision };
  }

  /** @brief `EntityBatchDestroyReq`. */
  async entityBatchDestroy(handles) {
    const writer = new PayloadWriter();
    writer.u32(handles.length);
    for (const handle of handles) {
      writer.u32(handle.index ?? 0).u32(handle.generation ?? 0);
    }
    const response = await this.call(MessageType.EntityBatchDestroyReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return { count: reader.remaining >= 4 ? reader.u32() : handles.length };
  }

  /** @brief `SceneSummaryReq`. */
  async sceneSummary() {
    const response = await this.call(MessageType.SceneSummaryReq, Buffer.alloc(0));
    const reader = new PayloadReader(response.body);
    return {
      entityCount: reader.u32(),
      activeSessions: reader.u32(),
      worldEpoch: reader.u64(),
      hasPendingDirtyRegions: reader.u32() !== 0,
      activeLeases: reader.u32(),
    };
  }

  // ══════════════════════════════════════════════════════════════════════════════════════════════
  // M-F1: staging (0x0013..0x0015) -- build something without touching the world yet
  // ══════════════════════════════════════════════════════════════════════════════════════════════

  /**
   * @brief `StagingBeginReq (0x0013)`: opens a staging scope owned by THIS session.
   *
   * Wire: `[u16 labelLen][utf8 label]` -> reply `[u32 stagingId]`. Every entity this session creates
   * afterwards is registered into the scope and stays out of the dirty set until `Merge`.
   *
   * @param {object} [options]
   * @param {string} [options.label=''] Human-readable label (truncated to 256 UTF-8 bytes).
   * @returns {Promise<{stagingId: number, worldEpoch: bigint}>}
   */
  async stagingBegin({ label = '' } = {}) {
    const writer = new PayloadWriter();
    writeText16(writer, label, MAX_STAGING_LABEL_BYTES);
    const response = await this.call(MessageType.StagingBeginReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return { stagingId: reader.u32(), worldEpoch: response.worldEpoch };
  }

  /**
   * @brief `StagingActionReq (0x0014)`: preview on / off, merge (publish) or discard (destroy).
   *
   * Wire: `[u32 stagingId][u8 actionType][u8 pad[3]]`
   * -> reply `[u32 stagingId][u8 statusType][u8 previewVisible][u16 affectedEntityCount]`.
   *
   * @param {object} options
   * @param {number} options.stagingId
   * @param {number|string} [options.action=StagingActionType.PreviewOn] Ordinal or name.
   * @returns {Promise<{stagingId:number,statusType:number,statusName:string,previewVisible:boolean,affectedEntityCount:number,worldEpoch:bigint}>}
   */
  async stagingAction({ stagingId = 0, action = StagingActionType.PreviewOn } = {}) {
    const actionType = stagingActionFrom(action);
    const writer = new PayloadWriter();
    writer.u32(stagingId >>> 0).u8(actionType).u8(0).u8(0).u8(0);
    const response = await this.call(MessageType.StagingActionReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    const id = reader.u32();
    const statusType = reader.u8();
    const previewVisible = reader.u8() !== 0;
    const affectedEntityCount = reader.u16();
    return {
      stagingId: id,
      statusType,
      statusName: StagingStatusName[statusType] ?? `Status(${statusType})`,
      previewVisible,
      affectedEntityCount,
      worldEpoch: response.worldEpoch,
    };
  }

  /**
   * @brief `StagingListReq (0x0015)`: the whole staging table.
   *
   * Reply: `[u32 count][count * (u32 stagingId, u32 ownerSessionId, u8 statusType, u8 previewVisible,
   * u16 labelLen, utf8 label, u32 entityCount)]`.
   *
   * @returns {Promise<{count:number, stagings:Array<object>, worldEpoch:bigint}>}
   */
  async stagingList() {
    const response = await this.call(MessageType.StagingListReq, Buffer.alloc(0));
    const reader = new PayloadReader(response.body);
    const count = reader.u32();
    const stagings = [];
    for (let index = 0; index < count; index += 1) {
      const stagingId = reader.u32();
      const ownerSessionId = reader.u32();
      const statusType = reader.u8();
      const previewVisible = reader.u8() !== 0;
      const label = readText16(reader);
      const entityCount = reader.u32();
      stagings.push({
        stagingId,
        ownerSessionId,
        statusType,
        statusName: StagingStatusName[statusType] ?? `Status(${statusType})`,
        previewVisible,
        label,
        entityCount,
      });
    }
    return { count, stagings, worldEpoch: response.worldEpoch };
  }

  // ══════════════════════════════════════════════════════════════════════════════════════════════
  // M-F1: prefab spawn (0x0034) / reflected component patch (0x0035) / paged entity list (0x0036)
  // ══════════════════════════════════════════════════════════════════════════════════════════════

  /**
   * @brief `EntityBatchSpawnPrefabReq (0x0034)`: instances real prefab hierarchies by stable guid.
   *
   * Wire: `[u32 count][count * FMaspPrefabSpawnRecord (52 B)]` where one record is
   * `[u64 guidHigh][u64 guidLow][f32 pos[3]][f32 rot[3]][f32 scale[3]]`.
   * Reply: `[u32 count][count * (u32 index, u32 generation)]`.
   *
   * @param {Array<{guidHigh:*,guidLow:*,position:number[],rotation?:number[],scale?:number[]}>} records
   * @returns {Promise<{count:number, handles:Array<{index:number,generation:number}>, worldEpoch:bigint}>}
   */
  async entityBatchSpawnPrefab(records) {
    const list = records ?? [];
    const writer = new PayloadWriter();
    writer.u32(list.length);
    for (const record of list) {
      writer.u64(toU64(record.guidHigh, 'guidHigh'));
      writer.u64(toU64(record.guidLow, 'guidLow'));
      writeVec3(writer, record.position, 0);
      writeVec3(writer, record.rotation, 0);
      writeVec3(writer, record.scale, 1);
    }
    const response = await this.call(MessageType.EntityBatchSpawnPrefabReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    const count = reader.u32();
    const handles = [];
    for (let index = 0; index < count; index += 1) {
      handles.push({ index: reader.u32(), generation: reader.u32() });
    }
    return { count, handles, worldEpoch: response.worldEpoch };
  }

  /**
   * @brief `EntityComponentPatchJsonReq (0x0035)`: an OCC-guarded reflected JSON delta patch.
   *
   * Wire: `[u32 index][u32 generation][u64 expectedRev][u16 compNameLen][utf8 compName]`
   *       `[u32 jsonLen][utf8 patchJson]`.
   * Reply: `[u32 index][u32 generation][u64 newRevision]`.
   *
   * @param {object} options
   * @param {number} options.index
   * @param {number} options.generation
   * @param {bigint|number|string} [options.expectedRevision=0n] `0` forces.
   * @param {string} options.componentName e.g. `'FTransformComponent'`.
   * @param {string|object} options.patchJson A JSON document string, or an object to serialize.
   * @returns {Promise<{index:number,generation:number,newRevision:bigint,worldEpoch:bigint}>}
   */
  async entityComponentPatchJson({
    index = 0,
    generation = 0,
    expectedRevision = 0n,
    componentName = '',
    patchJson = '{}',
  } = {}) {
    const json = typeof patchJson === 'string' ? patchJson : JSON.stringify(patchJson);
    const jsonBytes = Buffer.from(json, 'utf8');
    if (jsonBytes.length === 0) {
      throw new RangeError('MASP entityComponentPatchJson: patchJson must not be empty');
    }
    if (jsonBytes.length > MAX_COMPONENT_PATCH_JSON_BYTES) {
      throw new RangeError(
        `MASP entityComponentPatchJson: patchJson is ${jsonBytes.length} bytes, cap is ${MAX_COMPONENT_PATCH_JSON_BYTES}`,
      );
    }
    const writer = new PayloadWriter();
    writer.u32(index >>> 0).u32(generation >>> 0).u64(toU64(expectedRevision, 'expectedRevision'));
    writeText16(writer, componentName);
    writer.u32(jsonBytes.length).raw(jsonBytes);
    const response = await this.call(MessageType.EntityComponentPatchJsonReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return {
      index: reader.u32(),
      generation: reader.u32(),
      newRevision: reader.u64(),
      worldEpoch: response.worldEpoch,
    };
  }

  /**
   * @brief `EntityListReq (0x0036)`: a page of the live entity read model.
   *
   * Wire: `[u32 offset][u32 limit]` (`limit == 0` asks for `KMaspDefaultEntityListLimit`).
   * Reply: `[u32 total][u32 returned][returned * 84 B]`, one record being
   * `[u32 index][u32 generation][u64 revision][u32 stagingId][u32 meshId]`
   * `[f32 position[3]][f32 scale[3]][f32 color[4]][u8 visible][u8 pad[3]][u64 guidHigh][u64 guidLow]`.
   *
   * The stride is validated against BOTH the frozen `KMaspEntityListRecordBytes (84)` and the reply's
   * own arithmetic (`(bodyBytes - 8) / returnedCount`), so a future protocol change is a loud error
   * instead of silently misaligned structs.
   *
   * @param {object} [options]
   * @param {number} [options.offset=0]
   * @param {number} [options.limit=0] `0` == the server default (256); clamped to 2048.
   * @returns {Promise<{total:number,returned:number,stride:number,records:Array<object>,worldEpoch:bigint}>}
   */
  async entityList({ offset = 0, limit = 0 } = {}) {
    const writer = new PayloadWriter();
    writer.u32(offset >>> 0).u32(limit >>> 0);
    const response = await this.call(MessageType.EntityListReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    const total = reader.u32();
    const returned = reader.u32();
    const bodyBytes = response.body.length;
    if (returned === 0 && bodyBytes !== 8) {
      throw new MaspTransportError(
        `MASP EntityListReq: 0 records but ${bodyBytes - 8} trailing body bytes`,
      );
    }
    const stride = returned > 0 ? (bodyBytes - 8) / returned : ENTITY_LIST_RECORD_BYTES;
    if (!Number.isInteger(stride) || stride !== ENTITY_LIST_RECORD_BYTES) {
      throw new MaspTransportError(
        `MASP EntityListReq: stride ${stride} != ${ENTITY_LIST_RECORD_BYTES} ` +
          `(bodyBytes=${bodyBytes}, returned=${returned})`,
      );
    }
    const records = [];
    for (let index = 0; index < returned; index += 1) {
      const start = reader.cursor;
      const recordIndex = reader.u32();
      const generation = reader.u32();
      const revision = reader.u64();
      const stagingId = reader.u32();
      const meshId = reader.u32();
      const position = [reader.f32(), reader.f32(), reader.f32()];
      const scale = [reader.f32(), reader.f32(), reader.f32()];
      const color = [reader.f32(), reader.f32(), reader.f32(), reader.f32()];
      const visible = reader.u8() !== 0;
      reader.u8();
      reader.u8();
      reader.u8();
      const guidHigh = reader.u64();
      const guidLow = reader.u64();
      if (reader.cursor - start !== stride) {
        throw new MaspTransportError(
          `MASP EntityListReq: record ${index} consumed ${reader.cursor - start} bytes, expected ${stride}`,
        );
      }
      records.push({
        index: recordIndex,
        generation,
        revision,
        stagingId,
        meshId,
        hasMeshRender: meshId !== 0xffffffff,
        position,
        scale,
        color,
        visible,
        guidHigh,
        guidLow,
      });
    }
    return { total, returned, stride, records, worldEpoch: response.worldEpoch };
  }

  // ══════════════════════════════════════════════════════════════════════════════════════════════
  // M-F1: OFPA partition save (0x0037) / directory load (0x0038)
  // ══════════════════════════════════════════════════════════════════════════════════════════════

  /**
   * @brief `WorldSaveDirtyRegionsReq (0x0037)`: writes THIS session's dirty entities (or the world).
   *
   * Wire: `[u16 dirLen][utf8 worldDir][u8 saveAllFlag][u8 pad[3]][f32 cellSizeMetres]`
   *       `[u16 layerLen][utf8 defaultLayerName]`.
   * Reply: `[u32 savedEntities][u32 savedRegions][u32 savedLayers][u32 jsonLen][utf8 writtenFilesJson]`.
   *
   * @param {object} options
   * @param {string} options.worldDir Target directory (required by the server).
   * @param {boolean} [options.saveAll=false] `false` == only what this session touched.
   * @param {number} [options.cellSizeMetres=64]
   * @param {string} [options.defaultLayerName=''] Empty == the writer's own `"Default"`.
   * @returns {Promise<{savedEntities:number,savedRegions:number,savedLayers:number,writtenFiles:string[],writtenFilesJson:string,worldEpoch:bigint}>}
   */
  async worldSaveDirtyRegions({
    worldDir,
    saveAll = false,
    cellSizeMetres = 64,
    defaultLayerName = '',
  } = {}) {
    if (typeof worldDir !== 'string' || worldDir.length === 0) {
      throw new RangeError('MASP worldSaveDirtyRegions: worldDir is required');
    }
    const writer = new PayloadWriter();
    writeText16(writer, worldDir, MAX_DIRECTORY_PATH_BYTES);
    writer.u8(saveAll ? 1 : 0).u8(0).u8(0).u8(0);
    writer.f32(cellSizeMetres);
    writeText16(writer, defaultLayerName, MAX_STAGING_LABEL_BYTES);
    const response = await this.call(MessageType.WorldSaveDirtyRegionsReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    const savedEntities = reader.u32();
    const savedRegions = reader.u32();
    const savedLayers = reader.u32();
    const jsonBytes = reader.u32();
    const writtenFilesJson = reader.raw(jsonBytes).toString('utf8');
    let writtenFiles = [];
    try {
      const parsed = JSON.parse(writtenFilesJson);
      writtenFiles = Array.isArray(parsed) ? parsed : [];
    } catch {
      writtenFiles = [];
    }
    return {
      savedEntities,
      savedRegions,
      savedLayers,
      writtenFiles,
      writtenFilesJson,
      worldEpoch: response.worldEpoch,
    };
  }

  /**
   * @brief `WorldLoadDirectoryReq (0x0038)`: reads an OFPA world directory back into the world.
   *
   * Wire: `[u16 dirLen][utf8 worldDir][u8 clearFirst][u8 pad[3]]`.
   * Reply: `[u32 spawnedEntities][u32 loadedRegions][u32 loadedLayers]`.
   *
   * @param {object} options
   * @param {string} options.worldDir Source directory.
   * @param {boolean} [options.clearFirst=true]
   * @returns {Promise<{spawnedEntities:number,loadedRegions:number,loadedLayers:number,worldEpoch:bigint}>}
   */
  async worldLoadDirectory({ worldDir, clearFirst = true } = {}) {
    if (typeof worldDir !== 'string' || worldDir.length === 0) {
      throw new RangeError('MASP worldLoadDirectory: worldDir is required');
    }
    const writer = new PayloadWriter();
    writeText16(writer, worldDir, MAX_DIRECTORY_PATH_BYTES);
    writer.u8(clearFirst ? 1 : 0).u8(0).u8(0).u8(0);
    const response = await this.call(MessageType.WorldLoadDirectoryReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return {
      spawnedEntities: reader.u32(),
      loadedRegions: reader.u32(),
      loadedLayers: reader.u32(),
      worldEpoch: response.worldEpoch,
    };
  }

  // ══════════════════════════════════════════════════════════════════════════════════════════════
  // M-F1: asset content-root scan (0x0041) / hot reload (0x0042) / material slot (0x0043)
  // ══════════════════════════════════════════════════════════════════════════════════════════════

  /**
   * @brief `AssetScanContentReq (0x0041)`: indexes every `*.masset` header under a content root.
   *
   * Wire: `[u16 dirLen][utf8 dir]` -> reply `[u32 indexedCount]`.
   *
   * @param {string|{directory:string}} target The content root (a bare string is accepted too).
   * @returns {Promise<{indexedCount:number, directory:string, worldEpoch:bigint}>}
   */
  async assetScanContent(target = {}) {
    const directory = typeof target === 'string' ? target : target?.directory;
    if (typeof directory !== 'string' || directory.length === 0) {
      throw new RangeError('MASP assetScanContent: directory is required');
    }
    const writer = new PayloadWriter();
    writeText16(writer, directory, MAX_DIRECTORY_PATH_BYTES);
    const response = await this.call(MessageType.AssetScanContentReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return { indexedCount: reader.u32(), directory, worldEpoch: response.worldEpoch };
  }

  /**
   * @brief `AssetReloadReq (0x0042)`: hot-reloads one RESIDENT asset behind its stable handle.
   *
   * Wire: `[u64 guidHigh][u64 guidLow]` -> reply `[u8 reloaded][u8 pad[3]]`.
   *
   * @param {object} options
   * @param {bigint|number|string} options.guidHigh
   * @param {bigint|number|string} options.guidLow
   * @returns {Promise<{reloaded:boolean, guidHigh:bigint, guidLow:bigint, worldEpoch:bigint}>}
   */
  async assetReload({ guidHigh = 0, guidLow = 0 } = {}) {
    const high = toU64(guidHigh, 'guidHigh');
    const low = toU64(guidLow, 'guidLow');
    const writer = new PayloadWriter();
    writer.u64(high).u64(low);
    const response = await this.call(MessageType.AssetReloadReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return {
      reloaded: reader.remaining >= 1 ? reader.u8() !== 0 : true,
      guidHigh: high,
      guidLow: low,
      worldEpoch: response.worldEpoch,
    };
  }

  /**
   * @brief `MaterialAssignSlotReq (0x0043)`: binds one material guid to one MeshRender slot.
   *
   * Wire: `[u32 index][u32 generation][u32 slotIndex][u64 matGuidHigh][u64 matGuidLow]`
   * -> reply `[u32 index][u32 generation][u32 slotIndex][u64 newRevision]`.
   *
   * @param {object} options
   * @param {number} options.index
   * @param {number} options.generation
   * @param {number} [options.slotIndex=0] Must be below `FMeshRenderComponent::KMaxMaterialSlots`.
   * @param {bigint|number|string} [options.guidHigh=0]
   * @param {bigint|number|string} [options.guidLow=0]
   * @returns {Promise<{index:number,generation:number,slotIndex:number,newRevision:bigint,worldEpoch:bigint}>}
   */
  async materialAssignSlot({
    index = 0,
    generation = 0,
    slotIndex = 0,
    guidHigh = 0,
    guidLow = 0,
  } = {}) {
    const writer = new PayloadWriter();
    writer.u32(index >>> 0).u32(generation >>> 0).u32(slotIndex >>> 0);
    writer.u64(toU64(guidHigh, 'guidHigh')).u64(toU64(guidLow, 'guidLow'));
    const response = await this.call(MessageType.MaterialAssignSlotReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return {
      index: reader.u32(),
      generation: reader.u32(),
      slotIndex: reader.u32(),
      newRevision: reader.u64(),
      worldEpoch: response.worldEpoch,
    };
  }

  // ── PCG ─────────────────────────────────────────────────────────────────────────────────────

  /** @brief `PcgScatterCellReq`: deterministic blue-noise scatter over one terrain cell. */
  async pcgScatterCell({
    cx,
    cz,
    seed = 1,
    minSpacing = 8,
    density = 0.8,
    minHeight = 0,
    maxHeight = 300,
    maxSlopeDeg = 60,
    spawnEntities = false,
  } = {}) {
    const writer = new PayloadWriter();
    writer.i32(cx).i32(cz).u32(seed);
    writer.f32(minSpacing).f32(density).f32(minHeight).f32(maxHeight).f32(maxSlopeDeg);
    writer.u8(spawnEntities ? 1 : 0).u8(0).u8(0).u8(0);
    const response = await this.call(MessageType.PcgScatterCellReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    const total = reader.u32();
    const returned = reader.u32();
    const instances = [];
    for (let index = 0; index < returned; index += 1) {
      instances.push({
        position: [reader.f32(), reader.f32(), reader.f32()],
        yaw: reader.f32(),
        scale: reader.f32(),
      });
    }
    return { total, returned, instances };
  }

  // ── Per-agent history ───────────────────────────────────────────────────────────────────────

  /** @brief `AgentUndoReq`: rewinds exactly ONE of THIS session's edits. */
  async agentUndo(force = false) {
    const writer = new PayloadWriter().u8(force ? 1 : 0);
    const response = await this.call(MessageType.AgentUndoReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return {
      opType: reader.remaining >= 1 ? reader.u8() : 0,
      ok: reader.remaining >= 1 ? reader.u8() !== 0 : true,
      undoDepth: reader.remaining >= 2 ? reader.u16() : 0,
    };
  }

  /** @brief `AgentRedoReq`: re-applies exactly one undone record of this session. */
  async agentRedo(force = false) {
    const writer = new PayloadWriter().u8(force ? 1 : 0);
    const response = await this.call(MessageType.AgentRedoReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    return {
      opType: reader.remaining >= 1 ? reader.u8() : 0,
      ok: reader.remaining >= 1 ? reader.u8() !== 0 : true,
      undoDepth: reader.remaining >= 2 ? reader.u16() : 0,
    };
  }

  // ── The AI eye + control ────────────────────────────────────────────────────────────────────

  /**
   * @brief `CaptureViewReq`: ONE asynchronous offscreen render of `position -> target`.
   * @param {object} options
   * @param {number[]} options.position `[x, y, z]` eye position.
   * @param {number[]} options.target `[x, y, z]` look-at.
   * @param {number} [options.width=320]
   * @param {number} [options.height=180]
   * @param {0|1} [options.format=0] `0` == PNG, `1` == raw RGBA8.
   * @returns {Promise<{width:number,height:number,format:number,data:Buffer}>}
   */
  async captureView({ position, target, width = 320, height = 180, format = 0 }) {
    const writer = new PayloadWriter();
    for (let axis = 0; axis < 3; axis += 1) writer.f32(position[axis] ?? 0);
    for (let axis = 0; axis < 3; axis += 1) writer.f32(target[axis] ?? 0);
    writer.u32(width).u32(height).u8(format).u8(0).u8(0).u8(0);
    // A capture is answered 2-3 FRAMES later, so it gets a much longer deadline than a query.
    const response = await this.call(MessageType.CaptureViewReq, writer.toBuffer(), {
      timeoutMs: Math.max(this.requestTimeoutMs, 60000),
    });
    const reader = new PayloadReader(response.body);
    const outWidth = reader.u32();
    const outHeight = reader.u32();
    const outFormat = reader.u8();
    reader.u8();
    reader.u8();
    reader.u8();
    const dataBytes = reader.u32();
    const data = reader.raw(dataBytes);
    return { width: outWidth, height: outHeight, format: outFormat, data };
  }

  /** @brief `EngineShutdownReq`: asks the host to exit gracefully (`exit 0`). */
  async engineShutdown() {
    const response = await this.call(MessageType.EngineShutdownReq, Buffer.alloc(0));
    return { requested: true, worldEpoch: response.worldEpoch };
  }

  // ══════════════════════════════════════════════════════════════════════════════════════════════
  // M-F2: sequence capture (0x0061) / play control (0x0062) / input injection (0x0063) /
  //       script execution (0x0064) / telemetry (0x0065)
  // ══════════════════════════════════════════════════════════════════════════════════════════════

  /**
   * @brief `CaptureSequenceReq (0x0061)`: N camera poses on the ASYNCHRONOUS capture pool.
   *
   * Wire: `[u32 frameCount][f32 stepDt][u32 width][u32 height][u8 format][u8 pad[3]]`
   *       `[u32 keyframeCount][keyframeCount * (f32 t, f32 camPos[3], f32 camTarget[3])]`
   * Reply: `[u32 frameCount][frameCount * (u32 frameIndex, u32 width, u32 height, u8 format,`
   *        `u8 pad[3], u32 dataBytes, dataBytes...)]`.
   *
   * The engine interpolates the pose of frame `i` at `t = i / (frameCount - 1)` along the keyframes, so
   * the request never names a frame index. One pose is dispatched per host frame (zero
   * `vkDeviceWaitIdle`), and the reply arrives once when the LAST frame is encoded -- hence the much
   * longer deadline than a plain query.
   *
   * @param {object} options
   * @param {number} options.frameCount `1..60`
   * @param {number} [options.stepDt=0] `> 0` also advances the world one fixed step per image
   * @param {number} [options.width=320] `16..512`
   * @param {number} [options.height=180] `16..288`
   * @param {0|1} [options.format=0] `0` == PNG, `1` == raw RGBA8
   * @param {Array<{t:number, position:number[], target:number[]}>} options.keyframes `1..16` keyframes
   * @returns {Promise<{frameCount:number, frames:Array<{frameIndex:number,width:number,height:number,format:number,data:Buffer}>, worldEpoch:bigint}>}
   */
  async captureSequence({
    frameCount,
    stepDt = 0,
    width = 320,
    height = 180,
    format = 0,
    keyframes,
  } = {}) {
    if (!Number.isInteger(frameCount) || frameCount < 1 || frameCount > CAPTURE_SEQUENCE_MAX_FRAMES) {
      throw new RangeError(
        `MASP captureSequence: frameCount must be an integer in 1..${CAPTURE_SEQUENCE_MAX_FRAMES} (got ${frameCount})`,
      );
    }
    if (!Number.isInteger(width) || !Number.isInteger(height)
      || width < CAPTURE_SEQUENCE_MIN_SIZE || height < CAPTURE_SEQUENCE_MIN_SIZE
      || width > CAPTURE_SEQUENCE_MAX_WIDTH || height > CAPTURE_SEQUENCE_MAX_HEIGHT) {
      throw new RangeError(
        `MASP captureSequence: ${width}x${height} is outside the documented ` +
          `${CAPTURE_SEQUENCE_MIN_SIZE}..${CAPTURE_SEQUENCE_MAX_WIDTH} x ` +
          `${CAPTURE_SEQUENCE_MIN_SIZE}..${CAPTURE_SEQUENCE_MAX_HEIGHT} range`,
      );
    }
    if (format !== 0 && format !== 1) {
      throw new RangeError(`MASP captureSequence: format must be 0 (PNG) or 1 (RGBA8), got ${format}`);
    }
    const list = Array.isArray(keyframes) ? keyframes : [];
    if (list.length < 1 || list.length > CAPTURE_SEQUENCE_MAX_KEYFRAMES) {
      throw new RangeError(
        `MASP captureSequence: keyframes must hold 1..${CAPTURE_SEQUENCE_MAX_KEYFRAMES} entries (got ${list.length})`,
      );
    }

    const writer = new PayloadWriter();
    writer.u32(frameCount).f32(Number(stepDt)).u32(width).u32(height);
    writer.u8(format).u8(0).u8(0).u8(0);
    writer.u32(list.length);
    for (const keyframe of list) {
      const t = Number(keyframe?.t ?? 0);
      if (!Number.isFinite(t) || t < 0 || t > 1) {
        throw new RangeError(`MASP captureSequence: keyframe t must be in 0..1 (got ${keyframe?.t})`);
      }
      writer.f32(t);
      writeVec3(writer, keyframe?.position, 0);
      writeVec3(writer, keyframe?.target, 0);
    }

    // The reply lands when the LAST frame was PNG-encoded on a worker thread: 3-4 frames per pose, so a
    // 60-frame sequence is legitimately minutes-free but far longer than any query.
    const response = await this.call(MessageType.CaptureSequenceReq, writer.toBuffer(), {
      timeoutMs: Math.max(this.requestTimeoutMs, 120000),
    });
    const reader = new PayloadReader(response.body);
    const returnedCount = reader.u32();
    if (returnedCount > CAPTURE_SEQUENCE_MAX_FRAMES) {
      throw new MaspTransportError(
        `MASP captureSequence: reply carries ${returnedCount} frames, cap is ${CAPTURE_SEQUENCE_MAX_FRAMES}`,
      );
    }
    const frames = [];
    for (let index = 0; index < returnedCount; index += 1) {
      const frameIndex = reader.u32();
      const frameWidth = reader.u32();
      const frameHeight = reader.u32();
      const frameFormat = reader.u8();
      reader.u8();
      reader.u8();
      reader.u8();
      const dataBytes = reader.u32();
      frames.push({
        frameIndex,
        width: frameWidth,
        height: frameHeight,
        format: frameFormat,
        data: reader.raw(dataBytes),
      });
    }
    return { frameCount: returnedCount, frames, worldEpoch: response.worldEpoch };
  }

  /**
   * @brief `PlayControlReq (0x0062)`: enter / exit play mode, arm a fixed-step latch, or query state.
   *
   * Wire: `[u8 actionType][u8 pad[3]][u32 frames][f32 dt]` -> reply `[u32 jsonLen][utf8 json]` with
   * `{playMode, entityCount, frameIndex, elapsedSeconds, pendingStepFrames}`.
   *
   * @param {object} [options]
   * @param {number|string} [options.action=PlayActionType.QueryState] Ordinal or documented name.
   * @param {number} [options.frames=0] `StepFrames` only: how many fixed steps to arm (additive).
   * @param {number} [options.dt=0] `StepFrames` only: `<= 0` means "the host's 1/60 default".
   * @returns {Promise<{playMode:boolean, entityCount:number, frameIndex:bigint, elapsedSeconds:number, pendingStepFrames:number, actionType:number, actionName:string, worldEpoch:bigint}>}
   */
  async playControl({ action = PlayActionType.QueryState, frames = 0, dt = 0 } = {}) {
    const actionType = playActionFrom(action);
    if (!Number.isInteger(frames) || frames < 0) {
      throw new RangeError(`MASP playControl: frames must be a non-negative integer (got ${frames})`);
    }
    const writer = new PayloadWriter();
    writer.u8(actionType).u8(0).u8(0).u8(0);
    writer.u32(frames).f32(Number(dt));
    const response = await this.call(MessageType.PlayControlReq, writer.toBuffer());
    const document = readJsonReply(new PayloadReader(response.body));
    return {
      playMode: document.playMode === true,
      entityCount: Number(document.entityCount ?? 0),
      frameIndex: toU64(document.frameIndex, 'frameIndex'),
      elapsedSeconds: Number(document.elapsedSeconds ?? 0),
      pendingStepFrames: Number(document.pendingStepFrames ?? 0),
      actionType,
      actionName: PlayActionName[actionType] ?? `Action(${actionType})`,
      worldEpoch: response.worldEpoch,
    };
  }

  /**
   * @brief `PlayInjectInputReq (0x0063)`: publishes ONE deterministic `Input.*` snapshot.
   *
   * Wire: `[u32 eventCount][eventCount * (u8 eventType, u8 button, u16 pad, u32 keyCode,`
   *       `f32 x, f32 y, f32 wheelDelta)]` -> reply `[u32 injectedCount]`.
   *
   * No OS event is involved: the decoded records become an `FInputFrame` the plugin hands to
   * `IScriptBindingsService::UpdateInputSnapshot`, so Lua's `Input.IsKeyDown` / `WasKeyPressed` /
   * `GetMouseX` observe the injection on its next tick.
   *
   * @param {Array<{type?:number|string, eventType?:number|string, button?:number, keyCode?:number, x?:number, y?:number, wheelDelta?:number}>} events
   * @returns {Promise<{injectedCount:number, events:number, worldEpoch:bigint}>}
   */
  async playInjectInput(events) {
    const list = Array.isArray(events) ? events : [];
    if (list.length > MAX_INPUT_EVENTS) {
      throw new RangeError(
        `MASP playInjectInput: ${list.length} events exceeds the ${MAX_INPUT_EVENTS} cap`,
      );
    }
    const writer = new PayloadWriter();
    writer.u32(list.length);
    for (const event of list) {
      const eventType = inputEventFrom(event?.type ?? event?.eventType);
      writer.u8(eventType);
      writer.u8((Number(event?.button ?? 0) & 0xff));
      writer.u16(0);
      writer.u32(Number(event?.keyCode ?? 0) >>> 0);
      writer.f32(Number(event?.x ?? 0));
      writer.f32(Number(event?.y ?? 0));
      writer.f32(Number(event?.wheelDelta ?? 0));
    }
    const response = await this.call(MessageType.PlayInjectInputReq, writer.toBuffer());
    const reader = new PayloadReader(response.body);
    const injectedCount = reader.remaining >= 4 ? reader.u32() : 0;
    return { injectedCount, events: list.length, worldEpoch: response.worldEpoch };
  }

  /**
   * @brief `ScriptExecReq (0x0064)`: runs one chunk / file through `IScriptService`.
   *
   * Wire: `[u8 modeType][u8 pad[3]][u32 textLen][utf8 codeOrPath]` -> reply
   * `[u32 jsonLen][utf8 json]` with `{succeeded, valueType, value, error}`.
   *
   * A chunk that THREW is not a protocol failure: the RPC did exactly what was asked and
   * `succeeded:false` + `error` is the answer a QA script has to be able to assert on.
   *
   * @param {object|string} request A bare string is an `ExecString` chunk.
   * @param {number|string} [request.mode='ExecString'] Ordinal or documented name.
   * @param {string} request.text Source code (`ExecString`) or a virtual / physical path (`ReloadFile`).
   * @returns {Promise<{succeeded:boolean, valueType:string, value:string, error:string, modeType:number, modeName:string, worldEpoch:bigint}>}
   */
  async scriptExec(request = {}) {
    const options = typeof request === 'string' ? { text: request } : (request ?? {});
    const modeType = scriptModeFrom(options.mode ?? options.modeType ?? 'ExecString');
    const text = typeof options.text === 'string' ? options.text : String(options.text ?? '');
    const bytes = Buffer.from(text, 'utf8');
    if (bytes.length === 0) {
      throw new RangeError('MASP scriptExec: text must not be empty');
    }
    if (bytes.length > MAX_SCRIPT_TEXT_BYTES) {
      throw new RangeError(
        `MASP scriptExec: text is ${bytes.length} bytes, cap is ${MAX_SCRIPT_TEXT_BYTES}`,
      );
    }
    const writer = new PayloadWriter();
    writer.u8(modeType).u8(0).u8(0).u8(0);
    writer.u32(bytes.length).raw(bytes);
    const response = await this.call(MessageType.ScriptExecReq, writer.toBuffer());
    const document = readJsonReply(new PayloadReader(response.body));
    return {
      succeeded: document.succeeded === true,
      valueType: String(document.valueType ?? 'nil'),
      value: String(document.value ?? ''),
      error: String(document.error ?? ''),
      modeType,
      modeName: ScriptModeName[modeType] ?? `Mode(${modeType})`,
      worldEpoch: response.worldEpoch,
    };
  }

  /**
   * @brief `InspectTelemetryReq (0x0065)`: GPU timings + memory + recent logs + world counters.
   *
   * Wire: empty request -> reply `[u32 jsonLen][utf8 json]` holding
   * `{worldEpoch, entityCount, activeSessions, playMode, frameIndex, elapsedSeconds,`
   * `gpuTimings:{available,totalMs,passes:[{name,durationMs}]},`
   * `memory:{currentBytes,peakBytes,tagCount}, recentLogs:[{sequence,level,timestamp,category,message}]}`.
   *
   * M-F3 APPENDS two fields and changes nothing else, so every pre-existing client keeps parsing the
   * same document:
   *   - `diag`: `{available, subsystemCount, totals:{<counter>: <uint64> x10>}}`;
   *   - `perfCapture`: `{active, completed, capturedFrames, targetFrames, warmupFrames}`.
   * Both are normalised below (rather than dropped by the projection) so a caller can read them.
   *
   * @returns {Promise<object>} The decoded document (plus a normalised `recentLogs` array).
   */
  async inspectTelemetry() {
    const response = await this.call(MessageType.InspectTelemetryReq, Buffer.alloc(0));
    const document = readJsonReply(new PayloadReader(response.body));
    return {
      ...document,
      worldEpoch: toU64(document.worldEpoch, 'worldEpoch'),
      entityCount: Number(document.entityCount ?? 0),
      activeSessions: Number(document.activeSessions ?? 0),
      playMode: document.playMode === true,
      frameIndex: toU64(document.frameIndex, 'frameIndex'),
      elapsedSeconds: Number(document.elapsedSeconds ?? 0),
      gpuTimings: {
        available: document.gpuTimings?.available === true,
        totalMs: Number(document.gpuTimings?.totalMs ?? 0),
        passes: Array.isArray(document.gpuTimings?.passes) ? document.gpuTimings.passes : [],
      },
      memory: {
        currentBytes: toU64(document.memory?.currentBytes, 'memory.currentBytes'),
        peakBytes: toU64(document.memory?.peakBytes, 'memory.peakBytes'),
        tagCount: Number(document.memory?.tagCount ?? 0),
      },
      recentLogs: Array.isArray(document.recentLogs) ? document.recentLogs : [],
      // ── M-F3 appended fields, passed through (never dropped) ──────────────────────────────────
      diag: {
        available: document.diag?.available === true,
        subsystemCount: Number(document.diag?.subsystemCount ?? 0),
        totals: normaliseCounterBag(document.diag?.totals),
      },
      perfCapture: {
        active: document.perfCapture?.active === true,
        completed: document.perfCapture?.completed === true,
        capturedFrames: Number(document.perfCapture?.capturedFrames ?? 0),
        targetFrames: Number(document.perfCapture?.targetFrames ?? 0),
        warmupFrames: Number(document.perfCapture?.warmupFrames ?? 0),
      },
    };
  }

  /**
   * @brief `PerfCaptureWindowReq (0x0066)`: opens a bounded window and answers ONCE, asynchronously.
   *
   * The payload is a JSON object (`{"frames":30,"warmupFrames":2,"topK":10,"includeRawTrace":false,`
   * `"outputPath":"..."}`), which is exactly what `MaspEncodePerfCaptureRequest` writes; an EMPTY
   * payload means "all defaults". The server never blocks its frame loop: it samples once per frame
   * from the frame safety point and replies when the budget is full (or the host stops advancing).
   *
   * The reply is a `[u32 jsonLen][utf8 json]` body holding the `perf.get_report` document:
   * `{status, capturing, completed, capturedFrames, targetFrames, warmupFrames, spanCount, nodeCount,`
   * `edgeCount, truncated, startFrame, endFrame, ok, summary:{bottleneck, reasons, frameStats,`
   * `cpuHotspots, gpuHotspots, criticalPath, parallelism, diagAnomalies, gpuDrivenSummary,`
   * `memoryDelta}, frames:[...], outputPath?, bundleWritten?, rawTraceIncluded?}`.
   *
   * A window legitimately takes `(warmupFrames + frames)` host frames, so the default timeout is
   * `max(requestTimeoutMs, 60000)`.
   *
   * @param {object} [options]
   * @param {number} [options.frames=30] `1..240`
   * @param {number} [options.warmupFrames=2] `0..60`
   * @param {string} [options.outputPath=''] Full `perf_bundle.json` path the engine writes when done.
   * @param {number} [options.topK=10] `1..50`
   * @param {boolean} [options.includeRawTrace=false]
   * @param {number} [options.timeoutMs] Overrides the default async window timeout.
   * @returns {Promise<object>} The decoded report document.
   */
  async perfCaptureWindow({
    frames = 30,
    warmupFrames = 2,
    outputPath = '',
    topK = 10,
    includeRawTrace = false,
    timeoutMs,
  } = {}) {
    const frameCount = Number(frames);
    const warmup = Number(warmupFrames);
    const limit = Number(topK);
    const path = typeof outputPath === 'string' ? outputPath : String(outputPath ?? '');
    if (!Number.isInteger(frameCount) || frameCount < 1 || frameCount > PERF_MAX_FRAMES) {
      throw new RangeError(
        `MASP perfCaptureWindow: frames must be an integer in 1..${PERF_MAX_FRAMES} (got ${frames})`,
      );
    }
    if (!Number.isInteger(warmup) || warmup < 0 || warmup > PERF_MAX_WARMUP_FRAMES) {
      throw new RangeError(
        `MASP perfCaptureWindow: warmupFrames must be an integer in 0..${PERF_MAX_WARMUP_FRAMES} (got ${warmupFrames})`,
      );
    }
    if (!Number.isInteger(limit) || limit < 1 || limit > PERF_MAX_TOP_K) {
      throw new RangeError(
        `MASP perfCaptureWindow: topK must be an integer in 1..${PERF_MAX_TOP_K} (got ${topK})`,
      );
    }
    if (Buffer.byteLength(path, 'utf8') > PERF_MAX_OUTPUT_PATH_BYTES) {
      throw new RangeError(
        `MASP perfCaptureWindow: outputPath is ${Buffer.byteLength(path, 'utf8')} bytes, `
        + `cap is ${PERF_MAX_OUTPUT_PATH_BYTES}`,
      );
    }

    // An empty payload means "the protocol defaults", which is what the engine's flat decoder expects.
    const useDefaults = frameCount === 30 && warmup === 2 && limit === 10
      && includeRawTrace === false && path.length === 0;
    const document = { frames: frameCount, warmupFrames: warmup, topK: limit, includeRawTrace: includeRawTrace === true };
    if (path.length > 0) {
      document.outputPath = path;
    }
    const payload = useDefaults ? Buffer.alloc(0) : Buffer.from(JSON.stringify(document), 'utf8');

    const response = await this.call(MessageType.PerfCaptureWindowReq, payload, {
      timeoutMs: timeoutMs ?? Math.max(this.requestTimeoutMs, 60000),
    });
    return readJsonReply(new PayloadReader(response.body));
  }

  /**
   * @brief `InspectDiagReq (0x0067)`: the whole `IDiagService` counter table as one JSON document.
   *
   * Wire: empty request -> reply `[u32 jsonLen][utf8 json]` holding
   * `{available, enabled, subsystemCount, subsystems:[{name, uploadedBytes, micros, occupancy,`
   * `dirtyCount, overflow, lostPages, deferredDrains, staleFeedback, stackOverflow, evictedPages}]}`
   * -- word for word the same document `MahoMCP`'s `inspect.diag_snapshot` answers, so the two
   * surfaces describe the same engine state identically. A process without `Diag.dll` answers
   * `available: false` instead of an error (the plugin is optional by design).
   *
   * @returns {Promise<{available:boolean, enabled:boolean, subsystemCount:number, subsystems:Array<object>}>}
   */
  async inspectDiag() {
    const response = await this.call(MessageType.InspectDiagReq, Buffer.alloc(0));
    const document = readJsonReply(new PayloadReader(response.body));
    const subsystems = Array.isArray(document.subsystems) ? document.subsystems : [];
    return {
      available: document.available === true,
      enabled: document.enabled === true,
      subsystemCount: Number(document.subsystemCount ?? subsystems.length),
      subsystems: subsystems.map((entry) => ({
        name: String(entry?.name ?? ''),
        ...normaliseCounterBag(entry),
      })),
    };
  }
}

/**
 * @brief Keeps every `IDiag` counter of one bag as a safe non-negative integer.
 *
 * The engine emits `uint64` counters; a JS `number` holds them exactly up to 2^53, which is far above
 * any sane `UploadedBytes` / `Micros` value of one frame. A NON-numeric member (`name`, a nested
 * object) is skipped instead of being coerced to `0`, so `{ name: 'Render', ...counters }` keeps the
 * subsystem name and yields only real counters.
 *
 * @param {object|null|undefined} Bag
 * @returns {Record<string, number>}
 */
function normaliseCounterBag(Bag) {
  const Counters = {};
  if (Bag === null || typeof Bag !== 'object') {
    return Counters;
  }
  for (const [Key, Value] of Object.entries(Bag)) {
    if (typeof Value !== 'number' && typeof Value !== 'string') {
      continue;
    }
    const Number_ = Number(Value);
    if (Number.isFinite(Number_) && Number_ >= 0) {
      Counters[Key] = Number_;
    }
  }
  return Counters;
}


export default MaspSession;