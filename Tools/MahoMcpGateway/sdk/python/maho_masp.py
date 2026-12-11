"""MASP/1 -- the zero-dependency Python client of the Maho engine's binary agent bus.

This module is the Python mirror of `MahoAgentBus/MaspProtocol.h`, field for field, and it uses the
Python STANDARD LIBRARY only (`socket`, `struct`, `asyncio`, `threading`): no `pip install`, no compiled
extension, no protobuf.

THE FRAME (28 bytes, little-endian, byte-packed)::

    offset  size  field
         0     4  magic        == 0x5053414D  ('M','A','S','P' on the wire)
         4     2  version      == 1
         6     2  messageType  (EMaspMessageType)
         8     4  payloadBytes
        12     8  requestId
        20     8  sessionId

THE REPLY ENVELOPE (`GenericResponse`)::

    [u16 status][u16 opType][u64 worldEpoch][u64 cellOrEntityRev][u32 bodyBytes][body]

MULTIPLEXING: a connection is a request STREAM. Every request carries a caller-chosen `request_id`, the
server echoes it, and answers may arrive in ANY order -- a `capture_view` that needs 2-3 GPU frames never
blocks the `terrain_sample` sent after it. `AsyncMaspClient` therefore keeps a `{request_id: Future}`
table and lets `asyncio.gather` drive 100 agents over 100 connections (or over one, if that is what you
want).

EXAMPLE::

    import asyncio
    from maho_masp import AsyncMaspClient

    async def main():
        client = await AsyncMaspClient.connect(port=19900, name="art-agent")
        print(await client.scene_summary())
        await client.terrain_brush_delta(64, 64, 8, 8, 30.0)
        png = await client.capture_view([320, 180, 320], [0, 20, 0])
        assert list(png.data[:8]) == [0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A]
        await client.close()

    asyncio.run(main())
"""

from __future__ import annotations

import asyncio
import json
import socket
import struct
import threading
from dataclasses import dataclass, field
from enum import IntEnum
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

# ── Frozen wire constants ────────────────────────────────────────────────────────────────────────

MAGIC = 0x5053414D
PROTOCOL_VERSION = 1
HEADER_BYTES = 28
MAX_PAYLOAD_BYTES = 8 * 1024 * 1024

#: `KMaspPrefabSpawnRecordBytes`: one `EntityBatchSpawnPrefabReq` record (`8 + 8 + 9 * 4`).
PREFAB_SPAWN_RECORD_BYTES = 52

#: `KMaspEntityListRecordBytes` -- the stride of ONE `EntityListReq` reply record.
#:
#: The plan prose says "72 bytes" but lists twelve fields that encode to **84**
#: (`4 + 4 + 8 + 4 + 4 + 12 + 12 + 16 + 1 + 3 + 8 + 8`). The FIELD LIST is the authority, and a robust
#: client cross-checks the stride against the reply itself: `(bodyBytes - 8) / returnedCount`.
ENTITY_LIST_RECORD_BYTES = 84

#: `KMaspDefaultEntityListLimit` (`limit == 0` means "the server default").
DEFAULT_ENTITY_LIST_LIMIT = 256

#: `KMaspMaxEntityListLimit` (a larger `limit` is clamped server-side).
MAX_ENTITY_LIST_LIMIT = 2048

#: `KMaspMaxComponentPatchJsonBytes` -- the hard cap of ONE reflected patch document (1 MiB).
MAX_COMPONENT_PATCH_JSON_BYTES = 1024 * 1024

#: `KMaspMaxStagingLabelBytes` -- the hard cap of one staging label, in UTF-8 bytes.
MAX_STAGING_LABEL_BYTES = 256

#: `KMaspMaxDirectoryPathBytes` -- the hard cap of one world / content directory path.
MAX_DIRECTORY_PATH_BYTES = 1024

#: `KMaspMaxStagingRecords` -- the hard cap of one `StagingListReq` reply.
MAX_STAGING_RECORDS = 4096

#: The fixed size of one `WorldDeltaEvent` changed-cell record (`i32 cx, i32 cz, u64 rev`).
CHANGED_CELL_RECORD_BYTES = 16

#: The largest value a `[u16 byteLength][utf8 ...]` field can address.
MAX_TEXT16_BYTES = 0xFFFF

# ── M-F2 wire constants + bounds (the mirror of the `0x0061..0x0065` block of `MaspProtocol.h`) ─────

#: `KMaspCaptureSequenceMaxFrames`: the hard cap of ONE `CaptureSequenceReq`.
CAPTURE_SEQUENCE_MAX_FRAMES = 60

#: `KMaspCaptureSequenceMinSize` / `KMaspCaptureSequenceMaxWidth` / `...MaxHeight`.
CAPTURE_SEQUENCE_MIN_SIZE = 16
CAPTURE_SEQUENCE_MAX_WIDTH = 512
CAPTURE_SEQUENCE_MAX_HEIGHT = 288

#: `KMaspCaptureSequenceMaxKeyframes`: the hard cap of one keyframe list.
CAPTURE_SEQUENCE_MAX_KEYFRAMES = 16

#: `KMaspCaptureKeyframeRecordBytes`: `f32 t` + `f32 pos[3]` + `f32 target[3]`.
CAPTURE_KEYFRAME_RECORD_BYTES = 28

#: `KMaspCaptureSequenceFramePrefixBytes`: `u32 index + u32 w + u32 h + u8 fmt + pad[3]`.
CAPTURE_SEQUENCE_FRAME_PREFIX_BYTES = 20

#: `KMaspMaxInputEvents`: the hard cap of one `PlayInjectInputReq`.
MAX_INPUT_EVENTS = 256

#: `KMaspInputEventRecordBytes`: `u8 type + u8 button + u16 pad + u32 key + f32 x/y/wheel`.
INPUT_EVENT_RECORD_BYTES = 20

#: `KMaspMaxScriptTextBytes`: the hard cap of one script chunk / path (1 MiB).
MAX_SCRIPT_TEXT_BYTES = 1024 * 1024

#: `struct` format of the 28-byte header. `<` means little-endian with NO padding, which is exactly the
#: byte layout `MaspEncodeHeader` writes (a native `struct` would insert two bytes after `version`).
HEADER = struct.Struct("<IHHIQQ")


class MessageType(IntEnum):
    """`EMaspMessageType`, frozen by the protocol document."""

    HELLO_REQUEST = 0x0001
    HELLO_RESPONSE = 0x0002
    PING_REQUEST = 0x0003
    PING_RESPONSE = 0x0004
    LEASE_ACQUIRE_REQUEST = 0x0010
    LEASE_RELEASE_REQUEST = 0x0011
    LEASE_QUERY_REQUEST = 0x0012
    # ── M-F1: engine-level staging (preview / merge / discard) ──────────────────────────────────
    STAGING_BEGIN_REQ = 0x0013
    STAGING_ACTION_REQ = 0x0014
    STAGING_LIST_REQ = 0x0015
    TERRAIN_BRUSH_DELTA_REQ = 0x0020
    TERRAIN_SET_HEIGHT_REQ = 0x0021
    TERRAIN_SAMPLE_REQ = 0x0022
    ENTITY_BATCH_CREATE_REQ = 0x0030
    ENTITY_BATCH_PATCH_REQ = 0x0031
    ENTITY_BATCH_DESTROY_REQ = 0x0032
    SCENE_SUMMARY_REQ = 0x0033
    # ── M-F1: prefab spawn / reflected patch / paged list / OFPA partition save + load ──────────
    ENTITY_BATCH_SPAWN_PREFAB_REQ = 0x0034
    ENTITY_COMPONENT_PATCH_JSON_REQ = 0x0035
    ENTITY_LIST_REQ = 0x0036
    WORLD_SAVE_DIRTY_REGIONS_REQ = 0x0037
    WORLD_LOAD_DIRECTORY_REQ = 0x0038
    PCG_SCATTER_CELL_REQ = 0x0040
    # ── M-F1: asset content-root scan / hot reload / material slot binding ──────────────────────
    ASSET_SCAN_CONTENT_REQ = 0x0041
    ASSET_RELOAD_REQ = 0x0042
    MATERIAL_ASSIGN_SLOT_REQ = 0x0043
    AGENT_UNDO_REQ = 0x0050
    AGENT_REDO_REQ = 0x0051
    CAPTURE_VIEW_REQ = 0x0060
    # ── M-F2: sequence capture / play control / input injection / script / telemetry ────────────
    CAPTURE_SEQUENCE_REQ = 0x0061
    PLAY_CONTROL_REQ = 0x0062
    PLAY_INJECT_INPUT_REQ = 0x0063
    SCRIPT_EXEC_REQ = 0x0064
    INSPECT_TELEMETRY_REQ = 0x0065
    ENGINE_SHUTDOWN_REQ = 0x0070
    GENERIC_RESPONSE = 0x8000
    WORLD_DELTA_EVENT = 0x9000


class Status(IntEnum):
    """`EMaspStatusType`."""

    OK = 0
    BAD_REQUEST = 1
    UNAUTHORIZED = 2
    NOT_FOUND = 3
    CONFLICT = 4
    BUSY_BACKPRESSURE = 5
    UNSUPPORTED = 6
    INTERNAL_ERROR = 7


class LeaseMode(IntEnum):
    """`EMaspLeaseModeType`."""

    ADDITIVE = 0
    EXCLUSIVE = 1


class StagingActionType(IntEnum):
    """`EMaspStagingActionType` -- what a `StagingActionReq (0x0014)` asks for.

    The ordinals are FROZEN: a preview toggle is `0` / `1` so a client can express it as a boolean,
    while `MERGE` (publish) and `DISCARD` (destroy) are the two terminal actions.
    """

    PREVIEW_ON = 0
    PREVIEW_OFF = 1
    MERGE = 2
    DISCARD = 3


class StagingStatusType(IntEnum):
    """`EMaspStagingStatusType` -- the lifecycle of one staging scope."""

    ACTIVE = 0
    MERGED = 1
    DISCARDED = 2


class PlayActionType(IntEnum):
    """`EMaspPlayActionType` -- what a `PlayControlReq (0x0062)` asks the game world to do.

    The ordinals are FROZEN by `MaspProtocol.h`: `ENTER_PLAY` / `EXIT_PLAY` are the two lifecycle
    verbs, `STEP_FRAMES` arms the host's fixed-step latch and `QUERY_STATE` is the pure read-back.
    """

    ENTER_PLAY = 0
    EXIT_PLAY = 1
    STEP_FRAMES = 2
    QUERY_STATE = 3


class ScriptModeType(IntEnum):
    """`EMaspScriptModeType` -- how a `ScriptExecReq (0x0064)` interprets its text payload."""

    EXEC_STRING = 0
    RELOAD_FILE = 1


