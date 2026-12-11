/// @file
/// @brief The deterministic performance-hotspot analyser of the Maho engine.
///
/// INPUT (two shapes, one model)
///   1. `perf_bundle.json` -- what `FTaskTrace::ExportPerfBundleJson()` + the M-F3 window collector
///      produce: `{schemaVersion:1, status, capture, frames, nodes, edges, spans, gpuFrames,
///      diagDeltas, gpuDriven, memory, analysis}`. This is the ONLY shape that carries real DAG edges,
///      so it is the one that yields an exact critical path.
///   2. A standard Chrome Trace JSON (`{"traceEvents":[...]}`, e.g.
///      `build/runtime/bin/Release/Saved/scene3d_trace.json`): every `ph:"X"` event becomes a span. The
///      frame number comes from `args.frame` when the engine wrote it; otherwise frames are inferred
///      from the idle gaps of the trace (`frameSource: "gap"`). A Chrome trace carries no dependency
///      edges, so the DAG is synthetically chained per worker thread (`edgeSource:
///      "synthesized_thread_order"`) -- documented, never silently pretended to be exact.
///
/// WHAT IT COMPUTES
///   - frame statistics: count / avg / p50 / p95 / p99 / max + spike frames (max(16.67 ms, p50 x 1.5));
///   - CPU Top-K by `(name, category)` and GPU Top-K by RDG pass name;
///   - the DETERMINISTIC critical path of the slowest (or P95) frame: Kahn topological sort + longest
///     path DP over the DAG, plus the scheduling bubble of every node on it
///     (`dispatchDelayUs = max(0, span.ts - maxPredEndUs)`);
///   - parallelism: `avgConcurrency = sum(taskDur) / sum(frameWall)`, `waitSharePct`,
///     `rhiSyncSharePct`, `frameScopePct`;
///   - `IDiag` window totals + the frames that actually tripped a counter;
///   - `FGPUDrivenFrameStats` and `FMemory` summaries;
///   - a bottleneck verdict (`cpu_bound | gpu_bound | sync_stall | upload_churn | balanced | unknown`)
///     with a confidence and quantified `reasons`, plus structured `findings`.
///
/// ZERO DEPENDENCIES: `node:fs` / `node:path` only.

import fs from 'node:fs';
import path from 'node:path';

import { mapHotspots } from './source_mapper.mjs';

/** @brief The report schema this analyser emits. */
export const REPORT_SCHEMA_VERSION = 1;

/** @brief `reportType` of the documents `analyzeDocument` returns. */
export const REPORT_TYPE = 'maho.perf_report';

/** @brief The `max(16.67 ms, p50 x factor)` floor of the spike detector (one 60 Hz frame). */
export const SPIKE_FLOOR_MS = 16.67;

/** @brief How many times the p50 a frame must exceed to count as a spike. */
export const SPIKE_FACTOR = 1.5;

/** @brief The `IDiag` counters that are *errors* (any non-zero value is an anomaly). */
export const DIAG_ERROR_COUNTERS = Object.freeze([
  'Overflow',
  'LostPages',
  'EvictedPages',
  'StackOverflow',
  'DeferredDrains',
  'StaleFeedback',
]);

/// @brief The span categories `FTraceSpanCategoryType` prints (`ToTraceSpanCategoryName`).
export const SPAN_CATEGORIES = Object.freeze(['task', 'wait', 'rhi_sync', 'frame', 'gpu']);

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Small numeric helpers (deterministic, no locale, no floating-point surprises in the report)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Rounds to `digits` decimals (`Number((x).toFixed(n))`, never a string in the report).
export function round(value, digits = 3) {
  const number = Number(value);
  if (!Number.isFinite(number)) {
    return 0;
  }
  const factor = 10 ** digits;
  return Math.round(number * factor) / factor;
}

/// @brief The arithmetic mean of `values` (`0` for an empty list).
export function mean(values) {
  if (!Array.isArray(values) || values.length === 0) {
    return 0;
  }
  let total = 0;
  for (const value of values) {
    total += Number(value) || 0;
  }
  return total / values.length;
}

/**
 * @brief The percentile of an ALREADY SORTED ascending array, linearly interpolated.
 *
 * The same definition the engine uses (`Percentile`), so the numbers a user sees in the CLI and in
 * `perf.get_report` agree to the last digit.
 */
export function percentile(sorted, fraction) {
  if (!Array.isArray(sorted) || sorted.length === 0) {
    return 0;
  }
  const clamped = Math.min(1, Math.max(0, Number(fraction) || 0));
  if (sorted.length === 1) {
    return Number(sorted[0]) || 0;
  }
  const position = clamped * (sorted.length - 1);
  const lower = Math.floor(position);
  const upper = Math.ceil(position);
  if (lower === upper) {
    return Number(sorted[lower]) || 0;
  }
  const weight = position - lower;
  return (Number(sorted[lower]) || 0) * (1 - weight) + (Number(sorted[upper]) || 0) * weight;
}

/// @brief `percentile` on an unsorted copy (`0` for an empty list).
export function percentileOf(values, fraction) {
  const sorted = (Array.isArray(values) ? values : []).map(Number).filter(Number.isFinite).sort((a, b) => a - b);
  return percentile(sorted, fraction);
}

/// @brief `sum` of a numeric list.
export function sum(values) {
  let total = 0;
  for (const value of values ?? []) {
    total += Number(value) || 0;
  }
  return total;
}

/// @brief Clamps `value` into `[min, max]`.
export function clamp(value, min, max) {
  return Math.min(max, Math.max(min, value));
}

