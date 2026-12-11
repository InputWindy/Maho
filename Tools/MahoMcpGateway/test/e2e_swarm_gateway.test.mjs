/// @file
/// @brief M7 Phase 4 acceptance: the REAL 100-concurrent mixed ecosystem against a REAL engine process.
///
/// What this test proves, and why each step is a real process rather than a mock:
///   1. it spawns `MahoAgentHost.exe --headless --bus-port=0` and connects to the port the host printed
///      on stderr (`AGENT_BUS_READY port=...`) -- the exact handshake an external agent uses;
///   2. it runs the `MahoMcpGateway` in-process over real HTTP (Streamable MCP), so the MCP half is the
///      real server code, not a stub;
///   3. it drives **80 native `MaspSession` clients + 20 concurrent MCP HTTP clients = 100 agents** at
///      the same time against ONE world;
///   4. it pulls **24 offscreen PNGs** from 24 different camera poses, decodes them with a real PNG
///      decoder and asserts every one is drawn (not black) and that many of them differ;
///   5. it asserts the arithmetic invariances a concurrent world has to keep: 20 agents adding +1 to the
///      SAME rectangle sum to exactly +20, and 10 per-agent undos restore ONLY their own plot;
///   6. it ends with a standard MCP `engine.shutdown` and asserts the host exited with code 0.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import { MaspSession, MessageType, PROTOCOL_VERSION, encodeFrame, decodeHeader } from '../masp_client.mjs';
import { McpGateway, startHttpGateway } from '../mcp_gateway.mjs';
import { decodePng, countLitPixels, hashPixels } from './png_probe.mjs';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(HERE, '..', '..', '..');

/** @brief Finds the host executable (Release first, then Debug; `MAHO_AGENT_HOST` overrides). */
function locateHost() {
  const candidates = [];
  if (process.env.MAHO_AGENT_HOST) {
    candidates.push(process.env.MAHO_AGENT_HOST);
  }
  candidates.push(path.join(REPO_ROOT, 'build', 'editor', 'bin', 'Release', 'MahoAgentHost.exe'));
  candidates.push(path.join(REPO_ROOT, 'build', 'editor', 'bin', 'Debug', 'MahoAgentHost.exe'));
  for (const candidate of candidates) {
    if (fs.existsSync(candidate)) {
      return candidate;
    }
  }
  return null;
}

/** @brief Starts the host and waits for its `AGENT_BUS_READY` line. */
function startHost(exePath) {
  const child = spawn(exePath, ['--headless', '--bus-port=0', '--terrain-res=513', '--capture-budget=4'], {
    cwd: path.dirname(exePath),
    stdio: ['ignore', 'pipe', 'pipe'],
  });

  let stderrBuffer = '';
  let stdoutBuffer = '';
  child.stdout.on('data', (chunk) => {
    stdoutBuffer += chunk.toString();
    if (stdoutBuffer.length > 64 * 1024) {
      stdoutBuffer = stdoutBuffer.slice(-16 * 1024);
    }
  });
  child.stderr.on('data', (chunk) => {
    stderrBuffer += chunk.toString();
  });

  const ready = new Promise((resolve, reject) => {
    const deadline = setTimeout(() => {
      reject(new Error(`host did not print AGENT_BUS_READY in 45 s\nstderr:\n${stderrBuffer.slice(-4000)}\nstdout:\n${stdoutBuffer.slice(-2000)}`));
    }, 45000);
    const poll = setInterval(() => {
      const match = /AGENT_BUS_READY port=(\d+) bind=(\S+) terrainRes=(\d+) captureBudget=(\d+)/.exec(stderrBuffer);
      if (match) {
        clearInterval(poll);
        clearTimeout(deadline);
        resolve({
          port: Number(match[1]),
          bind: match[2],
          terrainResolution: Number(match[3]),
          captureBudget: Number(match[4]),
        });
      }
      if (child.exitCode !== null) {
        clearInterval(poll);
        clearTimeout(deadline);
        reject(new Error(`host exited (${child.exitCode}) before AGENT_BUS_READY\nstderr:\n${stderrBuffer.slice(-4000)}`));
      }
    }, 50);
  });

  const exited = new Promise((resolve) => {
    child.once('exit', (code, signal) => resolve({ code, signal, stderr: stderrBuffer, stdout: stdoutBuffer }));
  });

  return { child, ready, exited, getStderr: () => stderrBuffer };
}

