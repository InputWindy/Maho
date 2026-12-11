/// @file
/// @brief Baseline vs current comparison with a regression GATE (exit code / `passed` flag).
///
/// WHAT IT ACCEPTS
///   Three document shapes, because three surfaces produce one:
///   - a `maho.perf_report` of `trace_analyzer.mjs` (`frames.*`, `cpu.top`, `gpu.*`, `diag.totals`);
///   - the `analysis` summary of a `perf_bundle.json` (`frameStats`, `cpuHotspots`, `gpuHotspots`,
///     `diagAnomalies`) -- what the engine's own collector computes;
///   - a `perf.get_report` document (`summary` + optional `frames`).
///   `reportView()` normalises all three into the same handful of numbers, so the gate never depends on
///   which surface captured the run.
///
/// THE GATE
///   Four independent budgets, each with a documented default:
///     `--max-p95-regression-pct` (10)  the frame P95 may not grow more than N %;
///     `--max-avg-regression-pct` (10)  same for the frame average;
///     `--max-gpu-regression-ms`  (1.0) the GPU total average may not grow more than N ms;
///     `--max-diag-new-anomalies` (0)   how many IDiag counters may go from zero to non-zero.
///   `passed` is `regressions.length === 0`; the CLI turns that into exit code 1.
///
/// ZERO DEPENDENCIES.

import { percentileOf, round } from './trace_analyzer.mjs';

/** @brief The default gate budgets (each mirrors a CLI flag). */
export const DEFAULT_GATES = Object.freeze({
  maxP95RegressionPct: 10,
  maxAvgRegressionPct: 10,
  maxGpuRegressionMs: 1.0,
  maxDiagNewAnomalies: 0,
});

/// @brief Reads `a.b.c` without throwing.
function pick(object, path) {
  let cursor = object;
  for (const key of String(path).split('.')) {
    if (cursor === null || cursor === undefined || typeof cursor !== 'object') {
      return undefined;
    }
    cursor = cursor[key];
  }
  return cursor;
}

/// @brief `Number(value)` or `fallback` when it is not finite.
function numberOr(value, fallback = 0) {
  const number = Number(value);
  return Number.isFinite(number) ? number : fallback;
}

/**
 * @brief Normalises one of the three document shapes into the comparison view.
 *
 * @param {object} document
 * @param {string} [label='document']
 * @returns {{label:string, kind:string, frames:{count:number,avgMs:number,p50Ms:number,p95Ms:number,maxMs:number},
 *           cpu:Array<{key:string,name:string,category:string,totalMs:number}>,
 *           gpu:Array<{name:string,totalMs:number}>, gpuAvgMs:number, gpuP95Ms:number,
 *           diag:Record<string,number>, bottleneck:string}}
 */
export function reportView(document, label = 'document') {
  const source = document ?? {};

  // ── shape 1: our own report ─────────────────────────────────────────────────────────────────
  if (source.reportType === 'maho.perf_report' || (source.frames && source.cpu && source.bottleneck)) {
    const frames = source.frames ?? {};
    return {
      label,
      kind: 'maho.perf_report',
      frames: {
        count: numberOr(frames.count),
        avgMs: numberOr(frames.avgMs),
        p50Ms: numberOr(frames.p50Ms),
        p95Ms: numberOr(frames.p95Ms),
        maxMs: numberOr(frames.maxMs),
      },
      cpu: (Array.isArray(source.cpu?.top) ? source.cpu.top : []).map((row) => ({
        key: `${row.name}\u0000${row.category ?? 'task'}`,
        name: String(row.name ?? ''),
        category: String(row.category ?? 'task'),
        totalMs: numberOr(row.totalMs),
      })),
      gpu: (Array.isArray(source.gpu?.top) ? source.gpu.top : []).map((row) => ({
        name: String(row.name ?? ''),
        totalMs: numberOr(row.totalMs),
      })),
      gpuAvgMs: numberOr(source.gpu?.avgTotalMs),
      gpuP95Ms: numberOr(source.gpu?.p95TotalMs),
      diag: normaliseDiagTotals(source.diag?.totals),
      bottleneck: String(source.bottleneck?.type ?? 'unknown'),
    };
  }

  // ── shape 2 / 3: the engine summary (bundle `analysis`, or `perf.get_report.summary`) ──────
  const summary = source.analysis ?? source.summary ?? source;
  const stats = summary.frameStats ?? {};
  const cpuRows = Array.isArray(summary.cpuHotspots) ? summary.cpuHotspots : [];
  const gpuRows = Array.isArray(summary.gpuHotspots) ? summary.gpuHotspots : [];
  const gpuFrameTotals = Array.isArray(source.gpuFrames)
    ? source.gpuFrames.map((frame) => numberOr(frame.totalMs))
    : [];

  return {
    label,
    kind: source.bundleType === 'maho.perf_bundle' ? 'perf_bundle' : 'engine_summary',
    frames: {
      count: numberOr(stats.frameCount ?? stats.count),
      avgMs: numberOr(stats.avgMs),
      p50Ms: numberOr(stats.p50Ms),
      p95Ms: numberOr(stats.p95Ms),
      maxMs: numberOr(stats.maxMs),
    },
    cpu: cpuRows.map((row) => ({
      key: `${row.name}\u0000${row.category ?? 'task'}`,
      name: String(row.name ?? ''),
      category: String(row.category ?? 'task'),
      totalMs: numberOr(row.totalMs),
    })),
    gpu: gpuRows.map((row) => ({ name: String(row.name ?? ''), totalMs: numberOr(row.totalMs) })),
    gpuAvgMs: gpuFrameTotals.length > 0
      ? round(gpuFrameTotals.reduce((total, value) => total + value, 0) / gpuFrameTotals.length)
      : averageOf(gpuRows),
    gpuP95Ms: gpuFrameTotals.length > 0 ? round(percentileOf(gpuFrameTotals, 0.95)) : 0,
    diag: normaliseDiagTotals(summary.diagAnomalies),
    bottleneck: String(summary.bottleneck ?? 'unknown'),
  };
}

