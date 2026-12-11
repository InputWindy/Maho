/// @file
/// @brief The Maho M7 Phase 4 concurrency gateway: standard MCP (2024-11-05) <-> native `MASP/1`.
///
/// WHAT PROBLEM IT SOLVES
///   `MahoAgentHost.exe --bus-port=N` exposes a BINARY, MULTIPLEXED protocol that is a joy for a native
///   client and useless to Claude Desktop / Cursor / Codex, which speak MCP. This gateway is the bridge:
///   it accepts standard MCP over **Streamable HTTP** (`POST /mcp`, one `Mcp-Session-Id` per client) or
///   over **stdio** (a local child process), and every MCP session is bound to its OWN `MaspSession` --
///   its own `SessionId`, its own spatial leases and its own per-agent undo stack inside the engine.
///
/// WHY IT IS NOT A PROXY THAT SERIALIZES
///   The gateway never queues a tool call behind another: 100 HTTP requests arriving at once become 100
///   `MaspSession.request()` promises on the wire, and the engine's IOCP transport matches them by
///   `RequestId`. A slow `inspect.capture_view` (2-3 GPU frames) therefore does not delay the
///   `terrain.sample` that arrived right after it -- which is exactly the property the whole phase is
///   about.
///
/// ZERO DEPENDENCIES: `node:http`, `node:crypto`, `node:url` and the sibling `masp_client.mjs`.

import http from 'node:http';
import { randomUUID } from 'node:crypto';
import { MaspSession, MaspStatusError, StatusName, LeaseMode } from './masp_client.mjs';

/** @brief The MCP revision this gateway speaks. */
export const MCP_PROTOCOL_VERSION = '2024-11-05';

/** @brief The server identity advertised in `initialize`. */
export const SERVER_INFO = Object.freeze({ name: 'maho-swarm-gateway', version: '1.0.0' });

/**
 * @brief The tool table: 15 documented groups -> 33 concrete tools.
 *
 * `agent.undo` and `agent.redo` are the plan's single "per-agent history" entry, exposed as two tools
 * because an MCP client picks a tool by NAME and "undo or redo?" is not an argument a model should have
 * to encode. The eleven `M-F1` tools (`staging.*`, `entity.batch_spawn_prefab`,
 * `entity.patch_component_json`, `entity.list`, `world.save_dirty_regions`, `world.load_directory`,
 * `asset.scan_content`, `asset.reload`, `material.assign_slot`) are the `0x0013..0x0015`,
 * `0x0034..0x0038` and `0x0041..0x0043` opcodes, one tool per opcode. The five `M-F2` tools
 * (`inspect.capture_sequence`, `sim.play_control`, `sim.inject_input`, `script.exec`,
 * `inspect.telemetry`) are `0x0061..0x0065`, again one tool per opcode, and the two `M-F3` perf tools
 * (`perf.capture_window` -> `0x0066`, `inspect.diag_snapshot` -> `0x0067`) close the table.
 */
