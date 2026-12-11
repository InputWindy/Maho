# Maho MCP Gateway (`Tools/MahoMcpGateway`)

**Zero-dependency bridge between the standard MCP ecosystem and the native `MASP/1` binary agent bus of
`MahoAgentHost.exe`.** Node.js 24 native ESM + a Python 3 standard-library SDK. No `npm install`, no
`pip install`, no `node_modules`, no compiled extension.

```
 Claude / Cursor / Codex / any MCP client            native agents (Node / Python / C++ / any language)
                │  JSON-RPC 2.0 over HTTP or stdio                    │  MASP/1 over TCP
                ▼                                                     ▼
      ┌──────────────────────┐                                ┌────────────────────┐
      │  mcp_gateway.mjs     │   one MaspSession per MCP       │  masp_client.mjs   │
      │  (Streamable HTTP or │   session, fully multiplexed    │  sdk/python/       │
      │   stdio)             │ ─────────────────────────────► │  maho_masp.py      │
      └──────────────────────┘                                └────────────────────┘
                                     MASP/1 (28-byte LE header, out-of-order replies)
                                                     │
                                                     ▼
                                   MahoAgentHost.exe --bus-port=<N>
                                   (100 concurrent sessions, 0 blocking uploads/readbacks)
```

---

## 1. Quick start (the whole thing in three commands)

```powershell
# 1) the engine world (prints "AGENT_BUS_READY port=<P>" on stderr)
build\editor\bin\Release\MahoAgentHost.exe --headless --bus-port=0 --terrain-res=513 --capture-budget=4

# 2) the gateway in front of it (prints "MCP_GATEWAY_READY httpPort=<X> busPort=<P>")
node Tools\MahoMcpGateway/cli.mjs --bus-port=12345 --http-port=0

# 3) any MCP client
curl -X POST http://127.0.0.1:PORT/mcp -H 'content-type: application/json' \
     -d '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}'
```

For Claude Desktop / Cursor, use the **stdio** form (one engine session per client process):

```json
{
  "mcpServers": {
    "maho-swarm": {
      "command": "node",
      "args": [
        "<repo-root>/Tools/MahoMcpGateway/cli.mjs",
        "--bus-port=12345",
        "--stdio"
      ]
    }
  }
}
```

Ten Cursor windows can run that same entry point against the same `--bus-port`: each gets its own engine
session, its own spatial leases and its own undo stack.

---

## 2. What the gateway exposes (33 tools / the plan's 15 groups)

| MCP tool | Wire message | Notes |
|---|---|---|
| `world.summary` | `SceneSummaryReq` | entity count, active agents, epoch, pending uploads, leases |
| `world.lease_acquire` | `LeaseAcquireRequest` | `additive` (collaboration) or `exclusive` (fine sculpting) |
| `world.lease_release` | `LeaseReleaseRequest` | |
| `world.lease_query` | `LeaseQueryRequest` | |
| `terrain.brush_delta` | `TerrainBrushDeltaReq` | scalar or `width*height` array + optional 8-channel splats |
| `terrain.set_height` | `TerrainSetHeightReq` | OCC guarded (`expectedRevision`) |
| `terrain.sample` | `TerrainSampleReq` | lock-free parallel read |
| `entity.batch_create` | `EntityBatchCreateReq` | one frame-safety-point commit |
| `entity.batch_patch` | `EntityBatchPatchReq` | OCC guarded |
| `entity.batch_destroy` | `EntityBatchDestroyReq` | |
| `pcg.scatter_cell` | `PcgScatterCellReq` | deterministic blue noise, optional entity spawn |
| `agent.undo` | `AgentUndoReq` | rewinds ONE edit of THIS agent only |
| `agent.redo` | `AgentRedoReq` | |
| `inspect.capture_view` | `CaptureViewReq` | asynchronous offscreen PNG, returned as MCP `image` |
| `staging.begin` | `StagingBeginReq` (0x0013) | opens a scope; created entities stay out of the dirty set |
| `staging.action` | `StagingActionReq` (0x0014) | `preview_on` / `preview_off` / `merge` / `discard` |
| `staging.list` | `StagingListReq` (0x0015) | id, owner, status (`Active`/`Merged`/`Discarded`), label, count |
| `entity.batch_spawn_prefab` | `EntityBatchSpawnPrefabReq` (0x0034) | instances prefab hierarchies by asset guid (52-byte records) |
| `entity.patch_component_json` | `EntityComponentPatchJsonReq` (0x0035) | reflected JSON delta, OCC guarded, exact undo |
| `entity.list` | `EntityListReq` (0x0036) | paged 84-byte read model (`meshId == 4294967295` == no `MeshRender`) |
| `world.save_dirty_regions` | `WorldSaveDirtyRegionsReq` (0x0037) | OFPA partition write of THIS agent's dirty entities |
| `world.load_directory` | `WorldLoadDirectoryReq` (0x0038) | reads an OFPA world directory back in |
| `asset.scan_content` | `AssetScanContentReq` (0x0041) | indexes every `*.masset` header under a content root |
| `asset.reload` | `AssetReloadReq` (0x0042) | hot-reloads one RESIDENT asset by guid |
| `material.assign_slot` | `MaterialAssignSlotReq` (0x0043) | binds a material guid to one `MeshRender` slot |
| `inspect.capture_sequence` | `CaptureSequenceReq` (0x0061) | N poses interpolated along 1..16 keyframes, one pose per host frame |
| `sim.play_control` | `PlayControlReq` (0x0062) | enter / exit play mode, arm a fixed-step latch, query state |
| `sim.inject_input` | `PlayInjectInputReq` (0x0063) | publishes one deterministic `Input.*` snapshot (no OS event) |
| `script.exec` | `ScriptExecReq` (0x0064) | runs a Lua chunk / file, answers `succeeded` / `valueType` / `value` / `error` |
| `inspect.telemetry` | `InspectTelemetryReq` (0x0065) | GPU passes + memory + logs, plus the M-F3 `diag` / `perfCapture` fields |
| `inspect.diag_snapshot` | `InspectDiagReq` (0x0067) | the whole `IDiagService` counter table (10 counters x N subsystems) |
| `perf.capture_window` | `PerfCaptureWindowReq` (0x0066) | bounded multi-frame window; the engine samples once per frame and answers ONCE, asynchronously |
| `engine.shutdown` | `EngineShutdownReq` | host exits `0` |