/// @brief Means `totalMs` of a hotspot table (the fallback GPU average of a summary-only document).
function averageOf(rows) {
  if (rows.length === 0) {
    return 0;
  }
  return round(rows.reduce((total, row) => total + numberOr(row.totalMs), 0) / rows.length);
}

/// @brief Keeps only the numeric members of a `diagAnomalies` / `diag.totals` bag.
function normaliseDiagTotals(bag) {
  const totals = {};
  if (bag === null || typeof bag !== 'object') {
    return totals;
  }
  for (const [key, value] of Object.entries(bag)) {
    if (key === 'available' || typeof value !== 'number') {
      continue;
    }
    totals[key] = value;
  }
  return totals;
}

/**
 * @brief `{ deltaMs, deltaPct }` with a guard for a zero baseline.
 *
 * `deltaPct` is `null` when the baseline is 0 (a percentage of nothing is not a number), which is what
 * the markdown table prints as `n/a` instead of an infinite growth.
 */
export function delta(baselineValue, currentValue) {
  const base = numberOr(baselineValue);
  const current = numberOr(currentValue);
  const deltaMs = current - base;
  return {
    baselineMs: round(base),
    currentMs: round(current),
    deltaMs: round(deltaMs),
    deltaPct: base > 0 ? round((deltaMs / base) * 100, 2) : null,
  };
}

/// @brief Diffs two hotspot tables by name, returning every row that moved.
function diffTable(baselineRows, currentRows, keyOf, thresholdPct) {
  const baselineByKey = new Map(baselineRows.map((row) => [keyOf(row), row]));
  const currentByKey = new Map(currentRows.map((row) => [keyOf(row), row]));
  const keys = [...new Set([...baselineByKey.keys(), ...currentByKey.keys()])];
  const rows = [];
  for (const key of keys) {
    const before = baselineByKey.get(key);
    const after = currentByKey.get(key);
    const beforeMs = before?.totalMs ?? 0;
    const afterMs = after?.totalMs ?? 0;
    const changed = delta(beforeMs, afterMs);
    let status = 'unchanged';
    if (before === undefined && after !== undefined) {
      status = 'added';
    } else if (before !== undefined && after === undefined) {
      status = 'removed';
    } else if (changed.deltaMs > 0 && (changed.deltaPct === null || changed.deltaPct > thresholdPct)) {
      status = 'regressed';
    } else if (changed.deltaMs < 0 && (changed.deltaPct === null || changed.deltaPct < -thresholdPct)) {
      status = 'improved';
    }
    rows.push({
      name: (after ?? before).name,
      ...(key.includes('\u0000') ? { category: (after ?? before).category } : {}),
      ...changed,
      status,
    });
  }
  rows.sort((left, right) => Math.abs(right.deltaMs) - Math.abs(left.deltaMs)
    || (left.name < right.name ? -1 : left.name > right.name ? 1 : 0));
  return rows;
}

/**
 * @brief Compares two reports and applies the regression gate.
 *
 * @param {object} baselineDocument
 * @param {object} currentDocument
 * @param {object} [options]
 * @param {number} [options.maxP95RegressionPct=10]
 * @param {number} [options.maxAvgRegressionPct=10]
 * @param {number} [options.maxGpuRegressionMs=1.0]
 * @param {number} [options.maxDiagNewAnomalies=0]
 * @param {number} [options.taskChangeThresholdPct=5] Per-task / per-pass noise floor of the tables.
 * @param {string} [options.baselineLabel='baseline']
 * @param {string} [options.currentLabel='current']
 * @returns {object} The diff document (`passed`, `regressions`, `improvements`, the tables, ...).
 */