export const TOOLS = Object.freeze([
  {
    name: 'world.summary',
    description: 'Live world snapshot: entity count, active agent sessions, world epoch, pending terrain uploads and active spatial leases.',
    inputSchema: { type: 'object', properties: {}, additionalProperties: false },
  },
  {
    name: 'world.lease_acquire',
    description: 'Claim a set of spatial terrain cells so concurrent agents can collaborate (Additive) or sculpt exclusively (Exclusive).',
    inputSchema: {
      type: 'object',
      properties: {
        cells: {
          type: 'array',
          description: 'Cells to claim, in the engine grid (17x17 cells of 32 texels over 2048 m).',
          items: {
            type: 'object',
            properties: { cx: { type: 'integer' }, cz: { type: 'integer' } },
            required: ['cx', 'cz'],
          },
        },
        mode: { type: 'string', enum: ['additive', 'exclusive'], default: 'additive' },
        ttlMs: { type: 'integer', minimum: 1000, default: 30000 },
      },
      required: ['cells'],
    },
  },
  {
    name: 'world.lease_release',
    description: 'Release spatial cells this agent claimed.',
    inputSchema: {
      type: 'object',
      properties: {
        cells: {
          type: 'array',
          items: {
            type: 'object',
            properties: { cx: { type: 'integer' }, cz: { type: 'integer' } },
            required: ['cx', 'cz'],
          },
        },
      },
      required: ['cells'],
    },
  },
  {
    name: 'world.lease_query',
    description: 'The live spatial lease table (who owns which cells until when).',
    inputSchema: { type: 'object', properties: {}, additionalProperties: false },
  },
  {
    name: 'terrain.brush_delta',
    description: 'Additive terrain brush over a texel rectangle. `delta` is either one scalar for the whole rect or a width*height array (row-major). Optional 8-channel ecology splat weights.',
    inputSchema: {
      type: 'object',
      properties: {
        offsetX: { type: 'integer', minimum: 0 },
        offsetZ: { type: 'integer', minimum: 0 },
        width: { type: 'integer', minimum: 1, maximum: 513 },
        height: { type: 'integer', minimum: 1, maximum: 513 },
        delta: {
          oneOf: [
            { type: 'number' },
            { type: 'array', items: { type: 'number' } },
          ],
        },
        splats: {
          type: 'array',
          description: 'Optional width*height*8 bytes (Grass,Moss,Rock,Flowers,Sand,Snow,Dirt,Gravel).',
          items: { type: 'integer', minimum: 0, maximum: 255 },
        },
      },
      required: ['offsetX', 'offsetZ', 'width', 'height', 'delta'],
    },
  },
  {
    name: 'terrain.set_height',
    description: 'Overwrite a texel rectangle with explicit heights. `expectedRevision` is the optimistic-concurrency guard (0 forces).',
    inputSchema: {
      type: 'object',
      properties: {
        offsetX: { type: 'integer', minimum: 0 },
        offsetZ: { type: 'integer', minimum: 0 },
        width: { type: 'integer', minimum: 1, maximum: 513 },
        height: { type: 'integer', minimum: 1, maximum: 513 },
        heights: {
          oneOf: [
            { type: 'number' },
            { type: 'array', items: { type: 'number' } },
          ],
        },
        expectedRevision: { type: 'string', description: 'uint64 as a decimal string; "0" forces.' },
      },
      required: ['offsetX', 'offsetZ', 'width', 'height', 'heights'],
    },
  },
  {
    name: 'terrain.sample',
    description: 'Read height + normal at world points. Reads are lock-free and run in parallel on the engine worker pool.',
    inputSchema: {
      type: 'object',
      properties: {
        points: {
          type: 'array',
          items: {
            type: 'object',
            properties: { x: { type: 'number' }, z: { type: 'number' } },
            required: ['x', 'z'],
          },
        },
      },
      required: ['points'],
    },
  },
  {
    name: 'entity.batch_create',
    description: 'Create entities in one frame-safety-point commit. Each record needs a world position; meshId 0/1/2 are the built-in Cube/Plane/Sphere.',
    inputSchema: {
      type: 'object',
      properties: {
        records: {
          type: 'array',
          items: {
            type: 'object',
            properties: {
              position: { type: 'array', items: { type: 'number' }, minItems: 3, maxItems: 3 },
              rotation: { type: 'array', items: { type: 'number' }, minItems: 3, maxItems: 3 },
              scale: { type: 'array', items: { type: 'number' }, minItems: 3, maxItems: 3 },
              color: { type: 'array', items: { type: 'number' }, minItems: 4, maxItems: 4 },
              meshId: { type: 'integer' },
            },
            required: ['position'],
          },
        },
      },
      required: ['records'],
    },
  },
  {
    name: 'entity.batch_patch',
    description: 'Patch transforms / colours of existing entities with an optimistic-concurrency revision check.',
    inputSchema: {
      type: 'object',
      properties: {
        records: {
          type: 'array',
          items: {
            type: 'object',
            properties: {
              index: { type: 'integer' },
              generation: { type: 'integer' },
              expectedRevision: { type: 'string' },
              position: { type: 'array', items: { type: 'number' }, minItems: 3, maxItems: 3 },
              color: { type: 'array', items: { type: 'number' }, minItems: 4, maxItems: 4 },
            },
            required: ['index', 'generation'],
          },
        },
      },
      required: ['records'],
    },
  },
  {
    name: 'entity.batch_destroy',
    description: 'Destroy entities by (index, generation) handles.',
    inputSchema: {
      type: 'object',
      properties: {
        handles: {
          type: 'array',
          items: {
            type: 'object',
            properties: { index: { type: 'integer' }, generation: { type: 'integer' } },
            required: ['index', 'generation'],
          },
        },
      },
      required: ['handles'],
    },
  },
  {
    name: 'pcg.scatter_cell',
    description: 'Deterministic blue-noise scatter over one terrain cell (32 texels). Optionally spawns real entities at the accepted positions.',
    inputSchema: {
      type: 'object',
      properties: {
        cx: { type: 'integer' },
        cz: { type: 'integer' },
        seed: { type: 'integer', default: 1 },
        minSpacing: { type: 'number', default: 8 },
        density: { type: 'number', default: 0.8 },
        minHeight: { type: 'number', default: 0 },
        maxHeight: { type: 'number', default: 300 },
        maxSlopeDeg: { type: 'number', default: 60 },
        spawnEntities: { type: 'boolean', default: false },
      },
      required: ['cx', 'cz'],
    },
  },
  {
    name: 'agent.undo',
    description: 'Rewind exactly ONE edit made by THIS agent. Other agents working concurrently are never affected.',
    inputSchema: {
      type: 'object',
      properties: { force: { type: 'boolean', default: false } },
      additionalProperties: false,
    },
  },
  {
    name: 'agent.redo',
    description: 'Re-apply the last edit this agent undid.',
    inputSchema: {
      type: 'object',
      properties: { force: { type: 'boolean', default: false } },
      additionalProperties: false,
    },
  },
  {
    name: 'inspect.capture_view',
    description: 'Render ONE offscreen picture of this agent\'s own camera pose and return it as an MCP image (PNG). Asynchronous: the engine answers 2-3 frames later, and the main preview camera is never touched.',
    inputSchema: {
      type: 'object',
      properties: {
        position: { type: 'array', items: { type: 'number' }, minItems: 3, maxItems: 3 },
        target: { type: 'array', items: { type: 'number' }, minItems: 3, maxItems: 3 },
        width: { type: 'integer', minimum: 16, maximum: 512, default: 320 },
        height: { type: 'integer', minimum: 16, maximum: 288, default: 180 },
        format: { type: 'string', enum: ['png', 'rgba8'], default: 'png' },
        outputPath: { type: 'string', description: 'Optional: also write the bytes to this filesystem path.' },
      },
      required: ['position', 'target'],
    },
  },
  {
    name: 'staging.begin',
    description: 'Open a staging scope owned by THIS agent. Entities it creates afterwards are bound to the scope, stay invisible-or-visible at will and stay OUT of the world\'s dirty set until "staging.action: merge". Answers the new stagingId.',
    inputSchema: {
      type: 'object',
      properties: {
        label: { type: 'string', description: 'Human-readable label (truncated to 256 UTF-8 bytes).', default: '' },
      },
      additionalProperties: false,
    },
  },
  {
    name: 'staging.action',
    description: 'Drive one staging scope: preview_on / preview_off flip the visibility of its entities, merge publishes them into the world, discard destroys them. A merged / discarded scope is terminal.',
    inputSchema: {
      type: 'object',
      properties: {
        stagingId: { type: 'integer', minimum: 1 },
        action: {
          type: 'string',
          enum: ['preview_on', 'preview_off', 'merge', 'discard'],
          default: 'preview_on',
        },
      },
      required: ['stagingId'],
    },
  },
  {
    name: 'staging.list',
    description: 'The whole staging table: id, owner session, status (Active/Merged/Discarded), preview visibility, label and live entity count.',
    inputSchema: { type: 'object', properties: {}, additionalProperties: false },
  },
  {
    name: 'entity.batch_spawn_prefab',
    description: 'Instance prefab hierarchies by their stable asset guid (`*.masset`). Every guid is validated BEFORE the first entity is created, so a batch either resolves as a whole or answers NotFound.',
    inputSchema: {
      type: 'object',
      properties: {
        records: {
          type: 'array',
          items: {
            type: 'object',
            properties: {
              guidHigh: { type: 'string', description: 'uint64 high half as a decimal string.' },
              guidLow: { type: 'string', description: 'uint64 low half as a decimal string.' },
              position: { type: 'array', items: { type: 'number' }, minItems: 3, maxItems: 3 },
              rotation: { type: 'array', items: { type: 'number' }, minItems: 3, maxItems: 3 },
              scale: { type: 'array', items: { type: 'number' }, minItems: 3, maxItems: 3 },
            },
            required: ['guidHigh', 'guidLow', 'position'],
          },
        },
      },
      required: ['records'],
    },
  },
  {
    name: 'entity.patch_component_json',
    description: 'Patch one component through the reflection registry with a JSON delta. Optimistic concurrency: expectedRevision "0" forces, anything else is an exact match or Conflict. Undo is exact (binary before/after images).',
    inputSchema: {
      type: 'object',
      properties: {
        index: { type: 'integer' },
        generation: { type: 'integer' },
        expectedRevision: { type: 'string', description: 'uint64 as a decimal string; "0" forces.' },
        componentName: { type: 'string', description: 'e.g. FTransformComponent / FMeshRenderComponent.' },
        patch: {
          description: 'The JSON delta: an object, or a JSON document string (max 1 MiB).',
          oneOf: [
            { type: 'object' },
            { type: 'string' },
          ],
        },
      },
      required: ['index', 'generation', 'componentName', 'patch'],
    },
  },
  {
    name: 'entity.list',
    description: 'A page of the live entity read model (84-byte records): handle, revision, staging binding, mesh id, transform, colour, visibility and asset guid. meshId 4294967295 means "no MeshRender component".',
    inputSchema: {
      type: 'object',
      properties: {
        offset: { type: 'integer', minimum: 0, default: 0 },
        limit: { type: 'integer', minimum: 0, maximum: 2048, default: 0, description: '0 asks for the server default (256).' },
      },
      additionalProperties: false,
    },
  },
  {
    name: 'world.save_dirty_regions',
    description: 'Write the OFPA partition files for what THIS agent touched (saveAll=false) or for the whole world (saveAll=true, unpublished stagings excluded). Two agents saving two regions write disjoint file sets.',
    inputSchema: {
      type: 'object',
      properties: {
        worldDir: { type: 'string', description: 'Target directory.' },
        saveAll: { type: 'boolean', default: false },
        cellSizeMetres: { type: 'number', default: 64 },
        defaultLayerName: { type: 'string', description: 'Empty == the writer\'s own "Default".' },
      },
      required: ['worldDir'],
    },
  },
  {
    name: 'world.load_directory',
    description: 'Read an OFPA world directory back INTO the active world (clearFirst replaces the entity set). Answers the spawned entity / region / layer counts.',
    inputSchema: {
      type: 'object',
      properties: {
        worldDir: { type: 'string', description: 'Source directory.' },
        clearFirst: { type: 'boolean', default: true },
      },
      required: ['worldDir'],
    },
  },
  {
    name: 'asset.scan_content',
    description: 'Index every `*.masset` header under a content root so its assets become resolvable by guid.',
    inputSchema: {
      type: 'object',
      properties: { directory: { type: 'string', description: 'Content root directory.' } },
      required: ['directory'],
    },
  },
  {
    name: 'asset.reload',
    description: 'Hot-reload one RESIDENT asset behind its stable guid (edit a .masset, then reload). Not resident == NotFound: scan or load it first.',
    inputSchema: {
      type: 'object',
      properties: {
        guidHigh: { type: 'string', description: 'uint64 high half as a decimal string.' },
        guidLow: { type: 'string', description: 'uint64 low half as a decimal string.' },
      },
      required: ['guidHigh', 'guidLow'],
    },
  },
  {
    name: 'material.assign_slot',
    description: 'Bind one persistent material guid to one MeshRender material slot of an entity. Reversible with agent.undo.',
    inputSchema: {
      type: 'object',
      properties: {
        index: { type: 'integer' },
        generation: { type: 'integer' },
        slotIndex: { type: 'integer', minimum: 0, default: 0 },
        guidHigh: { type: 'string', description: 'Material uint64 high half as a decimal string.' },
        guidLow: { type: 'string', description: 'Material uint64 low half as a decimal string.' },
      },
      required: ['index', 'generation', 'guidHigh', 'guidLow'],
    },
  },
  {
    name: 'engine.shutdown',
    description: 'Ask MahoAgentHost.exe to exit gracefully (2 frames of grace, then exit 0).',
    inputSchema: { type: 'object', properties: {}, additionalProperties: false },
  },
  // ── M-F2: headless auto-play QA + zero-blocking sequence capture + telemetry (0x0061..0x0065) ──
  {
    name: 'inspect.capture_sequence',
    description: 'Render a whole CAMERA SEQUENCE offscreen: N poses interpolated along 1..16 keyframes, one pose per host frame on the same asynchronous pool \'inspect.capture_view\' uses (zero vkDeviceWaitIdle). Answers every frame as PNG (or raw RGBA8) once the last one is encoded.',
    inputSchema: {
      type: 'object',
      properties: {
        frameCount: { type: 'integer', minimum: 1, maximum: 60, default: 12 },
        stepDt: { type: 'number', minimum: 0, default: 0, description: '> 0 also advances the world one fixed step per image.' },
        width: { type: 'integer', minimum: 16, maximum: 512, default: 320 },
        height: { type: 'integer', minimum: 16, maximum: 288, default: 180 },
        format: { type: 'string', enum: ['png', 'rgba8'], default: 'png' },
        keyframes: {
          type: 'array',
          minItems: 1,
          maxItems: 16,
          description: 'Camera keyframes: t in 0..1 plus the pose at that time.',
          items: {
            type: 'object',
            properties: {
              t: { type: 'number', minimum: 0, maximum: 1 },
              position: { type: 'array', items: { type: 'number' }, minItems: 3, maxItems: 3 },
              target: { type: 'array', items: { type: 'number' }, minItems: 3, maxItems: 3 },
            },
            required: ['t', 'position', 'target'],
          },
        },
        includeImages: { type: 'boolean', default: false, description: 'Also return every frame as an MCP image block.' },
        outputDirectory: { type: 'string', description: 'Optional: write frame_0000.png.. into this directory.' },
      },
      required: ['keyframes'],
    },
  },
  {
    name: 'sim.play_control',
    description: 'Drive the game world: enter_play clones the edit state into an isolated PlayWorld, exit_play destroys the clone and restores the edit state, step_frames arms a deterministic fixed-step latch, query_state reads the play clock back.',
    inputSchema: {
      type: 'object',
      properties: {
        action: { type: 'string', enum: ['enter_play', 'exit_play', 'step_frames', 'query_state'], default: 'query_state' },
        frames: { type: 'integer', minimum: 0, default: 0, description: 'step_frames only: how many fixed steps to arm.' },
        dt: { type: 'number', minimum: 0, default: 0, description: 'step_frames only: <= 0 means the host\'s 1/60 default.' },
      },
      additionalProperties: false,
    },
  },
  {
    name: 'sim.inject_input',
    description: 'Publish one deterministic Input.* snapshot (no OS event involved): Lua\'s Input.IsKeyDown / WasKeyPressed / GetMouseX observe it on the next tick. Key codes are raw Win32 virtual-key codes (W=87, A=65, S=83, D=68, Space=32).',
    inputSchema: {
      type: 'object',
      properties: {
        events: {
          type: 'array',
          maxItems: 256,
          items: {
            type: 'object',
            properties: {
              type: { type: 'string', enum: ['key_down', 'key_up', 'mouse_move', 'mouse_button_down', 'mouse_button_up', 'mouse_wheel'] },
              button: { type: 'integer', minimum: 0, maximum: 255, default: 0 },
              keyCode: { type: 'integer', minimum: 0, default: 0 },
              x: { type: 'number', default: 0 },
              y: { type: 'number', default: 0 },
              wheelDelta: { type: 'number', default: 0 },
            },
            required: ['type'],
          },
        },
      },
      required: ['events'],
    },
  },
  {
    name: 'script.exec',
    description: 'Run a Lua chunk (mode "string") or a virtual / physical file (mode "file") through IScriptService and answer {succeeded, valueType, value, error}. A chunk that threw answers succeeded:false with the VM error verbatim instead of failing the RPC.',
    inputSchema: {
      type: 'object',
      properties: {
        mode: { type: 'string', enum: ['string', 'file'], default: 'string' },
        text: { type: 'string', description: 'Source code (string) or a script path (file), max 1 MiB.' },
      },
      required: ['text'],
    },
  },
  {
    name: 'inspect.telemetry',
    description: 'One aggregated telemetry document: world epoch / entity count / active sessions / play clock, the last profiled frame\'s per-pass GPU timings, the memory snapshot, the most recent engine log entries and (M-F3) the IDiag counter totals plus the live perf-capture state.',
    inputSchema: { type: 'object', properties: {}, additionalProperties: false },
  },
  {
    name: 'inspect.diag_snapshot',
    description: 'Returns IDiagService::CopySnapshots(): every subsystem\'s ten counters (uploadedBytes, micros, occupancy, dirtyCount, overflow, lostPages, deferredDrains, staleFeedback, stackOverflow, evictedPages).',
    inputSchema: { type: 'object', properties: {}, additionalProperties: false },
  },
  {
    name: 'perf.capture_window',
    description: 'Opens a BOUNDED performance capture window over N frames: the CPU task trace, the per-frame GPU pass timings, the IDiag counter deltas, the GPU-Driven frame stats and the memory delta. The engine samples once per frame at its frame safety point and answers ONCE, asynchronously, when the window is full; the report carries the bottleneck verdict, frame statistics, CPU / GPU Top-K tables and the DAG critical path.',
    inputSchema: {
      type: 'object',
      properties: {
        frames: { type: 'integer', minimum: 1, maximum: 240, default: 30 },
        warmupFrames: { type: 'integer', minimum: 0, maximum: 60, default: 2 },
        topK: { type: 'integer', minimum: 1, maximum: 50, default: 10 },
        outputPath: {
          type: 'string',
          description: 'When set, the engine also writes the complete perf_bundle.json there (max 1024 bytes).',
        },
        includeRawTrace: { type: 'boolean', default: false },
      },
      additionalProperties: false,
    },
  },
]);