/** @brief One MCP JSON-RPC round trip over Streamable HTTP. */
async function mcpRpc(baseUrl, message, sessionId) {
  const response = await fetch(`${baseUrl}/mcp`, {
    method: 'POST',
    headers: {
      'content-type': 'application/json',
      ...(sessionId ? { 'mcp-session-id': sessionId } : {}),
    },
    body: JSON.stringify(message),
  });
  const newSessionId = response.headers.get('mcp-session-id') ?? sessionId;
  const text = await response.text();
  const json = text.length > 0 ? JSON.parse(text) : null;
  return { json, sessionId: newSessionId };
}

/** @brief Calls one MCP tool and returns the parsed text payload. */
async function mcpTool(baseUrl, sessionId, id, name, args = {}) {
  const { json, sessionId: nextSession } = await mcpRpc(
    baseUrl,
    { jsonrpc: '2.0', id, method: 'tools/call', params: { name, arguments: args } },
    sessionId,
  );
  assert.ok(json, `tools/call ${name} produced no JSON response`);
  if (json.error) {
    throw new Error(`tools/call ${name} -> ${JSON.stringify(json.error)}`);
  }
  const result = json.result;
  const textBlock = result.content.find((block) => block.type === 'text');
  return {
    sessionId: nextSession,
    result,
    text: textBlock ? textBlock.text : '',
    parsed: textBlock ? safeJson(textBlock.text) : null,
  };
}

/** @brief `JSON.parse` that answers `null` instead of throwing (tool text is not always JSON). */
function safeJson(text) {
  try {
    return JSON.parse(text);
  } catch {
    return null;
  }
}

/** @brief Converts a terrain texel to the world XZ of that texel's centre. */
function texelToWorld(texel, resolution, worldSize) {
  const uv = (texel + 0.5) / resolution;
  return (uv - 0.5) * worldSize;
}

const AGENT_COUNT = 80;
const MCP_AGENT_COUNT = 20;
const CAPTURE_WIDTH = 320;
const CAPTURE_HEIGHT = 180;
const TERRAIN_RESOLUTION = 513;
const WORLD_SIZE = 2048;
const REGION_ORIGIN = 32;
const REGION_TEXELS = 8;
const REGION_STRIDE = 16;
const GRID_COLUMNS = 16;
const CENTER_OFFSET = 240;
const CENTER_TEXELS = 8;

test('MASP/1 header is byte-exact with MaspProtocol.h', () => {
  const frame = encodeFrame(MessageType.HelloRequest, 1n, 0n, Buffer.alloc(0));
  assert.equal(frame.length, 28);
  assert.deepEqual([...frame], [
    0x4d, 0x41, 0x53, 0x50, // 'MASP' little-endian
    0x01, 0x00, // version 1
    0x01, 0x00, // HelloRequest
    0x00, 0x00, 0x00, 0x00, // payloadBytes
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // requestId 1
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // sessionId 0
  ]);

  const withPayload = encodeFrame(MessageType.PingRequest, 0x0102030405060708n, 0x1112131415161718n, Buffer.from('abcde'));
  assert.equal(withPayload.length, 28 + 5);
  const header = decodeHeader(withPayload);
  assert.equal(header.magic, 0x5053414d);
  assert.equal(header.version, PROTOCOL_VERSION);
  assert.equal(header.messageType, MessageType.PingRequest);
  assert.equal(header.payloadBytes, 5);
  assert.equal(header.requestId, 0x0102030405060708n);
  assert.equal(header.sessionId, 0x1112131415161718n);
  assert.equal(withPayload.toString('utf8', 28), 'abcde');
});