class InputEventType(IntEnum):
    """`EMaspInputEventType` -- the six injectable input ids of a `PlayInjectInputReq (0x0063)`.

    The ordinals are IDENTICAL to `Maho::EInputEventType`, which is why the plugin can forward a decoded
    record into an `FInputFrame` with one `static_cast`. The set is NOT an ordinal RANGE: `CharInput (3)`,
    `WindowResize (8)` and `WindowFocus (9)` are not injectable state and are rejected.
    """

    KEY_DOWN = 1
    KEY_UP = 2
    MOUSE_MOVE = 4
    MOUSE_BUTTON_DOWN = 5
    MOUSE_BUTTON_UP = 6
    MOUSE_WHEEL = 7


_INPUT_EVENT_ORDINALS = frozenset(int(value) for value in InputEventType)


class MaspError(Exception):
    """A transport-level failure (socket closed, timeout, malformed frame)."""


class MaspStatusError(MaspError):
    """The server answered with a non-`Ok` `EMaspStatusType`."""

    def __init__(self, status: int, message_type: int):
        self.status = int(status)
        self.message_type = int(message_type)
        try:
            status_name = Status(self.status).name
        except ValueError:
            status_name = f"Status({self.status})"
        super().__init__(f"MASP type 0x{self.message_type:04X} failed: {status_name}")


@dataclass
class MaspReply:
    """One decoded `GenericResponse`."""

    status: int
    op_type: int
    world_epoch: int
    revision: int
    body: bytes


@dataclass
class CaptureImage:
    """One decoded `CaptureViewReq` reply: real pixels, not a placeholder."""

    width: int
    height: int
    format: int
    data: bytes

    @property
    def is_png(self) -> bool:
        return self.data[:8] == b"\x89PNG\r\n\x1a\n"


@dataclass
class CaptureFrame:
    """One decoded frame of a `CaptureSequenceReq` reply: real pixels, not a placeholder."""

    frame_index: int
    width: int
    height: int
    image_format: int
    data: bytes

    @property
    def is_png(self) -> bool:
        return self.data[:8] == b"\x89PNG\r\n\x1a\n"


@dataclass
class EntityHandle:
    """`(index, generation)` of one created entity."""

    index: int
    generation: int


@dataclass
class ChangedCell:
    """One changed spatial cell of a `WorldDeltaEvent` (`i32 cx, i32 cz, u64 rev`, 16 bytes)."""

    cx: int
    cz: int
    revision: int


@dataclass
class WorldDeltaEvent:
    """The value form of one `WorldDeltaEvent (0x9000)` broadcast.

    The frozen shape is `[u64 worldEpoch][u32 changedCellCount][count * (i32 cx, i32 cz, u64 rev)]`.

    A pure ENTITY edit (a spawn, a patch, a material bind, a staging merge) legitimately carries
    `changed_cells == []`: the epoch still advanced, so a client knows to re-read
    `EntityListReq` without being told which terrain cell moved.
    """

    world_epoch: int
    changed_cells: List[ChangedCell]


def parse_world_delta_event(payload: bytes) -> WorldDeltaEvent:
    """Parses one `WorldDeltaEvent` payload (WITHOUT the frame header)."""
    if len(payload) < 12:
        raise MaspError("WorldDeltaEvent payload truncated (no epoch / count)")
    world_epoch, count = struct.unpack_from("<QI", payload, 0)
    needed = 12 + count * CHANGED_CELL_RECORD_BYTES
    if len(payload) < needed:
        raise MaspError(
            f"WorldDeltaEvent truncated: {count} cells need {count * CHANGED_CELL_RECORD_BYTES} bytes, "
            f"have {len(payload) - 12}"
        )
    cells: List[ChangedCell] = []
    cursor = 12
    for _ in range(count):
        cx, cz, revision = struct.unpack_from("<iiQ", payload, cursor)
        cursor += CHANGED_CELL_RECORD_BYTES
        cells.append(ChangedCell(cx, cz, revision))
    return WorldDeltaEvent(world_epoch, cells)


# ── Frame encode / decode ───────────────────────────────────────────────────────────────────────


def encode_header(
    message_type: int,
    request_id: int,
    session_id: int,
    payload_bytes: int,
) -> bytes:
    """Serializes the 28-byte header exactly like `MaspEncodeHeader`."""
    return HEADER.pack(MAGIC, PROTOCOL_VERSION, int(message_type) & 0xFFFF, payload_bytes, request_id, session_id)


def decode_header(raw: bytes) -> Tuple[int, int, int, int, int, int]:
    """Decodes the 28-byte header exactly like `MaspDecodeHeader`."""
    return HEADER.unpack(raw[:HEADER_BYTES])


def encode_frame(message_type: int, request_id: int, payload: bytes = b"", session_id: int = 0) -> bytes:
    """Builds ONE complete frame (header + payload)."""
    return encode_header(message_type, request_id, session_id, len(payload)) + payload


def decode_generic_response(payload: bytes) -> MaspReply:
    """Parses one `GenericResponse` payload (WITHOUT the frame header)."""
    if len(payload) < 24:
        raise MaspError("GenericResponse payload truncated")
    status, op_type, world_epoch, revision, body_bytes = struct.unpack_from("<HHQQI", payload, 0)
    body = payload[24 : 24 + body_bytes]
    if len(body) != body_bytes:
        raise MaspError("GenericResponse body truncated")
    return MaspReply(status, op_type, world_epoch, revision, body)


# ── Payload builders (the encoders every convenience method shares) ─────────────────────────────


def _payload_hello(name: str, token: str) -> bytes:
    name_bytes = name.encode("utf-8")
    token_bytes = token.encode("utf-8")
    return (
        struct.pack("<I", PROTOCOL_VERSION)
        + struct.pack("<H", len(name_bytes))
        + name_bytes
        + struct.pack("<H", len(token_bytes))
        + token_bytes
    )


def _parse_hello(body: bytes) -> Dict[str, Any]:
    status, _padding, session_id, resolution, cell_texels, world_x, world_z, height_scale = struct.unpack_from(
        "<HHIIIfff", body, 0
    )
    if status != Status.OK:
        raise MaspStatusError(status, MessageType.HELLO_REQUEST)
    return {
        "session_id": session_id,
        "terrain_resolution": resolution,
        "cell_texels": cell_texels,
        "world_size_x": world_x,
        "world_size_z": world_z,
        "height_scale": height_scale,
    }


def _payload_cells(mode: int, ttl_ms: int, cells: Sequence[Tuple[int, int]]) -> bytes:
    out = bytearray(struct.pack("<BBHI", mode & 0xFF, 0, len(cells), ttl_ms))
    for cx, cz in cells:
        out += struct.pack("<ii", int(cx), int(cz))
    return bytes(out)


def _payload_release(cells: Sequence[Tuple[int, int]]) -> bytes:
    out = bytearray(struct.pack("<HH", len(cells), 0))
    for cx, cz in cells:
        out += struct.pack("<ii", int(cx), int(cz))
    return bytes(out)


def _parse_leases(body: bytes) -> List[Dict[str, Any]]:
    (count,) = struct.unpack_from("<I", body, 0)
    cursor = 4
    leases: List[Dict[str, Any]] = []
    for _ in range(count):
        session_id, mode, _pad, cell_count, expire_ms = struct.unpack_from("<IBBHQ", body, cursor)
        cursor += 16
        leases.append(
            {
                "session_id": session_id,
                "mode": mode,
                "cell_count": cell_count,
                "expire_ms": expire_ms,
                "cells": [],
            }
        )
    for lease in leases:
        for _ in range(lease["cell_count"]):
            cx, cz = struct.unpack_from("<ii", body, cursor)
            cursor += 8
            lease["cells"].append((cx, cz))
    return leases


def _payload_brush(
    offset_x: int,
    offset_z: int,
    width: int,
    height: int,
    deltas: Any,
    splats: Optional[bytes] = None,
) -> bytes:
    texels = int(width) * int(height)
    if isinstance(deltas, (int, float)):
        values = struct.pack("<f", float(deltas)) * texels
    else:
        values = struct.pack(f"<{texels}f", *[float(v) for v in deltas])
        if len(values) != texels * 4:
            raise ValueError(f"terrain_brush_delta: expected {texels} deltas")
    head = struct.pack("<IIII", int(offset_x), int(offset_z), int(width), int(height)) + bytes([1 if splats else 0, 0, 0, 0])
    out = head + values
    if splats:
        if len(splats) != texels * 8:
            raise ValueError(f"terrain_brush_delta: expected {texels * 8} splat bytes")
        out += bytes(splats)
    return out


def _payload_set_height(
    expected_revision: int,
    offset_x: int,
    offset_z: int,
    width: int,
    height: int,
    heights: Any,
) -> bytes:
    texels = int(width) * int(height)
    if isinstance(heights, (int, float)):
        values = struct.pack("<f", float(heights)) * texels
    else:
        values = struct.pack(f"<{texels}f", *[float(v) for v in heights])
    return struct.pack("<QIIII", int(expected_revision), int(offset_x), int(offset_z), int(width), int(height)) + values


def _payload_sample(points: Sequence[Tuple[float, float]]) -> bytes:
    out = bytearray(struct.pack("<I", len(points)))
    for x, z in points:
        out += struct.pack("<ff", float(x), float(z))
    return bytes(out)


def _parse_samples(body: bytes, count: int) -> List[Dict[str, Any]]:
    samples: List[Dict[str, Any]] = []
    cursor = 0
    for _ in range(count):
        height, nx, ny, nz = struct.unpack_from("<ffff", body, cursor)
        cursor += 16
        samples.append({"height": height, "normal": (nx, ny, nz)})
    return samples


def _payload_scatter(
    cx: int,
    cz: int,
    seed: int,
    min_spacing: float,
    density: float,
    min_height: float,
    max_height: float,
    max_slope_deg: float,
    spawn_entities: bool,
) -> bytes:
    return struct.pack(
        "<iiIfffffBBBB",
        int(cx),
        int(cz),
        int(seed),
        float(min_spacing),
        float(density),
        float(min_height),
        float(max_height),
        float(max_slope_deg),
        1 if spawn_entities else 0,
        0,
        0,
        0,
    )


def _parse_scatter(body: bytes) -> Dict[str, Any]:
    total, returned = struct.unpack_from("<II", body, 0)
    cursor = 8
    instances: List[Dict[str, Any]] = []
    for _ in range(returned):
        px, py, pz, yaw, scale = struct.unpack_from("<fffff", body, cursor)
        cursor += 20
        instances.append({"position": (px, py, pz), "yaw": yaw, "scale": scale})
    return {"total": total, "returned": returned, "instances": instances}


def _payload_capture(
    position: Sequence[float],
    target: Sequence[float],
    width: int,
    height: int,
    image_format: int,
) -> bytes:
    if len(position) != 3 or len(target) != 3:
        raise ValueError("capture_view: position and target must be [x, y, z]")
    return struct.pack(
        "<ffffffIIBBBB",
        float(position[0]),
        float(position[1]),
        float(position[2]),
        float(target[0]),
        float(target[1]),
        float(target[2]),
        int(width),
        int(height),
        int(image_format) & 0xFF,
        0,
        0,
        0,
    )