/** @brief A JSON-RPC 2.0 error object. */
export function jsonRpcError(id, code, message, data) {
  return { jsonrpc: '2.0', id: id ?? null, error: { code, message, ...(data ? { data } : {}) } };
}

/** @brief A JSON-RPC 2.0 success object. */
export function jsonRpcResult(id, result) {
  return { jsonrpc: '2.0', id, result };
}

/**
 * @brief One gateway: many MCP sessions, each with its own engine session.
 *
 * Threading: Node is single-threaded, and every engine call is an `await`, so a session's `Map` is never
 * mutated from two call stacks at once. The concurrency lives on the SOCKET, exactly like the engine's.
 */
export class McpGateway {
  constructor({ busHost = '127.0.0.1', busPort, token = '', requestTimeoutMs = 30000, logger = null }) {
    this.busHost = busHost;
    this.busPort = busPort;
    this.token = token;
    this.requestTimeoutMs = requestTimeoutMs;
    this.logger = logger;
    /** @type {Map<string, {masp: MaspSession, createdAt: number}>} */
    this.sessions = new Map();
    this.toolCallCount = 0;
    this.captureCount = 0;
  }

  _log(message) {
    if (this.logger) {
      this.logger(message);
    }
  }

  /** @brief Creates (or returns) the engine session bound to `mcpSessionId`. */
  async ensureSession(mcpSessionId) {
    const existing = this.sessions.get(mcpSessionId);
    if (existing && !existing.masp.closed) {
      return existing.masp;
    }
    const masp = await MaspSession.connect({
      host: this.busHost,
      port: this.busPort,
      name: `mcp-${mcpSessionId.slice(0, 24)}`,
      token: this.token,
      requestTimeoutMs: this.requestTimeoutMs,
    });
    this.sessions.set(mcpSessionId, { masp, createdAt: Date.now() });
    this._log(`session ${mcpSessionId} -> engine session ${masp.sessionId} (#${masp.hello?.terrainResolution ?? '?'} terrain)`);
    return masp;
  }

