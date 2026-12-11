/// @file
/// @brief M-F3 wire test: the `0x0066` / `0x0067` opcodes end to end, without an engine.
///
/// WHY A FAKE BUS INSTEAD OF THE REAL HOST
///   The gateway tests that need a Vulkan device live in `e2e_*.test.mjs` and spawn the real
///   `MahoAgentHost.exe`. This file covers the part that must never regress even on a machine without a
///   GPU: the exact BYTES of the two new opcodes and the exact JSON envelope the gateway hands to an MCP
///   client. A loopback `node:net` server that speaks the frozen 28-byte MASP header is enough, and it
///   lets the test assert the request payload VERBATIM (which a real host would swallow).
///
///   Nothing here mocks `MaspSession`: the client under test is the production client, framing included.

import test from 'node:test';
import assert from 'node:assert/strict';
import net from 'node:net';

import {
  MaspSession,
  MessageType,
  MessageTypeName,
  PayloadWriter,
  encodeFrame,
  decodeHeader,
  HEADER_BYTES,
  PERF_MAX_FRAMES,
  PERF_MAX_WARMUP_FRAMES,
  PERF_MAX_TOP_K,
} from '../masp_client.mjs';
import { McpGateway, TOOLS } from '../mcp_gateway.mjs';

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// A loopback MASP/1 server that answers `0x0065` / `0x0066` / `0x0067` (and the hello handshake)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

const TELEMETRY_DOCUMENT = {
  worldEpoch: '7',
  entityCount: 12,
  activeSessions: 2,
  playMode: false,
  frameIndex: '420',
  elapsedSeconds: 7.5,
  gpuTimings: {
    available: true,
    totalMs: 8.25,
    passes: [{ name: 'Render.SceneClearPass', durationMs: 1.5 }],
  },
  memory: { currentBytes: '1048576', peakBytes: '2097152', tagCount: 4 },
  recentLogs: [],
  // M-F3 appends these two: a client that dropped them would break the workbench's alarm row.
  diag: {
    available: true,
    subsystemCount: 2,
    totals: { uploadedBytes: 4096, overflow: 1, evictedPages: 0 },
  },
  perfCapture: { active: false, completed: true, capturedFrames: 20, targetFrames: 20, warmupFrames: 3 },
};

const DIAG_DOCUMENT = {
  available: true,
  enabled: true,
  subsystemCount: 2,
  subsystems: [
    {
      name: 'Render',
      uploadedBytes: 1024,
      micros: 250,
      occupancy: 3,
      dirtyCount: 1,
      overflow: 0,
      lostPages: 0,
      deferredDrains: 2,
      staleFeedback: 0,
      stackOverflow: 0,
      evictedPages: 0,
    },
    {
      name: 'GPUDriven',
      uploadedBytes: 8192,
      micros: 900,
      occupancy: 5,
      dirtyCount: 4,
      overflow: 1,
      lostPages: 3,
      deferredDrains: 0,
      staleFeedback: 1,
      stackOverflow: 0,
      evictedPages: 2,
    },
  ],
};

const PERF_REPORT = {
  status: 'completed',
  capturing: false,
  completed: true,
  capturedFrames: 20,
  targetFrames: 20,
  warmupFrames: 3,
  spanCount: 260,
  nodeCount: 140,
  edgeCount: 180,
  truncated: false,
  startFrame: 40,
  endFrame: 60,
  ok: true,
  summary: {
    bottleneck: 'cpu_bound',
    reasons: ['CPU task work 4.5 ms/frame dominates'],
    frameStats: { count: 20, avgMs: 6.1, p50Ms: 5.9, p95Ms: 8.2, p99Ms: 9.1, maxMs: 9.4, spikeFrameCount: 1, spikeFrames: [] },
    cpuHotspots: [{ name: 'Motion.Integrate', category: 'task', count: 60, totalMs: 12, avgMs: 0.2, p95Ms: 0.4, maxMs: 0.5, sharePct: 40 }],
    gpuHotspots: [{ name: 'Render.SceneClearPass', count: 20, totalMs: 30, avgMs: 1.5, p95Ms: 2.0, maxMs: 2.4, sharePct: 55 }],
    criticalPath: { frame: 55, frameMs: 9.4, nodeCount: 3, totalMs: 7.2, sharePct: 76.5, waitGapUs: 120, nodes: [] },
    parallelism: { avgConcurrency: 1.8, waitSharePct: 4.2, rhiSyncSharePct: 1.1 },
    diagAnomalies: { available: true, uploadedBytes: 12288, overflow: 0 },
    gpuDrivenSummary: { available: true, avgInstances: 900, avgVisible: 400, culledRatio: 0.55, avgDrawCalls: 12, uploadedBytesTotal: 4096 },
    memoryDelta: { available: true, startBytes: 1, endBytes: 2, deltaCurrentBytes: 1, peakBytes: 2, topGrowingTags: [] },
  },
  frames: [],
  outputPath: 'build/perf_e2e_verify/perf_bundle.json',
  bundleWritten: true,
};

