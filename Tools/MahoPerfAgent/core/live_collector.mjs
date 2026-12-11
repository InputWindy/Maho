/// @file
/// @brief The live capture path: talk to a running `MahoAgentHost.exe` and persist a real report.
///
/// TWO TRANSPORTS, ONE RESULT
///   - `--bus-port=<P>`: the native `MASP/1` trunk. Reuses the production client of
///     `Tools/MahoMcpGateway/masp_client.mjs` and sends ONE `PerfCaptureWindowReq (0x0066)`; the engine
///     answers once, asynchronously, when the window is full.
///   - `--mcp-port=<P>`: the NDJSON JSON-RPC 2.0 surface (`initialize` + `tools/call`). The window is
///     opened with `perf.capture_window` and polled with `perf.get_report`, because that surface is a
///     request/response stream and the host owns its own frame loop.
///
/// In BOTH cases the engine is asked to write the complete `perf_bundle.json` (`outputPath`), because
/// that document is the only one carrying the CPU trace (spans + DAG edges) the analyser needs. When the
/// write fails (a read-only install, a host that never reached the frame budget) the collector still
/// answers a DEGRADED bundle synthesised from the per-frame report samples -- and says so.
///
/// ZERO DEPENDENCIES: `node:net` / `node:fs` / `node:path`, plus the sibling gateway client.

import fs from 'node:fs';
import net from 'node:net';
import path from 'node:path';

import { MaspSession, MaspTransportError } from '../../MahoMcpGateway/masp_client.mjs';
import { analyze } from './trace_analyzer.mjs';
import { buildAgentJson, formatMarkdownReport } from './report_formatter.mjs';

/// @brief The default `--frames` of a capture window.
export const DEFAULT_FRAMES = 30;

/// @brief The default `--warmup`.
export const DEFAULT_WARMUP = 3;

/// @brief The default `--top-k`.
export const DEFAULT_TOP_K = 10;

/** @brief The three files `capture` writes into `--out-dir`. */
export const OUTPUT_FILES = Object.freeze({
  bundle: 'perf_bundle.json',
  reportJson: 'perf_report.json',
  reportMarkdown: 'perf_report.md',
});

/**
 * @brief Makes sure a directory exists and returns it as an absolute path.
 * @param {string} directory
 * @returns {string}
 */
export function ensureDirectory(directory) {
  const absolute = path.resolve(directory);
  fs.mkdirSync(absolute, { recursive: true });
  return absolute;
}

/**
 * @brief The `outputPath` to send to the engine.
 *
 * A RELATIVE path (relative to the repo root, which is also the host's working directory when it is
 * launched from there) is preferred: it is pure ASCII, so no code page can corrupt it on the way to the
 * engine's `std::filesystem::path`, and the engine creates the directories itself.
 *
 * @param {string} absoluteTarget The absolute `perf_bundle.json` path the collector wants.
 * @returns {string}
 */