  /** @brief Drops one MCP session (its engine socket closes and the engine reclaims its leases). */
  async closeSession(mcpSessionId) {
    const entry = this.sessions.get(mcpSessionId);
    if (!entry) {
      return false;
    }
    this.sessions.delete(mcpSessionId);
    entry.masp.close();
    return true;
  }

  /** @brief Closes every session (used by the CLI on SIGINT). */
  async closeAll() {
    for (const [id] of this.sessions) {
      await this.closeSession(id);
    }
  }

  /** @brief `tools/list`. */
  listTools() {
    return { tools: TOOLS };
  }

  /**
   * @brief Executes one MCP tool against the engineer.
   * @returns {Promise<{content: Array<object>, isError?: boolean}>}
   */
  async callTool(masp, name, args) {
    this.toolCallCount += 1;
    switch (name) {
      case 'world.summary': {
        const summary = await masp.sceneSummary();
        return textResult(JSON.stringify({
          ...summary,
          worldEpoch: summary.worldEpoch.toString(),
          sessionId: masp.sessionId,
        }, null, 2));
      }
      case 'world.lease_acquire': {
        const mode = args.mode === 'exclusive' ? LeaseMode.Exclusive : LeaseMode.Additive;
        const result = await masp.acquireLease({
          cells: args.cells ?? [],
          mode,
          ttlMs: args.ttlMs ?? 30000,
        });
        return textResult(JSON.stringify({ mode: mode === LeaseMode.Exclusive ? 'exclusive' : 'additive', ...result }));
      }
      case 'world.lease_release': {
        const result = await masp.releaseLease(args.cells ?? []);
        return textResult(JSON.stringify(result));
      }
      case 'world.lease_query': {
        const result = await masp.queryLeases();
        return textResult(JSON.stringify({
          count: result.leases.length,
          leases: result.leases.map((lease) => ({
            ...lease,
            mode: lease.mode === LeaseMode.Exclusive ? 'exclusive' : 'additive',
          })),
        }));
      }
      case 'terrain.brush_delta': {
        const result = await masp.terrainBrushDelta({
          offsetX: args.offsetX,
          offsetZ: args.offsetZ,
          width: args.width,
          height: args.height,
          deltas: args.delta,
          splats: args.splats ? Uint8Array.from(args.splats) : null,
        });
        return textResult(JSON.stringify({
          texels: result.texels,
          revision: result.revision.toString(),
          agentSessionId: masp.sessionId,
        }));
      }
      case 'terrain.set_height': {
        const result = await masp.terrainSetHeight({
          expectedRevision: BigInt(args.expectedRevision ?? '0'),
          offsetX: args.offsetX,
          offsetZ: args.offsetZ,
          width: args.width,
          height: args.height,
          heights: args.heights,
        });
        return textResult(JSON.stringify({ texels: result.texels, revision: result.revision.toString() }));
      }
      case 'terrain.sample': {
        const samples = await masp.terrainSample(args.points ?? []);
        return textResult(JSON.stringify(samples.map((sample) => ({
          x: sample.x,
          z: sample.z,
          height: sample.height,
          normal: sample.normal,
        }))));
      }
      case 'entity.batch_create': {
        const result = await masp.entityBatchCreate(args.records ?? []);
        return textResult(JSON.stringify(result));
      }
      case 'entity.batch_patch': {
        const result = await masp.entityBatchPatch((args.records ?? []).map((record) => ({
          ...record,
          expectedRevision: BigInt(record.expectedRevision ?? '0'),
        })));
        return textResult(JSON.stringify(result));
      }
      case 'entity.batch_destroy': {
        const result = await masp.entityBatchDestroy(args.handles ?? []);
        return textResult(JSON.stringify(result));
      }
      case 'pcg.scatter_cell': {
        const result = await masp.pcgScatterCell({
          cx: args.cx,
          cz: args.cz,
          seed: args.seed ?? 1,
          minSpacing: args.minSpacing ?? 8,
          density: args.density ?? 0.8,
          minHeight: args.minHeight ?? 0,
          maxHeight: args.maxHeight ?? 300,
          maxSlopeDeg: args.maxSlopeDeg ?? 60,
          spawnEntities: args.spawnEntities ?? false,
        });
        return textResult(JSON.stringify(result));
      }
      case 'agent.undo': {
        const result = await masp.agentUndo(args.force ?? false);
        return textResult(JSON.stringify(result));
      }
      case 'agent.redo': {
        const result = await masp.agentRedo(args.force ?? false);
        return textResult(JSON.stringify(result));
      }
      case 'inspect.capture_view': {
        const format = args.format === 'rgba8' ? 1 : 0;
        const capture = await masp.captureView({
          position: args.position,
          target: args.target,
          width: args.width ?? 320,
          height: args.height ?? 180,
          format,
        });
        this.captureCount += 1;
        const summary = {
          width: capture.width,
          height: capture.height,
          format: capture.format === 0 ? 'png' : 'rgba8',
          bytes: capture.data.length,
          sessionId: masp.sessionId,
          pngMagic: capture.data.subarray(0, 8).toString('hex'),
        };
        if (args.outputPath) {
          const { writeFile } = await import('node:fs/promises');
          await writeFile(args.outputPath, capture.data);
          summary.outputPath = args.outputPath;
        }
        if (capture.format === 0) {
          return {
            content: [
              { type: 'text', text: JSON.stringify(summary) },
              { type: 'image', data: capture.data.toString('base64'), mimeType: 'image/png' },
            ],
          };
        }
        return textResult(JSON.stringify(summary));
      }
      case 'engine.shutdown': {
        const result = await masp.engineShutdown();
        return textResult(JSON.stringify({ shuttingDown: true, requested: result.requested }));
      }
      // ── M-F2: sequence capture / play control / input / script / telemetry (0x0061..0x0065) ────
      case 'inspect.capture_sequence': {
        const format = args.format === 'rgba8' ? 1 : 0;
        const keyframes = (args.keyframes ?? []).map((keyframe) => ({
          t: keyframe.t ?? 0,
          position: keyframe.position ?? [0, 0, 0],
          target: keyframe.target ?? [0, 0, 0],
        }));
        const sequence = await masp.captureSequence({
          frameCount: args.frameCount ?? 12,
          stepDt: args.stepDt ?? 0,
          width: args.width ?? 320,
          height: args.height ?? 180,
          format,
          keyframes,
        });
        this.captureCount += sequence.frames.length;

        const frames = [];
        let outputDirectory = null;
        if (args.outputDirectory) {
          const { mkdir, writeFile } = await import('node:fs/promises');
          const path = await import('node:path');
          outputDirectory = path.resolve(String(args.outputDirectory));
          await mkdir(outputDirectory, { recursive: true });
        }
        for (const frame of sequence.frames) {
          const entry = {
            frameIndex: frame.frameIndex,
            width: frame.width,
            height: frame.height,
            format: frame.format === 0 ? 'png' : 'rgba8',
            bytes: frame.data.length,
            pngMagic: frame.data.subarray(0, 8).toString('hex'),
          };
          if (outputDirectory !== null && frame.format === 0) {
            const path = await import('node:path');
            const target = path.join(outputDirectory, `frame_${String(frame.frameIndex).padStart(4, '0')}.png`);
            const { writeFile } = await import('node:fs/promises');
            await writeFile(target, frame.data);
            entry.outputPath = target;
          }
          frames.push(entry);
        }
        const summary = {
          frameCount: sequence.frameCount,
          keyframes: keyframes.length,
          width: args.width ?? 320,
          height: args.height ?? 180,
          format: format === 0 ? 'png' : 'rgba8',
          totalBytes: sequence.frames.reduce((total, frame) => total + frame.data.length, 0),
          sessionId: masp.sessionId,
          ...(outputDirectory === null ? {} : { outputDirectory }),
          frames,
        };
        if (args.includeImages === true && format === 0) {
          return {
            content: [
              { type: 'text', text: JSON.stringify(summary) },
              ...sequence.frames.map((frame) => ({
                type: 'image',
                data: frame.data.toString('base64'),
                mimeType: 'image/png',
              })),
            ],
          };
        }
        return textResult(JSON.stringify(summary));
      }
      case 'sim.play_control': {
        const result = await masp.playControl({
          action: args.action ?? 'query_state',
          frames: args.frames ?? 0,
          dt: args.dt ?? 0,
        });
        return textResult(JSON.stringify({
          action: result.actionName,
          actionType: result.actionType,
          playMode: result.playMode,
          entityCount: result.entityCount,
          frameIndex: result.frameIndex.toString(),
          elapsedSeconds: result.elapsedSeconds,
          pendingStepFrames: result.pendingStepFrames,
          sessionId: masp.sessionId,
        }));
      }
      case 'sim.inject_input': {
        const result = await masp.playInjectInput(args.events ?? []);
        return textResult(JSON.stringify({
          injectedCount: result.injectedCount,
          events: result.events,
          sessionId: masp.sessionId,
        }));
      }
      case 'script.exec': {
        const result = await masp.scriptExec({
          mode: args.mode === 'file' ? 'ReloadFile' : 'ExecString',
          text: args.text ?? '',
        });
        return textResult(JSON.stringify({
          succeeded: result.succeeded,
          mode: result.modeName,
          valueType: result.valueType,
          value: result.value,
          error: result.error,
          sessionId: masp.sessionId,
        }));
      }
      case 'inspect.telemetry': {
        const telemetry = await masp.inspectTelemetry();
        return textResult(JSON.stringify({
          worldEpoch: telemetry.worldEpoch.toString(),
          entityCount: telemetry.entityCount,
          activeSessions: telemetry.activeSessions,
          playMode: telemetry.playMode,
          frameIndex: telemetry.frameIndex.toString(),
          elapsedSeconds: telemetry.elapsedSeconds,
          gpuTimings: telemetry.gpuTimings,
          memory: {
            currentBytes: telemetry.memory.currentBytes.toString(),
            peakBytes: telemetry.memory.peakBytes.toString(),
            tagCount: telemetry.memory.tagCount,
          },
          recentLogs: telemetry.recentLogs,
          // M-F3 appends `diag` / `perfCapture`: forwarding them here is what lets one telemetry poll
          // feed both the perf badge and the IDiag alarm row of the workbench.
          diag: telemetry.diag,
          perfCapture: telemetry.perfCapture,
          sessionId: masp.sessionId,
        }, null, 2));
      }
      case 'inspect.diag_snapshot': {
        const diag = await masp.inspectDiag();
        return textResult(JSON.stringify({
          ...diag,
          sessionId: masp.sessionId,
        }));
      }
      case 'perf.capture_window': {
        const report = await masp.perfCaptureWindow({
          frames: args.frames ?? 30,
          warmupFrames: args.warmupFrames ?? 2,
          topK: args.topK ?? 10,
          includeRawTrace: args.includeRawTrace === true,
          outputPath: typeof args.outputPath === 'string' ? args.outputPath : '',
        });
        return textResult(JSON.stringify(report, null, 2));
      }
      // ── M-F1: staging (0x0013..0x0015) ─────────────────────────────────────────────────────────
      case 'staging.begin': {
        const result = await masp.stagingBegin({ label: String(args.label ?? '') });
        return textResult(JSON.stringify({
          stagingId: result.stagingId,
          label: String(args.label ?? ''),
          sessionId: masp.sessionId,
          worldEpoch: result.worldEpoch.toString(),
        }));
      }
      case 'staging.action': {
        const result = await masp.stagingAction({
          stagingId: args.stagingId,
          action: args.action ?? 'preview_on',
        });
        return textResult(JSON.stringify({
          stagingId: result.stagingId,
          action: String(args.action ?? 'preview_on'),
          statusType: result.statusType,
          status: result.statusName,
          previewVisible: result.previewVisible,
          affectedEntityCount: result.affectedEntityCount,
          worldEpoch: result.worldEpoch.toString(),
        }, null, 2));
      }
      case 'staging.list': {
        const result = await masp.stagingList();
        return textResult(JSON.stringify({
          count: result.count,
          stagings: result.stagings.map((staging) => ({
            ...staging,
            // `status` is the human name `staging.action` also answers; `statusType` stays the ordinal.
            status: staging.statusName,
          })),
          worldEpoch: result.worldEpoch.toString(),
        }, null, 2));
      }
      // ── M-F1: prefab spawn / reflected patch / paged list ─────────────────────────────────────
      case 'entity.batch_spawn_prefab': {
        const result = await masp.entityBatchSpawnPrefab((args.records ?? []).map((record) => ({
          guidHigh: record.guidHigh,
          guidLow: record.guidLow,
          position: record.position,
          rotation: record.rotation ?? [0, 0, 0],
          scale: record.scale ?? [1, 1, 1],
        })));
        return textResult(JSON.stringify({
          count: result.count,
          handles: result.handles,
          worldEpoch: result.worldEpoch.toString(),
        }));
      }
      case 'entity.patch_component_json': {
        const result = await masp.entityComponentPatchJson({
          index: args.index,
          generation: args.generation,
          expectedRevision: BigInt(args.expectedRevision ?? '0'),
          componentName: args.componentName,
          patchJson: typeof args.patch === 'string' ? args.patch : (args.patch ?? {}),
        });
        return textResult(JSON.stringify({
          index: result.index,
          generation: result.generation,
          newRevision: result.newRevision.toString(),
          worldEpoch: result.worldEpoch.toString(),
        }));
      }
      case 'entity.list': {
        const result = await masp.entityList({ offset: args.offset ?? 0, limit: args.limit ?? 0 });
        return textResult(JSON.stringify({
          total: result.total,
          returned: result.returned,
          stride: result.stride,
          worldEpoch: result.worldEpoch.toString(),
          records: result.records.map((record) => ({
            ...record,
            revision: record.revision.toString(),
            guidHigh: record.guidHigh.toString(),
            guidLow: record.guidLow.toString(),
          })),
        }));
      }
      // ── M-F1: OFPA partition save / load ──────────────────────────────────────────────────────
      case 'world.save_dirty_regions': {
        const result = await masp.worldSaveDirtyRegions({
          worldDir: args.worldDir,
          saveAll: args.saveAll ?? false,
          cellSizeMetres: args.cellSizeMetres ?? 64,
          defaultLayerName: args.defaultLayerName ?? '',
        });
        return textResult(JSON.stringify({
          savedEntities: result.savedEntities,
          savedRegions: result.savedRegions,
          savedLayers: result.savedLayers,
          writtenFiles: result.writtenFiles,
          saveAll: args.saveAll ?? false,
          worldEpoch: result.worldEpoch.toString(),
        }, null, 2));
      }
      case 'world.load_directory': {
        const result = await masp.worldLoadDirectory({
          worldDir: args.worldDir,
          clearFirst: args.clearFirst ?? true,
        });
        return textResult(JSON.stringify({
          spawnedEntities: result.spawnedEntities,
          loadedRegions: result.loadedRegions,
          loadedLayers: result.loadedLayers,
          clearFirst: args.clearFirst ?? true,
          worldEpoch: result.worldEpoch.toString(),
        }, null, 2));
      }
      // ── M-F1: asset scan / reload / material slot ─────────────────────────────────────────────
      case 'asset.scan_content': {
        const result = await masp.assetScanContent({ directory: args.directory });
        return textResult(JSON.stringify({
          indexedCount: result.indexedCount,
          directory: result.directory,
          worldEpoch: result.worldEpoch.toString(),
        }));
      }
      case 'asset.reload': {
        const result = await masp.assetReload({
          guidHigh: args.guidHigh ?? 0,
          guidLow: args.guidLow ?? 0,
        });
        return textResult(JSON.stringify({
          reloaded: result.reloaded,
          guidHigh: result.guidHigh.toString(),
          guidLow: result.guidLow.toString(),
        }));
      }
      case 'material.assign_slot': {
        const result = await masp.materialAssignSlot({
          index: args.index,
          generation: args.generation,
          slotIndex: args.slotIndex ?? 0,
          guidHigh: args.guidHigh ?? 0,
          guidLow: args.guidLow ?? 0,
        });
        return textResult(JSON.stringify({
          index: result.index,
          generation: result.generation,
          slotIndex: result.slotIndex,
          newRevision: result.newRevision.toString(),
          worldEpoch: result.worldEpoch.toString(),
        }));
      }
      default:
        return { content: [{ type: 'text', text: `Unknown tool '${name}'` }], isError: true };
    }
  }

