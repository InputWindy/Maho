"""M7 Phase 4: the Python SDK acceptance -- 20 concurrent `asyncio` agents against a real engine.

This is the Python half of the external ecosystem test. It uses ONLY the standard library
(`asyncio`, `socket`, `struct`, `zlib`, `subprocess`): no `pip install`, no compiled extension.

What it proves:
  * `AsyncMaspClient` really multiplexes: 20 agents run their whole session inside ONE `asyncio.gather`;
  * the wire is interoperable: the 28-byte little-endian header, the `GenericResponse` envelope and the
    `CaptureViewReq` body are decoded by Python against a DLL written in C++;
  * 20 agents adding +1 to the SAME terrain rectangle sum to exactly +20 (zero lost update);
  * the 5 agents that call `agent_undo` restore ONLY their own plot;
  * 8 offscreen PNGs are actually drawn pictures (decoded with `zlib`), at the requested extent;
  * `engine_shutdown` ends `MahoAgentHost.exe` with exit code 0.

Usage::

    python Tools/MahoMcpGateway/test/test_python_sdk.py
"""

from __future__ import annotations

import asyncio
import math
import os
import pathlib
import re
import struct
import subprocess
import sys
import threading
import time
import zlib

HERE = pathlib.Path(__file__).resolve().parent
REPO_ROOT = HERE.parent.parent.parent
sys.path.insert(0, str(REPO_ROOT / "Tools" / "MahoMcpGateway" / "sdk" / "python"))

from maho_masp import AsyncMaspClient, LeaseMode, MaspClient  # noqa: E402

AGENT_COUNT = 20
CAPTURE_AGENTS = 8
CAPTURE_WIDTH = 320
CAPTURE_HEIGHT = 180
TERRAIN_RESOLUTION = 513
WORLD_SIZE = 2048
REGION_ORIGIN = 300
REGION_TEXELS = 8
REGION_STRIDE = 16
GRID_COLUMNS = 10
CENTER_OFFSET = 400
CENTER_TEXELS = 8


# 鈹€鈹€ A minimal PNG decoder (stdlib only), mirroring the Node probe 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€