/// @brief Builds one `GenericResponse` payload (`[u16 status][u16 op][u64 epoch][u64 rev][u32 n][body]`).
///
/// The body itself starts with the `[u32 jsonLen]` prefix `MaspWriteJsonReply` writes, so a JSON reply
/// carries TWO lengths: the envelope's body size and the body's own document size.
function genericResponsePayload(messageType, json, status = 0) {
  const document = Buffer.from(JSON.stringify(json), 'utf8');
  const body = new PayloadWriter().u32(document.length).raw(document).toBuffer();
  const writer = new PayloadWriter();
  writer.u16(status).u16(messageType).u64(0n).u64(0n).u32(body.length).raw(body);
  return writer.toBuffer();
}

/// @brief Starts the fake bus; resolves `{ port, requests, close }`.
async function startFakeBus() {
  const requests = [];
  const sockets = new Set();
  const server = net.createServer((socket) => {
    sockets.add(socket);
    socket.on('close', () => sockets.delete(socket));
    socket.on('error', () => sockets.delete(socket));

    let accumulator = Buffer.alloc(0);
    socket.on('data', (chunk) => {
      accumulator = Buffer.concat([accumulator, chunk]);
      for (;;) {
        if (accumulator.length < HEADER_BYTES) {
          return;
        }
        const header = decodeHeader(accumulator);
        if (accumulator.length < HEADER_BYTES + header.payloadBytes) {
          return;
        }
        const payload = accumulator.subarray(HEADER_BYTES, HEADER_BYTES + header.payloadBytes);
        accumulator = accumulator.subarray(HEADER_BYTES + header.payloadBytes);
        requests.push({ messageType: header.messageType, payload: Buffer.from(payload) });

        if (header.messageType === MessageType.HelloRequest) {
          // `HelloResponse` has its OWN 24-byte envelope (session / world shape), never a body length.
          const hello = new PayloadWriter();
          hello.u16(0).u16(0).u32(7).u32(513).u32(32).f32(2048).f32(2048).f32(256);
          socket.write(encodeFrame(MessageType.HelloResponse, header.requestId, 0n, hello.toBuffer()));
          continue;
        }

        let document = null;
        if (header.messageType === MessageType.InspectTelemetryReq) {
          document = TELEMETRY_DOCUMENT;
        } else if (header.messageType === MessageType.InspectDiagReq) {
          document = DIAG_DOCUMENT;
        } else if (header.messageType === MessageType.PerfCaptureWindowReq) {
          document = PERF_REPORT;
        }
        if (document === null) {
          socket.write(encodeFrame(MessageType.GenericResponse, header.requestId, 7n,
            genericResponsePayload(header.messageType, { error: 'unsupported' }, 6)));
          continue;
        }
        socket.write(encodeFrame(MessageType.GenericResponse, header.requestId, 7n,
          genericResponsePayload(header.messageType, document)));
      }
    });
  });

  await new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(0, '127.0.0.1', resolve);
  });
  return {
    port: server.address().port,
    requests,
    close: () => new Promise((resolve) => {
      for (const socket of sockets) {
        socket.destroy();
      }
      server.close(() => resolve());
    }),
  };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1. The opcode table (no socket at all)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('M-F3 opcodes keep their frozen byte values and never collide', () => {
  assert.equal(MessageType.PerfCaptureWindowReq, 0x0066);
  assert.equal(MessageType.InspectDiagReq, 0x0067);
  assert.equal(MessageType.InspectTelemetryReq, 0x0065, '0x0065 must not move');
  assert.equal(MessageType.EngineShutdownReq, 0x0070, '0x0070 must not move');
  assert.equal(MessageTypeName[0x0066], 'PerfCaptureWindowReq');
  assert.equal(MessageTypeName[0x0067], 'InspectDiagReq');
  assert.equal(new Set(Object.values(MessageType)).size, Object.keys(MessageType).length,
    'the message-type table must not repeat a value');
  assert.equal(PERF_MAX_FRAMES, 240);
  assert.equal(PERF_MAX_WARMUP_FRAMES, 60);
  assert.equal(PERF_MAX_TOP_K, 50);
});