export function engineOutputPath(absoluteTarget) {
  const relative = path.relative(process.cwd(), absoluteTarget);
  if (relative.length > 0 && !relative.startsWith('..') && !path.isAbsolute(relative)) {
    return relative.split(path.sep).join('/');
  }
  return absoluteTarget;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The native bus transport (one opcode, one reply)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/**
 * @brief Opens a bounded window over `MASP/1` and returns the engine's report.
 *
 * @param {object} options
 * @param {string} [options.host='127.0.0.1']
 * @param {number} options.port The `--bus-port` of the host.
 * @param {number} [options.frames=30]
 * @param {number} [options.warmup=3]
 * @param {number} [options.topK=10]
 * @param {string} options.bundlePath Absolute `perf_bundle.json` the engine should write.
 * @param {number} [options.timeoutMs]
 * @returns {Promise<{report:object, bundlePath:string, transport:'bus', outputPath:string}>}
 */
export async function captureViaBus(options) {
  const {
    host = '127.0.0.1',
    port,
    frames = DEFAULT_FRAMES,
    warmup = DEFAULT_WARMUP,
    topK = DEFAULT_TOP_K,
    bundlePath,
    timeoutMs,
  } = options ?? {};
  if (!Number.isInteger(Number(port)) || Number(port) <= 0) {
    throw new RangeError('captureViaBus: --bus-port must be a positive integer');
  }
  const outputPath = engineOutputPath(bundlePath);
  const session = await MaspSession.connect({
    host,
    port: Number(port),
    name: 'maho-perf-agent',
    requestTimeoutMs: Math.max(60000, Number(timeoutMs) || 0),
    connectTimeoutMs: 8000,
  });
  try {
    const report = await session.perfCaptureWindow({
      frames,
      warmupFrames: warmup,
      topK,
      includeRawTrace: true,
      outputPath,
      ...(Number.isFinite(Number(timeoutMs)) ? { timeoutMs: Number(timeoutMs) } : {}),
    });
    return { report, bundlePath, transport: 'bus', outputPath };
  } finally {
    session.close();
  }
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The NDJSON MCP transport (initialize + tools/call)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/** @brief A minimal, dependency-free NDJSON JSON-RPC 2.0 client (the shape `--mcp-port` speaks). */
export class McpNdjsonClient {
  /**
   * @param {object} options
   * @param {string} [options.host='127.0.0.1']
   * @param {number} options.port
   * @param {number} [options.connectTimeoutMs=8000]
   * @param {number} [options.requestTimeoutMs=60000]
   */
  constructor(options) {
    this.host = options.host ?? '127.0.0.1';
    this.port = Number(options.port);
    this.connectTimeoutMs = options.connectTimeoutMs ?? 8000;
    this.requestTimeoutMs = options.requestTimeoutMs ?? 60000;
    this.socket = null;
    this.pending = new Map();
    this.nextId = 1;
    this.closed = false;
    this._buffer = '';
    this._notifications = [];
  }

  /// @brief Connects and resolves the client (no handshake is performed here).
  static async connect(options) {
    const client = new McpNdjsonClient(options);
    await client._open();
    return client;
  }

  _open() {
    return new Promise((resolve, reject) => {
      const socket = net.createConnection({ host: this.host, port: this.port });
      socket.setNoDelay(true);
      this.socket = socket;
      const timer = setTimeout(() => {
        socket.destroy();
        reject(new MaspTransportError(`MCP connect to ${this.host}:${this.port} timed out`));
      }, this.connectTimeoutMs);
      socket.once('connect', () => {
        clearTimeout(timer);
        resolve();
      });
      socket.once('error', (error) => {
        clearTimeout(timer);
        reject(new MaspTransportError(`MCP socket error: ${error.message}`));
      });
      socket.on('data', (chunk) => this._onData(chunk));
      socket.on('close', () => this._onClose());
    });
  }

  _onData(chunk) {
    this._buffer += chunk.toString('utf8');
    for (;;) {
      const index = this._buffer.indexOf('\n');
      if (index < 0) {
        return;
      }
      const line = this._buffer.slice(0, index).trim();
      this._buffer = this._buffer.slice(index + 1);
      if (line.length === 0) {
        continue;
      }
      let message;
      try {
        message = JSON.parse(line);
      } catch {
        continue; // a non-JSON line is a host banner, not a reply
      }
      if (message === null || typeof message !== 'object') {
        continue;
      }
      if (message.id === undefined || message.id === null) {
        this._notifications.push(message);
        continue;
      }
      const entry = this.pending.get(String(message.id));
      if (entry === undefined) {
        continue;
      }
      this.pending.delete(String(message.id));
      clearTimeout(entry.timer);
      if (message.error) {
        entry.reject(new Error(`${entry.method}: ${message.error.message ?? 'the engine rejected the request'}`));
      } else {
        entry.resolve(message.result);
      }
    }
  }

  _onClose() {
    this.closed = true;
    for (const [, entry] of this.pending) {
      clearTimeout(entry.timer);
      entry.reject(new MaspTransportError('the MCP connection was closed'));
    }
    this.pending.clear();
  }

  /**
   * @brief Sends one JSON-RPC request and resolves its `result`.
   * @param {string} method
   * @param {object} [params]
   * @param {object} [options]
   * @param {number} [options.timeoutMs]
   * @returns {Promise<any>}
   */
  request(method, params = undefined, options = {}) {
    if (this.closed) {
      return Promise.reject(new MaspTransportError('the MCP client is closed'));
    }
    const id = this.nextId;
    this.nextId += 1;
    const timeoutMs = options.timeoutMs ?? this.requestTimeoutMs;
    const frame = { jsonrpc: '2.0', id, method };
    if (params !== undefined) {
      frame.params = params;
    }
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(String(id));
        reject(new MaspTransportError(`the engine did not answer '${method}' within ${timeoutMs} ms`));
      }, timeoutMs);
      this.pending.set(String(id), { resolve, reject, timer, method });
      try {
        this.socket.write(`${JSON.stringify(frame)}\n`);
      } catch (error) {
        clearTimeout(timer);
        this.pending.delete(String(id));
        reject(new MaspTransportError(`MCP write failed: ${error.message}`));
      }
    });
  }

  /// @brief `tools/call` + MCP `content` unwrapping (a tool error becomes an exception).
  async callTool(name, args = {}, options = {}) {
    const result = await this.request('tools/call', { name, arguments: args }, options);
    const text = Array.isArray(result?.content) ? result.content[0]?.text : undefined;
    let payload = result;
    if (typeof text === 'string') {
      try {
        payload = JSON.parse(text);
      } catch {
        payload = { ok: false, error: 'the engine returned an unparsable tool payload', raw: text };
      }
    }
    if (result?.isError === true) {
      const reason = String(payload?.error ?? 'the tool reported a failure');
      throw new Error(`${name}: ${reason}`);
    }
    return payload;
  }

  /// @brief `initialize` (protocol 2024-11-05) + the `notifications/initialized` courtesy frame.
  async handshake() {
    const result = await this.request('initialize', {
      protocolVersion: '2024-11-05',
      capabilities: { tools: {} },
      clientInfo: { name: 'maho-perf-agent', version: '1.0.0' },
    });
    this.socket.write(`${JSON.stringify({ jsonrpc: '2.0', method: 'notifications/initialized' })}\n`);
    return result;
  }

  /// @brief Closes the socket (idempotent).
  close() {
    this.closed = true;
    if (this.socket !== null) {
      try {
        this.socket.end();
        this.socket.destroy();
      } catch {
        // already gone
      }
      this.socket = null;
    }
    this._onClose();
  }
}