export function diffReports(baselineDocument, currentDocument, options = {}) {
  const gates = {
    maxP95RegressionPct: numberOr(options.maxP95RegressionPct, DEFAULT_GATES.maxP95RegressionPct),
    maxAvgRegressionPct: numberOr(options.maxAvgRegressionPct, DEFAULT_GATES.maxAvgRegressionPct),
    maxGpuRegressionMs: numberOr(options.maxGpuRegressionMs, DEFAULT_GATES.maxGpuRegressionMs),
    maxDiagNewAnomalies: numberOr(options.maxDiagNewAnomalies, DEFAULT_GATES.maxDiagNewAnomalies),
  };
  const thresholdPct = numberOr(options.taskChangeThresholdPct, 5);
  const baseline = reportView(baselineDocument, options.baselineLabel ?? 'baseline');
  const current = reportView(currentDocument, options.currentLabel ?? 'current');

  const frameComparison = {
    avg: delta(baseline.frames.avgMs, current.frames.avgMs),
    p50: delta(baseline.frames.p50Ms, current.frames.p50Ms),
    p95: delta(baseline.frames.p95Ms, current.frames.p95Ms),
    max: delta(baseline.frames.maxMs, current.frames.maxMs),
    frameCount: { baseline: baseline.frames.count, current: current.frames.count },
  };
  const gpuComparison = {
    avg: delta(baseline.gpuAvgMs, current.gpuAvgMs),
    p95: delta(baseline.gpuP95Ms, current.gpuP95Ms),
  };

  const cpuDeltas = diffTable(baseline.cpu, current.cpu, (row) => row.key ?? `${row.name}\u0000${row.category}`, thresholdPct);
  const gpuDeltas = diffTable(baseline.gpu, current.gpu, (row) => row.name, thresholdPct);

  // ── the gate ───────────────────────────────────────────────────────────────────────────────
  const regressions = [];
  const improvements = [];
  const fail = (gate, message, evidence) => regressions.push({ gate, message, evidence });

  const p95 = frameComparison.p95;
  if (p95.deltaPct !== null && p95.deltaPct > gates.maxP95RegressionPct) {
    fail('maxP95RegressionPct',
      `frame P95 grew ${p95.deltaPct}% (${p95.baselineMs} ms -> ${p95.currentMs} ms), budget ${gates.maxP95RegressionPct}%`,
      p95);
  } else if (p95.deltaPct !== null && p95.deltaPct < -gates.maxP95RegressionPct) {
    improvements.push({ gate: 'maxP95RegressionPct', message: `frame P95 dropped ${Math.abs(p95.deltaPct)}%`, evidence: p95 });
  }

  const avg = frameComparison.avg;
  if (avg.deltaPct !== null && avg.deltaPct > gates.maxAvgRegressionPct) {
    fail('maxAvgRegressionPct',
      `frame average grew ${avg.deltaPct}% (${avg.baselineMs} ms -> ${avg.currentMs} ms), budget ${gates.maxAvgRegressionPct}%`,
      avg);
  } else if (avg.deltaPct !== null && avg.deltaPct < -gates.maxAvgRegressionPct) {
    improvements.push({ gate: 'maxAvgRegressionPct', message: `frame average dropped ${Math.abs(avg.deltaPct)}%`, evidence: avg });
  }

  if (gpuComparison.avg.deltaMs > gates.maxGpuRegressionMs) {
    fail('maxGpuRegressionMs',
      `GPU total average grew ${gpuComparison.avg.deltaMs} ms (${gpuComparison.avg.baselineMs} ms -> `
      + `${gpuComparison.avg.currentMs} ms), budget ${gates.maxGpuRegressionMs} ms`,
      gpuComparison.avg);
  } else if (gpuComparison.avg.deltaMs < -gates.maxGpuRegressionMs) {
    improvements.push({ gate: 'maxGpuRegressionMs', message: `GPU total average dropped ${Math.abs(gpuComparison.avg.deltaMs)} ms`, evidence: gpuComparison.avg });
  }

  const newAnomalies = [];
  for (const [counter, value] of Object.entries(current.diag)) {
    const before = numberOr(baseline.diag[counter]);
    if (value > 0 && before === 0) {
      newAnomalies.push({ counter, baseline: 0, current: value });
    }
  }
  if (newAnomalies.length > gates.maxDiagNewAnomalies) {
    fail('maxDiagNewAnomalies',
      `${newAnomalies.length} IDiag counter(s) went from zero to non-zero, budget ${gates.maxDiagNewAnomalies}`,
      { newAnomalies });
  }

  return {
    schemaVersion: 1,
    reportType: 'maho.perf_diff',
    generatedAt: options.generatedAt ?? new Date().toISOString(),
    baseline: { label: baseline.label, kind: baseline.kind, bottleneck: baseline.bottleneck, frames: baseline.frames },
    current: { label: current.label, kind: current.kind, bottleneck: current.bottleneck, frames: current.frames },
    gates,
    passed: regressions.length === 0,
    frames: frameComparison,
    gpu: gpuComparison,
    cpuDeltas,
    gpuDeltas,
    regressions,
    improvements,
    diag: {
      baseline: baseline.diag,
      current: current.diag,
      newAnomalies,
    },
  };
}

/// @brief Parses one numeric CLI value with a precise error (the CLI maps it to exit code 2).
export function parseGateValue(name, raw, { min = -Infinity, max = Infinity } = {}) {
  const value = Number(raw);
  if (!Number.isFinite(value) || value < min || value > max) {
    throw new RangeError(`--${name} must be a number in [${min}, ${max}] (got ${raw})`);
  }
  return value;
}

export default { diffReports, reportView, delta, DEFAULT_GATES };
