/// @file
/// @brief The complete test suite of `Tools/MahoPerfAgent`.
///
/// Every case is deterministic: the DAG cases build a synthetic `perf_bundle.json` with exact
/// timestamps, so the critical path and the scheduling bubble are checked against hand-computed
/// numbers instead of "it ran without throwing". The only real-world input is
/// `build/runtime/bin/Release/Saved/scene3d_trace.json` (the offline Chrome Trace compatibility case),
/// and it is skipped with a diagnostic when the file is absent.
///
/// Temporary artefacts live under `build/perf_agent_test-*` INSIDE the workspace and are removed.

import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

import {
  analyze,
  analyzeFile,
  computeCriticalPath,
  normalizeDocument,
  percentileOf,
  REPORT_TYPE,
} from '../core/trace_analyzer.mjs';
import { diffReports } from '../core/baseline_diff.mjs';
import { mapHotspot, SOURCE_MAP } from '../core/source_mapper.mjs';
import { buildAgentJson, formatMarkdownReport } from '../core/report_formatter.mjs';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(HERE, '..', '..', '..');
const CLI = path.join(REPO_ROOT, 'Tools', 'MahoPerfAgent', 'cli.mjs');
const OFFLINE_TRACE = path.join(REPO_ROOT, 'build', 'runtime', 'bin', 'Release', 'Saved', 'scene3d_trace.json');

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Fixtures
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One span record in the exact shape `AgentPerfCollector::BuildBundleJson` emits.
function span(id, frame, name, cat, ts, dur, tid = 0) {
  return { id, frame, name, cat, tid, ts, dur };
}

/// @brief A `perf_bundle.json` skeleton: `schemaVersion:1` + the ten documented keys.
function makeBundle(overrides = {}) {
  return {
    schemaVersion: 1,
    bundleType: 'maho.perf_bundle',
    status: 'completed',
    capture: { targetFrames: 1, warmupFrames: 0, capturedFrames: 1, truncated: false },
    frames: [],
    nodes: [],
    edges: [],
    spans: [],
    gpuFrames: [],
    diagDeltas: [],
    gpuDriven: [],
    memory: [],
    analysis: null,
    ...overrides,
  };
}

/// @brief A bundle of `count` identical frames, each carrying one task span of `taskUs`.
function makeFlatBundle({ count = 10, taskUs = 2000, gpuMs = 0, waitUs = 0, frameUs = 16000, driven = null }) {
  const frames = [];
  const spans = [];
  const nodes = [];
  const edges = [];
  const gpuFrames = [];
  const gpuDriven = [];
  let id = 1;
  for (let index = 0; index < count; index += 1) {
    const frame = index + 1;
    const start = index * frameUs;
    frames.push({ frame, startUs: start, endUs: start + frameUs, durationUs: frameUs });
    const taskId = id++;
    nodes.push({ id: taskId, frame, name: 'Motion.Integrate' });
    spans.push(span(taskId, frame, 'Motion.Integrate', 'task', start + 100, taskUs));
    if (waitUs > 0) {
      const waitId = id++;
      nodes.push({ id: waitId, frame, name: 'TaskGraph.Wait' });
      spans.push(span(waitId, frame, 'TaskGraph.Wait', 'wait', start + 100 + taskUs + 50, waitUs));
      edges.push({ from: taskId, to: waitId });
    }
    if (gpuMs > 0) {
      gpuFrames.push({
        frame,
        gpuFrame: frame,
        passes: [{ name: 'Render.SceneClearPass', durationMs: gpuMs }],
        totalMs: gpuMs,
      });
    }
    if (driven !== null) {
      gpuDriven.push({ frame, ...driven });
    }
  }
  return makeBundle({ frames, nodes, edges, spans, gpuFrames, gpuDriven });
}