/// @brief Groups `items` by `keyOf(item)` and returns a `Map`.
function groupBy(items, keyOf) {
  const groups = new Map();
  for (const item of items) {
    const key = keyOf(item);
    const bucket = groups.get(key);
    if (bucket === undefined) {
      groups.set(key, [item]);
    } else {
      bucket.push(item);
    }
  }
  return groups;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Normalisation: perf_bundle / chrome_trace -> one internal model
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `'perf_bundle'`, `'perf_report'` or `'chrome_trace'` for one parsed document.
export function inferInputKind(document) {
  if (document === null || typeof document !== 'object') {
    return 'unknown';
  }
  if (Array.isArray(document.traceEvents)) {
    return 'chrome_trace';
  }
  if (Array.isArray(document.spans) || Array.isArray(document.frames) || Array.isArray(document.nodes)) {
    return 'perf_bundle';
  }
  if (document.summary !== undefined || document.frameStats !== undefined) {
    return 'perf_report';
  }
  return 'unknown';
}

/// @brief Reads one JSON file, with a precise error when it is not JSON.
export function readJsonFile(filePath) {
  const absolute = path.resolve(filePath);
  const text = fs.readFileSync(absolute, 'utf8');
  try {
    return { document: JSON.parse(text), path: absolute, bytes: Buffer.byteLength(text, 'utf8') };
  } catch (error) {
    throw new Error(`${absolute} is not valid JSON: ${error.message}`);
  }
}

/// @brief Normalises one Chrome Trace event into `{id, frame, name, cat, tid, ts, dur}` (or `null`).
function spanFromTraceEvent(event, index) {
  if (event === null || typeof event !== 'object' || event.ph !== 'X') {
    return null;
  }
  const name = String(event.name ?? '');
  if (name.length === 0) {
    return null;
  }
  const ts = Number(event.ts);
  const dur = Number(event.dur);
  if (!Number.isFinite(ts)) {
    return null;
  }
  const frame = event.args?.frame ?? event.frame;
  return {
    id: Number.isFinite(Number(event.args?.id)) ? Number(event.args.id) : index + 1,
    frame: frame === undefined || frame === null ? null : Number(frame),
    name,
    cat: String(event.cat ?? 'task'),
    tid: Number.isFinite(Number(event.tid)) ? Number(event.tid) : 0,
    ts: Math.round(ts),
    dur: Number.isFinite(dur) ? Math.max(0, Math.round(dur)) : 0,
  };
}

/**
 * @brief Infers frame boundaries from the idle gaps of a trace that carries no frame number.
 *
 * The threshold is adaptive: `clamp(p95(gaps) * 2, 1000, 50000)` microseconds. A trace written by
 * `FTaskTrace::ExportChromeTraceJson()` always carries `args.frame`, so this path exists only for a
 * legacy / foreign trace -- and the report says so (`frameSource: "gap"`).
 *
 * @param {Array<{ts:number, dur:number}>} spans
 * @param {number} [explicitGapUs]
 * @returns {{frameOf: Map<object, number>, gapUs: number}}
 */
function segmentByGaps(spans, explicitGapUs) {
  const ordered = [...spans].sort((left, right) => (left.ts - right.ts) || (left.dur - right.dur));
  const gaps = [];
  let previousEnd = null;
  for (const span of ordered) {
    if (previousEnd !== null && span.ts > previousEnd) {
      gaps.push(span.ts - previousEnd);
    }
    previousEnd = previousEnd === null ? span.ts + span.dur : Math.max(previousEnd, span.ts + span.dur);
  }
  const gapUs = Number.isFinite(Number(explicitGapUs)) && Number(explicitGapUs) > 0
    ? Number(explicitGapUs)
    : Math.round(clamp(percentileOf(gaps, 0.95) * 2, 1000, 50000));

  const frameOf = new Map();
  let frame = 1;
  let frameEnd = null;
  for (const span of ordered) {
    if (frameEnd !== null && span.ts - frameEnd > gapUs) {
      frame += 1;
      frameEnd = null;
    }
    frameOf.set(span, frame);
    frameEnd = frameEnd === null ? span.ts + span.dur : Math.max(frameEnd, span.ts + span.dur);
  }
  return { frameOf, gapUs };
}

/**
 * @brief Normalises either input shape into the single model every analysis step consumes.
 *
 * @param {object} document A parsed `perf_bundle.json` or Chrome Trace JSON.
 * @param {object} [options]
 * @param {number} [options.frameGapUs] Overrides the inferred idle-gap threshold.
 * @returns {object} `{kind, status, capture, frames, spans, edges, gpuFrames, diagTracks, drivenTracks,
 *          memoryTracks, engineSummary, frameSource, edgeSource, notes}`
 */
export function normalizeDocument(document, options = {}) {
  const kind = inferInputKind(document);
  if (kind === 'unknown') {
    throw new Error('unsupported input: expected a Maho perf_bundle.json, a perf report or a Chrome Trace JSON');
  }
  if (kind === 'perf_report') {
    return normalizeReportDocument(document);
  }
  if (kind === 'perf_bundle') {
    return normalizeBundle(document);
  }
  return normalizeChromeTrace(document, options);
}

/// @brief The `perf_bundle.json` fast path (the exact, edge-carrying model).
function normalizeBundle(document) {
  const notes = [];
  const frames = (Array.isArray(document.frames) ? document.frames : []).map((entry) => {
    const startUs = Number(entry.startUs ?? 0);
    const endUs = Number(entry.endUs ?? startUs);
    const durationUs = Number.isFinite(Number(entry.durationUs))
      ? Math.max(0, Number(entry.durationUs))
      : Math.max(0, endUs - startUs);
    return {
      frame: Number(entry.frame ?? 0),
      startUs: Math.round(startUs),
      endUs: Math.round(endUs),
      durationUs: Math.round(durationUs),
    };
  });

  const spans = [];
  let syntheticId = 1;
  for (const entry of Array.isArray(document.spans) ? document.spans : []) {
    const id = Number(entry.id ?? 0);
    const dur = Math.max(0, Number(entry.dur ?? 0));
    spans.push({
      // `RecordScope` spans carry id 0 (they are not DAG nodes): give them a stable negative key so a
      // Map/Set can still identify them without colliding with a real node id.
      id: id !== 0 ? id : -(syntheticId++),
      frame: Number(entry.frame ?? 0),
      name: String(entry.name ?? ''),
      cat: String(entry.cat ?? 'task'),
      tid: Number(entry.tid ?? 0),
      ts: Math.round(Number(entry.ts ?? 0)),
      dur: Math.round(dur),
    });
  }
  if (spans.length === 0) {
    notes.push('the bundle carries no spans: the capture window recorded no CPU trace');
  }

  // ── frame wall times: the engine does not always publish them ─────────────────────────────────
  //
  // `FTaskTrace::NotifyFrameEnd(Frame, EndUs)` is only called by a host that drives the frame clock
  // through `FEngineRuntime::Run()`. `MahoAgentHost` advances `FTaskSystem` itself, so its frame
  // records legitimately carry `startUs = endUs = 0` while the SPANS of those frames are perfectly
  // time-stamped. Instead of reporting a 0 ms frame (and a 0 % critical-path share), derive the wall
  // time from the spans of each frame -- and say so in `notes`.
  if (frames.length > 0 && frames.every((entry) => entry.durationUs === 0)) {
    const extents = new Map();
    for (const span of spans) {
      const start = span.ts;
      const end = span.ts + span.dur;
      const current = extents.get(span.frame);
      if (current === undefined) {
        extents.set(span.frame, { start, end });
      } else {
        current.start = Math.min(current.start, start);
        current.end = Math.max(current.end, end);
      }
    }
    let derived = 0;
    for (const entry of frames) {
      const extent = extents.get(entry.frame);
      if (extent === undefined || extent.end <= extent.start) {
        continue;
      }
      entry.startUs = extent.start;
      entry.endUs = extent.end;
      entry.durationUs = extent.end - extent.start;
      derived += 1;
    }
    if (derived > 0) {
      notes.push(
        'the engine published frame boundaries without timestamps; the per-frame wall time was derived '
        + `from the span extents of ${derived} frame(s)`,
      );
    } else {
      notes.push(
        'the engine published frame boundaries without timestamps and the spans carry none either: the '
        + 'frame statistics come from the engine summary',
      );
    }
  }

  const nodeIds = new Set(spans.filter((span) => span.id > 0).map((span) => span.id));
  const edges = [];
  let droppedEdges = 0;
  for (const entry of Array.isArray(document.edges) ? document.edges : []) {
    const from = Number(entry.from ?? 0);
    const to = Number(entry.to ?? 0);
    if (!nodeIds.has(from) || !nodeIds.has(to)) {
      droppedEdges += 1;
      continue;
    }
    edges.push({ from, to });
  }
  if (droppedEdges > 0) {
    notes.push(`${droppedEdges} DAG edge(s) referenced a node outside the captured window and were dropped`);
  }
  const edgeSource = edges.length > 0 ? 'trace' : 'synthesized_thread_order';
  const effectiveEdges = edges.length > 0 ? edges : synthesizeSequentialEdges(spans);

  return {
    kind: 'perf_bundle',
    status: String(document.status ?? 'unknown'),
    bundleType: String(document.bundleType ?? 'maho.perf_bundle'),
    capture: normaliseCapture(document.capture),
    frames: frames.sort((left, right) => left.frame - right.frame),
    spans,
    edges: effectiveEdges,
    gpuFrames: normaliseGpuFrames(document.gpuFrames),
    diagTracks: normaliseDiagTracks(document.diagDeltas),
    drivenTracks: normaliseDrivenTracks(document.gpuDriven),
    memoryTracks: normaliseMemoryTracks(document.memory),
    engineSummary: document.analysis ?? null,
    frameSource: 'trace',
    edgeSource,
    notes,
  };
}

/// @brief A `perf.get_report`-shaped document (no trace): a degraded but still useful analysis.
function normalizeReportDocument(document) {
  const summary = document.summary ?? document;
  const tracks = Array.isArray(document.frames) ? document.frames : [];
  const notes = [
    'the input is a perf report, not a perf_bundle: it carries no CPU trace, so the critical path and '
    + 'the per-task table come from the engine summary only',
  ];
  return {
    kind: 'perf_report',
    status: String(document.status ?? 'unknown'),
    bundleType: 'maho.perf_report',
    capture: normaliseCapture(document.capture ?? document),
    frames: [],
    spans: [],
    edges: [],
    gpuFrames: normaliseGpuFrames(tracks.map((entry) => ({
      frame: entry.frame,
      gpuFrame: entry.gpuFrame ?? entry.frame,
      passes: entry.gpuTimings ?? [],
      totalMs: entry.gpuTotalMs,
    }))),
    diagTracks: normaliseDiagTracks(tracks.map((entry) => ({ frame: entry.frame, counters: entry.diagDeltas }))),
    drivenTracks: normaliseDrivenTracks(tracks.map((entry) => ({
      frame: entry.frame,
      ...(entry.gpuDriven ?? {}),
    }))),
    memoryTracks: normaliseMemoryTracks(tracks.map((entry) => ({ frame: entry.frame, ...(entry.memory ?? {}) }))),
    engineSummary: summary,
    frameSource: 'summary',
    edgeSource: 'none',
    notes,
  };
}

/// @brief The Chrome Trace path (offline compatibility: `scene3d_trace.json`, Perfetto exports, ...).
function normalizeChromeTrace(document, options) {
  const notes = [];
  const events = Array.isArray(document.traceEvents) ? document.traceEvents : [];
  const spans = [];
  for (let index = 0; index < events.length; index += 1) {
    const span = spanFromTraceEvent(events[index], index);
    if (span !== null) {
      spans.push(span);
    }
  }
  if (spans.length === 0) {
    throw new Error(`the Chrome Trace carries no complete ("ph":"X") event (${events.length} event(s) read)`);
  }

  const hasFrame = spans.every((span) => Number.isFinite(span.frame));
  let frameSource = 'args.frame';
  if (!hasFrame) {
    const { frameOf, gapUs } = segmentByGaps(spans, options.frameGapUs);
    for (const span of spans) {
      span.frame = frameOf.get(span) ?? 1;
    }
    frameSource = 'gap';
    notes.push(
      'the trace carries no args.frame: frames were inferred from idle gaps '
      + `(threshold ${gapUs} us); per-frame numbers are therefore approximate`,
    );
  }

  const framesByNumber = groupBy(spans, (span) => span.frame);
  const frames = [...framesByNumber.entries()]
    .map(([frame, group]) => {
      const startUs = Math.min(...group.map((span) => span.ts));
      const endUs = Math.max(...group.map((span) => span.ts + span.dur));
      return { frame: Number(frame), startUs, endUs, durationUs: Math.max(0, endUs - startUs) };
    })
    .sort((left, right) => left.frame - right.frame);

  const edges = synthesizeSequentialEdges(spans);
  notes.push('a Chrome Trace encodes no dependency edges: the DAG was chained per worker thread in timestamp order');

  const gpuFrames = [];
  for (const [frame, group] of framesByNumber) {
    const passes = group.filter((span) => span.cat === 'gpu');
    if (passes.length === 0) {
      continue;
    }
    gpuFrames.push({
      frame,
      gpuFrame: frame,
      passes: passes.map((span) => ({ name: span.name, durationMs: round(span.dur / 1000) })),
      totalMs: round(sum(passes.map((span) => span.dur)) / 1000),
    });
  }

  return {
    kind: 'chrome_trace',
    status: 'trace',
    bundleType: 'chrome_trace',
    capture: normaliseCapture({ targetFrames: frames.length, warmupFrames: 0, capturedFrames: frames.length }),
    frames,
    spans,
    edges,
    gpuFrames,
    diagTracks: [],
    drivenTracks: [],
    memoryTracks: [],
    engineSummary: null,
    frameSource,
    edgeSource: 'synthesized_thread_order',
    notes,
  };
}

/// @brief `{targetFrames, warmupFrames, capturedFrames, truncated}` with numbers, never undefined.
function normaliseCapture(capture) {
  const source = capture ?? {};
  return {
    targetFrames: Number(source.targetFrames ?? 0),
    warmupFrames: Number(source.warmupFrames ?? 0),
    capturedFrames: Number(source.capturedFrames ?? 0),
    truncated: source.truncated === true,
  };
}

/// @brief `gpuFrames` -> `[{frame, gpuFrame, passes:[{name,durationMs}], totalMs}]`.
function normaliseGpuFrames(entries) {
  const frames = [];
  for (const entry of Array.isArray(entries) ? entries : []) {
    const passes = (Array.isArray(entry.passes) ? entry.passes : [])
      .map((pass) => ({
        name: String(pass.name ?? ''),
        durationMs: Math.max(0, Number(pass.durationMs ?? 0)),
      }))
      .filter((pass) => pass.name.length > 0);
    if (passes.length === 0) {
      continue;
    }
    frames.push({
      frame: Number(entry.frame ?? 0),
      gpuFrame: Number(entry.gpuFrame ?? entry.frame ?? 0),
      passes,
      totalMs: Number.isFinite(Number(entry.totalMs)) ? Number(entry.totalMs) : sum(passes.map((pass) => pass.durationMs)),
    });
  }
  return frames;
}

/// @brief `diagDeltas` -> `[{frame, counters:{...}}]` (an absent bag is simply skipped).
function normaliseDiagTracks(entries) {
  const tracks = [];
  for (const entry of Array.isArray(entries) ? entries : []) {
    const counters = entry?.counters;
    if (counters === null || typeof counters !== 'object') {
      continue;
    }
    const bag = {};
    for (const [key, value] of Object.entries(counters)) {
      bag[key] = Number(value) || 0;
    }
    tracks.push({ frame: Number(entry.frame ?? 0), counters: bag });
  }
  return tracks;
}

/// @brief `gpuDriven` -> `[{frame, instances, visible, scattered, drawCalls, uploadedBytes}]`.
function normaliseDrivenTracks(entries) {
  const tracks = [];
  for (const entry of Array.isArray(entries) ? entries : []) {
    if (entry === null || typeof entry !== 'object' || entry.instances === undefined) {
      continue;
    }
    tracks.push({
      frame: Number(entry.frame ?? 0),
      instances: Number(entry.instances ?? 0),
      visible: Number(entry.visible ?? 0),
      scattered: Number(entry.scattered ?? 0),
      drawCalls: Number(entry.drawCalls ?? 0),
      uploadedBytes: Number(entry.uploadedBytes ?? 0),
    });
  }
  return tracks;
}

/// @brief `memory` -> `[{frame, currentBytes, peakBytes, allocCount, tags:[{tag,currentBytes}]}]`.
function normaliseMemoryTracks(entries) {
  const tracks = [];
  for (const entry of Array.isArray(entries) ? entries : []) {
    if (entry === null || typeof entry !== 'object' || entry.currentBytes === undefined) {
      continue;
    }
    const tags = (Array.isArray(entry.tags) ? entry.tags : Array.isArray(entry.topTags) ? entry.topTags : [])
      .map((tag) => ({ tag: String(tag.tag ?? ''), currentBytes: Number(tag.currentBytes ?? 0) }))
      .filter((tag) => tag.tag.length > 0);
    tracks.push({
      frame: Number(entry.frame ?? 0),
      currentBytes: Number(entry.currentBytes ?? 0),
      peakBytes: Number(entry.peakBytes ?? 0),
      allocCount: Number(entry.allocCount ?? 0),
      tags,
    });
  }
  return tracks;
}

/**
 * @brief Chains every thread's spans in timestamp order: `prev -> next` within one `tid`.
 *
 * A Chrome trace has no dependency information, so this is the honest lower bound of the DAG: it
 * models "one thread runs its spans one after another", which is exactly true on a single worker.
 * `edgeSource` in the report always says whether the edges are real.
 */
export function synthesizeSequentialEdges(spans) {
  const edges = [];
  const byThread = groupBy(spans.filter((span) => span.id > 0), (span) => span.tid);
  for (const group of byThread.values()) {
    const ordered = [...group].sort((left, right) => (left.ts - right.ts) || (left.id - right.id));
    for (let index = 1; index < ordered.length; index += 1) {
      edges.push({ from: ordered[index - 1].id, to: ordered[index].id });
    }
  }
  return edges;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The DAG critical path (Kahn topological sort + longest-path DP)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/**
 * @brief The critical path of ONE frame.
 *
 * Algorithm (fully deterministic, no iteration order dependence):
 *   1. restrict the spans to `frame` and index them by id;
 *   2. build `preds` / `succs` from the edges whose BOTH ends live in that frame;
 *   3. Kahn: a node becomes ready when its in-degree hits 0; among the ready set the one with the
 *      smallest `(ts, id)` is consumed first, so two runs always produce the same chain;
 *   4. DP: `cost[node] = ownDuration + max(cost[pred])`, remembering the arg-max pred;
 *   5. the chain is reconstructed from the winning node;
 *   6. for every node on the chain, `dispatchDelayUs = max(0, span.ts - maxPredEndUs)` where
 *      `maxPredEndUs` is the latest end among ALL its predecessors -- the time the node was runnable
 *      but not running. That is the scheduling bubble the plan asks for.
 *
 * @param {object} model The normalised document.
 * @param {number} frameNumber
 * @param {number} frameUs The frame's wall duration (for `sharePct`).
 * @returns {object}
 */
export function computeCriticalPath(model, frameNumber, frameUs) {
  const frameSpans = model.spans.filter((span) => span.frame === frameNumber && span.id > 0);
  if (frameSpans.length === 0) {
    return {
      frame: frameNumber,
      frameMs: round(frameUs / 1000),
      nodeCount: 0,
      totalMs: 0,
      wallMs: 0,
      sharePct: 0,
      waitGapUs: 0,
      maxGapNode: null,
      nodes: [],
      edgeCount: 0,
    };
  }

  const byId = new Map(frameSpans.map((span) => [span.id, span]));
  const preds = new Map();
  const succs = new Map();
  let edgeCount = 0;
  for (const edge of model.edges) {
    if (!byId.has(edge.from) || !byId.has(edge.to)) {
      continue;
    }
    if (!succs.has(edge.from)) {
      succs.set(edge.from, []);
    }
    succs.get(edge.from).push(edge.to);
    if (!preds.has(edge.to)) {
      preds.set(edge.to, []);
    }
    preds.get(edge.to).push(edge.from);
    edgeCount += 1;
  }

  const inDegree = new Map();
  for (const span of frameSpans) {
    inDegree.set(span.id, (preds.get(span.id) ?? []).length);
  }

  const ready = frameSpans
    .filter((span) => inDegree.get(span.id) === 0)
    .sort((left, right) => (left.ts - right.ts) || (left.id - right.id));

  const cost = new Map();
  const bestPred = new Map();
  let bestNode = null;
  let bestCost = -1;
  let guard = frameSpans.length + 1;

  while (ready.length > 0 && guard > 0) {
    guard -= 1;
    const span = ready.shift();
    const own = span.dur;
    let predecessorCost = 0;
    let predecessor = null;
    for (const predId of preds.get(span.id) ?? []) {
      const value = cost.get(predId) ?? 0;
      if (value > predecessorCost || (value === predecessorCost && predecessor !== null && predId < predecessor)) {
        predecessorCost = value;
        predecessor = predId;
      }
    }
    const total = predecessorCost + own;
    cost.set(span.id, total);
    bestPred.set(span.id, predecessor);
    if (total > bestCost) {
      bestCost = total;
      bestNode = span.id;
    }
    for (const succId of succs.get(span.id) ?? []) {
      const degree = (inDegree.get(succId) ?? 0) - 1;
      inDegree.set(succId, degree);
      if (degree === 0) {
        // Keep the ready set ordered exactly like the initial one (canvas: ts, id).
        const succ = byId.get(succId);
        ready.push(succ);
        ready.sort((left, right) => (left.ts - right.ts) || (left.id - right.id));
      }
    }
  }

  const chain = [];
  let cursor = bestNode;
  while (cursor !== null && cursor !== undefined && chain.length <= frameSpans.length) {
    chain.push(byId.get(cursor));
    cursor = bestPred.get(cursor) ?? null;
  }
  chain.reverse();

  const nodes = [];
  let maxGapUs = 0;
  let maxGapNode = null;
  for (const span of chain) {
    let maxPredEnd = null;
    for (const predId of preds.get(span.id) ?? []) {
      const pred = byId.get(predId);
      const predEnd = pred.ts + pred.dur;
      maxPredEnd = maxPredEnd === null ? predEnd : Math.max(maxPredEnd, predEnd);
    }
    const dispatchDelayUs = maxPredEnd === null ? 0 : Math.max(0, span.ts - maxPredEnd);
    if (dispatchDelayUs > maxGapUs) {
      maxGapUs = dispatchDelayUs;
      maxGapNode = span.name;
    }
    nodes.push({
      id: span.id,
      name: span.name,
      cat: span.cat,
      tid: span.tid,
      startUs: span.ts,
      durationUs: span.dur,
      durationMs: round(span.dur / 1000),
      dispatchDelayUs,
      predecessorCount: (preds.get(span.id) ?? []).length,
    });
  }

  const pathStart = nodes.length > 0 ? Math.min(...nodes.map((node) => node.startUs)) : 0;
  const pathEnd = nodes.length > 0 ? Math.max(...nodes.map((node) => node.startUs + node.durationUs)) : 0;
  const wallUs = Math.max(0, pathEnd - pathStart);
  const totalUs = sum(nodes.map((node) => node.durationUs));

  return {
    frame: frameNumber,
    frameMs: round(frameUs / 1000),
    nodeCount: nodes.length,
    totalMs: round(totalUs / 1000),
    wallMs: round(wallUs / 1000),
    sharePct: frameUs > 0 ? round((wallUs / frameUs) * 100, 1) : 0,
    waitGapUs: Math.round(maxGapUs),
    maxGapNode,
    nodes,
    edgeCount,
  };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Aggregations
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/**
 * @brief Aggregates spans into Top-K rows: `count / totalMs / avgMs / p50Ms / p95Ms / maxMs / sharePct`.
 *
 * `keyOf` decides the bucket (the CPU table uses `(name, category)`, the GPU table uses the pass name),
 * exactly as the plan specifies.
 *
 * `unitScale` converts `span.dur` into MILLISECONDS. Trace spans carry MICROSECONDS, so the default
 * `1 / 1000` is right for them. The GPU pass table is ALREADY measured in milliseconds by the query
 * pool (`gpuFrames[].passes[].durationMs`), so its caller passes `1`: sharing the default silently
 * shrank every GPU pass by 1000x and made `sharePct` contradict the per-frame `totalMs` and the
 * engine's own `analysis.gpuHotspots`.
 */
export function aggregateSpans(spans, keyOf, grandTotalMs, limit, unitScale = 1 / 1000) {
  const buckets = new Map();
  for (const span of spans) {
    const key = keyOf(span);
    let bucket = buckets.get(key);
    if (bucket === undefined) {
      bucket = { key, name: span.name, category: span.cat, durationsMs: [] };
      buckets.set(key, bucket);
    }
    bucket.durationsMs.push(span.dur * unitScale);
  }
  const rows = [...buckets.values()].map((bucket) => {
    const sorted = [...bucket.durationsMs].sort((left, right) => left - right);
    const totalMs = sum(bucket.durationsMs);
    return {
      name: bucket.name,
      category: bucket.category,
      count: bucket.durationsMs.length,
      totalMs: round(totalMs),
      avgMs: round(mean(bucket.durationsMs)),
      p50Ms: round(percentile(sorted, 0.5)),
      p95Ms: round(percentile(sorted, 0.95)),
      maxMs: round(sorted.length > 0 ? sorted[sorted.length - 1] : 0),
      sharePct: grandTotalMs > 0 ? round((totalMs / grandTotalMs) * 100, 1) : 0,
    };
  });
  rows.sort((left, right) => (right.totalMs - left.totalMs)
    || (left.name < right.name ? -1 : left.name > right.name ? 1 : (left.category < right.category ? -1 : 1)));
  return limit > 0 ? rows.slice(0, limit) : rows;
}

/// @brief The frame statistics block, computed from `frames` (or from the engine summary as a fallback).
export function computeFrameStats(frameDurationsMs) {
  const sorted = [...frameDurationsMs].sort((left, right) => left - right);
  const p50 = percentile(sorted, 0.5);
  const spikeThreshold = Math.max(SPIKE_FLOOR_MS, p50 * SPIKE_FACTOR);
  return {
    count: sorted.length,
    avgMs: round(mean(sorted)),
    p50Ms: round(p50),
    p95Ms: round(percentile(sorted, 0.95)),
    p99Ms: round(percentile(sorted, 0.99)),
    maxMs: round(sorted.length > 0 ? sorted[sorted.length - 1] : 0),
    spikeThresholdMs: round(spikeThreshold),
    spikeFrameCount: 0,
    spikeFrames: [],
  };
}

/**
 * @brief Computes the `IDiag` window totals + the glitch frames.
 *
 * A frame is an "anomaly frame" when any error counter is non-zero, or when its `UploadedBytes` is
 * more than 8 MiB AND more than twice the window median (the `upload_churn` signature the engine's own
 * classifier uses).
 */
export function summarizeDiag(tracks) {
  const totals = {};
  const glitchFrames = [];
  const uploadedSeries = tracks.map((track) => Number(track.counters.UploadedBytes ?? track.counters.uploadedBytes ?? 0));
  const uploadedP95 = percentileOf(uploadedSeries, 0.95);
  for (const track of tracks) {
    const reasons = [];
    for (const [key, value] of Object.entries(track.counters)) {
      totals[key] = (totals[key] ?? 0) + value;
    }
    for (const counter of DIAG_ERROR_COUNTERS) {
      const value = Number(track.counters[counter] ?? 0);
      if (value > 0) {
        reasons.push(`${counter}=${value}`);
      }
    }
    const uploaded = Number(track.counters.UploadedBytes ?? track.counters.uploadedBytes ?? 0);
    if (uploaded > 8 * 1024 * 1024 && uploaded > uploadedP95 * 2) {
      reasons.push(`UploadedBytes=${uploaded}`);
    }
    if (reasons.length > 0) {
      glitchFrames.push({
        frame: track.frame,
        counters: { ...track.counters },
        reasons,
      });
    }
  }
  const anomalies = DIAG_ERROR_COUNTERS
    .filter((counter) => Number(totals[counter] ?? 0) > 0)
    .map((counter) => ({ counter, total: Number(totals[counter]) }));
  return {
    available: tracks.length > 0,
    sampleCount: tracks.length,
    totals,
    anomalies,
    uploadedBytes: Number(totals.UploadedBytes ?? totals.uploadedBytes ?? 0),
    glitchFrameCount: glitchFrames.length,
    glitchFrames: glitchFrames.slice(0, 12),
  };
}

/// @brief `FGPUDrivenFrameStats` summary.
export function summarizeGpuDriven(tracks) {
  if (tracks.length === 0) {
    return {
      available: false,
      sampleCount: 0,
      avgInstances: 0,
      peakInstances: 0,
      avgVisible: 0,
      avgCullRatio: 0,
      avgDrawCalls: 0,
      totalUploadedBytes: 0,
    };
  }
  const instances = sum(tracks.map((track) => track.instances));
  const visible = sum(tracks.map((track) => track.visible));
  return {
    available: true,
    sampleCount: tracks.length,
    avgInstances: round(mean(tracks.map((track) => track.instances)), 1),
    peakInstances: Math.max(...tracks.map((track) => track.instances)),
    avgVisible: round(mean(tracks.map((track) => track.visible)), 1),
    avgCullRatio: instances > 0 ? round(1 - visible / instances, 3) : 0,
    avgDrawCalls: round(mean(tracks.map((track) => track.drawCalls)), 1),
    totalUploadedBytes: sum(tracks.map((track) => track.uploadedBytes)),
  };
}

/// @brief `FMemory` summary: start / end / delta / peak / the tags that grew.
export function summarizeMemory(tracks) {
  if (tracks.length === 0) {
    return {
      available: false,
      startBytes: 0,
      endBytes: 0,
      deltaBytes: 0,
      peakBytes: 0,
      topGrowingTags: [],
    };
  }
  const first = tracks[0];
  const last = tracks[tracks.length - 1];
  const growth = [];
  for (const tag of last.tags) {
    const before = first.tags.find((entry) => entry.tag === tag.tag)?.currentBytes ?? 0;
    if (tag.currentBytes > before) {
      growth.push({ tag: tag.tag, deltaBytes: tag.currentBytes - before, currentBytes: tag.currentBytes });
    }
  }
  growth.sort((left, right) => right.deltaBytes - left.deltaBytes);
  return {
    available: true,
    startBytes: first.currentBytes,
    endBytes: last.currentBytes,
    deltaBytes: last.currentBytes - first.currentBytes,
    peakBytes: Math.max(...tracks.map((track) => track.peakBytes)),
    topGrowingTags: growth.slice(0, 8),
  };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Bottleneck attribution
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/**
 * @brief Classifies the window and quantifies WHY.
 *
 * The rule order is the engine's (`AgentPerfCollector.h` / `PerfCollector.h`) so the CLI never
 * contradicts `perf.get_report`:
 *   sync_stall  -> wait+rhi_sync > 30% of the frame AND > the GPU total;
 *   gpu_bound   -> GPU total > 1.2x the CPU task work AND > 35% of the frame;
 *   upload_churn-> > 8 MiB uploaded per frame, or any Overflow / LostPages / EvictedPages;
 *   cpu_bound   -> CPU task work > sync AND > GPU;
 *   balanced    -> everything else.
 *
 * `confidence` blends the decisiveness of the winning margin with the completeness of the evidence
 * (a window that published no GPU timing can never be a confident `gpu_bound`).
 */
export function classifyBottleneck(metrics, dataQuality) {
  const reasons = [];
  const {
    avgFrameMs,
    cpuTaskPerFrameMs,
    gpuPerFrameMs,
    syncPerFrameMs,
    uploadPerFrameBytes,
    diagTotals,
    gpuAvailable,
    frameCount,
  } = metrics;

  if (frameCount === 0) {
    return {
      bottleneck: 'unknown',
      confidence: 0,
      reasons: ['no frame duration was measured (the capture window recorded no frame boundary)'],
    };
  }

  const overflow = Number(diagTotals.Overflow ?? 0);
  const lostPages = Number(diagTotals.LostPages ?? 0);
  const evictedPages = Number(diagTotals.EvictedPages ?? 0);

  let bottleneck = 'balanced';
  if (syncPerFrameMs > avgFrameMs * 0.3 && syncPerFrameMs > gpuPerFrameMs) {
    bottleneck = 'sync_stall';
    reasons.push(
      `wait + rhi_sync is ${round(syncPerFrameMs)} ms/frame of a ${round(avgFrameMs)} ms frame `
      + `(${round((syncPerFrameMs / Math.max(avgFrameMs, 1e-9)) * 100, 1)}%) and exceeds the GPU total`,
    );
  } else if (gpuAvailable && gpuPerFrameMs > cpuTaskPerFrameMs * 1.2 && gpuPerFrameMs > avgFrameMs * 0.35) {
    bottleneck = 'gpu_bound';
    reasons.push(
      `GPU passes total ${round(gpuPerFrameMs)} ms/frame vs ${round(cpuTaskPerFrameMs)} ms of CPU task work`,
    );
  } else if (uploadPerFrameBytes > 8 * 1024 * 1024 || evictedPages > 0 || lostPages > 0 || overflow > 0) {
    bottleneck = 'upload_churn';
    reasons.push(
      `uploadedBytes/frame=${round(uploadPerFrameBytes / 1024, 1)} KiB, evictedPages=${evictedPages}, `
      + `lostPages=${lostPages}, overflow=${overflow}`,
    );
  } else if (cpuTaskPerFrameMs > syncPerFrameMs && cpuTaskPerFrameMs > gpuPerFrameMs) {
    bottleneck = 'cpu_bound';
    reasons.push(
      `CPU task work ${round(cpuTaskPerFrameMs)} ms/frame dominates GPU ${round(gpuPerFrameMs)} ms `
      + `and sync ${round(syncPerFrameMs)} ms`,
    );
  } else {
    reasons.push(
      `CPU ${round(cpuTaskPerFrameMs)} ms, GPU ${round(gpuPerFrameMs)} ms and sync ${round(syncPerFrameMs)} ms `
      + 'per frame are within noise',
    );
  }

  if (!gpuAvailable) {
    reasons.push('no GPU timings were captured (no timestamp query support, or a CPU-only host)');
  }

  // ── confidence: the winning margin, penalised by missing evidence ────────────────────────────
  const winner = bottleneck === 'sync_stall' ? syncPerFrameMs
    : bottleneck === 'gpu_bound' ? gpuPerFrameMs
      : bottleneck === 'cpu_bound' ? cpuTaskPerFrameMs
        : bottleneck === 'upload_churn' ? 1
          : Math.max(cpuTaskPerFrameMs, gpuPerFrameMs, syncPerFrameMs);
  const runnerUp = [cpuTaskPerFrameMs, gpuPerFrameMs, syncPerFrameMs]
    .filter((value) => value !== winner)
    .reduce((best, value) => Math.max(best, value), 0);
  const margin = winner > 0 ? clamp((winner - runnerUp) / winner, 0, 1) : 0;
  let confidence = 0.45 + 0.5 * margin;
  if (!gpuAvailable) {
    confidence = Math.min(confidence, 0.55);
  }
  if (frameCount < 5) {
    confidence *= 0.8;
  }
  if (dataQuality?.frameSource === 'gap' || dataQuality?.frameSource === 'summary') {
    confidence *= 0.85;
  }
  if (bottleneck === 'upload_churn') {
    confidence = Math.max(confidence, 0.6);
  }
  if (bottleneck === 'sync_stall') {
    confidence = Math.max(confidence, 0.55);
  }
  return { bottleneck, confidence: round(clamp(confidence, 0.05, 0.99), 2), reasons };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Findings
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Builds the structured `findings` array from every signal the window produced.
export function buildFindings(report) {
  const findings = [];
  const push = (severity, category, title, evidence, suspectedSystems, recommendedActions) => {
    findings.push({ severity, category, title, evidence, suspectedSystems, recommendedActions });
  };

  const { bottleneck, frames, cpu, gpu, parallelism, criticalPath, diag, memory, gpuDriven } = report;

  // ── 1. the frame-time profile ────────────────────────────────────────────────────────────────
  if (frames.spikeFrameCount > 0) {
    push(
      frames.spikeFrameCount >= Math.max(2, frames.count * 0.2) ? 'critical' : 'warn',
      'frame-time',
      `${frames.spikeFrameCount} of ${frames.count} frame(s) exceeded ${frames.spikeThresholdMs} ms`,
      {
        spikeFrames: frames.spikeFrames.map((entry) => ({ frame: entry.frame, ms: entry.durationMs })),
        p50Ms: frames.p50Ms,
        p99Ms: frames.p99Ms,
        maxMs: frames.maxMs,
      },
      [criticalPath.maxGapNode ?? (cpu.top[0]?.name ?? 'unknown')],
      [
        're-run `perf.capture_window` with warmupFrames >= 5 to rule out first-frame pipeline warmup',
        'compare the spike frames against the non-spike frames with `maho-perf-agent diff`',
      ],
    );
  }

  // ── 2. the bottleneck itself ─────────────────────────────────────────────────────────────────
  const primary = cpu.top[0]?.name ?? gpu.top[0]?.name ?? 'unknown';
  if (bottleneck.type === 'cpu_bound') {
    push('warn', 'bottleneck', `CPU-bound: ${cpu.top[0]?.name ?? 'task work'} dominates the frame`,
      {
        cpuTaskPerFrameMs: report.metrics.cpuTaskPerFrameMs,
        gpuPerFrameMs: report.metrics.gpuPerFrameMs,
        topTask: cpu.top[0],
      },
      cpu.top.slice(0, 3).map((row) => row.name),
      [
        'split or parallelise the hottest task; check its `FTaskGraph` predecessor count first',
        'look at `avgConcurrency`: a value near 1.0 on a multi-core host means the DAG is serial',
      ]);
  } else if (bottleneck.type === 'gpu_bound') {
    push('warn', 'bottleneck', `GPU-bound: ${gpu.top[0]?.name ?? 'RDG passes'} dominates the frame`,
      { gpuPerFrameMs: report.metrics.gpuPerFrameMs, topPass: gpu.top[0] },
      gpu.top.slice(0, 3).map((row) => row.name),
      [
        'shrink the heaviest RDG pass (resolution, dispatch occupancy, or pass fusion)',
        'verify the pass count against a known-good frame: a pass that appears twice is a scheduling bug',
      ]);
  } else if (bottleneck.type === 'sync_stall') {
    push('critical', 'bottleneck', 'Sync stall: the frame waits more than it works',
      {
        waitSharePct: parallelism.waitSharePct,
        rhiSyncSharePct: parallelism.rhiSyncSharePct,
        syncPerFrameMs: report.metrics.syncPerFrameMs,
      },
      ['TaskGraph.Wait', 'TaskSystem.AdvanceWait', 'RHI.WaitInFlightFence'],
      [
        'find the `Wait` / `RhiSync` span with the largest total and remove the false dependency',
        'check the frame-slot count: too few slots force the CPU to wait on the GPU every frame',
      ]);
  } else if (bottleneck.type === 'upload_churn') {
    push('critical', 'bottleneck', 'Upload churn: the GPU-Driven streaming path is thrashing',
      {
        uploadPerFrameBytes: report.metrics.uploadPerFrameBytes,
        diag: diag.anomalies,
        gpuDriven,
      },
      ['GPUDriven.Upload', 'GPUDriven.Scatter', 'SurfaceCache', 'VirtualShadowMap'],
      [
        'raise the page pool / resident budget so `EvictedPages` and `LostPages` stay at zero',
        'spread the upload across frames instead of re-uploading the whole cluster set',
      ]);
  } else if (bottleneck.type === 'balanced') {
    push('info', 'bottleneck', 'Balanced: no single subsystem dominates the frame',
      { metrics: report.metrics },
      [primary],
      ['capture a longer window and diff it against this baseline to catch a regression early']);
  }

  // ── 3. the critical path and its scheduling bubbles ──────────────────────────────────────────
  if (criticalPath.nodeCount > 0 && criticalPath.waitGapUs > 200) {
    push(
      criticalPath.waitGapUs > 2000 ? 'warn' : 'info',
      'dispatch-bubble',
      `Critical path carries a ${round(criticalPath.waitGapUs / 1000)} ms scheduling bubble`,
      {
        frame: criticalPath.frame,
        maxGapUs: criticalPath.waitGapUs,
        at: criticalPath.maxGapNode,
        chain: criticalPath.nodes.map((node) => node.name),
        sharePct: criticalPath.sharePct,
      },
      [criticalPath.maxGapNode ?? primary],
      [
        'a bubble means the node was ready but not scheduled: raise the worker count or shorten the '
        + 'predecessor chain',
        'check whether the predecessor finishes on a different worker than the successor starts on',
      ]);
  }
  if (criticalPath.sharePct >= 85 && criticalPath.nodeCount > 1) {
    push('info', 'critical-path', `The critical path covers ${criticalPath.sharePct}% of the slowest frame`,
      { frame: criticalPath.frame, totalMs: criticalPath.totalMs, nodeCount: criticalPath.nodeCount },
      criticalPath.nodes.slice(0, 3).map((node) => node.name),
      ['optimising anything OUTSIDE this chain cannot shorten the frame: start at its head']);
  }

  // ── 4. parallelism ──────────────────────────────────────────────────────────────────────────
  if (parallelism.taskSpanCount >= 8 && parallelism.avgConcurrency < 1.3) {
    push('warn', 'parallelism', `Effective concurrency is only ${parallelism.avgConcurrency}x`,
      {
        avgConcurrency: parallelism.avgConcurrency,
        taskSpanCount: parallelism.taskSpanCount,
        waitSharePct: parallelism.waitSharePct,
      },
      ['TaskGraph.Wait', 'TaskSystem.AdvanceWait'],
      [
        'the DAG is nearly serial: widen the independent branches before adding workers',
        'check `waitSharePct`: a high value with low concurrency means the main thread is the bottleneck',
      ]);
  }

  // ── 5. IDiag ────────────────────────────────────────────────────────────────────────────────
  if (diag.anomalies.length > 0) {
    push(
      diag.anomalies.some((entry) => ['Overflow', 'LostPages', 'EvictedPages'].includes(entry.counter)) ? 'critical' : 'warn',
      'diag-counter',
      `IDiag reported ${diag.anomalies.length} non-zero anomaly counter(s)`,
      {
        anomalies: diag.anomalies,
        glitchFrames: diag.glitchFrames.map((entry) => ({ frame: entry.frame, reasons: entry.reasons })),
      },
      ['Diag', 'GPUDriven.Streaming', 'SurfaceCache'],
      [
        'a non-zero Overflow / LostPages / EvictedPages is a hard capacity bug, not a tuning knob',
        'correlate the glitch frames with the spike frames before touching the budget',
      ]);
  }

  // ── 6. memory ──────────────────────────────────────────────────────────────────────────────
  if (memory.available && memory.deltaBytes > 16 * 1024 * 1024) {
    push('warn', 'memory', `Resident memory grew ${round(memory.deltaBytes / (1024 * 1024), 1)} MiB over the window`,
      {
        startBytes: memory.startBytes,
        endBytes: memory.endBytes,
        deltaBytes: memory.deltaBytes,
        topGrowingTags: memory.topGrowingTags,
      },
      memory.topGrowingTags.slice(0, 3).map((entry) => entry.tag),
      ['a tag that grows every frame is a leak; a tag that grows once is a cache warming up']);
  }

  // ── 7. GPU-Driven health ───────────────────────────────────────────────────────────────────
  if (gpuDriven.available && gpuDriven.avgCullRatio < 0.05 && gpuDriven.avgInstances > 5000) {
    push('info', 'gpu-driven', `Only ${round(gpuDriven.avgCullRatio * 100, 1)}% of ${gpuDriven.avgInstances} instances are culled`,
      { avgCullRatio: gpuDriven.avgCullRatio, avgInstances: gpuDriven.avgInstances, avgDrawCalls: gpuDriven.avgDrawCalls },
      ['GPUDriven.Cull', 'GPUDriven.Hzb'],
      ['a near-zero cull ratio means the HZB is missing or the cluster bounds are wrong']);
  }

  return findings;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The analysis entry point
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/**
 * @brief Analyses one normalised document and returns the complete report object.
 *
 * @param {object|string} input A parsed document, a JSON string, or a file path.
 * @param {object} [options]
 * @param {number} [options.topK=10] Size of the CPU / GPU tables.
 * @param {string} [options.repoRoot] When set, hotspot names are mapped onto real source files.
 * @param {'slowest'|'p95'} [options.criticalPathFrame='slowest'] Which frame the critical path targets.
 * @param {number} [options.frameGapUs] Overrides the idle-gap threshold of a frame-less trace.
 * @param {string} [options.source] The input path, echoed in the report (defaults to `<memory>`).
 * @returns {object} The `maho.perf_report` object.
 */
export function analyze(input, options = {}) {
  const topK = Number.isInteger(Number(options.topK)) && Number(options.topK) > 0 ? Number(options.topK) : 10;
  const { document, source } = resolveInput(input, options);
  const model = normalizeDocument(document, options);
  const notes = [...model.notes];

  // ── frames ───────────────────────────────────────────────────────────────────────────────────
  let frameEntries = model.frames.map((entry) => ({
    frame: entry.frame,
    durationMs: round(entry.durationUs / 1000),
  }));
  let frameStats = computeFrameStats(frameEntries.map((entry) => entry.durationMs));
  let usedEngineSummary = false;

  if ((frameEntries.length === 0 || frameStats.maxMs === 0) && model.engineSummary?.frameStats
    && Number(model.engineSummary.frameStats.avgMs ?? 0) > 0) {
    // The engine already measured the frames, so use ITS statistics instead of reporting "0 frames"
    // for a window that clearly captured some. This is the case for `MahoAgentHost`, which advances
    // `FTaskSystem` directly (no `NotifyFrameEnd` timestamps) -- its own collector times the window
    // from the per-frame sample deltas.
    const stats = model.engineSummary.frameStats;
    frameStats = {
      count: Number(stats.frameCount ?? stats.count ?? 0),
      avgMs: round(stats.avgMs ?? 0),
      p50Ms: round(stats.p50Ms ?? 0),
      p95Ms: round(stats.p95Ms ?? 0),
      p99Ms: round(stats.p99Ms ?? 0),
      maxMs: round(stats.maxMs ?? 0),
      spikeThresholdMs: round(Math.max(SPIKE_FLOOR_MS, Number(stats.p50Ms ?? 0) * SPIKE_FACTOR)),
      spikeFrameCount: Number(stats.spikeFrameCount ?? 0),
      spikeFrames: (Array.isArray(stats.spikeFrames) ? stats.spikeFrames : []).map((entry) => ({
        frame: Number(entry.frame ?? 0),
        durationMs: round(entry.ms ?? entry.durationMs ?? 0),
        ratioToP50: Number(stats.p50Ms) > 0 ? round(Number(entry.ms ?? 0) / Number(stats.p50Ms), 2) : 0,
      })),
    };
    frameEntries = [];
    usedEngineSummary = true;
    notes.push('frame statistics were taken from the engine summary (the input carried no trace frames)');
  }

  for (const entry of frameEntries) {
    if (entry.durationMs > frameStats.spikeThresholdMs) {
      frameStats.spikeFrames.push({
        frame: entry.frame,
        durationMs: entry.durationMs,
        ratioToP50: frameStats.p50Ms > 0 ? round(entry.durationMs / frameStats.p50Ms, 2) : 0,
      });
    }
  }
  frameStats.spikeFrameCount = frameStats.spikeFrames.length;

  // ── CPU / GPU / category totals ──────────────────────────────────────────────────────────────
  const cpuSpans = model.spans.filter((span) => span.cat !== 'gpu');
  const totalsByCategory = {};
  for (const category of SPAN_CATEGORIES) {
    totalsByCategory[category] = 0;
  }
  for (const span of cpuSpans) {
    const category = SPAN_CATEGORIES.includes(span.cat) ? span.cat : 'task';
    totalsByCategory[category] += span.dur / 1000;
  }
  const cpuTotalMs = round(sum(Object.values(totalsByCategory)));
  const taskMs = totalsByCategory.task;
  const waitMs = totalsByCategory.wait;
  const rhiSyncMs = totalsByCategory.rhi_sync;
  const frameScopeMs = totalsByCategory.frame;

  let cpuTop = aggregateSpans(cpuSpans, (span) => `${span.name}\u0000${span.cat}`, cpuTotalMs, topK);
  if (cpuTop.length === 0 && Array.isArray(model.engineSummary?.cpuHotspots)) {
    cpuTop = model.engineSummary.cpuHotspots.slice(0, topK).map((row) => ({
      name: String(row.name ?? ''),
      category: String(row.category ?? 'task'),
      count: Number(row.count ?? 0),
      totalMs: round(row.totalMs ?? 0),
      avgMs: round(row.avgMs ?? 0),
      p50Ms: round(row.p50Ms ?? 0),
      p95Ms: round(row.p95Ms ?? 0),
      maxMs: round(row.maxMs ?? 0),
      sharePct: round(row.sharePct ?? 0, 1),
    }));
  }

  // GPU: the per-frame pass table is authoritative (the query pool measured it). Its `durationMs` is
  // ALREADY in milliseconds, so `dur` here stays in ms and `aggregateSpans` is told `unitScale = 1`
  // (the default `1 / 1000` is for microsecond trace spans only).
  const gpuPasses = [];
  for (const frame of model.gpuFrames) {
    for (const pass of frame.passes) {
      gpuPasses.push({ name: pass.name, cat: 'gpu', dur: pass.durationMs });
    }
  }
  const gpuTotalMs = sum(gpuPasses.map((pass) => pass.dur));
  let gpuTop = aggregateSpans(gpuPasses, (pass) => pass.name, gpuTotalMs, topK, 1).map((row) => ({
    name: row.name,
    count: row.count,
    totalMs: row.totalMs,
    avgMs: row.avgMs,
    p50Ms: row.p50Ms,
    p95Ms: row.p95Ms,
    maxMs: row.maxMs,
    sharePct: row.sharePct,
  }));
  const gpuFrameTotals = model.gpuFrames.map((frame) => frame.totalMs);
  if (gpuTop.length === 0) {
    const summaryTop = Array.isArray(model.engineSummary?.gpuHotspots) ? model.engineSummary.gpuHotspots : [];
    gpuTop = summaryTop.slice(0, topK).map((row) => ({
      name: String(row.name ?? ''),
      count: Number(row.count ?? 0),
      totalMs: round(row.totalMs ?? 0),
      avgMs: round(row.avgMs ?? 0),
      p50Ms: round(row.p50Ms ?? 0),
      p95Ms: round(row.p95Ms ?? 0),
      maxMs: round(row.maxMs ?? 0),
      sharePct: round(row.sharePct ?? 0, 1),
    }));
  }
  const gpuAvailable = gpuTop.length > 0;
  const gpuAvgTotalMs = gpuFrameTotals.length > 0 ? round(mean(gpuFrameTotals)) : 0;
  const gpuP95TotalMs = round(percentileOf(gpuFrameTotals, 0.95));

  // ── parallelism ─────────────────────────────────────────────────────────────────────────────
  const wallMs = round(sum(frameEntries.map((entry) => entry.durationMs)))
    || round(frameStats.avgMs * Math.max(1, frameStats.count));
  const parallelism = {
    avgConcurrency: wallMs > 0 ? round(taskMs / wallMs, 2) : 0,
    waitSharePct: wallMs > 0 ? round((waitMs / wallMs) * 100, 1) : 0,
    rhiSyncSharePct: wallMs > 0 ? round((rhiSyncMs / wallMs) * 100, 1) : 0,
    frameScopePct: wallMs > 0 ? round((frameScopeMs / wallMs) * 100, 1) : 0,
    taskSpanCount: model.spans.filter((span) => span.cat === 'task').length,
    gpuFrameCount: model.gpuFrames.length,
    wallMs,
    taskMs: round(taskMs),
    waitMs: round(waitMs),
    rhiSyncMs: round(rhiSyncMs),
    frameScopeMs: round(frameScopeMs),
  };

  // ── diag / GPU-Driven / memory ──────────────────────────────────────────────────────────────
  let diag = summarizeDiag(model.diagTracks);
  if (!diag.available && model.engineSummary?.diagAnomalies) {
    const totals = {};
    for (const [key, value] of Object.entries(model.engineSummary.diagAnomalies)) {
      if (key === 'available' || typeof value !== 'number') {
        continue;
      }
      totals[key] = value;
    }
    diag = {
      available: model.engineSummary.diagAnomalies.available === true,
      sampleCount: 0,
      totals,
      anomalies: Object.entries(totals)
        .filter(([key, value]) => value > 0 && DIAG_ERROR_COUNTERS.some((counter) => counter.toLowerCase() === key.toLowerCase()))
        .map(([counter, total]) => ({ counter, total })),
      uploadedBytes: Number(totals.UploadedBytes ?? totals.uploadedBytes ?? 0),
      glitchFrameCount: 0,
      glitchFrames: [],
    };
  }
  const gpuDriven = summarizeGpuDriven(model.drivenTracks);
  const memory = summarizeMemory(model.memoryTracks);
  if (!diag.available) {
    notes.push(
      'IDiag published no counter deltas: this host has no Diag service loaded '
      + '(the plugin is optional, so the counters are reported as unavailable rather than zero)',
    );
  }
  if (model.drivenTracks.length > 0 && gpuDriven.avgVisible === 0) {
    notes.push('every GPU-Driven sample reported 0 visible instances: the host did not fill the visibility stat');
  }

  // ── critical path ───────────────────────────────────────────────────────────────────────────
  let criticalPath = emptyCriticalPath();
  if (frameEntries.length > 0 && model.spans.length > 0) {
    const ordered = [...frameEntries].sort((left, right) => left.durationMs - right.durationMs);
    const p95Index = Math.max(0, Math.min(ordered.length - 1, Math.ceil(ordered.length * 0.95) - 1));
    const target = options.criticalPathFrame === 'p95'
      ? ordered[p95Index]
      : ordered[ordered.length - 1];
    const frame = model.frames.find((entry) => entry.frame === target.frame);
    criticalPath = computeCriticalPath(model, target.frame, frame?.durationUs ?? Math.round(target.durationMs * 1000));
  } else if (model.engineSummary?.criticalPath) {
    const summaryPath = model.engineSummary.criticalPath;
    criticalPath = {
      frame: Number(summaryPath.frame ?? 0),
      frameMs: round(summaryPath.frameMs ?? 0),
      nodeCount: Number(summaryPath.nodeCount ?? (Array.isArray(summaryPath.nodes) ? summaryPath.nodes.length : 0)),
      totalMs: round(summaryPath.totalMs ?? 0),
      wallMs: round(summaryPath.totalMs ?? 0),
      sharePct: round(summaryPath.sharePct ?? 0, 1),
      waitGapUs: Number(summaryPath.waitGapUs ?? 0),
      maxGapNode: null,
      nodes: (Array.isArray(summaryPath.nodes) ? summaryPath.nodes : []).map((node) => ({
        id: Number(node.id ?? 0),
        name: String(node.name ?? ''),
        cat: 'task',
        tid: 0,
        startUs: Number(node.startUs ?? 0),
        durationUs: Math.round(Number(node.durationMs ?? 0) * 1000),
        durationMs: round(node.durationMs ?? 0),
        dispatchDelayUs: 0,
        predecessorCount: 0,
      })),
      edgeCount: 0,
      fromSummary: true,
    };
  }

  // ── metrics + verdict ──────────────────────────────────────────────────────────────────────
  const frameCount = frameEntries.length > 0 ? frameEntries.length : frameStats.count;
  const cpuTaskPerFrameMs = frameCount > 0 ? round(taskMs / frameCount) : 0;
  const gpuPerFrameMs = model.gpuFrames.length > 0 ? round(gpuTotalMs / model.gpuFrames.length) : gpuAvgTotalMs;
  const syncPerFrameMs = frameCount > 0 ? round((waitMs + rhiSyncMs) / frameCount) : 0;
  const uploadPerFrameBytes = gpuDriven.sampleCount > 0
    ? round(gpuDriven.totalUploadedBytes / gpuDriven.sampleCount, 1)
    : 0;
  const avgFrameMs = frameCount > 0 ? round(mean(frameEntries.map((entry) => entry.durationMs)) || frameStats.avgMs) : frameStats.avgMs;

  const metrics = {
    frameCount,
    avgFrameMs,
    cpuTaskPerFrameMs,
    cpuTotalPerFrameMs: frameCount > 0 ? round(cpuTotalMs / frameCount) : 0,
    gpuPerFrameMs,
    syncPerFrameMs,
    uploadPerFrameBytes,
    diagTotals: diag.totals,
    gpuAvailable,
    frameSource: model.frameSource,
    edgeSource: model.edgeSource,
  };
  const verdict = classifyBottleneck(metrics, { frameSource: model.frameSource });

  const report = {
    schemaVersion: REPORT_SCHEMA_VERSION,
    reportType: REPORT_TYPE,
    generatedAt: options.generatedAt ?? new Date().toISOString(),
    source: {
      input: source,
      inputType: model.kind,
      bundleType: model.bundleType,
      status: model.status,
      capture: model.capture,
      frameSource: model.frameSource,
      edgeSource: model.edgeSource,
      topK,
      notes,
    },
    frames: {
      ...frameStats,
      slowestFrame: frameEntries.length > 0 ? frameEntries.reduce((best, entry) => (entry.durationMs > best.durationMs ? entry : best)) : null,
      frameSource: model.frameSource,
      durations: frameEntries.slice(0, 240),
    },
    cpu: {
      totalMs: cpuTotalMs,
      taskMs: round(taskMs),
      waitMs: round(waitMs),
      rhiSyncMs: round(rhiSyncMs),
      frameScopeMs: round(frameScopeMs),
      spanCount: model.spans.length,
      top: cpuTop,
    },
    gpu: {
      available: gpuAvailable,
      frameCount: model.gpuFrames.length,
      totalMs: round(gpuTotalMs),
      avgTotalMs: gpuAvgTotalMs,
      p95TotalMs: gpuP95TotalMs,
      top: gpuTop,
    },
    parallelism,
    criticalPath,
    diag,
    gpuDriven,
    memory,
    bottleneck: {
      type: verdict.bottleneck,
      confidence: verdict.confidence,
      reasons: verdict.reasons,
    },
    metrics,
    findings: [],
    sourceMap: [],
    engineSummary: model.engineSummary,
    degraded: model.kind === 'perf_report' || usedEngineSummary,
  };

  report.findings = buildFindings(report);

  // ── source mapping (only when a repo root is available) ───────────────────────────────────
  const repoRoot = options.repoRoot ? path.resolve(options.repoRoot) : null;
  const targets = [
    ...report.cpu.top.slice(0, 6).map((row) => ({ target: row.name, kind: 'task', weight: row.totalMs })),
    ...report.gpu.top.slice(0, 4).map((row) => ({ target: row.name, kind: 'gpu', weight: row.totalMs })),
    ...report.criticalPath.nodes.slice(0, 4).map((node) => ({ target: node.name, kind: 'task', weight: node.durationMs })),
  ];
  const uniqueTargets = new Map();
  for (const entry of targets) {
    if (!uniqueTargets.has(entry.target)) {
      uniqueTargets.set(entry.target, entry);
    }
  }
  report.sourceMap = repoRoot === null
    ? mapHotspots([...uniqueTargets.keys()], { repoRoot: null })
    : mapHotspots([...uniqueTargets.keys()], { repoRoot, verify: true });

  return report;
}

/// @brief The empty critical path of a window that carries no trace.
export function emptyCriticalPath() {
  return {
    frame: 0,
    frameMs: 0,
    nodeCount: 0,
    totalMs: 0,
    wallMs: 0,
    sharePct: 0,
    waitGapUs: 0,
    maxGapNode: null,
    nodes: [],
    edgeCount: 0,
  };
}

/// @brief Turns a parsed document / JSON string / file path into `{document, source}`.
function resolveInput(input, options) {
  if (input !== null && typeof input === 'object') {
    return { document: input, source: options.source ?? '<memory>' };
  }
  if (typeof input !== 'string') {
    throw new Error('unsupported input: expected a file path, a JSON string or a parsed object');
  }
  const trimmed = input.trim();
  if (trimmed.startsWith('{')) {
    try {
      return { document: JSON.parse(trimmed), source: options.source ?? '<inline-json>' };
    } catch (error) {
      throw new Error(`the inline JSON is malformed: ${error.message}`);
    }
  }
  const { document, path: absolute } = readJsonFile(input);
  return { document, source: options.source ?? absolute };
}

/// @brief `analyze` on a file path (the CLI's `analyze --input=` path).
export function analyzeFile(filePath, options = {}) {
  return analyze(filePath, { ...options, source: options.source ?? path.resolve(filePath) });
}

export default { analyze, analyzeFile, normalizeDocument, computeCriticalPath, classifyBottleneck, buildFindings };