Every one of the eleven `M-F1` tools is a straight pass-through to the matching `MaspSession` method, so
they pipeline exactly like the older ones: the gateway never queues a call behind another.

The two `M-F3` tools are the first whose reply arrives LATER than the request by design:
`perf.capture_window` opens a bounded window on the engine's frame safety point, the frame loop keeps
running (nothing is blocked, no `vkDeviceWaitIdle`), and the reply lands once when the budget is full.
The `MaspSession` client therefore gives it a longer default timeout
(`max(requestTimeoutMs, 60000)`) than any other call, and the answer is the complete hotspot report
(`bottleneck`, `frameStats`, `cpuHotspots`, `gpuHotspots`, `criticalPath` with `waitGapUs`,
`parallelism`, `diagAnomalies`, `gpuDrivenSummary`, `memoryDelta`, per-frame `frames`). Pass
`outputPath` and the engine also writes the full `perf_bundle.json` there, which is the document
`Tools/MahoPerfAgent` analyses.

The engine's `WorldDeltaEvent` (`0x9000`) is NOT a tool -- it is a broadcast. A native client subscribes
with `session.onWorldDelta(cb)` (unsubscribe by calling the returned function):

```js
const off = session.onWorldDelta(({ worldEpoch, changedCells }) => {
  // `changedCells` is [{ cx, cz, revision }]; an entity-only edit legitimately sends [] (epoch still moved)
});
off();
```

`inspect.capture_view` answers with **two** MCP content blocks -- a JSON summary and a real
`image/png` -- so a multimodal model can look at the world it is sculpting:

```json
{"content": [
  {"type": "text",  "text": "{\"width\":320,\"height\":180,\"format\":\"png\",\"bytes\":45231,...}"},
  {"type": "image", "data": "iVBORw0KGgoAAAANSUhEUg...", "mimeType": "image/png"}
]}
```

---

## 3. The wire (`MASP/1`) -- implemented three times, byte for byte

28-byte fixed header, little-endian, byte-packed (`MahoAgentBus/MaspProtocol.h`):

| offset | size | field |
|---|---|---|
| 0 | 4 | `magic` = `0x5053414D` (`M A S P` on the wire) |
| 4 | 2 | `version` = 1 |
| 6 | 2 | `messageType` (`EMaspMessageType`) |
| 8 | 4 | `payloadBytes` |
| 12 | 8 | `requestId` |
| 20 | 8 | `sessionId` |

Every reply is a `GenericResponse`:

```
[u16 status][u16 opType][u64 worldEpoch][u64 cellOrEntityRev][u32 bodyBytes][body]
```

`capture_view` body (frozen contract shared by C++, Node and Python):

```
[u32 width][u32 height][u8 format (0=PNG, 1=RGBA8)][u8 pad[3]][u32 dataBytes][dataBytes...]
```