def _parse_capture(body: bytes) -> CaptureImage:
    width, height, image_format, _p0, _p1, _p2, data_bytes = struct.unpack_from("<IIBBBB I", body, 0)
    data = body[16 : 16 + data_bytes]
    if len(data) != data_bytes:
        raise MaspError("capture_view: PNG body truncated")
    return CaptureImage(width, height, image_format, bytes(data))


# ── M-F2 payload builders / parsers (0x0061..0x0065) ────────────────────────────────────────────


def _play_action(value: Any) -> int:
    """Resolves a play action from an ordinal or a documented name (`'enter_play'` / `'step'` / ...)."""
    if isinstance(value, PlayActionType):
        return int(value)
    if isinstance(value, int) and not isinstance(value, bool):
        if not int(PlayActionType.ENTER_PLAY) <= value <= int(PlayActionType.QUERY_STATE):
            raise ValueError(f"play_control: {value!r} is not a valid EMaspPlayActionType")
        return int(value)
    normalized = "".join(ch for ch in str(value or "").lower() if ch.isalnum())
    aliases = {
        "play": PlayActionType.ENTER_PLAY,
        "enter": PlayActionType.ENTER_PLAY,
        "enterplay": PlayActionType.ENTER_PLAY,
        "stop": PlayActionType.EXIT_PLAY,
        "exit": PlayActionType.EXIT_PLAY,
        "exitplay": PlayActionType.EXIT_PLAY,
        "step": PlayActionType.STEP_FRAMES,
        "stepframes": PlayActionType.STEP_FRAMES,
        "query": PlayActionType.QUERY_STATE,
        "querystate": PlayActionType.QUERY_STATE,
        "state": PlayActionType.QUERY_STATE,
    }
    if normalized in aliases:
        return int(aliases[normalized])
    raise ValueError(f"play_control: {value!r} is not one of {[m.name for m in PlayActionType]}")


def _script_mode(value: Any) -> int:
    """Resolves a script mode from an ordinal or a documented name (`'string'` / `'file'`)."""
    if isinstance(value, ScriptModeType):
        return int(value)
    if isinstance(value, int) and not isinstance(value, bool):
        if not int(ScriptModeType.EXEC_STRING) <= value <= int(ScriptModeType.RELOAD_FILE):
            raise ValueError(f"script_exec: {value!r} is not a valid EMaspScriptModeType")
        return int(value)
    normalized = "".join(ch for ch in str(value or "").lower() if ch.isalnum())
    if normalized in ("", "exec", "execstring", "string", "chunk", "code"):
        return int(ScriptModeType.EXEC_STRING)
    if normalized in ("reload", "reloadfile", "file", "path"):
        return int(ScriptModeType.RELOAD_FILE)
    raise ValueError(f"script_exec: {value!r} is not one of {[m.name for m in ScriptModeType]}")


def _input_event_type(value: Any) -> int:
    """Resolves one injectable input event id from an ordinal or a documented name."""
    if isinstance(value, InputEventType):
        return int(value)
    if isinstance(value, int) and not isinstance(value, bool):
        if value not in _INPUT_EVENT_ORDINALS:
            raise ValueError(f"play_inject_input: {value!r} is not a valid EMaspInputEventType ordinal")
        return int(value)
    normalized = "".join(ch for ch in str(value or "").lower() if ch.isalnum())
    for member in InputEventType:
        if member.name.lower().replace("_", "") == normalized:
            return int(member)
    raise ValueError(
        f"play_inject_input: {value!r} is not one of {[m.name for m in InputEventType]}"
    )


def _payload_capture_sequence(
    frame_count: int,
    keyframes: Sequence[Dict[str, Any]],
    step_dt: float,
    width: int,
    height: int,
    image_format: int,
) -> bytes:
    """`[u32 frameCount][f32 stepDt][u32 w][u32 h][u8 fmt][u8 pad3][u32 keys][keys...]`."""
    frame_total = int(frame_count)
    if not 1 <= frame_total <= CAPTURE_SEQUENCE_MAX_FRAMES:
        raise ValueError(
            f"capture_sequence: frame_count must be in 1..{CAPTURE_SEQUENCE_MAX_FRAMES} (got {frame_count})"
        )
    if not (
        CAPTURE_SEQUENCE_MIN_SIZE <= int(width) <= CAPTURE_SEQUENCE_MAX_WIDTH
        and CAPTURE_SEQUENCE_MIN_SIZE <= int(height) <= CAPTURE_SEQUENCE_MAX_HEIGHT
    ):
        raise ValueError(
            f"capture_sequence: {width}x{height} is outside "
            f"{CAPTURE_SEQUENCE_MIN_SIZE}..{CAPTURE_SEQUENCE_MAX_WIDTH} x "
            f"{CAPTURE_SEQUENCE_MIN_SIZE}..{CAPTURE_SEQUENCE_MAX_HEIGHT}"
        )
    keys = list(keyframes or [])
    if not 1 <= len(keys) <= CAPTURE_SEQUENCE_MAX_KEYFRAMES:
        raise ValueError(
            f"capture_sequence: keyframes must hold 1..{CAPTURE_SEQUENCE_MAX_KEYFRAMES} entries "
            f"(got {len(keys)})"
        )
    out = bytearray(
        struct.pack(
            "<IfIIBBBB I",
            frame_total,
            float(step_dt),
            int(width),
            int(height),
            int(image_format) & 0xFF,
            0,
            0,
            0,
            len(keys),
        )
    )
    for keyframe in keys:
        position = keyframe.get("position", (0.0, 0.0, 0.0))
        target = keyframe.get("target", (0.0, 0.0, 0.0))
        time = float(keyframe.get("t", keyframe.get("time", 0.0)))
        if not 0.0 <= time <= 1.0:
            raise ValueError(f"capture_sequence: keyframe t must be in 0..1 (got {time})")
        if len(tuple(position)) != 3 or len(tuple(target)) != 3:
            raise ValueError("capture_sequence: every keyframe needs a 3-component position and target")
        out += struct.pack(
            "<7f",
            time,
            float(position[0]),
            float(position[1]),
            float(position[2]),
            float(target[0]),
            float(target[1]),
            float(target[2]),
        )
    return bytes(out)


def _parse_capture_sequence(body: bytes) -> Dict[str, Any]:
    if len(body) < 4:
        raise MaspError("CaptureSequenceReq reply truncated (no frameCount)")
    (count,) = struct.unpack_from("<I", body, 0)
    if count > CAPTURE_SEQUENCE_MAX_FRAMES:
        raise MaspError(
            f"CaptureSequenceReq reply carries {count} frames, cap is {CAPTURE_SEQUENCE_MAX_FRAMES}"
        )
    cursor = 4
    frames: List[CaptureFrame] = []
    for _ in range(count):
        if cursor + CAPTURE_SEQUENCE_FRAME_PREFIX_BYTES > len(body):
            raise MaspError("CaptureSequenceReq frame header truncated")
        frame_index, width, height, image_format, _p0, _p1, _p2, data_bytes = struct.unpack_from(
            "<IIIBBBB I", body, cursor
        )
        cursor += CAPTURE_SEQUENCE_FRAME_PREFIX_BYTES
        data = body[cursor : cursor + data_bytes]
        if len(data) != data_bytes:
            raise MaspError("CaptureSequenceReq frame body truncated")
        cursor += data_bytes
        frames.append(CaptureFrame(frame_index, width, height, image_format, bytes(data)))
    return {"frame_count": count, "frames": frames}


def _parse_json_reply(body: bytes) -> Dict[str, Any]:
    """Parses the `[u32 jsonLen][utf8 json]` envelope `0x0062` / `0x0064` / `0x0065` answer."""
    if len(body) < 4:
        raise MaspError("MASP JSON reply truncated (no length prefix)")
    (length,) = struct.unpack_from("<I", body, 0)
    raw = body[4 : 4 + length]
    if len(raw) != length:
        raise MaspError("MASP JSON reply truncated (body shorter than its length)")
    if not raw:
        return {}
    try:
        document = json.loads(raw.decode("utf-8", errors="replace"))
    except (ValueError, TypeError) as error:
        raise MaspError(f"MASP JSON reply is not valid JSON: {error}") from error
    return document if isinstance(document, dict) else {"value": document}


def _payload_play_control(action: Any, frames: int, dt: float) -> bytes:
    action_type = _play_action(action)
    frame_count = int(frames)
    if frame_count < 0:
        raise ValueError("play_control: frames must be a non-negative integer")
    return struct.pack("<BBBBIf", action_type, 0, 0, 0, frame_count, float(dt))


def _payload_inject_input(events: Sequence[Dict[str, Any]]) -> bytes:
    entries = list(events or [])
    if len(entries) > MAX_INPUT_EVENTS:
        raise ValueError(
            f"play_inject_input: {len(entries)} events exceeds the {MAX_INPUT_EVENTS} cap"
        )
    out = bytearray(struct.pack("<I", len(entries)))
    for event in entries:
        event_type = _input_event_type(event.get("type", event.get("event_type")))
        out += struct.pack(
            "<BBH I fff",
            event_type,
            int(event.get("button", 0)) & 0xFF,
            0,
            int(event.get("keyCode", event.get("key_code", 0))) & 0xFFFFFFFF,
            float(event.get("x", 0.0)),
            float(event.get("y", 0.0)),
            float(event.get("wheelDelta", event.get("wheel_delta", 0.0))),
        )
    return bytes(out)


def _payload_script_exec(text: Any, mode: Any) -> bytes:
    mode_type = _script_mode(mode)
    raw = str("" if text is None else text).encode("utf-8")
    if not raw:
        raise ValueError("script_exec: text must not be empty")
    if len(raw) > MAX_SCRIPT_TEXT_BYTES:
        raise ValueError(
            f"script_exec: text is {len(raw)} bytes, cap is {MAX_SCRIPT_TEXT_BYTES}"
        )
    return struct.pack("<BBBB I", mode_type, 0, 0, 0, len(raw)) + raw


# ── M-F1 payload builders / parsers (the JS `masp_client.mjs` mirrors these byte for byte) ──────

_STAGING_STATUS_NAMES = {0: "Active", 1: "Merged", 2: "Discarded"}


def _staging_status_name(status: int) -> str:
    """The `ToString(EMaspStagingStatusType)` name of one status byte."""
    return _STAGING_STATUS_NAMES.get(int(status), f"Status({int(status)})")


def _u64(value: Any) -> int:
    """Coerces a caller-supplied uint64 (int / decimal string) without silent wraparound."""
    if value is None:
        return 0
    number = int(value)
    if number < 0 or number > 0xFFFFFFFFFFFFFFFF:
        raise ValueError(f"{value!r} is not a uint64")
    return number


def _text16(value: Any, cap: int = MAX_TEXT16_BYTES) -> bytes:
    """Appends `[u16 byteLength][utf8 bytes]`, truncated to `cap` exactly like `MaspWriteText16`."""
    raw = str("" if value is None else value).encode("utf-8")[: min(int(cap), MAX_TEXT16_BYTES)]
    return struct.pack("<H", len(raw)) + raw