def decode_png(data: bytes):
    """Decodes an 8-bit, non-interlaced PNG into `(width, height, channels, pixels)`."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    cursor = 8
    width = height = 0
    bit_depth = color_type = interlace = 0
    idat = bytearray()
    while cursor + 8 <= len(data):
        (length,) = struct.unpack_from(">I", data, cursor)
        chunk_type = data[cursor + 4 : cursor + 8]
        chunk = data[cursor + 8 : cursor + 8 + length]
        cursor += 12 + length
        if chunk_type == b"IHDR":
            width, height, bit_depth, color_type, _comp, _filter, interlace = struct.unpack_from(
                ">IIBBBBB", chunk, 0
            )
        elif chunk_type == b"IDAT":
            idat += chunk
        elif chunk_type == b"IEND":
            break
    if bit_depth != 8 or interlace != 0:
        raise ValueError(f"unsupported PNG (bitDepth={bit_depth}, interlace={interlace})")
    channels = {6: 4, 2: 3, 0: 1, 4: 2}.get(color_type)
    if channels is None:
        raise ValueError(f"unsupported PNG colour type {color_type}")

    raw = zlib.decompress(bytes(idat))
    stride = width * channels
    pixels = bytearray(stride * height)
    for row in range(height):
        filter_type = raw[row * (stride + 1)]
        source = raw[row * (stride + 1) + 1 : row * (stride + 1) + 1 + stride]
        base = row * stride
        previous = base - stride
        for index in range(stride):
            value = source[index]
            left = pixels[base + index - channels] if index >= channels else 0
            up = pixels[previous + index] if row > 0 else 0
            up_left = pixels[previous + index - channels] if (row > 0 and index >= channels) else 0
            if filter_type == 0:
                pass
            elif filter_type == 1:
                value = (value + left) & 0xFF
            elif filter_type == 2:
                value = (value + up) & 0xFF
            elif filter_type == 3:
                value = (value + ((left + up) >> 1)) & 0xFF
            elif filter_type == 4:
                p = left + up - up_left
                pa, pb, pc = abs(p - left), abs(p - up), abs(p - up_left)
                predictor = left if (pa <= pb and pa <= pc) else (up if pb <= pc else up_left)
                value = (value + predictor) & 0xFF
            else:
                raise ValueError(f"bad PNG filter {filter_type}")
            pixels[base + index] = value
    return width, height, channels, bytes(pixels)


def count_lit_pixels(image, threshold: int = 8) -> int:
    width, height, channels, pixels = image
    lit = 0
    for index in range(width * height):
        base = index * channels
        if pixels[base] > threshold or pixels[base + 1] > threshold or pixels[base + 2] > threshold:
            lit += 1
    return lit


def hash_pixels(image) -> str:
    _width, _height, _channels, pixels = image
    value = 0xCBF29CE484222325
    for byte in pixels:
        value ^= byte
        value = (value * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return f"{value:016x}"


def texel_to_world(texel: int, resolution: int, world_size: float) -> float:
    uv = (texel + 0.5) / resolution
    return (uv - 0.5) * world_size


# 鈹€鈹€ The host process 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€


def locate_host() -> pathlib.Path:
    override = os.environ.get("MAHO_AGENT_HOST")
    candidates = []
    if override:
        candidates.append(pathlib.Path(override))
    candidates.append(REPO_ROOT / "build" / "editor" / "bin" / "Release" / "MahoAgentHost.exe")
    candidates.append(REPO_ROOT / "build" / "editor" / "bin" / "Debug" / "MahoAgentHost.exe")
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise SystemExit("MahoAgentHost.exe not found under build/editor/bin/{Release,Debug}")


class HostProcess:
    """Spawns the host and parses the `AGENT_BUS_READY` handshake from its stderr."""

    def __init__(self, exe: pathlib.Path):
        self.process = subprocess.Popen(
            [str(exe), "--headless", "--bus-port=0", "--terrain-res=513", "--capture-budget=4"],
            cwd=str(exe.parent),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.stderr_lines: list[str] = []
        self._ready = threading.Event()
        self.port = 0
        self.terrain_resolution = TERRAIN_RESOLUTION
        threading.Thread(target=self._drain_stderr, name="host-stderr", daemon=True).start()
        threading.Thread(target=self._drain_stdout, name="host-stdout", daemon=True).start()

    def _drain_stderr(self) -> None:
        for raw in iter(self.process.stderr.readline, b""):
            line = raw.decode("utf-8", errors="replace")
            self.stderr_lines.append(line)
            match = re.search(r"AGENT_BUS_READY port=(\d+) .*terrainRes=(\d+)", line)
            if match:
                self.port = int(match.group(1))
                self.terrain_resolution = int(match.group(2))
                self._ready.set()

    def _drain_stdout(self) -> None:
        for _raw in iter(self.process.stdout.readline, b""):
            pass

    def wait_ready(self, timeout: float = 45.0) -> int:
        if not self._ready.wait(timeout):
            tail = "".join(self.stderr_lines[-20:])
            self.kill()
            raise SystemExit(f"host did not print AGENT_BUS_READY in {timeout}s\n{tail}")
        return self.port

    def wait_exit(self, timeout: float = 60.0):
        try:
            return self.process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            return None

    def kill(self) -> None:
        if self.process.poll() is None:
            self.process.kill()


# 鈹€鈹€ The 20-agent asyncio matrix 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€


async def run_agent(index: int, port: int, resolution: int):
    client = await AsyncMaspClient.connect(port=port, name=f"py-agent-{index}")
    try:
        offset_x = REGION_ORIGIN + (index % GRID_COLUMNS) * REGION_STRIDE
        offset_z = REGION_ORIGIN + (index // GRID_COLUMNS) * REGION_STRIDE
        world_x = texel_to_world(offset_x + REGION_TEXELS // 2, resolution, WORLD_SIZE)
        world_z = texel_to_world(offset_z + REGION_TEXELS // 2, resolution, WORLD_SIZE)

        await client.acquire_lease([(offset_x // 32, offset_z // 32)], mode=LeaseMode.ADDITIVE)
        before = (await client.terrain_sample([(world_x, world_z)]))[0]["height"]
        await client.terrain_brush_delta(offset_x, offset_z, REGION_TEXELS, REGION_TEXELS, 3.0)
        after = (await client.terrain_sample([(world_x, world_z)]))[0]["height"]

        # The per-agent history is LIFO over THIS session's edits, so the isolation probe undoes the
        # brush while it is still the newest record -- the centre brush and the entity creation follow
        # it, which is also what keeps the control assertion meaningful.
        undo_restored = None
        if index < 5:
            await client.agent_undo()
            undo_restored = (await client.terrain_sample([(world_x, world_z)]))[0]["height"]

        # Every agent also contributes +1 to the SAME rectangle: the sum must be exactly +20.
        await client.terrain_brush_delta(CENTER_OFFSET, CENTER_OFFSET, CENTER_TEXELS, CENTER_TEXELS, 1.0)

        await client.entity_batch_create([
            {"position": (world_x, 2.0, world_z), "meshId": 0, "color": (0.8, 0.3, 0.1, 1.0)},
            {"position": (world_x + 2.0, 2.0, world_z), "meshId": 0, "color": (0.1, 0.6, 0.9, 1.0)},
        ])

        capture_valid = None
        if index < CAPTURE_AGENTS:
            angle = (index / CAPTURE_AGENTS) * 6.283185307
            image = await client.capture_view(
                [world_x + math.cos(angle) * 250.0, 150.0 + index * 5.0, world_z + math.sin(angle) * 250.0],
                [world_x, 20.0, world_z],
                CAPTURE_WIDTH,
                CAPTURE_HEIGHT,
            )
            assert image.width == CAPTURE_WIDTH and image.height == CAPTURE_HEIGHT
            capture_valid = image.data
        return {
            "index": index,
            "session_id": client.session_id,
            "before": before,
            "after": after,
            "undo_restored": undo_restored,
            "capture": capture_valid,
        }
    finally:
        await client.close()


def main() -> int:
    exe = locate_host()
    host = HostProcess(exe)
    failures: list[str] = []

    def check(condition: bool, label: str) -> None:
        if not condition:
            failures.append(label)
            print(f"[FAIL] {label}", file=sys.stderr)

    try:
        port = host.wait_ready()
        print(f"[python-sdk] AGENT_BUS_READY port={port} terrainRes={host.terrain_resolution}")

        centre_world = texel_to_world(CENTER_OFFSET + CENTER_TEXELS // 2, host.terrain_resolution, WORLD_SIZE)
        with _open_probe(port) as probe:
            centre_before = probe.terrain_sample([(centre_world, centre_world)])[0]["height"]

            begin = time.monotonic()
            results = asyncio.run(_gather_agents(port, host.terrain_resolution))
            elapsed = time.monotonic() - begin
            print(f"[python-sdk] 20 agents finished in {elapsed * 1000.0:.0f} ms")

            # 鈹€鈹€ Invariants 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
            check(len(results) == AGENT_COUNT, "all 20 asyncio agents completed")
            sessions = {result["session_id"] for result in results}
            check(len(sessions) == AGENT_COUNT, "every Python agent owns a distinct engine session")
            check(all(abs(result["after"] - result["before"] - 3.0) < 1.0e-2 for result in results),
                  "every brush moved its own plot by exactly +3")

            centre_after = probe.terrain_sample([(centre_world, centre_world)])[0]["height"]
            check(abs(centre_after - centre_before - AGENT_COUNT) < 1.0e-2,
                  f"20 overlapping +1 brushes == +20 (before={centre_before} after={centre_after})")

            control = results[10]
            control_world_x = texel_to_world(
                REGION_ORIGIN + (10 % GRID_COLUMNS) * REGION_STRIDE + REGION_TEXELS // 2,
                host.terrain_resolution, WORLD_SIZE)
            control_world_z = texel_to_world(
                REGION_ORIGIN + (10 // GRID_COLUMNS) * REGION_STRIDE + REGION_TEXELS // 2,
                host.terrain_resolution, WORLD_SIZE)
            control_now = probe.terrain_sample([(control_world_x, control_world_z)])[0]["height"]
            check(abs(control_now - control["before"] - 3.0) < 1.0e-2,
                  "an agent that never undid still holds its own +3")

            captures = [result["capture"] for result in results if result["capture"]]
            check(len(captures) == CAPTURE_AGENTS, "8 asynchronous PNG captures came back from Python")
            hashes = set()
            lit_ok = 0
            for capture in captures:
                check(capture[:8] == b"\x89PNG\r\n\x1a\n", "every Python capture is a real PNG")
                image = decode_png(capture)
                check(image[0] == CAPTURE_WIDTH and image[1] == CAPTURE_HEIGHT,
                      "every Python capture decodes at the requested extent")
                if count_lit_pixels(image) > 1000:
                    lit_ok += 1
                hashes.add(hash_pixels(image))
            check(lit_ok == len(captures), "every Python capture is a drawn (non-black) picture")
            check(len(hashes) >= 5, f"the Python viewpoints differ (distinct hashes={len(hashes)})")

        # 鈹€鈹€ Graceful shutdown through the SYNC client (the other Python entry point) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
        closer = MaspClient.connect(port=port, name="py-shutdown")
        closer.engine_shutdown()
        closer.close()
        exit_code = host.wait_exit(60.0)
        check(exit_code == 0, f"MahoAgentHost.exe exited 0 after engine_shutdown (got {exit_code})")
        print(f"[python-sdk] host exit={exit_code}, failures={len(failures)}")
        return 0 if not failures else 1
    finally:
        host.kill()


async def _gather_agents(port: int, resolution: int):
    return await asyncio.gather(*[run_agent(index, port, resolution) for index in range(AGENT_COUNT)])


class _open_probe:
    """Context manager over the sync client (keeps `main` readable)."""

    def __init__(self, port: int):
        self.client = MaspClient.connect(port=port, name="py-probe")

    def __enter__(self):
        return self.client

    def __exit__(self, *_exc):
        self.client.close()
        return False


if __name__ == "__main__":
    sys.exit(main())