test('the perf window rejects out-of-range arguments before touching the wire', async () => {
  const session = new MaspSession({ port: 1 });
  await assert.rejects(() => session.perfCaptureWindow({ frames: 0 }), RangeError);
  await assert.rejects(() => session.perfCaptureWindow({ frames: PERF_MAX_FRAMES + 1 }), RangeError);
  await assert.rejects(() => session.perfCaptureWindow({ warmupFrames: -1 }), RangeError);
  await assert.rejects(() => session.perfCaptureWindow({ warmupFrames: PERF_MAX_WARMUP_FRAMES + 1 }), RangeError);
  await assert.rejects(() => session.perfCaptureWindow({ topK: 0 }), RangeError);
  await assert.rejects(() => session.perfCaptureWindow({ topK: PERF_MAX_TOP_K + 1 }), RangeError);
  await assert.rejects(() => session.perfCaptureWindow({ outputPath: 'x'.repeat(2048) }), RangeError);
});

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2. The two new session methods against a live loopback bus
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('M-F3: the perf window request encodes the documented JSON and decodes the report', async () => {
  const bus = await startFakeBus();
  const session = await MaspSession.connect({ port: bus.port, name: 'perf-wire' });
  try {
    const report = await session.perfCaptureWindow({
      frames: 20,
      warmupFrames: 3,
      topK: 8,
      includeRawTrace: true,
      outputPath: 'build/perf_e2e_verify/perf_bundle.json',
      timeoutMs: 5000,
    });

    const request = bus.requests.find((entry) => entry.messageType === MessageType.PerfCaptureWindowReq);
    assert.ok(request, 'the session must have sent a PerfCaptureWindowReq');
    // The payload is a JSON OBJECT -- the shape `MaspDecodePerfCaptureRequest` flat-scans.
    const decoded = JSON.parse(request.payload.toString('utf8'));
    assert.deepEqual(decoded, {
      frames: 20,
      warmupFrames: 3,
      topK: 8,
      includeRawTrace: true,
      outputPath: 'build/perf_e2e_verify/perf_bundle.json',
    });

    assert.equal(report.status, 'completed');
    assert.equal(report.bottleneck ?? report.summary.bottleneck, 'cpu_bound');
    assert.equal(report.summary.cpuHotspots[0].name, 'Motion.Integrate');
    assert.equal(report.summary.gpuHotspots[0].name, 'Render.SceneClearPass');
    assert.equal(report.summary.criticalPath.waitGapUs, 120);
    assert.equal(report.outputPath, 'build/perf_e2e_verify/perf_bundle.json');
    assert.equal(report.bundleWritten, true);
  } finally {
    session.close();
    await bus.close();
  }
});

test('M-F3: the default perf window sends an EMPTY payload (protocol defaults)', async () => {
  const bus = await startFakeBus();
  const session = await MaspSession.connect({ port: bus.port, name: 'perf-defaults' });
  try {
    const report = await session.perfCaptureWindow();
    const request = bus.requests.find((entry) => entry.messageType === MessageType.PerfCaptureWindowReq);
    assert.ok(request);
    assert.equal(request.payload.length, 0, 'the 30/2/10/false window is the empty payload');
    assert.equal(report.capturedFrames, 20);
  } finally {
    session.close();
    await bus.close();
  }
});

test('M-F3: inspectDiag decodes every subsystem counter', async () => {
  const bus = await startFakeBus();
  const session = await MaspSession.connect({ port: bus.port, name: 'diag' });
  try {
    const diag = await session.inspectDiag();
    const request = bus.requests.find((entry) => entry.messageType === MessageType.InspectDiagReq);
    assert.ok(request);
    assert.equal(request.payload.length, 0, 'InspectDiagReq carries no payload at all');
    assert.equal(diag.available, true);
    assert.equal(diag.enabled, true);
    assert.equal(diag.subsystemCount, 2);
    assert.equal(diag.subsystems.length, 2);
    assert.equal(diag.subsystems[0].name, 'Render');
    assert.equal(diag.subsystems[0].uploadedBytes, 1024);
    assert.equal(diag.subsystems[1].lostPages, 3);
    assert.equal(diag.subsystems[1].evictedPages, 2);
    assert.equal(diag.subsystems[1].stackOverflow, 0);
  } finally {
    session.close();
    await bus.close();
  }
});