  /**
   * @brief Handles ONE JSON-RPC message for an MCP session.
   * @returns {Promise<{response: object|null, sessionId: string}>} `response === null` for notifications.
   */
  async handleMessage(message, mcpSessionId) {
    const id = message?.id;
    const method = message?.method;
    let sessionId = mcpSessionId;

    if (method === undefined) {
      // A response to a server-initiated request: this gateway never initiates one, so ignore it.
      return { response: null, sessionId };
    }
    if (id === undefined) {
      // Notification (`notifications/initialized`, `notifications/cancelled`, ...): nothing to answer.
      return { response: null, sessionId };
    }

    try {
      switch (method) {
        case 'initialize': {
          if (!sessionId) {
            sessionId = randomUUID();
          }
          return {
            response: jsonRpcResult(id, {
              protocolVersion: MCP_PROTOCOL_VERSION,
              capabilities: { tools: { listChanged: false } },
              serverInfo: SERVER_INFO,
            }),
            sessionId,
          };
        }
        case 'ping':
          return { response: jsonRpcResult(id, {}), sessionId: sessionId || randomUUID() };
        case 'tools/list':
          return { response: jsonRpcResult(id, this.listTools()), sessionId: sessionId || randomUUID() };
        case 'tools/call': {
          if (!sessionId) {
            sessionId = randomUUID();
          }
          const name = message?.params?.name;
          const args = message?.params?.arguments ?? {};
          const masp = await this.ensureSession(sessionId);
          const result = await this.callTool(masp, name, args);
          return { response: jsonRpcResult(id, result), sessionId };
        }
        case 'resources/list':
          return { response: jsonRpcResult(id, { resources: [] }), sessionId: sessionId || randomUUID() };
        case 'prompts/list':
          return { response: jsonRpcResult(id, { prompts: [] }), sessionId: sessionId || randomUUID() };
        default:
          return {
            response: jsonRpcError(id, -32601, `Method not found: ${method}`),
            sessionId: sessionId || randomUUID(),
          };
      }
    } catch (error) {
      const status = error instanceof MaspStatusError ? StatusName[error.status] : undefined;
      return {
        response: jsonRpcResult(id, {
          content: [{ type: 'text', text: `${error.name ?? 'Error'}: ${error.message}` }],
          isError: true,
          ...(status ? { status } : {}),
        }),
        sessionId: sessionId || randomUUID(),
      };
    }
  }
}