/// @brief Creates a temp directory inside the workspace (never `%TEMP%`).
function makeTempDir(prefix = 'perf_agent_test-') {
  const root = path.join(REPO_ROOT, 'build');
  fs.mkdirSync(root, { recursive: true });
  return fs.mkdtempSync(path.join(root, prefix));
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1. The DAG critical path and its scheduling bubble
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('critical path: Kahn + DP picks the longest chain and measures the scheduling bubble', () => {
  // The DAG of frame 1 (all times in MICROSECONDS, like the engine):
  //
  //   A (0..1000)  ->  B (1000..3000)  ->  D (4500..5500)
  //        \---------->  C (5000..5500)
  //
  // A->B->D costs 1000 + 2000 + 1000 = 4000 us; A->C costs 1500 us. D starts 1500 us after B ended
  // (3000 -> 4500), which is exactly the dispatch bubble of the chain.
  const bundle = makeBundle({
    capture: { targetFrames: 1, warmupFrames: 0, capturedFrames: 1, truncated: false },
    frames: [{ frame: 1, startUs: 0, endUs: 10000, durationUs: 10000 }],
    nodes: [
      { id: 1, frame: 1, name: 'A' },
      { id: 2, frame: 1, name: 'B' },
      { id: 3, frame: 1, name: 'C' },
      { id: 4, frame: 1, name: 'D' },
    ],
    edges: [{ from: 1, to: 2 }, { from: 2, to: 4 }, { from: 1, to: 3 }],
    spans: [
      span(1, 1, 'A', 'task', 0, 1000),
      span(2, 1, 'B', 'task', 1000, 2000),
      span(3, 1, 'C', 'task', 5000, 500),
      span(4, 1, 'D', 'task', 4500, 1000),
    ],
  });
  const model = normalizeDocument(bundle);
  assert.equal(model.edgeSource, 'trace');
  const path = computeCriticalPath(model, 1, 10000);

  assert.deepEqual(path.nodes.map((node) => node.name), ['A', 'B', 'D']);
  assert.equal(path.totalMs, 4, 'the DP accumulates every node duration on the chain');
  assert.equal(path.wallMs, 5.5, 'the wall span is first start -> last end');
  assert.equal(path.sharePct, 55, '5.5 ms of a 10 ms frame');
  assert.equal(path.waitGapUs, 1500, 'D was runnable at 3000 us but started at 4500 us');
  assert.equal(path.maxGapNode, 'D');
  assert.equal(path.nodeCount, 3);
  assert.equal(path.edgeCount, 3);

  // The bubble of the banal nodes is exactly zero: A has no predecessor, B starts when A ends.
  assert.equal(path.nodes[0].dispatchDelayUs, 0);
  assert.equal(path.nodes[1].dispatchDelayUs, 0);

  // The full analysis exposes the same chain at the top level.
  const report = analyze(bundle, { topK: 5 });
  assert.equal(report.criticalPath.frame, 1);
  assert.deepEqual(report.criticalPath.nodes.map((node) => node.name), ['A', 'B', 'D']);
  assert.equal(report.criticalPath.waitGapUs, 1500);
});

test('critical path: the DP is deterministic and agrees with a brute-force longest-path search', () => {
  // A random-but-fixed diamond mesh: 12 nodes, several equal-length paths (the tie-break must not drift).
  const edges = [];
  const spans = [];
  const timestamps = [0, 500, 900, 1400, 1800, 2300, 2600, 3100, 3500, 4000, 4400, 9000];
  for (let index = 0; index < 12; index += 1) {
    spans.push(span(index + 1, 1, `N${index}`, 'task', timestamps[index], 300 + (index % 3) * 100));
    if (index > 0) {
      edges.push({ from: index, to: index + 1 });
    }
    if (index + 3 < 12) {
      edges.push({ from: index + 1, to: index + 4 });
    }
  }
  const bundle = makeBundle({
    frames: [{ frame: 1, startUs: 0, endUs: 12000, durationUs: 12000 }],
    nodes: spans.map((entry) => ({ id: entry.id, frame: 1, name: entry.name })),
    edges,
    spans,
    capture: { targetFrames: 1, warmupFrames: 0, capturedFrames: 1, truncated: false },
  });
  const model = normalizeDocument(bundle);
  const first = computeCriticalPath(model, 1, 12000);
  const second = computeCriticalPath(model, 1, 12000);
  assert.deepEqual(first.nodes.map((node) => node.name), second.nodes.map((node) => node.name),
    'two runs of the same analysis must produce the same chain');

  // Brute force: enumerate every root-to-sink path and compare the total.
  const byId = new Map(spans.map((entry) => [entry.id, entry]));
  const succs = new Map();
  for (const edge of edges) {
    succs.set(edge.from, [...(succs.get(edge.from) ?? []), edge.to]);
  }
  let best = 0;
  const walk = (id, total) => {
    const next = succs.get(id) ?? [];
    const cost = total + byId.get(id).dur;
    if (next.length === 0) {
      best = Math.max(best, cost);
      return;
    }
    for (const succ of next) {
      walk(succ, cost);
    }
  };
  const hasPred = new Set(edges.map((edge) => edge.to));
  for (const entry of spans) {
    if (!hasPred.has(entry.id)) {
      walk(entry.id, 0);
    }
  }
  assert.equal(Math.round(first.wallMs * 1000) >= 0, true);
  assert.equal(Math.round((first.totalMs * 1000)), best, `DP total ${first.totalMs} ms vs brute force ${best} us`);
});

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2. The four bottleneck classifications
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('bottleneck: cpu_bound', () => {
  const report = analyze(makeFlatBundle({ count: 10, taskUs: 6000, gpuMs: 1, frameUs: 16000 }));
  assert.equal(report.bottleneck.type, 'cpu_bound');
  assert.ok(report.bottleneck.confidence > 0 && report.bottleneck.confidence <= 0.99);
  assert.match(report.bottleneck.reasons.join(' '), /CPU task work/);
  assert.ok(report.cpu.top.some((row) => row.name === 'Motion.Integrate' && row.category === 'task'));
});

test('bottleneck: gpu_bound', () => {
  const report = analyze(makeFlatBundle({ count: 10, taskUs: 2000, gpuMs: 12, frameUs: 16000 }));
  assert.equal(report.bottleneck.type, 'gpu_bound');
  assert.match(report.bottleneck.reasons.join(' '), /GPU passes total/);
  assert.equal(report.gpu.available, true);
  assert.equal(report.gpu.top[0].name, 'Render.SceneClearPass');
});

test('bottleneck: sync_stall', () => {
  const report = analyze(makeFlatBundle({ count: 10, taskUs: 1500, waitUs: 8000, gpuMs: 2, frameUs: 16000 }));
  assert.equal(report.bottleneck.type, 'sync_stall');
  assert.match(report.bottleneck.reasons.join(' '), /wait \+ rhi_sync/);
  assert.equal(report.cpu.waitMs > 0, true);
  assert.ok(report.parallelism.waitSharePct > 0);
});

test('bottleneck: upload_churn', () => {
  const driven = { instances: 9000, visible: 4000, scattered: 9000, drawCalls: 12, uploadedBytes: 12 * 1024 * 1024 };
  const report = analyze(makeFlatBundle({
    count: 10,
    taskUs: 1000,
    gpuMs: 1,
    frameUs: 16000,
    driven,
  }));
  assert.equal(report.bottleneck.type, 'upload_churn');
  assert.match(report.bottleneck.reasons.join(' '), /uploadedBytes\/frame/);
  assert.equal(report.gpuDriven.available, true);
  assert.equal(report.gpuDriven.totalUploadedBytes, 120 * 1024 * 1024);
  assert.ok(report.gpuDriven.avgCullRatio > 0.5);
});

test('bottleneck: balanced when nothing dominates', () => {
  const report = analyze(makeFlatBundle({ count: 10, taskUs: 2000, gpuMs: 2, frameUs: 16000 }));
  assert.equal(report.bottleneck.type, 'balanced');
  assert.ok(report.bottleneck.reasons.length >= 1);
});

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2b. GPU pass units: `gpuFrames[].passes[].durationMs` is ALREADY milliseconds
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('GPU pass table: millisecond passes are not rescaled to microseconds', () => {
  // Regression: `aggregateSpans` divides by 1000 (trace spans carry microseconds), but the GPU pass
  // table is already in milliseconds. Feeding it through the default scale shrank every pass by
  // 1000x -- `GPUDriven.Draw.0` at 28.72 ms became 0.03 ms / 0.1 %, contradicting the same report's
  // `GPU total / frame = 2.51 ms` and the engine's own `analysis.gpuHotspots`.
  const passPlan = [
    { name: 'GPUDriven.Draw.0', durationMs: 1.436 },
    { name: 'Render.SceneClearPass', durationMs: 0.536 },
    { name: 'UIFeature.Composite', durationMs: 0.536 },
  ];
  const frames = [];
  const gpuFrames = [];
  for (let index = 0; index < 20; index += 1) {
    const frame = index + 1;
    frames.push({ frame, startUs: index * 16000, endUs: index * 16000 + 16000, durationUs: 16000 });
    gpuFrames.push({
      frame,
      gpuFrame: frame,
      passes: passPlan.map((pass) => ({ name: pass.name, durationMs: pass.durationMs })),
      totalMs: 2.508,
    });
  }
  const report = analyze(makeBundle({ frames, gpuFrames }));

  const draw = report.gpu.top.find((row) => row.name === 'GPUDriven.Draw.0');
  assert.ok(draw !== undefined, 'the dominant GPU pass is in the Top-K table');
  assert.equal(draw.count, 20);
  // 20 frames x 1.436 ms -- the value the query pool measured, NOT 0.02872 ms.
  assert.equal(draw.totalMs, 28.72, 'totalMs is the real millisecond total');
  assert.equal(draw.avgMs, 1.436, 'avgMs is the real per-frame millisecond cost');
  assert.equal(draw.p50Ms, 1.436);
  assert.equal(draw.maxMs, 1.436);
  assert.equal(draw.sharePct, 57.3, 'sharePct is computed against the real GPU window total');
  assert.ok(draw.avgMs > 1, 'no GPU pass may have been shrunk by the microsecond assumption');

  // The window total is the sum of the real per-frame GPU totals, so the shares close on 100 %.
  assert.equal(report.gpu.totalMs, 50.16);
  assert.equal(report.gpu.avgTotalMs, 2.508, 'the per-frame GPU total agrees with the pass total / frames');
  const shareSum = report.gpu.top.reduce((total, row) => total + row.sharePct, 0);
  assert.ok(Math.abs(shareSum - 100) <= 0.5, `GPU pass shares must close on 100 %, got ${shareSum}`);

  // The same table must survive the markdown formatter with millisecond magnitudes.
  const markdown = formatMarkdownReport(report, null, { topK: 10 });
  assert.match(markdown, /GPUDriven\.Draw\.0/);
  assert.match(markdown, /28\.72/);
});

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3. Frame statistics + spike localisation
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('frame statistics: percentiles, the spike threshold and the spike frame list', () => {
  const durationsUs = [10000, 10000, 10000, 10000, 10000, 10000, 10000, 10000, 10000, 40000];
  const frames = durationsUs.map((durationUs, index) => ({
    frame: index + 1,
    startUs: index * 20000,
    endUs: index * 20000 + durationUs,
    durationUs,
  }));
  const spans = durationsUs.map((durationUs, index) => span(index + 1, index + 1, 'Motion.Integrate', 'task', index * 20000, 1000));
  const report = analyze(makeBundle({ frames, spans }));

  assert.equal(report.frames.count, 10);
  assert.equal(report.frames.p50Ms, 10);
  assert.equal(report.frames.maxMs, 40);
  // max(16.67, p50 * 1.5) == 16.67, so ONLY the 40 ms frame trips it.
  assert.equal(report.frames.spikeThresholdMs, 16.67);
  assert.equal(report.frames.spikeFrameCount, 1);
  assert.equal(report.frames.spikeFrames[0].frame, 10);
  assert.equal(report.frames.spikeFrames[0].durationMs, 40);
  assert.equal(report.frames.spikeFrames[0].ratioToP50, 4);
  // The critical path targets the SLOWEST frame by default.
  assert.equal(report.criticalPath.frame, 10);

  // `--critical-path=p95` retargets the same machinery.
  const p95 = analyze(makeBundle({ frames, spans }), { criticalPathFrame: 'p95' });
  assert.equal(p95.criticalPath.frame, 10, 'with 10 frames the P95 index IS the slowest frame');

  const lowSpike = analyze(makeFlatBundle({ count: 5, taskUs: 1000, frameUs: 5000 }));
  assert.equal(lowSpike.frames.spikeThresholdMs, 16.67, 'the 60 Hz floor always wins below 11 ms');
});

test('percentile utility matches the engine definition', () => {
  assert.equal(percentileOf([1, 2, 3, 4], 0.5), 2.5);
  assert.equal(percentileOf([], 0.5), 0);
  assert.equal(percentileOf([7], 0.95), 7);
  assert.equal(percentileOf([0, 10], 0.95), 9.5);
});

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4. IDiag anomalies + glitch frames
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('diag: window totals, anomaly list and the glitch frame each counter appeared on', () => {
  const diagDeltas = [
    { frame: 1, counters: { UploadedBytes: 1024, Overflow: 0, LostPages: 0, EvictedPages: 2, DeferredDrains: 0, StaleFeedback: 0, StackOverflow: 0, Micros: 10 } },
    { frame: 2, counters: { UploadedBytes: 2048, Overflow: 1, LostPages: 0, EvictedPages: 0, DeferredDrains: 0, StaleFeedback: 0, StackOverflow: 0, Micros: 12 } },
    { frame: 3, counters: { UploadedBytes: 4096, Overflow: 0, LostPages: 3, EvictedPages: 0, DeferredDrains: 1, StaleFeedback: 0, StackOverflow: 0, Micros: 11 } },
  ];
  const report = analyze(makeBundle({
    frames: [1, 2, 3].map((frame) => ({ frame, startUs: frame * 16000, endUs: frame * 16000 + 16000, durationUs: 16000 })),
    diagDeltas,
  }));

  assert.equal(report.diag.available, true);
  assert.equal(report.diag.totals.UploadedBytes, 7168);
  assert.equal(report.diag.totals.Overflow, 1);
  assert.equal(report.diag.totals.LostPages, 3);
  assert.equal(report.diag.totals.EvictedPages, 2);
  assert.deepEqual(report.diag.anomalies.map((entry) => entry.counter).sort(), 
    ['DeferredDrains', 'EvictedPages', 'LostPages', 'Overflow']);
  assert.equal(report.diag.glitchFrameCount, 3, 'every frame of the fixture tripped at least one counter');
  assert.deepEqual(report.diag.glitchFrames.map((entry) => entry.frame), [1, 2, 3]);
  assert.match(report.diag.glitchFrames[0].reasons.join(','), /EvictedPages=2/);
  // An anomaly must surface as a finding too.
  assert.ok(report.findings.some((finding) => finding.category === 'diag-counter'));
});

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5. Offline Chrome Trace compatibility (`scene3d_trace.json`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('offline chrome trace: scene3d_trace.json is parsed and analysed', (t) => {
  if (!fs.existsSync(OFFLINE_TRACE)) {
    t.diagnostic(`skipped: ${OFFLINE_TRACE} is absent`);
    return;
  }
  const report = analyzeFile(OFFLINE_TRACE, { topK: 20 });
  assert.equal(report.source.inputType, 'chrome_trace');
  assert.equal(report.source.frameSource, 'gap', 'the legacy trace carries no args.frame');
  assert.equal(report.source.edgeSource, 'synthesized_thread_order');
  assert.ok(report.frames.count > 0, 'frames must be inferred from the idle gaps');
  assert.ok(report.cpu.top.length > 0);
  assert.ok(report.cpu.top.some((row) => row.name === 'Motion.Integrate'), 'the ECS node must be a hotspot');
  assert.ok(report.criticalPath.nodeCount > 0, 'the synthesised chain must still produce a critical path');
  assert.ok(['cpu_bound', 'gpu_bound', 'sync_stall', 'upload_churn', 'balanced', 'unknown']
    .includes(report.bottleneck.type));
  assert.equal(report.source.notes.length > 0, true, 'the approximation must be documented in the report');
  assert.equal(REPORT_TYPE, 'maho.perf_report');
});

test('offline chrome trace: args.frame wins over gap inference', () => {
  const traceEvents = [];
  for (let frame = 1; frame <= 3; frame += 1) {
    const base = frame * 100000;
    traceEvents.push({ name: 'Motion.Integrate', cat: 'task', ph: 'X', tid: 1, ts: base, dur: 500, args: { frame } });
    traceEvents.push({ name: 'Render.SubmitFrame', cat: 'task', ph: 'X', tid: 2, ts: base + 600, dur: 400, args: { frame } });
  }
  const report = analyze({ traceEvents });
  assert.equal(report.source.frameSource, 'args.frame');
  assert.equal(report.frames.count, 3);
  assert.equal(report.frames.p50Ms, 1, 'min(ts) .. max(ts+dur) of one frame is 1 ms');
});

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6. The source mapper
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('source mapper: the curated table covers every documented family', () => {
  const required = [
    'Motion.Integrate', 'SceneMirror.PublishSnapshot', 'Render.SceneClearPass', 'RHI.WaitInFlightFence',
    'GPUDriven.Upload', 'UIFeature.DrawUI', 'TaskGraph.Wait', 'TaskSystem.AdvanceWait', 'Runtime.OnFrame',
    'PostProcess.Bloom', 'Terrain.Update', 'Foliage.Scatter', 'Water.Draw', 'VolumetricCloud.Render',
    'VirtualShadowMap.PageAlloc', 'SurfaceCache.Capture', 'VoxelSDF.Bake',
  ];
  for (const name of required) {
    const mapping = mapHotspot(name);
    assert.equal(mapping.matched, true, `${name} must be in the curated table`);
    assert.ok(mapping.files.length > 0, `${name} must list at least one candidate file`);
  }
  assert.ok(SOURCE_MAP.length >= 17);
});

test('source mapper: repo paths are verified on disk and the symbol is found', () => {
  const motion = mapHotspot('Motion.Integrate', { repoRoot: REPO_ROOT });
  assert.equal(motion.matched, true);
  assert.equal(motion.files[0].exists, true, 'Samples/AgentHost/Private/Main.cpp must exist');
  assert.equal(motion.files[0].symbolFound, true, '"Motion.Integrate" is a string literal in that file');

  const clear = mapHotspot('Render.SceneClearPass', { repoRoot: REPO_ROOT });
  const renderKit = clear.files.find((file) => file.path.endsWith('RenderKitModule.cpp'));
  assert.ok(renderKit !== undefined);
  assert.equal(renderKit.exists, true);
  assert.equal(renderKit.symbolFound, true);

  const wait = mapHotspot('TaskGraph.Wait', { repoRoot: REPO_ROOT });
  assert.ok(wait.files.every((file) => file.exists === true), 'both TaskGraph files must exist');

  // An unknown family falls back to the filename scan instead of lying.
  const unknown = mapHotspot('TotallyUnknown.System', { repoRoot: REPO_ROOT });
  assert.equal(unknown.matched, false);
  assert.equal(unknown.system, 'unmapped');
});

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7. Baseline diff + gate
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('baseline diff: a 5% regression passes the default gate, a 30% one fails it', () => {
  const baseline = analyze(makeFlatBundle({ count: 10, taskUs: 2000, gpuMs: 2, frameUs: 16000 }));
  const small = analyze(makeFlatBundle({ count: 10, taskUs: 2000, gpuMs: 2, frameUs: 16800 }));
  const large = analyze(makeFlatBundle({ count: 10, taskUs: 2000, gpuMs: 2, frameUs: 20800 }));

  const pass = diffReports(baseline, small);
  assert.equal(pass.passed, true);
  assert.equal(pass.regressions.length, 0);
  assert.equal(pass.frames.p50.deltaMs, 0.8);
  assert.equal(pass.frames.p50.deltaPct, 5);

  const fail = diffReports(baseline, large);
  assert.equal(fail.passed, false);
  assert.ok(fail.regressions.some((entry) => entry.gate === 'maxP95RegressionPct'));
  assert.ok(fail.regressions.some((entry) => entry.gate === 'maxAvgRegressionPct'));
  assert.equal(fail.frames.p95.deltaPct, 30);
});

test('baseline diff: the GPU and IDiag gates fire independently', () => {
  const baseline = analyze(makeFlatBundle({ count: 6, taskUs: 2000, gpuMs: 2, frameUs: 16000 }));
  const slowerGpu = analyze(makeFlatBundle({ count: 6, taskUs: 2000, gpuMs: 4, frameUs: 16000 }));
  const gpuDiff = diffReports(baseline, slowerGpu);
  assert.equal(gpuDiff.passed, false);
  assert.ok(gpuDiff.regressions.some((entry) => entry.gate === 'maxGpuRegressionMs'));
  assert.equal(gpuDiff.gpu.avg.deltaMs, 2);

  const withDiag = analyze(makeBundle({
    frames: [{ frame: 1, startUs: 0, endUs: 16000, durationUs: 16000 }],
    diagDeltas: [{ frame: 1, counters: { UploadedBytes: 1024, Overflow: 2 } }],
  }));
  const cleanDiag = analyze(makeBundle({
    frames: [{ frame: 1, startUs: 0, endUs: 16000, durationUs: 16000 }],
    diagDeltas: [{ frame: 1, counters: { UploadedBytes: 1024, Overflow: 0 } }],
  }));
  const diagDiff = diffReports(cleanDiag, withDiag);
  assert.equal(diagDiff.passed, false);
  assert.deepEqual(diagDiff.diag.newAnomalies.map((entry) => entry.counter), ['Overflow']);

  // A relaxed budget must let the same pair through.
  const relaxed = diffReports(cleanDiag, withDiag, { maxDiagNewAnomalies: 4 });
  assert.equal(relaxed.passed, true);
});

test('baseline diff: per-task and per-pass deltas are reported with a status', () => {
  const baseline = analyze(makeFlatBundle({ count: 6, taskUs: 2000, gpuMs: 2, frameUs: 16000 }));
  const current = analyze(makeBundle({
    frames: [1, 2, 3, 4, 5, 6].map((frame) => ({ frame, startUs: frame * 16000, endUs: frame * 16000 + 16000, durationUs: 16000 })),
    spans: [1, 2, 3, 4, 5, 6].map((frame) => span(frame, frame, 'Motion.Integrate', 'task', frame * 16000 + 100, 4000)),
    gpuFrames: [1, 2, 3, 4, 5, 6].map((frame) => ({
      frame, gpuFrame: frame, passes: [{ name: 'Render.SceneClearPass', durationMs: 2 }], totalMs: 2,
    })),
  }));
  const result = diffReports(baseline, current);
  const cpuRow = result.cpuDeltas.find((entry) => entry.name === 'Motion.Integrate');
  assert.ok(cpuRow !== undefined);
  assert.equal(cpuRow.status, 'regressed', '2 ms -> 4 ms per frame is a regression');
  assert.equal(cpuRow.deltaMs, 12);
  const gpuRow = result.gpuDeltas.find((entry) => entry.name === 'Render.SceneClearPass');
  assert.equal(gpuRow.status, 'unchanged');
});

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8. Formatters
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('agent JSON is strictly smaller than the full report and keeps the invariants', () => {
  const report = analyze(makeFlatBundle({ count: 8, taskUs: 3000, gpuMs: 3, frameUs: 16000 }), { topK: 5 });
  const agent = buildAgentJson(report);
  const full = JSON.stringify(report);
  const compact = JSON.stringify(agent);
  assert.ok(compact.length < full.length * 0.6, `agent JSON ${compact.length} vs report ${full.length}`);
  assert.equal(agent.type, 'maho.perf_agent');
  assert.equal(agent.bottleneck.type, report.bottleneck.type);
  assert.equal(agent.frames.p95, report.frames.p95Ms);
  assert.ok(Array.isArray(agent.cpu) && agent.cpu.length <= 5);
  assert.equal(agent.cpu[0].n, 'Motion.Integrate');
  assert.equal(agent.crit.chain.length, report.criticalPath.nodeCount);
});

test('markdown report carries every section', () => {
  const report = analyze(makeFlatBundle({ count: 8, taskUs: 3000, gpuMs: 3, frameUs: 16000 }), {
    topK: 5, repoRoot: REPO_ROOT,
  });
  const markdown = formatMarkdownReport(report, null, { topK: 5 });
  for (const section of [
    '# Maho performance hotspot report', '## Verdict', '## Key metrics', '## CPU Top-5',
    '## GPU Top-5', '## Critical path', '## Spike frames', '## IDiag counters',
    '## GPU-Driven & memory', '## Findings', '## Candidate source locations',
  ]) {
    assert.ok(markdown.includes(section), `missing section: ${section}`);
  }
  const diff = diffReports(report, report);
  assert.ok(formatMarkdownReport(report, diff).includes('## Baseline comparison'));
  const diffOnly = formatMarkdownReport(null, diff);
  assert.ok(diffOnly.startsWith('# Maho performance baseline diff'));
  assert.ok(!diffOnly.includes('## CPU Top-5'), 'a diff-only report must not claim to be an analysis');
});

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 9. CLI end to end
// ══════════════════════════════════════════════════════════════════════════════════════════════════

test('CLI: analyze writes the JSON + Markdown and prints the compact agent JSON', () => {
  const directory = makeTempDir();
  try {
    const bundlePath = path.join(directory, 'perf_bundle.json');
    fs.writeFileSync(bundlePath, JSON.stringify(makeFlatBundle({ count: 6, taskUs: 3000, gpuMs: 3 }), null, 2));
    const outJson = path.join(directory, 'out', 'report.json');
    const outMd = path.join(directory, 'out', 'report.md');

    const run = spawnSync(process.execPath, [
      CLI, 'analyze', `--input=${bundlePath}`, `--out-json=${outJson}`, `--out-md=${outMd}`,
      `--repo-root=${REPO_ROOT}`, '--top-k=5', '--json',
    ], { cwd: REPO_ROOT, encoding: 'utf8' });
    assert.equal(run.status, 0, run.stderr);
    const agent = JSON.parse(run.stdout);
    assert.equal(agent.type, 'maho.perf_agent');
    assert.equal(agent.src.kind, 'perf_bundle');
    assert.ok(fs.existsSync(outJson));
    assert.ok(fs.existsSync(outMd));
    const written = JSON.parse(fs.readFileSync(outJson, 'utf8'));
    assert.equal(written.reportType, 'maho.perf_report');
    assert.ok(fs.readFileSync(outMd, 'utf8').includes('## Verdict'));
  } finally {
    fs.rmSync(directory, { recursive: true, force: true });
  }
});

test('CLI: analyze without --json prints the summary line, and bad arguments exit 2', () => {
  const directory = makeTempDir();
  try {
    const bundlePath = path.join(directory, 'perf_bundle.json');
    fs.writeFileSync(bundlePath, JSON.stringify(makeFlatBundle({ count: 4 })));
    const summary = spawnSync(process.execPath, [CLI, 'analyze', `--input=${bundlePath}`], { cwd: REPO_ROOT, encoding: 'utf8' });
    assert.equal(summary.status, 0, summary.stderr);
    assert.match(summary.stdout, /bottleneck=/);

    const badTopK = spawnSync(process.execPath, [CLI, 'analyze', `--input=${bundlePath}`, '--top-k=999'], { cwd: REPO_ROOT, encoding: 'utf8' });
    assert.equal(badTopK.status, 2);
    assert.match(badTopK.stderr, /--top-k/);

    const missingInput = spawnSync(process.execPath, [CLI, 'analyze'], { cwd: REPO_ROOT, encoding: 'utf8' });
    assert.equal(missingInput.status, 2);
    assert.match(missingInput.stderr, /--input/);

    const unknown = spawnSync(process.execPath, [CLI, 'bogus'], { cwd: REPO_ROOT, encoding: 'utf8' });
    assert.equal(unknown.status, 2);

    const help = spawnSync(process.execPath, [CLI, '--help'], { cwd: REPO_ROOT, encoding: 'utf8' });
    assert.equal(help.status, 0);
    for (const command of ['analyze', 'capture', 'diff', '--bus-port', '--mcp-port']) {
      assert.ok(help.stdout.includes(command), `--help must document ${command}`);
    }
  } finally {
    fs.rmSync(directory, { recursive: true, force: true });
  }
});

test('CLI: diff gates on exit code 0 / 1 and writes the markdown', () => {
  const directory = makeTempDir();
  try {
    const baselinePath = path.join(directory, 'baseline.json');
    const samePath = path.join(directory, 'same.json');
    const worsePath = path.join(directory, 'worse.json');
    fs.writeFileSync(baselinePath, JSON.stringify(analyze(makeFlatBundle({ count: 8, taskUs: 2000, gpuMs: 2, frameUs: 16000 }))));
    fs.writeFileSync(samePath, JSON.stringify(analyze(makeFlatBundle({ count: 8, taskUs: 2000, gpuMs: 2, frameUs: 16000 }))));
    fs.writeFileSync(worsePath, JSON.stringify(analyze(makeFlatBundle({ count: 8, taskUs: 2000, gpuMs: 2, frameUs: 24000 }))));

    const pass = spawnSync(process.execPath, [
      CLI, 'diff', `--baseline=${baselinePath}`, `--current=${samePath}`, '--json',
    ], { cwd: REPO_ROOT, encoding: 'utf8' });
    assert.equal(pass.status, 0, pass.stderr);
    const parsed = JSON.parse(pass.stdout);
    assert.equal(parsed.passed, true);
    assert.equal(parsed.frames.p95.deltaMs, 0);

    const outMd = path.join(directory, 'diff.md');
    const fail = spawnSync(process.execPath, [
      CLI, 'diff', `--baseline=${baselinePath}`, `--current=${worsePath}`, '--json', `--out-md=${outMd}`,
    ], { cwd: REPO_ROOT, encoding: 'utf8' });
    assert.equal(fail.status, 1, 'a failed gate must exit 1');
    const failed = JSON.parse(fail.stdout);
    assert.equal(failed.passed, false);
    assert.ok(failed.regressions.length > 0);
    assert.ok(fs.readFileSync(outMd, 'utf8').includes('FAILED'));

    // A relaxed budget turns the same pair into a pass.
    const relaxed = spawnSync(process.execPath, [
      CLI, 'diff', `--baseline=${baselinePath}`, `--current=${worsePath}`, '--max-p95-regression-pct=1000',
      '--max-avg-regression-pct=1000', '--max-gpu-regression-ms=1000',
    ], { cwd: REPO_ROOT, encoding: 'utf8' });
    assert.equal(relaxed.status, 0, relaxed.stderr);
  } finally {
    fs.rmSync(directory, { recursive: true, force: true });
  }
});

test('CLI: capture rejects a missing / doubled transport before connecting', () => {
  const noPort = spawnSync(process.execPath, [CLI, 'capture'], { cwd: REPO_ROOT, encoding: 'utf8' });
  assert.equal(noPort.status, 2);
  assert.match(noPort.stderr, /--bus-port/);

  const both = spawnSync(process.execPath, [CLI, 'capture', '--bus-port=1', '--mcp-port=2'], { cwd: REPO_ROOT, encoding: 'utf8' });
  assert.equal(both.status, 2);

  const badFrames = spawnSync(process.execPath, [CLI, 'capture', '--bus-port=1', '--frames=0'], { cwd: REPO_ROOT, encoding: 'utf8' });
  assert.equal(badFrames.status, 2);
});