test('100 concurrent agents (80 native MASP + 20 MCP HTTP) drive one engine world', { timeout: 300000 }, async () => {
  const hostPath = locateHost();
  assert.ok(hostPath, 'MahoAgentHost.exe must exist under build/editor/bin/{Release,Debug}');

  const host = startHost(hostPath);
  const gateway = new McpGateway({ busPort: 0 });
  // The gateway is constructed after the port is known; patch it once the host is ready.
  let bound = null;
  const sessions = [];

  try {
    const ready = await host.ready;
    gateway.busPort = ready.port;
    bound = await startHttpGateway(gateway, { port: 0, host: '127.0.0.1' });
    const baseUrl = `http://127.0.0.1:${bound.port}`;

    // ── Phase 0: a probe session takes the pre-swarm baseline of the shared centre rectangle ──
    const probe = await MaspSession.connect({ port: ready.port, name: 'probe' });
    sessions.push(probe);
    const centreWorld = texelToWorld(CENTER_OFFSET + CENTER_TEXELS / 2, TERRAIN_RESOLUTION, WORLD_SIZE);
    const centreBefore = (await probe.terrainSample([{ x: centreWorld, z: centreWorld }]))[0].height;

    // ── Phase 1: 80 native MASP agents, all live at the same time ────────────────────────────
    const nativeResults = [];
    const nativeTasks = [];
    for (let index = 0; index < AGENT_COUNT; index += 1) {
      nativeTasks.push((async () => {
        const session = await MaspSession.connect({ port: ready.port, name: `native-${index}` });
        try {
          const offsetX = REGION_ORIGIN + (index % GRID_COLUMNS) * REGION_STRIDE;
          const offsetZ = REGION_ORIGIN + Math.floor(index / GRID_COLUMNS) * REGION_STRIDE;
          const worldX = texelToWorld(offsetX + REGION_TEXELS / 2, TERRAIN_RESOLUTION, WORLD_SIZE);
          const worldZ = texelToWorld(offsetZ + REGION_TEXELS / 2, TERRAIN_RESOLUTION, WORLD_SIZE);
          const cellX = Math.floor(offsetX / 32);
          const cellZ = Math.floor(offsetZ / 32);

          await session.acquireLease({ cells: [{ cx: cellX, cz: cellZ }], ttlMs: 30000 });
          const before = (await session.terrainSample([{ x: worldX, z: worldZ }]))[0].height;
          await session.terrainBrushDelta({
            offsetX,
            offsetZ,
            width: REGION_TEXELS,
            height: REGION_TEXELS,
            deltas: 4.0,
          });
          const afterBrush = (await session.terrainSample([{ x: worldX, z: worldZ }]))[0].height;

          // The per-agent undo is a LIFO of THIS session's edits, so the isolation probe has to undo the
          // BRUSH (the newest edit at this point) -- creating the entities first would make `agent.undo`
          // destroy those entities instead, which is correct engine behaviour but says nothing about the
          // terrain record. Ten agents undo their own plot here and nothing else.
          let afterUndo = null;
          if (index < 10) {
            await session.agentUndo();
            afterUndo = (await session.terrainSample([{ x: worldX, z: worldZ }]))[0].height;
          }

          const created = await session.entityBatchCreate([
            { position: [worldX, 2, worldZ], meshId: 0, color: [0.9, 0.4, 0.2, 1] },
            { position: [worldX + 1.5, 2, worldZ], meshId: 2, color: [0.2, 0.8, 0.9, 1] },
          ]);

          let capture = null;
          if (index < 16) {
            const png = await session.captureView({
              position: [worldX + 240, 150, worldZ + 240],
              target: [worldX, 20, worldZ],
              width: CAPTURE_WIDTH,
              height: CAPTURE_HEIGHT,
            });
            capture = png.data;
            assert.equal(png.width, CAPTURE_WIDTH);
            assert.equal(png.height, CAPTURE_HEIGHT);
          }

          return {
            index,
            sessionId: session.sessionId,
            before,
            afterBrush,
            afterUndo,
            created: created.count,
            capture,
          };
        } finally {
          session.close();
        }
      })());
    }

    // ── Phase 1b: 20 concurrent STANDARD MCP clients over HTTP (each its own MCP + engine session) ─
    const mcpTasks = [];
    for (let index = 0; index < MCP_AGENT_COUNT; index += 1) {
      mcpTasks.push((async () => {
        const init = await mcpRpc(baseUrl, {
          jsonrpc: '2.0',
          id: 1,
          method: 'initialize',
          params: {
            protocolVersion: '2024-11-05',
            capabilities: {},
            clientInfo: { name: `mcp-${index}`, version: '1.0.0' },
          },
        });
        const sessionId = init.sessionId;
        assert.ok(sessionId, 'initialize must answer an Mcp-Session-Id');

        const tools = await mcpRpc(baseUrl, { jsonrpc: '2.0', id: 2, method: 'tools/list', params: {} }, sessionId);
        assert.ok(tools.json.result.tools.length >= 14, 'tools/list must advertise the full tool set');

        await mcpTool(baseUrl, sessionId, 3, 'world.lease_acquire', {
          cells: [{ cx: Math.floor(CENTER_OFFSET / 32), cz: Math.floor(CENTER_OFFSET / 32) }],
          mode: 'additive',
        });
        await mcpTool(baseUrl, sessionId, 4, 'terrain.brush_delta', {
          offsetX: CENTER_OFFSET,
          offsetZ: CENTER_OFFSET,
          width: CENTER_TEXELS,
          height: CENTER_TEXELS,
          delta: 1.0,
        });
        await mcpTool(baseUrl, sessionId, 5, 'entity.batch_create', {
          records: [
            { position: [centreWorld + index, 3, centreWorld], meshId: 0, color: [0.1, 0.9, 0.3, 1] },
            { position: [centreWorld + index, 4, centreWorld + 1], meshId: 0, color: [0.3, 0.2, 0.9, 1] },
            { position: [centreWorld + index, 5, centreWorld + 2], meshId: 0, color: [0.9, 0.9, 0.1, 1] },
          ],
        });

        let capture = null;
        if (index < 8) {
          const angle = (index / 8) * Math.PI * 2;
          const captured = await mcpTool(baseUrl, sessionId, 6, 'inspect.capture_view', {
            position: [centreWorld + Math.cos(angle) * 260, 140 + index * 6, centreWorld + Math.sin(angle) * 260],
            target: [centreWorld, 20, centreWorld],
            width: CAPTURE_WIDTH,
            height: CAPTURE_HEIGHT,
          });
          const imageBlock = captured.result.content.find((block) => block.type === 'image');
          assert.ok(imageBlock, 'inspect.capture_view must return an MCP image content block');
          assert.equal(imageBlock.mimeType, 'image/png');
          capture = Buffer.from(imageBlock.data, 'base64');
        }
        return { index, sessionId, capture };
      })());
    }

    const [natives, mcps] = await Promise.all([Promise.all(nativeTasks), Promise.all(mcpTasks)]);

    // ── Invariant 1: 100 DISTINCT engine sessions (80 native + 20 MCP) ────────────────────────
    const sessionIds = new Set(natives.map((entry) => entry.sessionId));
    assert.equal(sessionIds.size, AGENT_COUNT, 'every native agent must own a distinct engine session');
    assert.equal(gateway.sessions.size, MCP_AGENT_COUNT, 'every MCP client must own its own engine session');

    // ── Invariant 2: every brush landed, and the 10 per-agent undos restored ONLY their own plot ─
    for (const entry of natives) {
      assert.ok(Math.abs(entry.afterBrush - entry.before - 4.0) < 1.0e-2,
        `agent ${entry.index}: brush +4 must be visible (before=${entry.before} after=${entry.afterBrush})`);
      assert.equal(entry.created, 2, `agent ${entry.index}: two entities must be created`);
      if (entry.afterUndo !== null) {
        assert.ok(Math.abs(entry.afterUndo - entry.before) < 1.0e-2,
          `agent ${entry.index}: its own undo must restore exactly its own plot (before=${entry.before} undo=${entry.afterUndo})`);
      }
    }
    // A control agent that never undid still holds its +4 -- the undos touched nothing else.
    const control = natives.find((entry) => entry.index === 40);
    const controlAfter = (await probe.terrainSample([{
      x: texelToWorld(REGION_ORIGIN + (40 % GRID_COLUMNS) * REGION_STRIDE + REGION_TEXELS / 2, TERRAIN_RESOLUTION, WORLD_SIZE),
      z: texelToWorld(REGION_ORIGIN + Math.floor(40 / GRID_COLUMNS) * REGION_STRIDE + REGION_TEXELS / 2, TERRAIN_RESOLUTION, WORLD_SIZE),
    }]))[0].height;
    assert.ok(Math.abs(controlAfter - control.before - 4.0) < 1.0e-2,
      `control agent 40 must still hold its +4 (before=${control.before} now=${controlAfter})`);

    // ── Invariant 3: 20 MCP agents adding +1 to the SAME rectangle == exactly +20 ──────────────
    const centreAfter = (await probe.terrainSample([{ x: centreWorld, z: centreWorld }]))[0].height;
    assert.ok(Math.abs(centreAfter - centreBefore - MCP_AGENT_COUNT) < 1.0e-2,
      `20 overlapping +1 brushes must sum to +20 (before=${centreBefore} after=${centreAfter})`);

    // ── Invariant 4: 24 real PNGs, decoded, non-black, and many DISTINCT viewpoints ───────────
    const captures = [
      ...natives.filter((entry) => entry.capture).map((entry) => entry.capture),
      ...mcps.filter((entry) => entry.capture).map((entry) => entry.capture),
    ];
    assert.equal(captures.length, 24, 'the mixed swarm must pull exactly 24 PNGs');

    const hashes = new Set();
    let decoded = 0;
    let lit = 0;
    for (const capture of captures) {
      assert.equal(capture.subarray(0, 8).toString('hex'), '89504e470d0a1a0a', 'every capture must be a real PNG');
      const image = decodePng(capture);
      assert.equal(image.width, CAPTURE_WIDTH);
      assert.equal(image.height, CAPTURE_HEIGHT);
      decoded += 1;
      const litPixels = countLitPixels(image, 8);
      if (litPixels > 1000) {
        lit += 1;
      }
      hashes.add(hashPixels(image));
    }
    assert.equal(decoded, 24, 'every PNG must decode at the requested extent');
    assert.equal(lit, 24, 'every captured view must be a drawn picture, never a black frame');
    assert.ok(hashes.size >= 8, `the 24 viewpoints must differ (distinct pixel hashes=${hashes.size})`);

    // ── Invariant 5: a standard MCP `engine.shutdown` ends the host with exit code 0 ──────────
    const finalClient = await mcpRpc(baseUrl, {
      jsonrpc: '2.0',
      id: 900,
      method: 'initialize',
      params: { protocolVersion: '2024-11-05', capabilities: {}, clientInfo: { name: 'shutdown', version: '1' } },
    });
    const shutdown = await mcpTool(baseUrl, finalClient.sessionId, 901, 'engine.shutdown', {});
    assert.ok(shutdown.text.includes('shuttingDown'), 'engine.shutdown must answer shuttingDown: true');

    // The host answers `Ok` and then exits two frames later; the race exists only so a wedged host fails
// fast. The timer is CLEARED when the host wins, otherwise it would keep the test process alive for a
// minute after the assertions already passed.
    let exitTimer = null;
    const timeoutPromise = new Promise((resolve) => {
      exitTimer = setTimeout(() => resolve({ code: 'timeout' }), 60000);
    });
    const exit = await Promise.race([host.exited, timeoutPromise]);
    clearTimeout(exitTimer);
    assert.equal(exit.code, 0, `the host must exit 0 after engine.shutdown (stderr tail:\n${String(exit.stderr ?? '').slice(-3000)})`);
    assert.ok(!/\[FAIL\]/.test(String(exit.stdout ?? '')),
      `the host must report zero failures (stdout tail:\n${String(exit.stdout ?? '').slice(-2000)})`);
  } finally {
    for (const session of sessions) {
      session.close();
    }
    if (bound) {
      await bound.close().catch(() => {});
    }
    await gateway.closeAll().catch(() => {});
    if (host.child.exitCode === null) {
      host.child.kill();
    }
  }
});