**Multiplexing** is the point: a connection is a request *stream*. Every request carries a caller-chosen
`requestId`, the server echoes it, and replies may arrive in any order. A capture that needs 2-3 GPU
frames never blocks the `terrain.sample` sent 100 µs later.

---

## 4. The two SDKs

### Node (`masp_client.mjs`)

```js
import { MaspSession } from './Tools/MahoMcpGateway/masp_client.mjs';

const a = await MaspSession.connect({ port: 12345, name: 'claude' });
const b = await MaspSession.connect({ port: 12345, name: 'claude-2' });

// 100% concurrent: both sessions pipeline their whole script
const [summary, sample] = await Promise.all([
  a.sceneSummary(),
  b.terrainSample([{ x: 0, z: 0 }]),
]);

await a.terrainBrushDelta({ offsetX: 64, offsetZ: 64, width: 8, height: 8, deltas: 30 });
const image = await a.captureView({
  position: [320, 180, 320], target: [0, 20, 0], width: 320, height: 180,
});
console.log(image.data.subarray(0, 8).toString('hex')); // 89504e470d0a1a0a
a.close(); b.close();
```

Methods: `hello`, `ping`, `acquireLease`, `releaseLease`, `queryLeases`, `terrainBrushDelta`,
`terrainSetHeight`, `terrainSample`, `entityBatchCreate`, `entityBatchPatch`, `entityBatchDestroy`,
`sceneSummary`, `pcgScatterCell`, `agentUndo`, `agentRedo`, `captureView`, `engineShutdown`.

### Python 3 (`sdk/python/maho_masp.py`)

```python
import asyncio
from maho_masp import AsyncMaspClient

async def agent(i: int):
    client = await AsyncMaspClient.connect(port=12345, name=f"py-{i}")
    await client.terrain_brush_delta(64 + i * 16, 64, 8, 8, 2.5)
    height = (await client.terrain_sample([(0.0, 0.0)]))[0]["height"]
    image = await client.capture_view([300, 160, 300], [0, 20, 0])
    await client.close()
    return height, image.data

async def main():
    results = await asyncio.gather(*[agent(i) for i in range(100)])

asyncio.run(main())
```

`MaspClient` is the blocking twin (background reader thread) for scripts and notebooks.

---

## 5. Measured on this machine

| Scenario | Result |
|---|---|
| `node --test test/e2e_swarm_gateway.test.mjs` | **2/2 pass** in 2.9 s: 80 native `MaspSession` + 20 MCP HTTP agents, 100 distinct engine sessions, 24 decoded PNGs, distinctive viewpoints, `engine.shutdown` → host exit `0` |
| `python test/test_python_sdk.py` | 20 `asyncio` agents in 32 ms, 8 PNGs decoded with `zlib`, host exit `0`, **0 failures** |
| `MahoAgentHost --headless --test-swarm --frames=60` | **939 checks / 0 failures**, 64 PNGs, `blockingUploads +0`, `readbacks +0`, validation 0/0 |
| `--test-agent-bus` regression | 5,990 checks / 0 failures, 5,210 requests, 10.5 k ops/s |
| `--test-mcp` regression | 322 checks / 0 failures, 34 tools, 6 resources |

---

## 6. Layout

```
Tools/MahoMcpGateway/
├── cli.mjs                     CLI entry (--bus-port, --http-port, --stdio, --token)
├── mcp_gateway.mjs             MCP 2024-11-05 server + tool table + Streamable HTTP / stdio
├── masp_client.mjs             MASP/1 client (node:net, out-of-order multiplexing)
├── package.json                "type": "module", zero dependencies
├── sdk/python/maho_masp.py     AsyncMaspClient + MaspClient (stdlib only)
└── test/
    ├── e2e_swarm_gateway.test.mjs   100-concurrent mixed ecosystem acceptance
    ├── test_python_sdk.py           20-concurrent Python acceptance
    └── png_probe.mjs                real PNG decoder (node:zlib) used by the test
```

---

## 7. Troubleshooting

| Symptom | Cause |
|---|---|
| `MASP connect ... timed out` | the host is not running, or `--bus-port` names the wrong port |
| `Unauthorized` on every call | the host was started with `--bus-token=<secret>`; pass `--token=<secret>` |
| `inspect.capture_view` → `Unsupported` | the host was started without the capture pool (`--bus-port` mounts it; a plain host does not) |
| `BusyBackpressure` | more than 1024 captures queued, or a session queue over 256; retry |
| `capture_view` slow | it is *supposed* to be: 2-3 frames, 4 captures per frame, never a device stall |
| `tools/call` → `MASP ... BadRequest` | e.g. a rect outside the 513x513 height field, or a capture above 512x288 |