def _read_text16(body: bytes, cursor: int) -> Tuple[str, int]:
    """Reads one `[u16 byteLength][utf8 bytes]` field; answers `(text, nextCursor)`."""
    if cursor + 2 > len(body):
        raise MaspError("MASP text16 field truncated (no length prefix)")
    (length,) = struct.unpack_from("<H", body, cursor)
    cursor += 2
    if cursor + length > len(body):
        raise MaspError("MASP text16 field truncated (payload shorter than its length)")
    return body[cursor : cursor + length].decode("utf-8", errors="replace"), cursor + length


# (1) `StagingBeginReq (0x0013)` -- `[u16 labelLen][utf8 label]`


def _payload_staging_begin(label: Any) -> bytes:
    return _text16(label, MAX_STAGING_LABEL_BYTES)


def _parse_staging_begin(body: bytes) -> Dict[str, Any]:
    if len(body) < 4:
        raise MaspError("StagingBeginReq reply truncated (no stagingId)")
    (staging_id,) = struct.unpack_from("<I", body, 0)
    return {"staging_id": staging_id}


# (2) `StagingActionReq (0x0014)` -- `[u32 stagingId][u8 actionType][u8 pad[3]]`


def _payload_staging_action(staging_id: int, action: Any) -> bytes:
    ordinal = int(action)
    if not 0 <= ordinal <= int(StagingActionType.DISCARD):
        raise ValueError(f"staging_action: {action!r} is not a valid EMaspStagingActionType")
    return struct.pack("<IBBBB", int(staging_id) & 0xFFFFFFFF, ordinal, 0, 0, 0)


def _parse_staging_action(body: bytes) -> Dict[str, Any]:
    if len(body) < 8:
        raise MaspError("StagingActionReq reply truncated")
    staging_id, status, visible, affected = struct.unpack_from("<IBBH", body, 0)
    return {
        "staging_id": staging_id,
        "status_type": status,
        "status": _staging_status_name(status),
        "preview_visible": bool(visible),
        "affected_entity_count": affected,
    }


# (3) `StagingListReq (0x0015)` -- `[u32 count][count * FMaspStagingInfoRecord]`


def _parse_staging_list(body: bytes) -> Dict[str, Any]:
    if len(body) < 4:
        raise MaspError("StagingListReq reply truncated (no count)")
    (count,) = struct.unpack_from("<I", body, 0)
    cursor = 4
    records: List[Dict[str, Any]] = []
    for _ in range(count):
        if cursor + 10 > len(body):
            raise MaspError("StagingListReq record truncated (no header)")
        staging_id, owner_session_id, status, visible = struct.unpack_from("<IIBB", body, cursor)
        cursor += 10
        label, cursor = _read_text16(body, cursor)
        if cursor + 4 > len(body):
            raise MaspError("StagingListReq record truncated (no entityCount)")
        (entity_count,) = struct.unpack_from("<I", body, cursor)
        cursor += 4
        records.append(
            {
                "staging_id": staging_id,
                "owner_session_id": owner_session_id,
                "status_type": status,
                "status": _staging_status_name(status),
                "preview_visible": bool(visible),
                "label": label,
                "entity_count": entity_count,
            }
        )
    return {"count": count, "stagings": records}


# (4) `EntityBatchSpawnPrefabReq (0x0034)` -- `[u32 count][count * FMaspPrefabSpawnRecord (52 B)]`


def _payload_prefab_spawn(records: Sequence[Dict[str, Any]]) -> bytes:
    out = bytearray(struct.pack("<I", len(records)))
    for record in records:
        position = record.get("position", (0.0, 0.0, 0.0))
        rotation = record.get("rotation", (0.0, 0.0, 0.0))
        scale = record.get("scale", (1.0, 1.0, 1.0))
        out += struct.pack(
            "<QQ",
            _u64(record.get("guidHigh", record.get("guid_high", 0))),
            _u64(record.get("guidLow", record.get("guid_low", 0))),
        )
        out += struct.pack(
            "<9f",
            *[float(v) for v in position],
            *[float(v) for v in rotation],
            *[float(v) for v in scale],
        )
    return bytes(out)


def _parse_entity_handles(body: bytes) -> Dict[str, Any]:
    if len(body) < 4:
        raise MaspError("entity handle reply truncated (no count)")
    (count,) = struct.unpack_from("<I", body, 0)
    if len(body) < 4 + count * 8:
        raise MaspError(f"entity handle reply truncated: {count} handles need {count * 8} bytes")
    handles = []
    for index in range(count):
        entity_index, generation = struct.unpack_from("<II", body, 4 + index * 8)
        handles.append(EntityHandle(entity_index, generation))
    return {"count": count, "handles": handles}


# (5) `EntityComponentPatchJsonReq (0x0035)`


def _payload_component_patch(
    index: int,
    generation: int,
    expected_revision: Any,
    component_name: Any,
    patch_json: Any,
) -> bytes:
    if isinstance(patch_json, (dict, list)):
        json_bytes = json.dumps(patch_json, separators=(",", ":")).encode("utf-8")
    else:
        json_bytes = str("" if patch_json is None else patch_json).encode("utf-8")
    if not json_bytes:
        raise ValueError("entity_component_patch_json: patch_json must not be empty")
    if len(json_bytes) > MAX_COMPONENT_PATCH_JSON_BYTES:
        raise ValueError(
            f"entity_component_patch_json: patch_json is {len(json_bytes)} bytes, "
            f"cap is {MAX_COMPONENT_PATCH_JSON_BYTES}"
        )
    return (
        struct.pack("<IIQ", int(index) & 0xFFFFFFFF, int(generation) & 0xFFFFFFFF, _u64(expected_revision))
        + _text16(component_name)
        + struct.pack("<I", len(json_bytes))
        + json_bytes
    )


def _parse_component_patch(body: bytes) -> Dict[str, Any]:
    if len(body) < 16:
        raise MaspError("EntityComponentPatchJsonReq reply truncated")
    index, generation, new_revision = struct.unpack_from("<IIQ", body, 0)
    return {"index": index, "generation": generation, "new_revision": new_revision}


# (6) `EntityListReq (0x0036)` -- `[u32 total][u32 returned][returned * 84 B]`


def _payload_entity_list(offset: int, limit: int) -> bytes:
    return struct.pack("<II", max(0, int(offset)) & 0xFFFFFFFF, max(0, int(limit)) & 0xFFFFFFFF)