/// @brief `true` while the collected window has not finished yet.
function isPending(status) {
  return status === 'capturing' || status === 'pending' || status === 'unknown';
}

/**
 * @brief Opens a window over NDJSON MCP and polls `perf.get_report` until it closes.
 *
 * @param {object} options Same shape as `captureViaBus`, plus `pollIntervalMs` / `timeoutMs`.
 * @returns {Promise<{report:object, bundlePath:string, transport:'mcp', outputPath:string}>}
 */
export async function captureViaMcp(options) {
  const {
    host = '127.0.0.1',
    port,
    frames = DEFAULT_FRAMES,
    warmup = DEFAULT_WARMUP,
    topK = DEFAULT_TOP_K,
    bundlePath,
    timeoutMs = 90000,
    pollIntervalMs = 120,
  } = options ?? {};
  if (!Number.isInteger(Number(port)) || Number(port) <= 0) {
    throw new RangeError('captureViaMcp: --mcp-port must be a positive integer');
  }
  const outputPath = engineOutputPath(bundlePath);
  const client = await McpNdjsonClient.connect({ host, port: Number(port), requestTimeoutMs: 60000 });
  try {
    await client.handshake();
    let report = await client.callTool('perf.capture_window', {
      frames,
      warmupFrames: warmup,
      topK,
      outputPath,
      includeRawTrace: true,
    }, { timeoutMs: 60000 });

    // `renderFramesNow` is the engine's synchronous mode; when the host supports it the first reply is
    // already the complete window and there is nothing to poll.
    if (report?.mode === 'synchronous' || report?.status === 'completed') {
      return { report, bundlePath, transport: 'mcp', outputPath };
    }

    const deadline = Date.now() + timeoutMs;
    while (isPending(report?.status) && Date.now() < deadline) {
      await new Promise((resolve) => setTimeout(resolve, pollIntervalMs));
      report = await client.callTool('perf.get_report', { topK, includeFrames: true }, { timeoutMs: 30000 });
    }
    return { report, bundlePath, transport: 'mcp', outputPath };
  } finally {
    client.close();
  }
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Bundle handling + the capture orchestrator
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/**
 * @brief Synthesises a `schemaVersion: 1` bundle out of a report that carries per-frame samples.
 *
 * This is the DEGRADED path: the engine could not write `perf_bundle.json` (read-only install, host
 * stopped early), so the per-frame `gpuTimings` / `diagDeltas` / `memory` samples become the bundle's
 * correlation tables and the trace arrays stay empty. `bundleType` says `maho.perf_bundle.degraded`, so
 * nobody mistakes it for a full trace.
 *
 * @param {object} report A `perf.get_report` document.
 * @returns {object}
 */
export function synthesizeBundle(report) {
  const samples = Array.isArray(report?.frames) ? report.frames : [];
  const gpuFrames = [];
  const diagDeltas = [];
  const gpuDriven = [];
  const memory = [];
  for (const sample of samples) {
    const frame = Number(sample.frame ?? 0);
    if (Array.isArray(sample.gpuTimings) && sample.gpuTimings.length > 0) {
      gpuFrames.push({
        frame,
        gpuFrame: Number(sample.gpuFrame ?? frame),
        passes: sample.gpuTimings,
        totalMs: Number(sample.gpuTotalMs ?? 0),
      });
    }
    if (sample.diagDeltas && typeof sample.diagDeltas === 'object') {
      diagDeltas.push({ frame, counters: sample.diagDeltas });
    }
    if (sample.gpuDriven && typeof sample.gpuDriven === 'object') {
      gpuDriven.push({ frame, ...sample.gpuDriven });
    }
    if (sample.memory && typeof sample.memory === 'object') {
      memory.push({ frame, ...sample.memory });
    }
  }
  return {
    schemaVersion: 1,
    bundleType: 'maho.perf_bundle.degraded',
    status: String(report?.status ?? 'completed'),
    capture: {
      targetFrames: Number(report?.targetFrames ?? samples.length),
      warmupFrames: Number(report?.warmupFrames ?? 0),
      capturedFrames: Number(report?.capturedFrames ?? samples.length),
      truncated: report?.truncated === true,
    },
    frames: [],
    nodes: [],
    edges: [],
    spans: [],
    gpuFrames,
    diagDeltas,
    gpuDriven,
    memory,
    analysis: report?.summary ?? null,
    degradedReason: 'the engine wrote no perf_bundle.json; the bundle was rebuilt from the report samples',
  };
}

/**
 * @brief Captures one window, analyses it and writes `perf_bundle.json` / `perf_report.json` /
 *        `perf_report.md` into `outDir`.
 *
 * @param {object} options
 * @param {'bus'|'mcp'} options.transport
 * @param {string} [options.host='127.0.0.1']
 * @param {number} options.port
 * @param {number} [options.frames=30]
 * @param {number} [options.warmup=3]
 * @param {number} [options.topK=10]
 * @param {string} options.outDir
 * @param {string} [options.repoRoot]
 * @param {number} [options.timeoutMs]
 * @param {boolean} [options.writeFiles=true]
 * @returns {Promise<{report:object, analysis:object, files:{bundle:string, reportJson:string, reportMarkdown:string},
 *          transport:string, outputPath:string, bundleWritten:boolean, notes:string[]}>}
 */
export async function runCapture(options) {
  const {
    transport,
    host = '127.0.0.1',
    port,
    frames = DEFAULT_FRAMES,
    warmup = DEFAULT_WARMUP,
    topK = DEFAULT_TOP_K,
    outDir,
    repoRoot,
    timeoutMs,
    writeFiles = true,
  } = options ?? {};

  const directory = ensureDirectory(outDir ?? path.join('build', 'perf_capture'));
  const bundlePath = path.join(directory, OUTPUT_FILES.bundle);
  // A stale bundle from a previous run would be mistaken for this run's result: remove it first.
  if (fs.existsSync(bundlePath)) {
    fs.rmSync(bundlePath, { force: true });
  }

  const notes = [];
  const collected = transport === 'mcp'
    ? await captureViaMcp({ host, port, frames, warmup, topK, bundlePath, ...(timeoutMs ? { timeoutMs } : {}) })
    : await captureViaBus({ host, port, frames, warmup, topK, bundlePath, ...(timeoutMs ? { timeoutMs } : {}) });

  const engineReport = collected.report ?? {};
  let bundleWritten = false;
  let document;
  if (fs.existsSync(bundlePath)) {
    bundleWritten = true;
    document = JSON.parse(fs.readFileSync(bundlePath, 'utf8'));
  } else {
    notes.push(
      `the engine did not write ${collected.outputPath} (bundleWritten=${engineReport.bundleWritten ?? 'n/a'}); `
      + 'the capture fell back to the report samples (no CPU trace)',
    );
    document = synthesizeBundle(engineReport);
    if (writeFiles) {
      fs.writeFileSync(bundlePath, `${JSON.stringify(document, null, 2)}\n`, 'utf8');
    }
  }

  const analysis = analyze(document, {
    topK,
    repoRoot,
    source: bundlePath,
    generatedAt: new Date().toISOString(),
  });
  // Keep the engine's own verdict next to ours: a disagreement between the two analysers is a finding.
  analysis.engineReport = {
    status: engineReport.status ?? null,
    capturedFrames: engineReport.capturedFrames ?? null,
    targetFrames: engineReport.targetFrames ?? null,
    bottleneck: engineReport.summary?.bottleneck ?? null,
    outputPath: engineReport.outputPath ?? collected.outputPath,
    bundleWritten: engineReport.bundleWritten ?? null,
  };
  analysis.source.transport = collected.transport;
  analysis.source.notes.push(...notes);

  const files = {
    bundle: bundlePath,
    reportJson: path.join(directory, OUTPUT_FILES.reportJson),
    reportMarkdown: path.join(directory, OUTPUT_FILES.reportMarkdown),
  };
  if (writeFiles) {
    fs.writeFileSync(files.reportJson, `${JSON.stringify(analysis, null, 2)}\n`, 'utf8');
    fs.writeFileSync(files.reportMarkdown, formatMarkdownReport(analysis, null, { topK }), 'utf8');
  }

  return {
    report: engineReport,
    analysis,
    agentJson: buildAgentJson(analysis),
    files,
    transport: collected.transport,
    outputPath: collected.outputPath,
    bundleWritten,
    notes,
  };
}

export default { runCapture, captureViaBus, captureViaMcp, synthesizeBundle, McpNdjsonClient, engineOutputPath };