/** @brief Builds an MCP text-only tool result. */
export function textResult(text) {
  return { content: [{ type: 'text', text }] };
}

/**
 * @brief Starts the Streamable-HTTP MCP transport.
 *
 * `POST /mcp` carries one JSON-RPC message (or a batch) and answers with `application/json`.
 * `GET /mcp` answers 405 (this gateway pushes no server-initiated SSE stream), `DELETE /mcp` closes the
 * session. `Mcp-Session-Id` is honoured on every request and generated on `initialize`.
 *
 * @returns {Promise<{server: http.Server, port: number, gateway: McpGateway, close: () => Promise<void>}>}
 */
export async function startHttpGateway(gateway, { port = 0, host = '127.0.0.1' } = {}) {
  const server = http.createServer((request, response) => {
    const url = new URL(request.url ?? '/', `http://${request.headers.host ?? 'localhost'}`);
    if (url.pathname !== '/mcp') {
      response.writeHead(404, { 'content-type': 'application/json' });
      response.end(JSON.stringify({ error: 'not_found' }));
      return;
    }

    if (request.method === 'DELETE') {
      const sessionId = String(request.headers['mcp-session-id'] ?? '');
      gateway.closeSession(sessionId).catch(() => {});
      response.writeHead(200, { 'content-type': 'application/json' });
      response.end(JSON.stringify({ ok: true }));
      return;
    }
    if (request.method !== 'POST') {
      response.writeHead(405, { 'content-type': 'application/json', allow: 'POST, DELETE' });
      response.end(JSON.stringify({ error: 'method_not_allowed' }));
      return;
    }

    const chunks = [];
    request.on('data', (chunk) => chunks.push(chunk));
    request.on('end', async () => {
      let parsed;
      try {
        parsed = JSON.parse(Buffer.concat(chunks).toString('utf8'));
      } catch (error) {
        response.writeHead(400, { 'content-type': 'application/json' });
        response.end(JSON.stringify(jsonRpcError(null, -32700, `Parse error: ${error.message}`)));
        return;
      }

      const incomingSessionId = request.headers['mcp-session-id']
        ? String(request.headers['mcp-session-id'])
        : '';

      try {
        if (Array.isArray(parsed)) {
          const answers = [];
          let sessionId = incomingSessionId;
          for (const message of parsed) {
            const handled = await gateway.handleMessage(message, sessionId);
            if (handled.sessionId) {
              sessionId = handled.sessionId;
            }
            if (handled.response) {
              answers.push(handled.response);
            }
          }
          response.writeHead(200, {
            'content-type': 'application/json',
            ...(sessionId ? { 'mcp-session-id': sessionId } : {}),
          });
          response.end(JSON.stringify(answers));
          return;
        }

        const handled = await gateway.handleMessage(parsed, incomingSessionId);
        const headers = { 'content-type': 'application/json' };
        if (handled.sessionId) {
          headers['mcp-session-id'] = handled.sessionId;
        }
        if (handled.response === null) {
          response.writeHead(202, headers);
          response.end();
          return;
        }
        response.writeHead(200, headers);
        response.end(JSON.stringify(handled.response));
      } catch (error) {
        response.writeHead(500, { 'content-type': 'application/json' });
        response.end(JSON.stringify(jsonRpcError(null, -32603, `Internal error: ${error.message}`)));
      }
    });
  });

  await new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(port, host, () => resolve());
  });

  const boundPort = server.address().port;
  return {
    server,
    port: boundPort,
    gateway,
    close: async () => {
      await gateway.closeAll();
      await new Promise((resolve) => server.close(() => resolve()));
    },
  };
}