def _parse_entity_list(body: bytes) -> Dict[str, Any]:
    if len(body) < 8:
        raise MaspError("EntityListReq reply truncated (no total / returned)")
    total, returned = struct.unpack_from("<II", body, 0)
    trailing = len(body) - 8
    if returned == 0 and trailing != 0:
        raise MaspError(f"EntityListReq: 0 records but {trailing} trailing body bytes")
    stride = (trailing // returned) if returned else ENTITY_LIST_RECORD_BYTES
    if returned and trailing % returned != 0:
        raise MaspError(
            f"EntityListReq: {trailing} body bytes do not divide into {returned} records"
        )
    if stride != ENTITY_LIST_RECORD_BYTES:
        raise MaspError(
            f"EntityListReq: stride {stride} != {ENTITY_LIST_RECORD_BYTES} "
            f"(bodyBytes={len(body)}, returned={returned})"
        )
    cursor = 8
    records: List[Dict[str, Any]] = []
    for _ in range(returned):
        start = cursor
        index, generation, revision = struct.unpack_from("<IIQ", body, cursor)
        cursor += 16
        staging_id, mesh_id = struct.unpack_from("<II", body, cursor)
        cursor += 8
        position = struct.unpack_from("<fff", body, cursor)
        cursor += 12
        scale = struct.unpack_from("<fff", body, cursor)
        cursor += 12
        color = struct.unpack_from("<ffff", body, cursor)
        cursor += 16
        visible = body[cursor]
        cursor += 4  # u8 visible + pad[3]
        guid_high, guid_low = struct.unpack_from("<QQ", body, cursor)
        cursor += 16
        if cursor - start != stride:
            raise MaspError(
                f"EntityListReq: record {len(records)} consumed {cursor - start} bytes, expected {stride}"
            )
        records.append(
            {
                "index": index,
                "generation": generation,
                "revision": revision,
                "staging_id": staging_id,
                "mesh_id": mesh_id,
                "has_mesh_render": mesh_id != 0xFFFFFFFF,
                "position": position,
                "scale": scale,
                "color": color,
                "visible": bool(visible),
                "guid_high": guid_high,
                "guid_low": guid_low,
            }
        )
    return {"total": total, "returned": returned, "stride": stride, "records": records}


# (7) `WorldSaveDirtyRegionsReq (0x0037)`


def _payload_world_save(
    world_dir: Any,
    save_all: bool,
    cell_size_metres: float,
    default_layer_name: Any,
) -> bytes:
    if not str(world_dir or ""):
        raise ValueError("world_save_dirty_regions: world_dir is required")
    return (
        _text16(world_dir, MAX_DIRECTORY_PATH_BYTES)
        + struct.pack("<BBBB", 1 if save_all else 0, 0, 0, 0)
        + struct.pack("<f", float(cell_size_metres))
        + _text16(default_layer_name, MAX_STAGING_LABEL_BYTES)
    )


def _parse_world_save(body: bytes) -> Dict[str, Any]:
    if len(body) < 16:
        raise MaspError("WorldSaveDirtyRegionsReq reply truncated")
    saved_entities, saved_regions, saved_layers, json_bytes = struct.unpack_from("<IIII", body, 0)
    raw = body[16 : 16 + json_bytes]
    if len(raw) != json_bytes:
        raise MaspError("WorldSaveDirtyRegionsReq reply truncated (writtenFilesJson)")
    written_files_json = raw.decode("utf-8", errors="replace")
    try:
        parsed = json.loads(written_files_json)
    except (ValueError, TypeError):
        parsed = []
    return {
        "saved_entities": saved_entities,
        "saved_regions": saved_regions,
        "saved_layers": saved_layers,
        "written_files": parsed if isinstance(parsed, list) else [],
        "written_files_json": written_files_json,
    }


# (8) `WorldLoadDirectoryReq (0x0038)`


def _payload_world_load(world_dir: Any, clear_first: bool) -> bytes:
    if not str(world_dir or ""):
        raise ValueError("world_load_directory: world_dir is required")
    return _text16(world_dir, MAX_DIRECTORY_PATH_BYTES) + struct.pack("<BBBB", 1 if clear_first else 0, 0, 0, 0)


def _parse_world_load(body: bytes) -> Dict[str, Any]:
    if len(body) < 12:
        raise MaspError("WorldLoadDirectoryReq reply truncated")
    spawned, regions, layers = struct.unpack_from("<III", body, 0)
    return {"spawned_entities": spawned, "loaded_regions": regions, "loaded_layers": layers}


# (9) `AssetScanContentReq (0x0041)`


def _payload_asset_scan(directory: Any) -> bytes:
    if not str(directory or ""):
        raise ValueError("asset_scan_content: directory is required")
    return _text16(directory, MAX_DIRECTORY_PATH_BYTES)


def _parse_asset_scan(body: bytes) -> Dict[str, Any]:
    if len(body) < 4:
        raise MaspError("AssetScanContentReq reply truncated")
    (indexed,) = struct.unpack_from("<I", body, 0)
    return {"indexed_count": indexed}


# (10) `AssetReloadReq (0x0042)`


def _payload_asset_reload(guid_high: Any, guid_low: Any) -> bytes:
    return struct.pack("<QQ", _u64(guid_high), _u64(guid_low))


def _parse_asset_reload(body: bytes) -> Dict[str, Any]:
    return {"reloaded": bool(body[0]) if body else True}


# (11) `MaterialAssignSlotReq (0x0043)`


def _payload_material_slot(
    index: int,
    generation: int,
    slot_index: int,
    guid_high: Any,
    guid_low: Any,
) -> bytes:
    return struct.pack(
        "<III",
        int(index) & 0xFFFFFFFF,
        int(generation) & 0xFFFFFFFF,
        int(slot_index) & 0xFFFFFFFF,
    ) + struct.pack("<QQ", _u64(guid_high), _u64(guid_low))


def _parse_material_slot(body: bytes) -> Dict[str, Any]:
    if len(body) < 20:
        raise MaspError("MaterialAssignSlotReq reply truncated")
    index, generation, slot_index, new_revision = struct.unpack_from("<IIIQ", body, 0)
    return {
        "index": index,
        "generation": generation,
        "slot_index": slot_index,
        "new_revision": new_revision,
    }


# ── The asynchronous client (the one the 100-agent example uses) ───────────────────────────────


class AsyncMaspClient:
    """One `MASP/1` connection with arbitrary request pipelining, driven by `asyncio`."""

    def __init__(self, host: str = "127.0.0.1", port: int = 19900, name: str = "python-agent", token: str = "",
                 request_timeout: float = 30.0):
        self.host = host
        self.port = port
        self.name = name
        self.token = token
        self.request_timeout = request_timeout
        self.session_id = 0
        self.hello: Dict[str, Any] = {}
        self.last_world_delta: Optional[WorldDeltaEvent] = None
        self._world_delta_handlers: List[Callable[[WorldDeltaEvent], None]] = []
        self._reader_task: Optional[asyncio.Task] = None
        self._writer: Optional[asyncio.StreamWriter] = None
        self._pending: Dict[int, Tuple[asyncio.Future, float]] = {}
        self._next_request_id = 1
        self._closed = False
        self._read_lock = asyncio.Lock()

    # ── Lifetime ────────────────────────────────────────────────────────────────────────────

    @classmethod
    async def connect(cls, host: str = "127.0.0.1", port: int = 19900, name: str = "python-agent",
                      token: str = "", request_timeout: float = 30.0) -> "AsyncMaspClient":
        client = cls(host, port, name, token, request_timeout)
        reader, writer = await asyncio.wait_for(
            asyncio.open_connection(host, port), timeout=min(request_timeout, 10.0)
        )
        client._writer = writer
        client._reader_task = asyncio.create_task(client._read_loop(reader))
        client.hello = await client._hello()
        return client

    async def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        if self._reader_task is not None:
            self._reader_task.cancel()
            try:
                await self._reader_task
            except (asyncio.CancelledError, Exception):  # noqa: BLE001 - a cancelled reader is expected
                pass
        if self._writer is not None:
            try:
                self._writer.close()
                await self._writer.wait_closed()
            except Exception:  # noqa: BLE001 - the peer may already be gone
                pass
        for future, _ in self._pending.values():
            if not future.done():
                future.set_exception(MaspError("MASP session closed"))
        self._pending.clear()

    # ── Transport ───────────────────────────────────────────────────────────────────────────

    async def _read_loop(self, reader: asyncio.StreamReader) -> None:
        try:
            while not self._closed:
                header = await reader.readexactly(HEADER_BYTES)
                magic, _version, message_type, payload_bytes, request_id, _session_id = decode_header(header)
                if magic != MAGIC:
                    raise MaspError(f"MASP magic mismatch: 0x{magic:08X}")
                if payload_bytes > MAX_PAYLOAD_BYTES:
                    raise MaspError("MASP payload above the 8 MiB cap")
                payload = await reader.readexactly(payload_bytes) if payload_bytes else b""
                # An EVENT is not a reply: it carries `requestId == 0` and must never be matched
                # against the pending table (that would drop it or mis-resolve an unrelated request).
                if message_type == MessageType.WORLD_DELTA_EVENT:
                    self._dispatch_world_delta(payload)
                    continue
                entry = self._pending.pop(request_id, None)
                if entry is None:
                    continue  # an unmatched frame (an event or a late reply) is not an error
                future, _deadline = entry
                if not future.done():
                    future.set_result((message_type, payload))
        except asyncio.IncompleteReadError:
            self._fail_all(MaspError("MASP connection closed by the host"))
        except asyncio.CancelledError:
            raise
        except Exception as error:  # noqa: BLE001 - every transport failure fails the in-flight requests
            self._fail_all(error if isinstance(error, MaspError) else MaspError(str(error)))

    def _fail_all(self, error: Exception) -> None:
        self._closed = True
        for future, _ in self._pending.values():
            if not future.done():
                future.set_exception(error)
        self._pending.clear()

    # ── The `WorldDeltaEvent (0x9000)` broadcast ───────────────────────────────────────────

    def on_world_delta(self, handler: Callable[[WorldDeltaEvent], None]) -> Callable[[], None]:
        """Subscribes to decoded `WorldDeltaEvent` broadcasts; answers the unsubscribe callable."""
        self._world_delta_handlers.append(handler)

        def unsubscribe() -> None:
            try:
                self._world_delta_handlers.remove(handler)
            except ValueError:
                pass

        return unsubscribe

    def _dispatch_world_delta(self, payload: bytes) -> None:
        try:
            event = parse_world_delta_event(payload)
        except MaspError:
            # A malformed broadcast must never break the read loop.
            return
        self.last_world_delta = event
        for handler in list(self._world_delta_handlers):
            try:
                handler(event)
            except Exception:  # noqa: BLE001 - a subscriber must never break the transport
                pass

    async def request(self, message_type: int, payload: bytes = b"", timeout: Optional[float] = None) -> MaspReply:
        """Sends one request and resolves with the decoded `GenericResponse` (never serialized)."""
        if self._closed or self._writer is None:
            raise MaspError("MASP session is closed")
        request_id = self._next_request_id
        self._next_request_id += 1
        loop = asyncio.get_running_loop()
        future: asyncio.Future = loop.create_future()
        self._pending[request_id] = (future, loop.time() + (timeout or self.request_timeout))
        self._writer.write(encode_frame(message_type, request_id, payload))
        await self._writer.drain()
        effective = timeout or self.request_timeout
        try:
            message_type, response_payload = await asyncio.wait_for(future, timeout=effective)
        except asyncio.TimeoutError as error:
            self._pending.pop(request_id, None)
            raise MaspError(f"MASP request 0x{message_type:04X} timed out after {effective}s") from error
        # `HelloResponse` is its OWN 24-byte envelope, NOT a `GenericResponse`: decoding it as one would
        # read the trailing `heightScale` float as a body length. Only the generic reply carries a body.
        if message_type == MessageType.GENERIC_RESPONSE:
            return decode_generic_response(response_payload)
        return MaspReply(status=Status.OK, op_type=message_type, world_epoch=0, revision=0, body=response_payload)

    async def call(self, message_type: int, payload: bytes = b"", timeout: Optional[float] = None) -> MaspReply:
        """Like `request`, but raises `MaspStatusError` unless the answer is `Ok`."""
        reply = await self.request(message_type, payload, timeout)
        if reply.status != Status.OK:
            raise MaspStatusError(reply.status, message_type)
        return reply

    # ── Handshake ──────────────────────────────────────────────────────────────────────────

    async def _hello(self) -> Dict[str, Any]:
        reply = await self.call(MessageType.HELLO_REQUEST, _payload_hello(self.name, self.token))
        hello = _parse_hello(reply.body)
        self.session_id = hello["session_id"]
        return hello

    async def ping(self, token: str = "ping") -> str:
        reply = await self.call(MessageType.PING_REQUEST, token.encode("utf-8"))
        return reply.body.decode("utf-8", errors="replace")

    # ── Leases ─────────────────────────────────────────────────────────────────────────────

    async def acquire_lease(self, cells: Sequence[Tuple[int, int]], mode: int = LeaseMode.ADDITIVE,
                            ttl_ms: int = 30000) -> Dict[str, Any]:
        reply = await self.call(MessageType.LEASE_ACQUIRE_REQUEST, _payload_cells(int(mode), ttl_ms, cells))
        cell_count = struct.unpack_from("<I", reply.body, 0)[0] if len(reply.body) >= 4 else len(cells)
        return {"cell_count": cell_count}

    async def release_lease(self, cells: Sequence[Tuple[int, int]]) -> Dict[str, Any]:
        reply = await self.call(MessageType.LEASE_RELEASE_REQUEST, _payload_release(cells))
        released = struct.unpack_from("<I", reply.body, 0)[0] if len(reply.body) >= 4 else 0
        return {"released": released}

    async def query_leases(self) -> List[Dict[str, Any]]:
        reply = await self.call(MessageType.LEASE_QUERY_REQUEST, b"")
        return _parse_leases(reply.body)

    # ── Terrain ────────────────────────────────────────────────────────────────────────────

    async def terrain_brush_delta(self, offset_x: int, offset_z: int, width: int, height: int,
                                  deltas: Any, splats: Optional[bytes] = None) -> Dict[str, Any]:
        reply = await self.call(
            MessageType.TERRAIN_BRUSH_DELTA_REQ,
            _payload_brush(offset_x, offset_z, width, height, deltas, splats),
        )
        texels, revision = struct.unpack_from("<IQ", reply.body, 0) if len(reply.body) >= 12 else (0, 0)
        return {"texels": texels, "revision": revision}

    async def terrain_set_height(self, offset_x: int, offset_z: int, width: int, height: int,
                                 heights: Any, expected_revision: int = 0) -> Dict[str, Any]:
        reply = await self.call(
            MessageType.TERRAIN_SET_HEIGHT_REQ,
            _payload_set_height(expected_revision, offset_x, offset_z, width, height, heights),
        )
        texels, revision = struct.unpack_from("<IQ", reply.body, 0) if len(reply.body) >= 12 else (0, 0)
        return {"texels": texels, "revision": revision}

    async def terrain_sample(self, points: Sequence[Tuple[float, float]]) -> List[Dict[str, Any]]:
        reply = await self.call(MessageType.TERRAIN_SAMPLE_REQ, _payload_sample(points))
        return _parse_samples(reply.body, len(points))

    # ── ECS ────────────────────────────────────────────────────────────────────────────────

    async def entity_batch_create(self, records: Sequence[Dict[str, Any]]) -> Dict[str, Any]:
        payload = bytearray(struct.pack("<I", len(records)))
        for record in records:
            position = record.get("position", (0.0, 0.0, 0.0))
            rotation = record.get("rotation", (0.0, 0.0, 0.0))
            scale = record.get("scale", (1.0, 1.0, 1.0))
            color = record.get("color", (1.0, 1.0, 1.0, 1.0))
            payload += struct.pack("<9f", *[float(v) for v in position], *[float(v) for v in rotation],
                                   *[float(v) for v in scale])
            payload += struct.pack("<I", int(record.get("meshId", 0)))
            payload += struct.pack("<4f", *[float(v) for v in color])
        reply = await self.call(MessageType.ENTITY_BATCH_CREATE_REQ, bytes(payload))
        (count,) = struct.unpack_from("<I", reply.body, 0)
        handles = []
        for index in range(count):
            entity_index, generation = struct.unpack_from("<II", reply.body, 4 + index * 8)
            handles.append(EntityHandle(entity_index, generation))
        return {"count": count, "handles": handles}

    async def entity_batch_destroy(self, handles: Sequence[EntityHandle]) -> Dict[str, Any]:
        payload = bytearray(struct.pack("<I", len(handles)))
        for handle in handles:
            payload += struct.pack("<II", handle.index, handle.generation)
        reply = await self.call(MessageType.ENTITY_BATCH_DESTROY_REQ, bytes(payload))
        count = struct.unpack_from("<I", reply.body, 0)[0] if len(reply.body) >= 4 else len(handles)
        return {"count": count}

    async def scene_summary(self) -> Dict[str, Any]:
        reply = await self.call(MessageType.SCENE_SUMMARY_REQ, b"")
        entity_count, active_sessions, world_epoch, pending, active_leases = struct.unpack_from("<IIQII", reply.body, 0)
        return {
            "entity_count": entity_count,
            "active_sessions": active_sessions,
            "world_epoch": world_epoch,
            "has_pending_dirty_regions": bool(pending),
            "active_leases": active_leases,
        }

    # ── M-F1: staging (0x0013..0x0015) ──────────────────────────────────────────────────────

    async def staging_begin(self, label: str = "") -> Dict[str, Any]:
        """`StagingBeginReq`: opens a staging scope owned by THIS session; answers its id."""
        reply = await self.call(MessageType.STAGING_BEGIN_REQ, _payload_staging_begin(label))
        return {**_parse_staging_begin(reply.body), "world_epoch": reply.world_epoch}

    async def staging_action(self, staging_id: int, action: Any = StagingActionType.PREVIEW_ON) -> Dict[str, Any]:
        """`StagingActionReq`: preview on / off, merge (publish) or discard (destroy)."""
        reply = await self.call(
            MessageType.STAGING_ACTION_REQ, _payload_staging_action(staging_id, action)
        )
        return {**_parse_staging_action(reply.body), "world_epoch": reply.world_epoch}

    async def staging_list(self) -> Dict[str, Any]:
        """`StagingListReq`: the whole staging table (id, owner, status, preview flag, count)."""
        reply = await self.call(MessageType.STAGING_LIST_REQ, b"")
        return {**_parse_staging_list(reply.body), "world_epoch": reply.world_epoch}

    # ── M-F1: prefab spawn (0x0034) / reflected patch (0x0035) / paged list (0x0036) ─────────

    async def entity_batch_spawn_prefab(self, records: Sequence[Dict[str, Any]]) -> Dict[str, Any]:
        """`EntityBatchSpawnPrefabReq`: instances prefab hierarchies by stable asset guid."""
        reply = await self.call(
            MessageType.ENTITY_BATCH_SPAWN_PREFAB_REQ, _payload_prefab_spawn(records)
        )
        return {**_parse_entity_handles(reply.body), "world_epoch": reply.world_epoch}

    async def entity_component_patch_json(
        self,
        index: int,
        generation: int,
        component_name: Any,
        patch_json: Any,
        expected_revision: Any = 0,
    ) -> Dict[str, Any]:
        """`EntityComponentPatchJsonReq`: an OCC-guarded reflected JSON delta patch."""
        reply = await self.call(
            MessageType.ENTITY_COMPONENT_PATCH_JSON_REQ,
            _payload_component_patch(index, generation, expected_revision, component_name, patch_json),
        )
        return {**_parse_component_patch(reply.body), "world_epoch": reply.world_epoch}

    async def entity_list(self, offset: int = 0, limit: int = 0) -> Dict[str, Any]:
        """`EntityListReq`: one page of the 84-byte live entity read model."""
        reply = await self.call(MessageType.ENTITY_LIST_REQ, _payload_entity_list(offset, limit))
        return {**_parse_entity_list(reply.body), "world_epoch": reply.world_epoch}

    # ── M-F1: OFPA partition save (0x0037) / directory load (0x0038) ─────────────────────────

    async def world_save_dirty_regions(
        self,
        world_dir: Any,
        save_all: bool = False,
        cell_size_metres: float = 64.0,
        default_layer_name: Any = "",
    ) -> Dict[str, Any]:
        """`WorldSaveDirtyRegionsReq`: writes THIS session's dirty entities (or the whole world)."""
        reply = await self.call(
            MessageType.WORLD_SAVE_DIRTY_REGIONS_REQ,
            _payload_world_save(world_dir, save_all, cell_size_metres, default_layer_name),
        )
        return {**_parse_world_save(reply.body), "world_epoch": reply.world_epoch}

    async def world_load_directory(self, world_dir: Any, clear_first: bool = True) -> Dict[str, Any]:
        """`WorldLoadDirectoryReq`: reads an OFPA world directory back into the active world."""
        reply = await self.call(
            MessageType.WORLD_LOAD_DIRECTORY_REQ, _payload_world_load(world_dir, clear_first)
        )
        return {**_parse_world_load(reply.body), "world_epoch": reply.world_epoch}

    # ── M-F1: asset scan (0x0041) / reload (0x0042) / material slot (0x0043) ─────────────────

    async def asset_scan_content(self, directory: Any) -> Dict[str, Any]:
        """`AssetScanContentReq`: indexes every `*.masset` header under a content root."""
        reply = await self.call(MessageType.ASSET_SCAN_CONTENT_REQ, _payload_asset_scan(directory))
        return {**_parse_asset_scan(reply.body), "directory": str(directory), "world_epoch": reply.world_epoch}

    async def asset_reload(self, guid_high: Any, guid_low: Any) -> Dict[str, Any]:
        """`AssetReloadReq`: hot-reloads one RESIDENT asset behind its stable guid."""
        reply = await self.call(
            MessageType.ASSET_RELOAD_REQ, _payload_asset_reload(guid_high, guid_low)
        )
        return {
            **_parse_asset_reload(reply.body),
            "guid_high": _u64(guid_high),
            "guid_low": _u64(guid_low),
            "world_epoch": reply.world_epoch,
        }

    async def material_assign_slot(
        self,
        index: int,
        generation: int,
        slot_index: int = 0,
        guid_high: Any = 0,
        guid_low: Any = 0,
    ) -> Dict[str, Any]:
        """`MaterialAssignSlotReq`: binds one persistent material guid to one MeshRender slot."""
        reply = await self.call(
            MessageType.MATERIAL_ASSIGN_SLOT_REQ,
            _payload_material_slot(index, generation, slot_index, guid_high, guid_low),
        )
        return {**_parse_material_slot(reply.body), "world_epoch": reply.world_epoch}

    # ── PCG ────────────────────────────────────────────────────────────────────────────────

    async def pcg_scatter_cell(self, cx: int, cz: int, seed: int = 1, min_spacing: float = 8.0,
                               density: float = 0.8, min_height: float = 0.0, max_height: float = 300.0,
                               max_slope_deg: float = 60.0, spawn_entities: bool = False) -> Dict[str, Any]:
        reply = await self.call(
            MessageType.PCG_SCATTER_CELL_REQ,
            _payload_scatter(cx, cz, seed, min_spacing, density, min_height, max_height, max_slope_deg, spawn_entities),
        )
        return _parse_scatter(reply.body)

    # ── Per-agent history ──────────────────────────────────────────────────────────────────

    async def agent_undo(self, force: bool = False) -> Dict[str, Any]:
        reply = await self.call(MessageType.AGENT_UNDO_REQ, bytes([1 if force else 0]))
        op_type = reply.body[0] if len(reply.body) >= 1 else 0
        ok = bool(reply.body[1]) if len(reply.body) >= 2 else True
        depth = struct.unpack_from("<H", reply.body, 2)[0] if len(reply.body) >= 4 else 0
        return {"op_type": op_type, "ok": ok, "undo_depth": depth}

    async def agent_redo(self, force: bool = False) -> Dict[str, Any]:
        reply = await self.call(MessageType.AGENT_REDO_REQ, bytes([1 if force else 0]))
        op_type = reply.body[0] if len(reply.body) >= 1 else 0
        ok = bool(reply.body[1]) if len(reply.body) >= 2 else True
        depth = struct.unpack_from("<H", reply.body, 2)[0] if len(reply.body) >= 4 else 0
        return {"op_type": op_type, "ok": ok, "undo_depth": depth}

    # ── The AI eye + control ───────────────────────────────────────────────────────────────

    async def capture_view(self, position: Sequence[float], target: Sequence[float], width: int = 320,
                           height: int = 180, image_format: int = 0) -> CaptureImage:
        """ONE asynchronous offscreen render. The engine answers 2-3 frames later (never a stall)."""
        reply = await self.call(
            MessageType.CAPTURE_VIEW_REQ,
            _payload_capture(position, target, width, height, image_format),
            timeout=max(self.request_timeout, 60.0),
        )
        return _parse_capture(reply.body)

    async def engine_shutdown(self) -> Dict[str, Any]:
        """Asks the host to exit gracefully (`exit 0`)."""
        reply = await self.call(MessageType.ENGINE_SHUTDOWN_REQ, b"")
        return {"requested": True, "world_epoch": reply.world_epoch}

    # ── M-F2: sequence capture (0x0061) / play control (0x0062) / input (0x0063) / script (0x0064) /
    #          telemetry (0x0065) ────────────────────────────────────────────────────────────────

    async def capture_sequence(
        self,
        frame_count: int,
        keyframes: Sequence[Dict[str, Any]],
        step_dt: float = 0.0,
        width: int = 320,
        height: int = 180,
        image_format: int = 0,
    ) -> Dict[str, Any]:
        """`CaptureSequenceReq`: N poses interpolated along the keyframes, one per host frame, async pool.

        The reply lands once the LAST frame was encoded on a worker thread, so this call gets a much
        longer deadline than a query.
        """
        reply = await self.call(
            MessageType.CAPTURE_SEQUENCE_REQ,
            _payload_capture_sequence(frame_count, keyframes, step_dt, width, height, image_format),
            timeout=max(self.request_timeout, 120.0),
        )
        return {**_parse_capture_sequence(reply.body), "world_epoch": reply.world_epoch}

    async def play_control(
        self,
        action: Any = PlayActionType.QUERY_STATE,
        frames: int = 0,
        dt: float = 0.0,
    ) -> Dict[str, Any]:
        """`PlayControlReq`: enter / exit play mode, arm a fixed-step latch, or query the play clock."""
        reply = await self.call(
            MessageType.PLAY_CONTROL_REQ, _payload_play_control(action, frames, dt)
        )
        document = _parse_json_reply(reply.body)
        return {
            "play_mode": bool(document.get("playMode", False)),
            "entity_count": int(document.get("entityCount", 0) or 0),
            "frame_index": int(document.get("frameIndex", 0) or 0),
            "elapsed_seconds": float(document.get("elapsedSeconds", 0.0) or 0.0),
            "pending_step_frames": int(document.get("pendingStepFrames", 0) or 0),
            "action_type": _play_action(action),
            "world_epoch": reply.world_epoch,
        }

    async def play_inject_input(self, events: Sequence[Dict[str, Any]]) -> Dict[str, Any]:
        """`PlayInjectInputReq`: publishes ONE deterministic `Input.*` snapshot (no OS event involved)."""
        reply = await self.call(
            MessageType.PLAY_INJECT_INPUT_REQ, _payload_inject_input(events)
        )
        injected = struct.unpack_from("<I", reply.body, 0)[0] if len(reply.body) >= 4 else 0
        return {
            "injected_count": injected,
            "events": len(list(events or [])),
            "world_epoch": reply.world_epoch,
        }

    async def script_exec(self, text: Any, mode: Any = ScriptModeType.EXEC_STRING) -> Dict[str, Any]:
        """`ScriptExecReq`: runs one chunk / file and reports the value or the VM's error verbatim."""
        reply = await self.call(MessageType.SCRIPT_EXEC_REQ, _payload_script_exec(text, mode))
        document = _parse_json_reply(reply.body)
        return {
            "succeeded": bool(document.get("succeeded", False)),
            "value_type": str(document.get("valueType", "nil")),
            "value": str(document.get("value", "")),
            "error": str(document.get("error", "")),
            "mode_type": _script_mode(mode),
            "world_epoch": reply.world_epoch,
        }

    async def inspect_telemetry(self) -> Dict[str, Any]:
        """`InspectTelemetryReq`: GPU timings + memory + recent logs + world counters in one document."""
        reply = await self.call(MessageType.INSPECT_TELEMETRY_REQ, b"")
        document = _parse_json_reply(reply.body)
        gpu = document.get("gpuTimings") or {}
        memory = document.get("memory") or {}
        logs = document.get("recentLogs")
        return {
            **document,
            "world_epoch": int(document.get("worldEpoch", 0) or 0),
            "entity_count": int(document.get("entityCount", 0) or 0),
            "active_sessions": int(document.get("activeSessions", 0) or 0),
            "play_mode": bool(document.get("playMode", False)),
            "frame_index": int(document.get("frameIndex", 0) or 0),
            "elapsed_seconds": float(document.get("elapsedSeconds", 0.0) or 0.0),
            "gpu_timings": {
                "available": bool(gpu.get("available", False)),
                "total_ms": float(gpu.get("totalMs", 0.0) or 0.0),
                "passes": list(gpu.get("passes") or []),
            },
            "memory": {
                "current_bytes": int(memory.get("currentBytes", 0) or 0),
                "peak_bytes": int(memory.get("peakBytes", 0) or 0),
                "tag_count": int(memory.get("tagCount", 0) or 0),
            },
            "recent_logs": list(logs) if isinstance(logs, list) else [],
        }


# ── The synchronous client (scripts, notebooks, quick probes) ──────────────────────────────────


class MaspClient:
    """A blocking `MASP/1` client with a background reader thread (same wire, no `asyncio`)."""

    def __init__(self, host: str = "127.0.0.1", port: int = 19900, name: str = "python-agent",
                 token: str = "", request_timeout: float = 30.0):
        self.host = host
        self.port = port
        self.name = name
        self.token = token
        self.request_timeout = request_timeout
        self.session_id = 0
        self.hello: Dict[str, Any] = {}
        self.last_world_delta: Optional[WorldDeltaEvent] = None
        self._world_delta_handlers: List[Callable[[WorldDeltaEvent], None]] = []
        self._socket: Optional[socket.socket] = None
        self._pending: Dict[int, Dict[str, Any]] = {}
        self._pending_lock = threading.Lock()
        self._next_request_id = 1
        self._closed = False
        self._reader: Optional[threading.Thread] = None

    @classmethod
    def connect(cls, host: str = "127.0.0.1", port: int = 19900, name: str = "python-agent",
                token: str = "", request_timeout: float = 30.0) -> "MaspClient":
        client = cls(host, port, name, token, request_timeout)
        client._socket = socket.create_connection((host, port), timeout=min(request_timeout, 10.0))
        client._socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        client._reader = threading.Thread(target=client._read_loop, name="MaspClientReader", daemon=True)
        client._reader.start()
        client.hello = client._hello()
        return client

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        if self._socket is not None:
            try:
                self._socket.close()
            except OSError:
                pass
        with self._pending_lock:
            for entry in self._pending.values():
                entry["event"].set()
            self._pending.clear()

    def _read_loop(self) -> None:
        sock = self._socket
        try:
            while not self._closed and sock is not None:
                header = self._recv_exact(sock, HEADER_BYTES)
                magic, _version, message_type, payload_bytes, request_id, _session_id = decode_header(header)
                if magic != MAGIC:
                    break
                payload = self._recv_exact(sock, payload_bytes) if payload_bytes else b""
                # An EVENT is not a reply (`requestId == 0`): dispatch it, never treat it as unknown.
                if message_type == MessageType.WORLD_DELTA_EVENT:
                    self._dispatch_world_delta(payload)
                    continue
                with self._pending_lock:
                    entry = self._pending.pop(request_id, None)
                if entry is not None:
                    entry["payload"] = payload
                    entry["type"] = message_type
                    entry["event"].set()
        except OSError:
            pass
        finally:
            with self._pending_lock:
                for entry in self._pending.values():
                    entry["event"].set()
                self._pending.clear()
            self._closed = True

    @staticmethod
    def _recv_exact(sock: socket.socket, size: int) -> bytes:
        chunks = bytearray()
        while len(chunks) < size:
            chunk = sock.recv(size - len(chunks))
            if not chunk:
                raise MaspError("MASP connection closed by the host")
            chunks += chunk
        return bytes(chunks)

    def on_world_delta(self, handler: Callable[[WorldDeltaEvent], None]) -> Callable[[], None]:
        """Subscribes to decoded `WorldDeltaEvent` broadcasts; answers the unsubscribe callable."""
        self._world_delta_handlers.append(handler)

        def unsubscribe() -> None:
            try:
                self._world_delta_handlers.remove(handler)
            except ValueError:
                pass

        return unsubscribe

    def _dispatch_world_delta(self, payload: bytes) -> None:
        try:
            event = parse_world_delta_event(payload)
        except MaspError:
            return
        self.last_world_delta = event
        for handler in list(self._world_delta_handlers):
            try:
                handler(event)
            except Exception:  # noqa: BLE001 - a subscriber must never break the transport
                pass

    def request(self, message_type: int, payload: bytes = b"", timeout: Optional[float] = None) -> MaspReply:
        if self._closed or self._socket is None:
            raise MaspError("MASP session is closed")
        request_id = self._next_request_id
        self._next_request_id += 1
        event = threading.Event()
        entry: Dict[str, Any] = {"event": event, "payload": None}
        with self._pending_lock:
            self._pending[request_id] = entry
        self._socket.sendall(encode_frame(message_type, request_id, payload))
        if not event.wait(timeout or self.request_timeout):
            with self._pending_lock:
                self._pending.pop(request_id, None)
            raise MaspError(f"MASP request 0x{message_type:04X} timed out")
        if entry["payload"] is None:
            raise MaspError("MASP connection closed before the reply arrived")
        if entry.get("type") == MessageType.GENERIC_RESPONSE:
            return decode_generic_response(entry["payload"])
        return MaspReply(
            status=Status.OK,
            op_type=int(entry.get("type", message_type)),
            world_epoch=0,
            revision=0,
            body=entry["payload"],
        )

    def call(self, message_type: int, payload: bytes = b"", timeout: Optional[float] = None) -> MaspReply:
        reply = self.request(message_type, payload, timeout)
        if reply.status != Status.OK:
            raise MaspStatusError(reply.status, message_type)
        return reply

    def _hello(self) -> Dict[str, Any]:
        hello = _parse_hello(self.call(MessageType.HELLO_REQUEST, _payload_hello(self.name, self.token)).body)
        self.session_id = hello["session_id"]
        return hello

    def scene_summary(self) -> Dict[str, Any]:
        reply = self.call(MessageType.SCENE_SUMMARY_REQ, b"")
        entity_count, active_sessions, world_epoch, pending, active_leases = struct.unpack_from("<IIQII", reply.body, 0)
        return {
            "entity_count": entity_count,
            "active_sessions": active_sessions,
            "world_epoch": world_epoch,
            "has_pending_dirty_regions": bool(pending),
            "active_leases": active_leases,
        }

    # ── M-F1: staging (0x0013..0x0015) ──────────────────────────────────────────────────────

    def staging_begin(self, label: str = "") -> Dict[str, Any]:
        """`StagingBeginReq`: opens a staging scope owned by THIS session; answers its id."""
        reply = self.call(MessageType.STAGING_BEGIN_REQ, _payload_staging_begin(label))
        return {**_parse_staging_begin(reply.body), "world_epoch": reply.world_epoch}

    def staging_action(self, staging_id: int, action: Any = StagingActionType.PREVIEW_ON) -> Dict[str, Any]:
        """`StagingActionReq`: preview on / off, merge (publish) or discard (destroy)."""
        reply = self.call(MessageType.STAGING_ACTION_REQ, _payload_staging_action(staging_id, action))
        return {**_parse_staging_action(reply.body), "world_epoch": reply.world_epoch}

    def staging_list(self) -> Dict[str, Any]:
        """`StagingListReq`: the whole staging table."""
        reply = self.call(MessageType.STAGING_LIST_REQ, b"")
        return {**_parse_staging_list(reply.body), "world_epoch": reply.world_epoch}

    # ── M-F1: prefab spawn (0x0034) / reflected patch (0x0035) / paged list (0x0036) ─────────

    def entity_batch_spawn_prefab(self, records: Sequence[Dict[str, Any]]) -> Dict[str, Any]:
        """`EntityBatchSpawnPrefabReq`: instances prefab hierarchies by stable asset guid."""
        reply = self.call(MessageType.ENTITY_BATCH_SPAWN_PREFAB_REQ, _payload_prefab_spawn(records))
        return {**_parse_entity_handles(reply.body), "world_epoch": reply.world_epoch}

    def entity_component_patch_json(
        self,
        index: int,
        generation: int,
        component_name: Any,
        patch_json: Any,
        expected_revision: Any = 0,
    ) -> Dict[str, Any]:
        """`EntityComponentPatchJsonReq`: an OCC-guarded reflected JSON delta patch."""
        reply = self.call(
            MessageType.ENTITY_COMPONENT_PATCH_JSON_REQ,
            _payload_component_patch(index, generation, expected_revision, component_name, patch_json),
        )
        return {**_parse_component_patch(reply.body), "world_epoch": reply.world_epoch}

    def entity_list(self, offset: int = 0, limit: int = 0) -> Dict[str, Any]:
        """`EntityListReq`: one page of the 84-byte live entity read model."""
        reply = self.call(MessageType.ENTITY_LIST_REQ, _payload_entity_list(offset, limit))
        return {**_parse_entity_list(reply.body), "world_epoch": reply.world_epoch}

    # ── M-F1: OFPA partition save (0x0037) / directory load (0x0038) ─────────────────────────

    def world_save_dirty_regions(
        self,
        world_dir: Any,
        save_all: bool = False,
        cell_size_metres: float = 64.0,
        default_layer_name: Any = "",
    ) -> Dict[str, Any]:
        """`WorldSaveDirtyRegionsReq`: writes THIS session's dirty entities (or the whole world)."""
        reply = self.call(
            MessageType.WORLD_SAVE_DIRTY_REGIONS_REQ,
            _payload_world_save(world_dir, save_all, cell_size_metres, default_layer_name),
        )
        return {**_parse_world_save(reply.body), "world_epoch": reply.world_epoch}

    def world_load_directory(self, world_dir: Any, clear_first: bool = True) -> Dict[str, Any]:
        """`WorldLoadDirectoryReq`: reads an OFPA world directory back into the active world."""
        reply = self.call(MessageType.WORLD_LOAD_DIRECTORY_REQ, _payload_world_load(world_dir, clear_first))
        return {**_parse_world_load(reply.body), "world_epoch": reply.world_epoch}

    # ── M-F1: asset scan (0x0041) / reload (0x0042) / material slot (0x0043) ─────────────────

    def asset_scan_content(self, directory: Any) -> Dict[str, Any]:
        """`AssetScanContentReq`: indexes every `*.masset` header under a content root."""
        reply = self.call(MessageType.ASSET_SCAN_CONTENT_REQ, _payload_asset_scan(directory))
        return {**_parse_asset_scan(reply.body), "directory": str(directory), "world_epoch": reply.world_epoch}

    def asset_reload(self, guid_high: Any, guid_low: Any) -> Dict[str, Any]:
        """`AssetReloadReq`: hot-reloads one RESIDENT asset behind its stable guid."""
        reply = self.call(MessageType.ASSET_RELOAD_REQ, _payload_asset_reload(guid_high, guid_low))
        return {
            **_parse_asset_reload(reply.body),
            "guid_high": _u64(guid_high),
            "guid_low": _u64(guid_low),
            "world_epoch": reply.world_epoch,
        }

    def material_assign_slot(
        self,
        index: int,
        generation: int,
        slot_index: int = 0,
        guid_high: Any = 0,
        guid_low: Any = 0,
    ) -> Dict[str, Any]:
        """`MaterialAssignSlotReq`: binds one persistent material guid to one MeshRender slot."""
        reply = self.call(
            MessageType.MATERIAL_ASSIGN_SLOT_REQ,
            _payload_material_slot(index, generation, slot_index, guid_high, guid_low),
        )
        return {**_parse_material_slot(reply.body), "world_epoch": reply.world_epoch}

    def terrain_brush_delta(self, offset_x: int, offset_z: int, width: int, height: int, deltas: Any) -> Dict[str, Any]:
        reply = self.call(MessageType.TERRAIN_BRUSH_DELTA_REQ, _payload_brush(offset_x, offset_z, width, height, deltas))
        texels, revision = struct.unpack_from("<IQ", reply.body, 0) if len(reply.body) >= 12 else (0, 0)
        return {"texels": texels, "revision": revision}

    def terrain_sample(self, points: Sequence[Tuple[float, float]]) -> List[Dict[str, Any]]:
        reply = self.call(MessageType.TERRAIN_SAMPLE_REQ, _payload_sample(points))
        return _parse_samples(reply.body, len(points))

    def agent_undo(self, force: bool = False) -> Dict[str, Any]:
        reply = self.call(MessageType.AGENT_UNDO_REQ, bytes([1 if force else 0]))
        return {"op_type": reply.body[0] if reply.body else 0}

    def capture_view(self, position: Sequence[float], target: Sequence[float], width: int = 320,
                     height: int = 180, image_format: int = 0) -> CaptureImage:
        reply = self.call(
            MessageType.CAPTURE_VIEW_REQ,
            _payload_capture(position, target, width, height, image_format),
            timeout=max(self.request_timeout, 60.0),
        )
        return _parse_capture(reply.body)

    def engine_shutdown(self) -> Dict[str, Any]:
        self.call(MessageType.ENGINE_SHUTDOWN_REQ, b"")
        return {"requested": True}

    # ── M-F2: sequence capture (0x0061) / play control (0x0062) / input (0x0063) / script (0x0064) /
    #          telemetry (0x0065) ────────────────────────────────────────────────────────────────

    def capture_sequence(
        self,
        frame_count: int,
        keyframes: Sequence[Dict[str, Any]],
        step_dt: float = 0.0,
        width: int = 320,
        height: int = 180,
        image_format: int = 0,
    ) -> Dict[str, Any]:
        """`CaptureSequenceReq`: N poses interpolated along the keyframes, one per host frame."""
        reply = self.call(
            MessageType.CAPTURE_SEQUENCE_REQ,
            _payload_capture_sequence(frame_count, keyframes, step_dt, width, height, image_format),
            timeout=max(self.request_timeout, 120.0),
        )
        return {**_parse_capture_sequence(reply.body), "world_epoch": reply.world_epoch}

    def play_control(
        self,
        action: Any = PlayActionType.QUERY_STATE,
        frames: int = 0,
        dt: float = 0.0,
    ) -> Dict[str, Any]:
        """`PlayControlReq`: enter / exit play mode, arm a fixed-step latch, or query the play clock."""
        reply = self.call(MessageType.PLAY_CONTROL_REQ, _payload_play_control(action, frames, dt))
        document = _parse_json_reply(reply.body)
        return {
            "play_mode": bool(document.get("playMode", False)),
            "entity_count": int(document.get("entityCount", 0) or 0),
            "frame_index": int(document.get("frameIndex", 0) or 0),
            "elapsed_seconds": float(document.get("elapsedSeconds", 0.0) or 0.0),
            "pending_step_frames": int(document.get("pendingStepFrames", 0) or 0),
            "action_type": _play_action(action),
            "world_epoch": reply.world_epoch,
        }

    def play_inject_input(self, events: Sequence[Dict[str, Any]]) -> Dict[str, Any]:
        """`PlayInjectInputReq`: publishes ONE deterministic `Input.*` snapshot."""
        reply = self.call(MessageType.PLAY_INJECT_INPUT_REQ, _payload_inject_input(events))
        injected = struct.unpack_from("<I", reply.body, 0)[0] if len(reply.body) >= 4 else 0
        return {
            "injected_count": injected,
            "events": len(list(events or [])),
            "world_epoch": reply.world_epoch,
        }

    def script_exec(self, text: Any, mode: Any = ScriptModeType.EXEC_STRING) -> Dict[str, Any]:
        """`ScriptExecReq`: runs one chunk / file and reports the value or the VM's error verbatim."""
        reply = self.call(MessageType.SCRIPT_EXEC_REQ, _payload_script_exec(text, mode))
        document = _parse_json_reply(reply.body)
        return {
            "succeeded": bool(document.get("succeeded", False)),
            "value_type": str(document.get("valueType", "nil")),
            "value": str(document.get("value", "")),
            "error": str(document.get("error", "")),
            "mode_type": _script_mode(mode),
            "world_epoch": reply.world_epoch,
        }

    def inspect_telemetry(self) -> Dict[str, Any]:
        """`InspectTelemetryReq`: GPU timings + memory + recent logs + world counters."""
        reply = self.call(MessageType.INSPECT_TELEMETRY_REQ, b"")
        document = _parse_json_reply(reply.body)
        gpu = document.get("gpuTimings") or {}
        memory = document.get("memory") or {}
        logs = document.get("recentLogs")
        return {
            **document,
            "world_epoch": int(document.get("worldEpoch", 0) or 0),
            "entity_count": int(document.get("entityCount", 0) or 0),
            "active_sessions": int(document.get("activeSessions", 0) or 0),
            "play_mode": bool(document.get("playMode", False)),
            "frame_index": int(document.get("frameIndex", 0) or 0),
            "elapsed_seconds": float(document.get("elapsedSeconds", 0.0) or 0.0),
            "gpu_timings": {
                "available": bool(gpu.get("available", False)),
                "total_ms": float(gpu.get("totalMs", 0.0) or 0.0),
                "passes": list(gpu.get("passes") or []),
            },
            "memory": {
                "current_bytes": int(memory.get("currentBytes", 0) or 0),
                "peak_bytes": int(memory.get("peakBytes", 0) or 0),
                "tag_count": int(memory.get("tagCount", 0) or 0),
            },
            "recent_logs": list(logs) if isinstance(logs, list) else [],
        }


__all__ = [
    "AsyncMaspClient",
    "CAPTURE_KEYFRAME_RECORD_BYTES",
    "CAPTURE_SEQUENCE_FRAME_PREFIX_BYTES",
    "CAPTURE_SEQUENCE_MAX_FRAMES",
    "CAPTURE_SEQUENCE_MAX_HEIGHT",
    "CAPTURE_SEQUENCE_MAX_KEYFRAMES",
    "CAPTURE_SEQUENCE_MAX_WIDTH",
    "CAPTURE_SEQUENCE_MIN_SIZE",
    "CaptureFrame",
    "CaptureImage",
    "ChangedCell",
    "CHANGED_CELL_RECORD_BYTES",
    "DEFAULT_ENTITY_LIST_LIMIT",
    "ENTITY_LIST_RECORD_BYTES",
    "EntityHandle",
    "HEADER",
    "HEADER_BYTES",
    "INPUT_EVENT_RECORD_BYTES",
    "InputEventType",
    "LeaseMode",
    "MAGIC",
    "MAX_COMPONENT_PATCH_JSON_BYTES",
    "MAX_DIRECTORY_PATH_BYTES",
    "MAX_ENTITY_LIST_LIMIT",
    "MAX_INPUT_EVENTS",
    "MAX_SCRIPT_TEXT_BYTES",
    "MAX_STAGING_LABEL_BYTES",
    "MAX_TEXT16_BYTES",
    "MaspClient",
    "MaspError",
    "MaspReply",
    "MaspStatusError",
    "MessageType",
    "PREFAB_SPAWN_RECORD_BYTES",
    "PROTOCOL_VERSION",
    "PlayActionType",
    "ScriptModeType",
    "StagingActionType",
    "StagingStatusType",
    "Status",
    "WorldDeltaEvent",
    "decode_generic_response",
    "decode_header",
    "encode_frame",
    "encode_header",
    "parse_world_delta_event",
]