test('M-F3: inspectTelemetry passes the appended diag / perfCapture fields through', async () => {
  const bus = await startFakeBus();
  const session = await MaspSession.connect({ port: bus.port, name: 'telemetry' });
  try {
    const telemetry = await session.inspectTelemetry();
    assert.equal(telemetry.entityCount, 12);
    assert.equal(telemetry.frameIndex, 420n);
    assert.equal(telemetry.diag.available, true);
    assert.equal(telemetry.diag.totals.uploadedBytes, 4096);
    assert.equal(telemetry.diag.totals.overflow, 1);
    assert.equal(telemetry.perfCapture.completed, true);
    assert.equal(telemetry.perfCapture.capturedFrames, 20);
    assert.equal(telemetry.perfCapture.targetFrames, 20);
    assert.equal(telemetry.perfCapture.warmupFrames, 3);
    // The pre-M-F3 surface is untouched.
    assert.equal(telemetry.gpuTimings.totalMs, 8.25);
    assert.equal(telemetry.memory.tagCount, 4);
    assert.ok(Array.isArray(telemetry.recentLogs));
  } finally {
    session.close();
    await bus.close();
  }
});

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3. The gateway routes the two new tools onto those opcodes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('the gateway advertises perf.capture_window and inspect.diag_snapshot', () => {
  const names = TOOLS.map((tool) => tool.name);
  assert.ok(names.includes('perf.capture_window'));
  assert.ok(names.includes('inspect.diag_snapshot'));
  assert.equal(new Set(names).size, names.length, 'the tool table must not repeat a name');
  const capture = TOOLS.find((tool) => tool.name === 'perf.capture_window');
  assert.equal(capture.inputSchema.properties.frames.maximum, PERF_MAX_FRAMES);
  assert.equal(capture.inputSchema.properties.warmupFrames.maximum, PERF_MAX_WARMUP_FRAMES);
  assert.equal(capture.inputSchema.properties.topK.maximum, PERF_MAX_TOP_K);
  assert.ok(names.includes('inspect.telemetry'), 'the pre-existing telemetry tool must stay');
});

test('the gateway routes perf.capture_window / inspect.diag_snapshot / inspect.telemetry', async () => {
  const bus = await startFakeBus();
  const session = await MaspSession.connect({ port: bus.port, name: 'gateway' });
  const gateway = new McpGateway({ busPort: bus.port });
  try {
    const capture = await gateway.callTool(session, 'perf.capture_window', {
      frames: 20,
      warmupFrames: 3,
      topK: 5,
      outputPath: 'build/perf_e2e_verify/perf_bundle.json',
    });
    assert.equal(capture.isError, undefined);
    const report = JSON.parse(capture.content[0].text);
    assert.equal(report.status, 'completed');
    assert.equal(report.summary.bottleneck, 'cpu_bound');
    const wire = bus.requests.find((entry) => entry.messageType === MessageType.PerfCaptureWindowReq);
    assert.deepEqual(JSON.parse(wire.payload.toString('utf8')), {
      frames: 20,
      warmupFrames: 3,
      topK: 5,
      includeRawTrace: false,
      outputPath: 'build/perf_e2e_verify/perf_bundle.json',
    });

    const diag = await gateway.callTool(session, 'inspect.diag_snapshot', {});
    const snapshot = JSON.parse(diag.content[0].text);
    assert.equal(snapshot.subsystems.length, 2);
    assert.equal(snapshot.subsystems[1].evictedPages, 2);
    assert.equal(snapshot.sessionId, session.sessionId);

    const telemetry = await gateway.callTool(session, 'inspect.telemetry', {});
    const document = JSON.parse(telemetry.content[0].text);
    assert.equal(document.diag.totals.overflow, 1);
    assert.equal(document.perfCapture.completed, true);
    assert.equal(document.worldEpoch, '7');
  } finally {
    await gateway.closeAll();
    session.close();
    await bus.close();
  }
});