/**
 * @brief Bridges one stdio MCP client (newline-delimited JSON-RPC 2.0) to a single engine session.
 *
 * `readline` is not needed: the frame is one JSON object per line, which is the format every stdio MCP
 * client uses.
 */
export async function startStdioGateway(gateway, { input = process.stdin, output = process.stdout } = {}) {
  const mcpSessionId = randomUUID();
  let buffer = '';

  const write = (object) => {
    output.write(`${JSON.stringify(object)}\n`);
  };

  input.setEncoding('utf8');
  input.on('data', (chunk) => {
    buffer += chunk;
    let newlineIndex = buffer.indexOf('\n');
    while (newlineIndex >= 0) {
      const line = buffer.slice(0, newlineIndex).trim();
      buffer = buffer.slice(newlineIndex + 1);
      newlineIndex = buffer.indexOf('\n');
      if (line.length === 0) {
        continue;
      }
      let message;
      try {
        message = JSON.parse(line);
      } catch (error) {
        write(jsonRpcError(null, -32700, `Parse error: ${error.message}`));
        continue;
      }
      gateway
        .handleMessage(message, mcpSessionId)
        .then((handled) => {
          if (handled.response) {
            write(handled.response);
          }
        })
        .catch((error) => write(jsonRpcError(message?.id ?? null, -32603, error.message)));
    }
  });

  await new Promise((resolve) => {
    input.once('end', resolve);
    input.once('close', resolve);
  });
  await gateway.closeAll();
}

export default McpGateway;